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
#include "feishu.h"
#include "i18n.h"
#include "ui.h"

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

static void print_help(void) {
    printf("%s\n\n", i18n_get("help.usage"));
    printf("%s\n", i18n_get("help.commands"));
    printf("  tui            %s\n", i18n_get("help.cmd.tui"));
    printf("  watch          %s\n", i18n_get("help.cmd.watch"));
    printf("  test-feishu    %s\n", i18n_get("help.cmd.test_feishu"));
    printf("\n%s\n", i18n_get("help.options"));
    printf("  -h, --help     %s\n", i18n_get("help.opt.help"));
    printf("      --version  %s\n", i18n_get("help.opt.version"));
    printf("      --lang     %s\n", i18n_get("help.opt.lang"));
    printf("      --config   %s\n", i18n_get("help.opt.config"));
    printf("\n%s\n", i18n_get("help.examples"));
    printf("  %s\n", i18n_get("help.ex.1"));
    printf("  %s\n", i18n_get("help.ex.2"));
    printf("  %s\n", i18n_get("help.ex.3"));
    printf("  %s\n", i18n_get("help.ex.4"));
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
    /* Default-config fallback still honors MTRTOOL_FEISHU_WEBHOOK / _SECRET,
     * matching config_load() so a secrets-only environment works without a
     * config file (e.g. mtrtool test-feishu). */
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
        if (!end_opts && arg[0] == '-' && arg[1] != '\0') {
            print_i18n_1(stderr, "error.unknown_option", arg);
            return 2;
        }
        if (strcmp(arg, "tui") != 0 && strcmp(arg, "watch") != 0 &&
            strcmp(arg, "test-feishu") != 0) {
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
        /* alerts_watch_run prints its own localized diagnostics (including
         * precondition failures); avoid a duplicate error.runtime line. */
        rc = alerts_watch_run(&cfg);
        if (rc != MTRTOOL_OK) {
            config_free(&cfg);
            return 1;
        }
        config_free(&cfg);
        return 0;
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
