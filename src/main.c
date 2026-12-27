#include <errno.h>
#include <locale.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "alerts.h"
#include "collectors.h"
#include "common.h"
#include "config.h"
#include "daemon.h"
#include "feishu.h"
#include "history.h"
#include "i18n.h"
#include "report.h"
#include "storage.h"
#include "ui.h"
#include "util.h"

static void set_err(char *buf, size_t bufsz, const char *fmt, ...) {
    if (!buf || bufsz == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, bufsz, fmt, ap);
    va_end(ap);
}

/* Print a localized message containing one %s placeholder (without printf
 * format-string hazards for translated text). */
static void print_i18n_1(FILE *out, const char *key, const char *arg) {
    const char *fmt = i18n_get(key);
    const char *mark = strstr(fmt, "%s");
    if (!mark) {
        fputs(fmt, out);
        return;
    }
    fwrite(fmt, 1, (size_t)(mark - fmt), out);
    fputs(arg ? arg : "", out);
    fputs(mark + 2, out);
}

static void print_i18n_2(FILE *out, const char *key, const char *arg1,
                         const char *arg2) {
    const char *fmt = i18n_get(key);
    const char *m1 = strstr(fmt, "%s");
    if (!m1) {
        fputs(fmt, out);
        return;
    }
    fwrite(fmt, 1, (size_t)(m1 - fmt), out);
    fputs(arg1 ? arg1 : "", out);
    const char *rest = m1 + 2;
    const char *m2 = strstr(rest, "%s");
    if (!m2) {
        fputs(rest, out);
        return;
    }
    fwrite(rest, 1, (size_t)(m2 - rest), out);
    fputs(arg2 ? arg2 : "", out);
    fputs(m2 + 2, out);
}

static void print_help(void) {
    printf("%s\n\n", i18n_get("help.usage"));
    printf("%s\n", i18n_get("help.commands"));
    printf("  tui            %s\n", i18n_get("help.cmd.tui"));
    printf("  daemon         %s\n", i18n_get("help.cmd.daemon"));
    printf("  watch          %s\n", i18n_get("help.cmd.watch"));
    printf("  export         %s\n", i18n_get("help.cmd.export"));
    printf("  report         %s\n", i18n_get("help.cmd.report"));
    printf("  test-feishu    %s\n", i18n_get("help.cmd.test_feishu"));
    printf("\n%s\n", i18n_get("help.options"));
    printf("  -h, --help     %s\n", i18n_get("help.opt.help"));
    printf("      --version  %s\n", i18n_get("help.opt.version"));
    printf("      --lang     %s\n", i18n_get("help.opt.lang"));
    printf("      --config   %s\n", i18n_get("help.opt.config"));
    printf("      --range    %s\n", i18n_get("help.opt.range"));
    printf("      --from     %s\n", i18n_get("help.opt.from"));
    printf("      --to       %s\n", i18n_get("help.opt.to"));
    printf("      --type     %s\n", i18n_get("help.opt.type"));
    printf("      --name     %s\n", i18n_get("help.opt.name"));
    printf("      --out      %s\n", i18n_get("help.opt.out"));
    printf("      --send     %s\n", i18n_get("help.opt.send"));
    printf("\n%s\n", i18n_get("help.examples"));
    printf("  %s\n", i18n_get("help.ex.1"));
    printf("  %s\n", i18n_get("help.ex.2"));
    printf("  %s\n", i18n_get("help.ex.3"));
    printf("  %s\n", i18n_get("help.ex.4"));
    printf("  %s\n", i18n_get("help.ex.5"));
    printf("  %s\n", i18n_get("help.ex.6"));
    printf("  %s\n", i18n_get("help.ex.7"));
    printf("\n%s\n", i18n_get("help.tui.notes"));
}

static void print_version(void) {
    printf("mtrtool %s%s\n", MTRTOOL_VERSION, i18n_get("version.suffix"));
}

/* Prescan --lang so option errors and help use the requested language. */
static void prescan_language(int argc, char **argv) {
    int end_opts = 0;
    for (int i = 1; i < argc; i++) {
        if (!end_opts && strcmp(argv[i], "--") == 0) {
            end_opts = 1;
            continue;
        }
        if (end_opts) continue;
        if (strcmp(argv[i], "--lang") == 0) {
            if (i + 1 < argc) {
                i18n_lang_t lang;
                if (i18n_lang_from_string(argv[i + 1], &lang) == 0) {
                    i18n_set_lang(lang);
                }
                i++;
            }
        } else if (strncmp(argv[i], "--lang=", 7) == 0) {
            i18n_lang_t lang;
            if (i18n_lang_from_string(argv[i] + 7, &lang) == 0) {
                i18n_set_lang(lang);
            }
        }
    }
}

static int default_config_path(char *out, size_t outsz) {
    const char *home = getenv("HOME");
    const char *suffix = "/.config/mtrtool/config.ini";
    if (!home || home[0] == '\0') return -1;
    size_t hlen = strlen(home);
    size_t slen = strlen(suffix);
    if (hlen + slen >= outsz) return -1;
    memcpy(out, home, hlen);
    memcpy(out + hlen, suffix, slen + 1);
    return 0;
}

static int load_defaults_with_env(config_t *cfg, char *errbuf,
                                  size_t errbuf_sz) {
    config_set_defaults(cfg);
    /* Default-config fallback still honors MTRTOOL_FEISHU_WEBHOOK / _SECRET /
     * MTRTOOL_STORAGE_DIR, matching config_load() so env-only settings work
     * without a config file. */
    return config_apply_env_overrides(cfg, errbuf, errbuf_sz);
}

static int load_config_for_run(const char *explicit_path, config_t *cfg,
                               char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    if (explicit_path) {
        return config_load(explicit_path, cfg, errbuf, errbuf_sz);
    }

    char path[4096];
    if (default_config_path(path, sizeof(path)) != 0) {
        /* No usable HOME: fall back to built-in defaults + env overrides. */
        return load_defaults_with_env(cfg, errbuf, errbuf_sz);
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno == ENOENT) {
            return load_defaults_with_env(cfg, errbuf, errbuf_sz);
        }
        set_err(errbuf, errbuf_sz, "%s: %s", path, strerror(errno));
        return -1;
    }
    return config_load(path, cfg, errbuf, errbuf_sz);
}

static int take_option_value(int argc, char **argv, int *i,
                             const char *arg, const char *prefix,
                             const char **out) {
    if (strcmp(arg, prefix) == 0) {
        if (*i + 1 >= argc) {
            print_i18n_1(stderr, "error.missing_value", arg);
            return -1;
        }
        const char *val = argv[++(*i)];
        if (val[0] == '\0') {
            print_i18n_1(stderr, "error.missing_value", prefix);
            return -1;
        }
        *out = val;
        return 1;
    }
    size_t plen = strlen(prefix);
    if (strncmp(arg, prefix, plen) == 0 && arg[plen] == '=') {
        const char *val = arg + plen + 1;
        if (val[0] == '\0') {
            print_i18n_1(stderr, "error.missing_value", prefix);
            return -1;
        }
        *out = val;
        return 1;
    }
    return 0;
}

static int validate_export_name(const char *type, const char *name,
                                char *errbuf, size_t errbuf_sz) {
    if (!name) return 0;
    if (strcmp(type, "host") == 0) {
        fputs(i18n_get("export.err.name_not_supported"), stderr);
        return -1;
    }
    if (name[0] == '\0') {
        i18n_format(errbuf, errbuf_sz, "export.err.invalid_name", name);
        fputs(errbuf, stderr);
        return -1;
    }
    if (strcmp(type, "disk") == 0) {
        int ok = strlen(name) < STORAGE_DEVICE_MAX;
        for (const char *p = name; ok && *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
                ok = 0;
            }
        }
        if (!ok) {
            i18n_format(errbuf, errbuf_sz, "export.err.invalid_name", name);
            fputs(errbuf, stderr);
            return -1;
        }
    } else {
        if (strlen(name) >= STORAGE_SERVICE_PATH_MAX) {
            i18n_format(errbuf, errbuf_sz, "export.err.invalid_name", name);
            fputs(errbuf, stderr);
            return -1;
        }
    }
    return 0;
}

/* Validate and parse export bounds. Returns 0 on success, 2 on usage error. */
static int parse_export_bounds(const char *range_str, const char *from_str,
                               const char *to_str, int64_t *out_start,
                               int64_t *out_end) {
    int have_range = 0;
    config_range_t range = CONFIG_RANGE_1H;
    if (range_str) {
        if (config_range_from_string(range_str, &range) != 0) {
            fputs(i18n_get("export.err.range"), stderr);
            return 2;
        }
        have_range = 1;
    }
    int have_from = 0, have_to = 0;
    int64_t from_epoch = 0, to_epoch = 0;
    if (from_str) {
        if (util_parse_epoch_or_iso(from_str, &from_epoch) != 0) {
            char msg[512];
            i18n_format(msg, sizeof(msg), "export.err.time", from_str);
            fputs(msg, stderr);
            return 2;
        }
        have_from = 1;
    }
    if (to_str) {
        if (util_parse_epoch_or_iso(to_str, &to_epoch) != 0) {
            char msg[512];
            i18n_format(msg, sizeof(msg), "export.err.time", to_str);
            fputs(msg, stderr);
            return 2;
        }
        have_to = 1;
    }
    if (!have_range && (!have_from || !have_to)) {
        fputs(i18n_get("export.err.range"), stderr);
        return 2;
    }
    int64_t start = 0, end = 0;
    if (have_range && !have_from && !have_to) {
        end = util_now_epoch();
        start = end - (int64_t)config_range_seconds(range);
    } else if (!have_range) {
        start = from_epoch;
        end = to_epoch;
    } else {
        end = have_to ? to_epoch : util_now_epoch();
        start = have_from ? from_epoch
                          : end - (int64_t)config_range_seconds(range);
    }
    if (start < 0) start = 0;
    if (start >= end) {
        fputs(i18n_get("export.err.range_bounds"), stderr);
        return 2;
    }
    *out_start = start;
    *out_end = end;
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--mount-probe-helper") == 0) {
        return collectors_mount_probe_helper_main(argc, argv);
    }
    setlocale(LC_ALL, "");
    i18n_set_lang(I18N_LANG_ZH);
    prescan_language(argc, argv);

    const char *explicit_lang = NULL;
    const char *config_path = NULL;
    const char *command = "tui";
    int command_set = 0;
    int want_help = 0;
    int want_version = 0;
    int end_opts = 0;

    const char *range_str = NULL;
    const char *from_str = NULL;
    const char *to_str = NULL;
    const char *type_str = NULL;
    const char *name_str = NULL;
    const char *out_str = NULL;
    int want_send = 0;
    const char *first_export_opt = NULL;
    const char *first_report_opt = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!end_opts && strcmp(arg, "--") == 0) {
            end_opts = 1;
            continue;
        }
        if (!end_opts && (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)) {
            want_help = 1;
            continue;
        }
        if (!end_opts && strcmp(arg, "--version") == 0) {
            want_version = 1;
            continue;
        }
        if (!end_opts && strcmp(arg, "--lang") == 0) {
            if (i + 1 >= argc) {
                print_i18n_1(stderr, "error.missing_value", arg);
                return 2;
            }
            const char *val = argv[++i];
            i18n_lang_t lang;
            if (i18n_lang_from_string(val, &lang) != 0) {
                print_i18n_1(stderr, "error.invalid_lang", val);
                return 2;
            }
            i18n_set_lang(lang);
            explicit_lang = val;
            continue;
        }
        if (!end_opts && strncmp(arg, "--lang=", 7) == 0) {
            const char *val = arg + 7;
            i18n_lang_t lang;
            if (i18n_lang_from_string(val, &lang) != 0) {
                print_i18n_1(stderr, "error.invalid_lang", val);
                return 2;
            }
            i18n_set_lang(lang);
            explicit_lang = val;
            continue;
        }
        if (!end_opts && strcmp(arg, "--config") == 0) {
            if (i + 1 >= argc) {
                print_i18n_1(stderr, "error.missing_value", arg);
                return 2;
            }
            const char *val = argv[++i];
            if (val[0] == '\0') {
                print_i18n_1(stderr, "error.missing_value", arg);
                return 2;
            }
            config_path = val;
            continue;
        }
        if (!end_opts && strncmp(arg, "--config=", 9) == 0) {
            const char *val = arg + 9;
            if (val[0] == '\0') {
                print_i18n_1(stderr, "error.missing_value", "--config");
                return 2;
            }
            config_path = val;
            continue;
        }
        if (!end_opts) {
            int took = 0;
            struct {
                const char *prefix;
                const char **dst;
            } opts[] = {
                {"--range", &range_str}, {"--from", &from_str},
                {"--to", &to_str},       {"--type", &type_str},
                {"--name", &name_str},   {"--out", &out_str}
            };
            for (size_t oi = 0; oi < sizeof(opts) / sizeof(opts[0]); oi++) {
                int r = take_option_value(argc, argv, &i, arg, opts[oi].prefix,
                                          opts[oi].dst);
                if (r < 0) return 2;
                if (r > 0) {
                    took = 1;
                    if (!first_export_opt) first_export_opt = opts[oi].prefix;
                    break;
                }
            }
            if (took) continue;
            if (strcmp(arg, "--send") == 0) {
                want_send = 1;
                if (!first_report_opt) first_report_opt = "--send";
                continue;
            }
        }
        if (!end_opts && arg[0] == '-' && arg[1] != '\0') {
            print_i18n_1(stderr, "error.unknown_option", arg);
            return 2;
        }
        if (strcmp(arg, "tui") != 0 && strcmp(arg, "watch") != 0 &&
            strcmp(arg, "daemon") != 0 && strcmp(arg, "export") != 0 &&
            strcmp(arg, "report") != 0 && strcmp(arg, "test-feishu") != 0) {
            print_i18n_1(stderr, "error.unknown_command", arg);
            return 2;
        }
        if (command_set) {
            print_i18n_1(stderr, "error.unexpected_arg", arg);
            return 2;
        }
        command = arg;
        command_set = 1;
    }

    if (want_help) {
        print_help();
        return 0;
    }
    if (want_version) {
        print_version();
        return 0;
    }

    /* Command-specific option validation. */
    if (first_export_opt && strcmp(command, "export") != 0) {
        print_i18n_2(stderr, "error.option_not_allowed", first_export_opt,
                     command);
        return 2;
    }
    if (first_report_opt && strcmp(command, "report") != 0) {
        print_i18n_2(stderr, "error.option_not_allowed", first_report_opt,
                     command);
        return 2;
    }

    int64_t export_start = 0, export_end = 0;
    if (strcmp(command, "export") == 0) {
        if (!out_str) {
            fputs(i18n_get("export.err.missing_out"), stderr);
            return 2;
        }
        if (!type_str) {
            fputs(i18n_get("export.err.missing_type"), stderr);
            return 2;
        }
        if (strcmp(type_str, "host") != 0 && strcmp(type_str, "disk") != 0 &&
            strcmp(type_str, "mount") != 0 &&
            strcmp(type_str, "service") != 0) {
            char msg[512];
            i18n_format(msg, sizeof(msg), "export.err.type", type_str);
            fputs(msg, stderr);
            return 2;
        }
        char errbuf[512];
        errbuf[0] = '\0';
        if (validate_export_name(type_str, name_str, errbuf,
                                 sizeof(errbuf)) != 0) {
            return 2;
        }
        int brc = parse_export_bounds(range_str, from_str, to_str,
                                      &export_start, &export_end);
        if (brc != 0) return brc;
    }

    config_t cfg;
    char errbuf[512];
    if (load_config_for_run(config_path, &cfg, errbuf, sizeof(errbuf)) != 0) {
        print_i18n_1(stderr, "error.config_load", errbuf);
        return 1;
    }

    if (explicit_lang) {
        i18n_lang_t lang;
        if (i18n_lang_from_string(explicit_lang, &lang) == 0) {
            i18n_set_lang(lang);
            /* Keep runtime cfg.language in sync with --lang so alerts/watch
             * and Feishu payloads use the same explicit language. */
            snprintf(cfg.language, sizeof(cfg.language), "%s",
                     i18n_lang_code(lang));
        }
    } else {
        i18n_lang_t lang;
        if (i18n_lang_from_string(cfg.language, &lang) == 0) i18n_set_lang(lang);
    }

    int rc = MTRTOOL_OK;
    char runtime_err[512] = {0};
    if (strcmp(command, "tui") == 0) {
        rc = ui_run(&cfg);
    } else if (strcmp(command, "watch") == 0) {
        /* watch is a v0.4a compatibility alias for daemon. */
        rc = alerts_watch_run(&cfg);
        if (rc != MTRTOOL_OK) {
            config_free(&cfg);
            return 1;
        }
        config_free(&cfg);
        return 0;
    } else if (strcmp(command, "daemon") == 0) {
        rc = daemon_run(&cfg);
        if (rc != MTRTOOL_OK) {
            config_free(&cfg);
            return 1;
        }
        config_free(&cfg);
        return 0;
    } else if (strcmp(command, "export") == 0) {
        char ex_err[1024];
        ex_err[0] = '\0';
        size_t rows = 0;
        storage_read_stats_t stats;
        storage_read_stats_reset(&stats);
        int erc = history_export_run(&cfg, export_start, export_end, type_str,
                                     name_str, out_str, &rows, &stats, ex_err,
                                     sizeof(ex_err));
        if (erc == 0 || erc == HISTORY_EXPORT_NO_DATA) {
            if (erc == HISTORY_EXPORT_NO_DATA) {
                fputs(i18n_get("export.no_data"), stderr);
            }
            if (stats.files_corrupt > 0) {
                char msg[256];
                i18n_format(msg, sizeof(msg), "export.warn.corrupt",
                            stats.files_corrupt);
                fputs(msg, stderr);
            }
            config_free(&cfg);
            return erc == HISTORY_EXPORT_NO_DATA ? 1 : 0;
        }
        if (ex_err[0] != '\0') {
            fputs(ex_err, stderr);
        } else {
            print_i18n_1(stderr, "error.runtime",
                         mtrtool_status_str((mtrtool_status_t)erc));
        }
        config_free(&cfg);
        return erc == -2 ? 2 : 1;
    } else if (strcmp(command, "report") == 0) {
        int code = report_cli_run(&cfg, want_send);
        config_free(&cfg);
        return code;
    } else {
        rc = feishu_send_test(&cfg, runtime_err, sizeof(runtime_err));
    }

    if (rc == MTRTOOL_ERR_NO_TTY || rc == MTRTOOL_ERR_LOCALE ||
        rc == MTRTOOL_ERR_TERM) {
        /* ui_run already printed the localized environment diagnostic. */
        config_free(&cfg);
        return 1;
    }
    if (rc != MTRTOOL_OK) {
        print_i18n_1(stderr, "error.runtime",
                     runtime_err[0] ? runtime_err : mtrtool_status_str((mtrtool_status_t)rc));
        config_free(&cfg);
        return 1;
    }
    config_free(&cfg);
    return 0;
}
