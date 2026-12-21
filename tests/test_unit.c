/*
 * mtrtool unit tests (self-contained, no external framework).
 * Run with: make test  (linked with ASan/UBSan when available)
 */

#include <locale.h>
#include <math.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>

#include "alerts.h"
#include "charts.h"
#include "collectors.h"
#include "common.h"
#include "config.h"
#include "feishu.h"
#include "i18n.h"
#include "metrics.h"
#include "ui.h"
#include "util.h"

static int g_tests = 0;
static int g_checks = 0;
static int g_failures = 0;

static volatile sig_atomic_t g_test_alarm = 0;

static void test_alarm_handler(int sig) {
    (void)sig;
    g_test_alarm = 1;
}

#define CHECK(cond)                                                           \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_failures++;                                                     \
            fprintf(stderr, "    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                     \
    } while (0)

static void run_test(const char *name, void (*fn)(void)) {
    int failures_before = g_failures;
    int checks_before = g_checks;
    fn();
    g_tests++;
    if (g_failures == failures_before) {
        printf("[ PASS ] %s (%d checks)\n", name, g_checks - checks_before);
    } else {
        printf("[ FAIL ] %s (%d new failures)\n", name,
               g_failures - failures_before);
    }
    fflush(stdout);
}

static const char *fixture_path(const char *name) {
    static char buf[1024];
    const char *prefix = "tests/fixtures/";
    size_t plen = strlen(prefix);
    size_t nlen = strlen(name);
    if (plen + nlen >= sizeof(buf)) return "";
    memcpy(buf, prefix, plen);
    memcpy(buf + plen, name, nlen + 1);
    return buf;
}

static void fixture_path_into(const char *name, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    snprintf(out, outsz, "tests/fixtures/%s", name);
}

static int write_text_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -1;
    fputs(content, fp);
    fclose(fp);
    return 0;
}

static void escape_mount_token(const char *src, char *dst, size_t dstsz) {
    if (!dst || dstsz == 0) return;
    size_t o = 0;
    for (const char *p = src; *p && o + 1 < dstsz; p++) {
        if (*p == ' ') {
            if (o + 4 >= dstsz) break;
            memcpy(dst + o, "\\040", 4);
            o += 4;
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
}

static char *make_test_temp_dir(char *buf, size_t bufsz) {
    if (mkdir("build", 0755) != 0 && errno != EEXIST) return NULL;
    if (mkdir("build/test_tmp", 0755) != 0 && errno != EEXIST) return NULL;
    int n = snprintf(buf, bufsz, "build/test_tmp/mtrtool_XXXXXX");
    if (n <= 0 || (size_t)n >= bufsz) return NULL;
    return mkdtemp(buf);
}

static int mkdir_path_parts(char *buf) {
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (buf[0] != '\0' && mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_nested_file(const char *path, const char *content) {
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%.4080s", path);
    char *slash = strrchr(tmp, '/');
    if (slash) {
        *slash = '\0';
        if (mkdir_path_parts(tmp) != 0) return -1;
    }
    return write_text_file(path, content);
}

static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 ||
                    strcmp(ent->d_name, "..") == 0) {
                    continue;
                }
                char child[4096];
                snprintf(child, sizeof(child), "%.3800s/%.250s", path,
                         ent->d_name);
                remove_tree(child);
            }
            closedir(dir);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void set_missing_paths(collectors_paths_t *paths) {
    collectors_paths_default(paths);
    snprintf(paths->proc_stat, sizeof(paths->proc_stat),
             "tests/fixtures/no_such_stat.txt");
    snprintf(paths->proc_meminfo, sizeof(paths->proc_meminfo),
             "tests/fixtures/no_such_meminfo.txt");
    snprintf(paths->proc_net_dev, sizeof(paths->proc_net_dev),
             "tests/fixtures/no_such_netdev.txt");
    snprintf(paths->proc_diskstats, sizeof(paths->proc_diskstats),
             "tests/fixtures/no_such_diskstats.txt");
    snprintf(paths->proc_mounts, sizeof(paths->proc_mounts),
             "tests/fixtures/no_such_mounts.txt");
    snprintf(paths->sys_block_root, sizeof(paths->sys_block_root),
             "tests/fixtures/no_such_sysblock");
    snprintf(paths->cgroup_root, sizeof(paths->cgroup_root),
             "tests/fixtures/no_such_cgroup");
    snprintf(paths->dev_root, sizeof(paths->dev_root),
             "tests/fixtures/no_such_dev");
    snprintf(paths->sys_drm_root, sizeof(paths->sys_drm_root),
             "tests/fixtures/no_such_drm");
    paths->nvidia_smi_path[0] = '\0';
}

static void set_ok_probe_helper(collectors_paths_t *paths) {
    snprintf(paths->mount_probe_helper, sizeof(paths->mount_probe_helper),
             "tests/fixtures/mount_probe_ok.sh");
}

static double g_test_clock_value = 0.0;

static double test_clock_fn(void *userdata) {
    (void)userdata;
    return g_test_clock_value;
}

static collectors_ctx_t *test_ctx_create(const config_t *cfg) {
    collectors_ctx_t *ctx = collectors_ctx_create(cfg);
    if (ctx) collectors_ctx_set_clock(ctx, test_clock_fn, NULL);
    return ctx;
}

static int test_collect_at(collectors_ctx_t *ctx, double now,
                           metrics_snapshot_t *snap, char *err, size_t errsz) {
    g_test_clock_value = now;
    return collectors_ctx_collect_at(ctx, now, snap, err, errsz);
}

static int wait_disk_usage_update(collectors_ctx_t *ctx, double now,
                                  metrics_snapshot_t *snap, char *err,
                                  size_t errsz) {
    for (int i = 0; i < 800; i++) {
        if (snap->updated & METRICS_UPDATE_DISK_USAGE) return 1;
        usleep(5000);
        if (test_collect_at(ctx, now, snap, err, errsz) != 0) return -1;
    }
    return (snap->updated & METRICS_UPDATE_DISK_USAGE) ? 1 : 0;
}

static void write_exec_script(const char *path, const char *content) {
    CHECK(write_text_file(path, content) == 0);
    CHECK(chmod(path, 0755) == 0);
}

static int count_file_lines(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    int lines = 0;
    char buf[1024];
    while (fgets(buf, sizeof(buf), fp)) lines++;
    fclose(fp);
    return lines;
}

static int read_text_file_test(const char *path, char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return -1;
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    size_t n = fread(buf, 1, bufsz - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return (int)n;
}

static double test_mono_s(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int pump_gpu_until_update(collectors_ctx_t *ctx, double start,
                                 metrics_snapshot_t *snap, char *err,
                                 size_t errsz, double max_wait_s,
                                 double *max_call_s) {
    double t0 = test_mono_s();
    double max_call = 0.0;
    for (int i = 0; i < 400; i++) {
        double synth = start + (double)i * 0.001;
        double a = test_mono_s();
        int rc = test_collect_at(ctx, synth, snap, err, errsz);
        double d = test_mono_s() - a;
        if (d > max_call) max_call = d;
        if (max_call_s) *max_call_s = max_call;
        if (rc != 0) return -1;
        if (snap->updated & METRICS_UPDATE_GPU) return 1;
        if (test_mono_s() - t0 >= max_wait_s) break;
        usleep(5000);
    }
    return 0;
}

static int error_has_line(const char *err, int line) {
    char needle[32];
    int n = snprintf(needle, sizeof(needle), ":%d:", line);
    if (n <= 0 || (size_t)n >= sizeof(needle)) return 0;
    return strstr(err, needle) != NULL;
}

static int near(double a, double b) {
    return fabs(a - b) < 1e-9;
}

static const metrics_disk_io_t *find_disk_io(const metrics_snapshot_t *snap,
                                             const char *name) {
    for (size_t i = 0; i < snap->disk_io_count; i++) {
        if (strcmp(snap->disks[i].name, name) == 0) return &snap->disks[i];
    }
    return NULL;
}

/* ---------------- i18n ---------------- */

static void test_i18n(void) {
    /* Default language must be zh when the process starts. */
    CHECK(i18n_get_lang() == I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("label.cpu"), "CPU \xE5\x88\xA9\xE7\x94\xA8\xE7\x8E\x87") == 0);
    const char *zh_usage = i18n_get("help.usage");
    CHECK(strstr(zh_usage, "mtrtool") != NULL);

    i18n_set_lang(I18N_LANG_EN);
    CHECK(i18n_get_lang() == I18N_LANG_EN);
    CHECK(strcmp(i18n_get("label.cpu"), "CPU Usage") == 0);
    CHECK(strcmp(i18n_get("help.usage"), zh_usage) != 0);
    CHECK(strstr(i18n_get("stub.not_implemented"), "not implemented") != NULL);

    /* Unknown key returns the key itself. */
    CHECK(strcmp(i18n_get("no.such.key"), "no.such.key") == 0);
    CHECK(strcmp(i18n_get(NULL), "") == 0);

    i18n_lang_t lang = I18N_LANG_EN;
    CHECK(i18n_lang_from_string("zh", &lang) == 0 && lang == I18N_LANG_ZH);
    CHECK(i18n_lang_from_string("en", &lang) == 0 && lang == I18N_LANG_EN);
    CHECK(i18n_lang_from_string("fr", &lang) == -1);
    CHECK(i18n_lang_from_string(NULL, &lang) == -1);
    CHECK(strcmp(i18n_lang_code(I18N_LANG_ZH), "zh") == 0);
    CHECK(strcmp(i18n_lang_code(I18N_LANG_EN), "en") == 0);

    i18n_set_lang(I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("label.swap"), "Swap") == 0);
}

/* ---------------- config ---------------- */

static void test_config_defaults(void) {
    config_t cfg;
    config_set_defaults(&cfg);

    CHECK(strcmp(cfg.language, "zh") == 0);
    CHECK(cfg.interval_seconds == 1);
    CHECK(cfg.history_seconds == 900);
    CHECK(cfg.disk_usage_seconds == 5);
    CHECK(cfg.services_seconds == 2);
    CHECK(strcmp(cfg.public_interfaces, "eth0") == 0);
    CHECK(strcmp(cfg.internal_interfaces, "tailscale0") == 0);
    CHECK(cfg.alerts_enabled == 0);
    CHECK(cfg.feishu_webhook[0] == '\0');
    CHECK(cfg.feishu_secret[0] == '\0');
    CHECK(cfg.feishu_timeout_seconds == 5);

    static const config_rule_t expected[CONFIG_RULE_COUNT] = {
        {1, 85.0, 95.0, 60, 900},
        {1, 85.0, 92.0, 30, 900},
        {1, 80.0, 90.0, 60, 900},
        {1, 85.0, 90.0, 60, 900},
        {1, 85.0, 95.0, 60, 900},
        {1, 100.0, 500.0, 60, 900}
    };
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        CHECK(cfg.rules[i].enabled == expected[i].enabled);
        CHECK(near(cfg.rules[i].warn, expected[i].warn));
        CHECK(near(cfg.rules[i].crit, expected[i].crit));
        CHECK(cfg.rules[i].for_seconds == expected[i].for_seconds);
        CHECK(cfg.rules[i].cooldown_seconds == expected[i].cooldown_seconds);
    }
    CHECK(strcmp(config_rule_name(CONFIG_RULE_CPU), "cpu") == 0);
    CHECK(strcmp(config_rule_name(CONFIG_RULE_IO_BUSY), "io_busy") == 0);
    CHECK(strcmp(config_rule_name(CONFIG_RULE_AWAIT), "await") == 0);
    CHECK(config_rule_name(-1) == NULL);
    CHECK(config_rule_name(CONFIG_RULE_COUNT) == NULL);

    config_free(&cfg);
    CHECK(cfg.language[0] == '\0');
    config_free(NULL);
}

static void test_config_load_full(void) {
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    config_set_warnings_enabled(0);

    config_t cfg;
    char err[512];
    int rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "en") == 0);
        CHECK(cfg.interval_seconds == 2);
        CHECK(cfg.history_seconds == 600);
        CHECK(cfg.disk_usage_seconds == 10);
        CHECK(cfg.services_seconds == 4);
        CHECK(strcmp(cfg.public_interfaces, "eth0,eth1") == 0);
        CHECK(strcmp(cfg.internal_interfaces, "tailscale0,wg0") == 0);
        CHECK(cfg.alerts_enabled == 1);
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/open-apis/bot/v2/hook/test-only") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
        CHECK(cfg.feishu_timeout_seconds == 3);

        static const config_rule_t expected[CONFIG_RULE_COUNT] = {
            {0, 70.0, 90.0, 10, 300},
            {1, 75.0, 93.0, 15, 600},
            {1, 70.0, 89.0, 45, 700},
            {1, 80.0, 91.0, 30, 800},
            {1, 80.0, 96.0, 20, 400},
            {1, 50.0, 250.0, 5, 100}
        };
        for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
            CHECK(cfg.rules[i].enabled == expected[i].enabled);
            CHECK(near(cfg.rules[i].warn, expected[i].warn));
            CHECK(near(cfg.rules[i].crit, expected[i].crit));
            CHECK(cfg.rules[i].for_seconds == expected[i].for_seconds);
            CHECK(cfg.rules[i].cooldown_seconds == expected[i].cooldown_seconds);
        }

        char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
        size_t count = 0;
        CHECK(config_split_interfaces(cfg.public_interfaces, tokens,
                                      CONFIG_MAX_INTERFACES, &count) == 0);
        CHECK(count == 2);
        CHECK(count == 2 && strcmp(tokens[0], "eth0") == 0 &&
              strcmp(tokens[1], "eth1") == 0);
        CHECK(config_split_interfaces(cfg.internal_interfaces, tokens,
                                      CONFIG_MAX_INTERFACES, &count) == 0);
        CHECK(count == 2);
        CHECK(count == 2 && strcmp(tokens[0], "tailscale0") == 0 &&
              strcmp(tokens[1], "wg0") == 0);
    }
    config_free(&cfg);
}

static void test_config_comments_quotes(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    char err[512];
    int rc = config_load(fixture_path("comments_quotes.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "zh") == 0);
        CHECK(cfg.interval_seconds == 1);
        CHECK(cfg.history_seconds == 900);
        CHECK(strcmp(cfg.public_interfaces, "eth0, eth1") == 0);
        CHECK(strcmp(cfg.internal_interfaces, "tailscale0") == 0);
        CHECK(cfg.alerts_enabled == 0);
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/hook#frag") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
        CHECK(near(cfg.rules[CONFIG_RULE_CPU].warn, 85.0));
        CHECK(cfg.rules[CONFIG_RULE_CPU].for_seconds == 60);

        char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
        size_t count = 0;
        CHECK(config_split_interfaces(cfg.public_interfaces, tokens,
                                      CONFIG_MAX_INTERFACES, &count) == 0);
        CHECK(count == 2);
        CHECK(count == 2 && strcmp(tokens[0], "eth0") == 0 &&
              strcmp(tokens[1], "eth1") == 0);
    }
    config_free(&cfg);
}

static void test_config_errors(void) {
    config_set_warnings_enabled(0);
    char err[512];
    config_t cfg;

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_syntax.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 4));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_language.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "language") != NULL);

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_interval.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_bool.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_interfaces.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));

    err[0] = '\0';
    CHECK(config_load(fixture_path("key_outside_section.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 1));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_rule_order.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "rules.cpu") != NULL);
    CHECK(strstr(err, "warn") != NULL);

    err[0] = '\0';
    CHECK(config_load(fixture_path("no_such_fixture.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "cannot open") != NULL);

    err[0] = '\0';
    CHECK(config_load(NULL, &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "invalid argument") != NULL);

    config_free(&cfg);
}

static void test_config_unknown_keys(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    char err[512];
    int rc = config_load(fixture_path("unknown_key.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "zh") == 0);
        CHECK(cfg.interval_seconds == 1);
    }
    config_free(&cfg);

    err[0] = '\0';
    rc = config_load(fixture_path("unknown_section.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "en") == 0);
    }
    config_free(&cfg);
}

static void test_example_config_matches_defaults(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    config_t def;
    char err[512];
    config_set_defaults(&def);
    int rc = config_load("config.example.ini", &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, def.language) == 0);
        CHECK(cfg.interval_seconds == def.interval_seconds);
        CHECK(cfg.history_seconds == def.history_seconds);
        CHECK(cfg.disk_usage_seconds == def.disk_usage_seconds);
        CHECK(cfg.services_seconds == def.services_seconds);
        CHECK(strcmp(cfg.public_interfaces, def.public_interfaces) == 0);
        CHECK(strcmp(cfg.internal_interfaces, def.internal_interfaces) == 0);
        CHECK(cfg.alerts_enabled == def.alerts_enabled);
        CHECK(strcmp(cfg.feishu_webhook, def.feishu_webhook) == 0);
        CHECK(strcmp(cfg.feishu_secret, def.feishu_secret) == 0);
        CHECK(cfg.feishu_timeout_seconds == def.feishu_timeout_seconds);
        for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
            CHECK(cfg.rules[i].enabled == def.rules[i].enabled);
            CHECK(near(cfg.rules[i].warn, def.rules[i].warn));
            CHECK(near(cfg.rules[i].crit, def.rules[i].crit));
            CHECK(cfg.rules[i].for_seconds == def.rules[i].for_seconds);
            CHECK(cfg.rules[i].cooldown_seconds == def.rules[i].cooldown_seconds);
        }
    }
    config_free(&cfg);
    config_free(&def);
}

static void test_config_env_override(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    char err[512];

    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    int rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/open-apis/bot/v2/hook/test-only") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
    }
    config_free(&cfg);

    setenv("MTRTOOL_FEISHU_WEBHOOK", "https://env.invalid/hook", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "env-only-secret", 1);
    rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.feishu_webhook, "https://env.invalid/hook") == 0);
        CHECK(strcmp(cfg.feishu_secret, "env-only-secret") == 0);
    }
    config_free(&cfg);

    /* Empty environment values do not override file values. */
    setenv("MTRTOOL_FEISHU_WEBHOOK", "", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "", 1);
    rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/open-apis/bot/v2/hook/test-only") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
    }
    config_free(&cfg);

    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");

    /* Interface list validation helper edge cases. */
    char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
    size_t count = 0;
    CHECK(config_split_interfaces("", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth0,", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces(",eth0", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth0,,eth1", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth 0", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth0, eth1 ,wg0", tokens,
                                  CONFIG_MAX_INTERFACES, &count) == 0);
    CHECK(count == 3);
    CHECK(count == 3 && strcmp(tokens[0], "eth0") == 0 &&
          strcmp(tokens[1], "eth1") == 0 && strcmp(tokens[2], "wg0") == 0);
    CHECK(config_split_interfaces(NULL, tokens, CONFIG_MAX_INTERFACES, &count) == -1);
}

/* ---------------- util ---------------- */

static void test_utf8_width(void) {
    CHECK(utf8_display_width(NULL) == 0);
    CHECK(utf8_display_width("") == 0);
    CHECK(utf8_display_width("abc") == 3);
    CHECK(utf8_display_width("\xE4\xB8\xAD\xE6\x96\x87") == 4); /* 中文 */
    CHECK(utf8_display_width("a\xE4\xB8\xAD" "b") == 4);
    CHECK(utf8_display_width("\xE2\xA0\x80") == 1); /* U+2800 braille blank */

    const char invalid[] = {'a', (char)0xFF, 'b', '\0'};
    CHECK(utf8_display_width(invalid) == 3);
    const char partial[] = {(char)0xE4, (char)0xB8, '\0'};
    CHECK(utf8_display_width(partial) == 2);
    const char surrogate[] = {(char)0xED, (char)0xA0, (char)0x80, '\0'};
    CHECK(utf8_display_width(surrogate) == 3);
    const char overlong[] = {(char)0xC0, (char)0xAF, '\0'};
    CHECK(utf8_display_width(overlong) == 2);

    /* 中文abc: 3 bytes each for CJK; width of first 3 bytes is 2. */
    const char *mixed = "\xE4\xB8\xAD\xE6\x96\x87" "abc";
    CHECK(utf8_display_width_n(mixed, 3) == 2);
    CHECK(utf8_display_width_n(mixed, 4) == 3); /* 中 + partial 文 byte */
    CHECK(utf8_display_width_n(mixed, 0) == 0);
    CHECK(utf8_display_width_n(mixed, 9) == 7);

    /* Combining acute accent has zero width in a UTF-8 locale. */
    CHECK(utf8_display_width("e\xCC\x81") == 1);
}

static void test_format_helpers(void) {
    char buf[64];

    format_bytes(0.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "0 B") == 0);
    format_bytes(512.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "512 B") == 0);
    format_bytes(1024.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 KB") == 0);
    format_bytes(1536.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.5 KB") == 0);
    format_bytes(1048576.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 MB") == 0);
    format_bytes(1073741824.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 GB") == 0);
    format_bytes(1099511627776.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 TB") == 0);
    format_bytes(-2048.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "-2.0 KB") == 0);
    format_bytes(NAN, buf, sizeof(buf));
    CHECK(strcmp(buf, "--") == 0);

    format_rate(512.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "512 B/s") == 0);
    format_rate(2048.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "2.0 KB/s") == 0);
    format_rate(1048576.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 MB/s") == 0);
    format_rate(INFINITY, buf, sizeof(buf));
    CHECK(strcmp(buf, "--") == 0);

    format_ms(12.5, buf, sizeof(buf));
    CHECK(strcmp(buf, "12.50 ms") == 0);
    format_ms(0.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "0.00 ms") == 0);
    format_ms(NAN, buf, sizeof(buf));
    CHECK(strcmp(buf, "--") == 0);
}

/* ---------------- metrics ---------------- */

static void test_metrics_snapshot(void) {
    metrics_snapshot_t snap;
    memset(&snap, 0xAA, sizeof(snap));
    metrics_snapshot_init(&snap);
    CHECK(snap.timestamp == 0.0);
    CHECK(isnan(snap.cpu_util_pct));
    CHECK(isnan(snap.mem_used_mb));
    CHECK(isnan(snap.swap_util_pct));
    CHECK(snap.gpu_present == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.io_busy_pct));
    CHECK(snap.disk_usage_count == 0);
    CHECK(snap.service_count == 0);
    metrics_snapshot_init(NULL);
}

static void test_ring_buffer(void) {
    metric_ring_t ring;
    CHECK(metric_ring_init(&ring, 3) == 0);
    CHECK(metric_ring_count(&ring) == 0);

    CHECK(metric_ring_push(&ring, 1.0, 10.0) == 0);
    CHECK(metric_ring_push(&ring, 2.0, 11.0) == 0);
    CHECK(metric_ring_push(&ring, 3.0, 12.0) == 0);
    CHECK(metric_ring_count(&ring) == 3);
    CHECK(metric_ring_push(&ring, 4.0, 13.0) == 0);
    CHECK(metric_ring_count(&ring) == 3);

    double value = 0.0;
    double ts = 0.0;
    CHECK(metric_ring_get(&ring, 0, &value, &ts) == 0);
    CHECK(value == 2.0 && ts == 11.0);
    CHECK(metric_ring_get(&ring, 1, &value, &ts) == 0);
    CHECK(value == 3.0 && ts == 12.0);
    CHECK(metric_ring_get(&ring, 2, &value, &ts) == 0);
    CHECK(value == 4.0 && ts == 13.0);
    CHECK(metric_ring_get(&ring, 3, &value, &ts) == -1);

    double arr[5] = {0.0};
    size_t n = metric_ring_to_array(&ring, arr, 5);
    CHECK(n == 3);
    CHECK(arr[0] == 2.0 && arr[1] == 3.0 && arr[2] == 4.0);
    n = metric_ring_to_array(&ring, arr, 2);
    CHECK(n == 2 && arr[0] == 2.0 && arr[1] == 3.0);

    metric_ring_clear(&ring);
    CHECK(metric_ring_count(&ring) == 0);
    CHECK(metric_ring_get(&ring, 0, &value, &ts) == -1);
    CHECK(metric_ring_push(&ring, 9.0, 20.0) == 0);
    CHECK(metric_ring_count(&ring) == 1);
    CHECK(metric_ring_get(&ring, 0, &value, &ts) == 0 && value == 9.0);

    metric_ring_free(&ring);
    CHECK(metric_ring_count(&ring) == 0);
    CHECK(metric_ring_push(&ring, 1.0, 1.0) == -1);
    metric_ring_free(NULL);

    CHECK(metric_ring_init(NULL, 3) == -1);
    CHECK(metric_ring_init(&ring, 0) == -1);
}

static void test_counter_delta(void) {
    counter_baseline_t base;
    memset(&base, 0, sizeof(base));
    double delta = 0.0;
    double dt = 0.0;

    CHECK(counter_delta(&base, 100.0, 1.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 160.0, 2.0, &delta, &dt) == 1);
    CHECK(near(delta, 60.0));
    CHECK(near(dt, 1.0));

    /* Counter rollback: discard sample and rebuild baseline. */
    CHECK(counter_delta(&base, 10.0, 3.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 30.0, 4.0, &delta, &dt) == 1);
    CHECK(near(delta, 20.0));
    CHECK(near(dt, 1.0));

    /* Non-positive delta t: discard and rebuild baseline. */
    CHECK(counter_delta(&base, 40.0, 4.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 45.0, 5.0, &delta, &dt) == 1);
    CHECK(near(delta, 5.0));

    /* Non-finite sample resets the baseline. */
    CHECK(counter_delta(&base, NAN, 6.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 50.0, 7.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 60.0, 8.0, &delta, &dt) == 1);
    CHECK(near(delta, 10.0));

    double rate = 0.0;
    CHECK(counter_rate(&base, 80.0, 9.0, &rate) == 1);
    CHECK(near(rate, 20.0));
    CHECK(counter_delta(NULL, 1.0, 1.0, &delta, &dt) == 0);
    CHECK(counter_rate(NULL, 1.0, 1.0, &rate) == 0);
}

/* ---------------- charts ---------------- */

static int decode_braille_at(const unsigned char *p, unsigned int *mask) {
    if (p[0] != 0xE2u) return 0;
    if (p[1] < 0xA0u || p[1] > 0xA3u) return 0;
    if ((p[2] & 0xC0u) != 0x80u) return 0;
    unsigned int cp = ((unsigned int)(p[0] & 0x0Fu) << 12) |
                      ((unsigned int)(p[1] & 0x3Fu) << 6) |
                      (unsigned int)(p[2] & 0x3Fu);
    if (cp < 0x2800u || cp > 0x28FFu) return 0;
    *mask = cp - 0x2800u;
    return 1;
}

/*
 * Validate chart output: height rows of width Braille characters separated by
 * '\n' (no trailing newline). Sets *has_dots when any cell has a raised dot.
 */
static int validate_chart(const char *out, int width, int height, int *has_dots) {
    if (!out || width < 1 || height < 1) return 0;
    const char *p = out;
    int dots = 0;
    for (int row = 0; row < height; row++) {
        const char *row_start = p;
        const char *row_end;
        if (row + 1 < height) {
            row_end = strchr(row_start, '\n');
            if (!row_end) return 0;
        } else {
            if (strchr(row_start, '\n') != NULL) return 0;
            row_end = row_start + strlen(row_start);
        }
        size_t row_len = (size_t)(row_end - row_start);
        if (row_len != (size_t)width * 3u) return 0;
        if (row_len >= 1024u) return 0;
        char rowbuf[1024];
        memcpy(rowbuf, row_start, row_len);
        rowbuf[row_len] = '\0';
        if (utf8_display_width(rowbuf) != (size_t)width) return 0;
        for (int col = 0; col < width; col++) {
            unsigned int mask = 0;
            if (!decode_braille_at((const unsigned char *)(row_start + (size_t)col * 3u),
                                   &mask)) {
                return 0;
            }
            if (mask != 0) dots = 1;
        }
        p = (row + 1 < height) ? row_end + 1 : row_end;
    }
    if (*p != '\0') return 0;
    if (has_dots) *has_dots = dots;
    return 1;
}

static void test_braille_canvas(void) {
    braille_canvas_t canvas;
    CHECK(braille_canvas_init(&canvas, 2, 1) == 0);
    CHECK(canvas.pixel_width == 4);
    CHECK(canvas.pixel_height == 4);

    braille_canvas_set(&canvas, 0, 0, 1); /* cell 0 left col, row 0 -> bit 0x01 */
    braille_canvas_set(&canvas, 3, 0, 1); /* cell 1 right col, row 0 -> bit 0x08 */
    braille_canvas_set(&canvas, 0, 3, 1); /* cell 0 left col, row 3 -> bit 0x40 */
    braille_canvas_set(&canvas, 99, 99, 1); /* out of bounds: ignored */

    char out[64];
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    /* Cell 0: bits 0x01|0x40 = 0x41 -> U+2841; cell 1: bit 0x08 -> U+2808. */
    const unsigned char expected0[3] = {0xE2, 0xA1, 0x81};
    const unsigned char expected1[3] = {0xE2, 0xA0, 0x88};
    CHECK(memcmp(out, expected0, 3) == 0);
    CHECK(memcmp(out + 3, expected1, 3) == 0);
    CHECK(out[6] == '\0');

    braille_canvas_set(&canvas, 0, 0, 0);
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    unsigned int mask = 0;
    CHECK(decode_braille_at((const unsigned char *)out, &mask) == 1);
    CHECK(mask == 0x40u);

    braille_canvas_clear(&canvas);
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    CHECK(decode_braille_at((const unsigned char *)out, &mask) == 1);
    CHECK(mask == 0u);

    /* Line drawing marks endpoints. */
    braille_canvas_line(&canvas, 0, 0, 3, 3);
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    CHECK(decode_braille_at((const unsigned char *)out, &mask) == 1 && mask != 0u);
    CHECK(decode_braille_at((const unsigned char *)(out + 3), &mask) == 1 && mask != 0u);

    braille_canvas_free(&canvas);
    braille_canvas_free(NULL);
    CHECK(braille_canvas_init(&canvas, 0, 2) == -1);
    CHECK(braille_canvas_init(&canvas, 2, 0) == -1);
    CHECK(braille_canvas_init(NULL, 2, 2) == -1);
}

static void test_braille_chart(void) {
    char out[4096];
    int dots = 0;

    /* Empty series: blank grid with exact dimensions. */
    CHECK(braille_chart_render(NULL, 0, 10, 3, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);
    CHECK(strlen(out) == 3u * 10u * 3u + 2u);

    /* Flat series: centered horizontal line with dots. */
    const double flat[4] = {5.0, 5.0, 5.0, 5.0};
    CHECK(braille_chart_render(flat, 4, 20, 5, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 20, 5, &dots) == 1);
    CHECK(dots == 1);

    /* Single point. */
    const double single[1] = {42.0};
    CHECK(braille_chart_render(single, 1, 8, 3, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 8, 3, &dots) == 1);
    CHECK(dots == 1);

    /* Auto-scaled ramp across the full height. */
    double ramp[50];
    for (int i = 0; i < 50; i++) ramp[i] = (double)i;
    CHECK(braille_chart_render(ramp, 50, 16, 5, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 16, 5, &dots) == 1);
    CHECK(dots == 1);

    /* Non-finite values create gaps; all-NaN renders blank. */
    double gaps[4] = {1.0, NAN, 2.0, 3.0};
    CHECK(braille_chart_render(gaps, 4, 12, 4, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 12, 4, &dots) == 1);
    CHECK(dots == 1);

    double all_nan[2] = {NAN, NAN};
    CHECK(braille_chart_render(all_nan, 2, 12, 4, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 12, 4, &dots) == 1);
    CHECK(dots == 0);

    /* Buffer size and argument validation. */
    size_t required = braille_chart_render_size(10, 3);
    CHECK(required == 3u * 10u * 3u + 3u);
    CHECK(braille_chart_render(flat, 4, 10, 3, out, required - 1) == -1);
    CHECK(braille_chart_render(flat, 4, 10, 3, out, required) == 0);
    CHECK(braille_chart_render(flat, 4, 0, 3, out, sizeof(out)) == -1);
    CHECK(braille_chart_render(flat, 4, 10, 0, out, sizeof(out)) == -1);
    CHECK(braille_chart_render(flat, 4, 10, 3, NULL, sizeof(out)) == -1);
    CHECK(braille_chart_render(NULL, 3, 10, 3, out, sizeof(out)) == -1);
    CHECK(braille_chart_render_size(0, 3) == 0);
}

/* ---------------- collectors ---------------- */

static void test_collectors_cpu(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == MTRTOOL_OK);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(isfinite(snap.cpu_util_pct));
    CHECK(fabs(snap.cpu_util_pct - 100.0 * 150.0 / 450.0) < 1e-6);

    /* Zero total delta: unavailable rather than divide by zero. */
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    /* Counter rollback discards the sample and rebuilds the baseline. */
    fixture_path_into("proc_stat_rollback.txt", paths.proc_stat,
                      sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    double expected = 100.0 * (1650.0 - 750.0) / (10450.0 - 5000.0);
    CHECK(isfinite(snap.cpu_util_pct));
    CHECK(fabs(snap.cpu_util_pct - expected) < 1e-6);

    /* Missing file degrades to unavailable and clears the baseline. */
    snprintf(paths.proc_stat, sizeof(paths.proc_stat),
             "tests/fixtures/no_such_stat.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 107.0, &snap, err, sizeof(err)) == 0);
    CHECK(fabs(snap.cpu_util_pct - 100.0 * 150.0 / 450.0) < 1e-6);

    CHECK(test_collect_at(NULL, 107.0, &snap, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    CHECK(test_collect_at(ctx, NAN, &snap, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    CHECK(test_collect_at(ctx, 108.0, NULL, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    collectors_ctx_destroy(ctx);
    CHECK(test_ctx_create(NULL) == NULL);
    collectors_ctx_destroy(NULL);
}

static void test_collectors_memory(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("meminfo.txt", paths.proc_meminfo, sizeof(paths.proc_meminfo));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.mem_total_mb, 4000000.0 / 1024.0));
    CHECK(near(snap.mem_used_mb, (4000000.0 - 1500000.0) / 1024.0));
    CHECK(near(snap.mem_util_pct, 62.5));
    CHECK(near(snap.swap_total_mb, 2000000.0 / 1024.0));
    CHECK(near(snap.swap_used_mb, 1500000.0 / 1024.0));
    CHECK(near(snap.swap_util_pct, 75.0));

    snprintf(paths.proc_meminfo, sizeof(paths.proc_meminfo),
             "tests/fixtures/no_such_meminfo.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.mem_used_mb));
    CHECK(isnan(snap.mem_util_pct));
    CHECK(isnan(snap.swap_used_mb));
    CHECK(isnan(snap.swap_util_pct));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_network(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    snprintf(cfg.public_interfaces, sizeof(cfg.public_interfaces), "eth0,eth1");
    snprintf(cfg.internal_interfaces, sizeof(cfg.internal_interfaces),
             "tailscale0,missing0");
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("net_dev_a.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.net_internal_tx_mbps));

    fixture_path_into("net_dev_b.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.net_public_tx_mbps, 2.0));
    CHECK(near(snap.net_internal_tx_mbps, 1.0));

    /* Existing interfaces with zero delta report 0, not unavailable. */
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.net_public_tx_mbps, 0.0));
    CHECK(near(snap.net_internal_tx_mbps, 0.0));

    /* Counter rollback discards the sample and rebuilds baselines. */
    fixture_path_into("net_dev_rollback.txt", paths.proc_net_dev,
                      sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.net_internal_tx_mbps));

    fixture_path_into("net_dev_b.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    double pub_expected = ((1500000.0 - 100.0) + (2000000.0 - 100.0)) * 8.0 / 1e6;
    double int_expected = (750000.0 - 100.0) * 8.0 / 1e6;
    CHECK(near(snap.net_public_tx_mbps, pub_expected));
    CHECK(near(snap.net_internal_tx_mbps, int_expected));
    collectors_ctx_destroy(ctx);

    /* lo is ignored; missing interfaces degrade to unavailable. */
    config_set_defaults(&cfg);
    snprintf(cfg.public_interfaces, sizeof(cfg.public_interfaces), "lo");
    snprintf(cfg.internal_interfaces, sizeof(cfg.internal_interfaces), "eth99");
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        set_missing_paths(&paths);
        fixture_path_into("net_dev_a.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx2, &paths);
        CHECK(test_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        fixture_path_into("net_dev_b.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx2, &paths);
        CHECK(test_collect_at(ctx2, 102.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(isnan(snap.net_internal_tx_mbps));
        collectors_ctx_destroy(ctx2);
    }
}

static void test_collectors_disk_io(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("diskstats_a.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(snap.disk_io_count == 1 && strcmp(snap.disks[0].name, "vda") == 0);
    CHECK(isnan(snap.disks[0].read_kbps));
    CHECK(isnan(snap.disk_read_kbps));
    CHECK(isnan(snap.io_busy_pct));

    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 500.0));
    CHECK(near(snap.disks[0].write_kbps, 250.0));
    CHECK(near(snap.disks[0].await_ms, 35.0));
    CHECK(near(snap.disks[0].svctm_ms, 30.0));
    CHECK(near(snap.disks[0].busy_pct, 30.0));
    CHECK(near(snap.disk_read_kbps, 500.0));
    CHECK(near(snap.disk_write_kbps, 250.0));
    CHECK(near(snap.io_await_ms, 35.0));
    CHECK(near(snap.io_svctm_ms, 30.0));
    CHECK(near(snap.io_busy_pct, 30.0));

    /* Zero IO denominator: await/svctm unavailable, busy/rates 0. */
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 0.0));
    CHECK(near(snap.disks[0].write_kbps, 0.0));
    CHECK(isnan(snap.disks[0].await_ms));
    CHECK(isnan(snap.disks[0].svctm_ms));
    CHECK(near(snap.disks[0].busy_pct, 0.0));
    CHECK(isnan(snap.io_await_ms));
    CHECK(isnan(snap.io_svctm_ms));
    CHECK(near(snap.io_busy_pct, 0.0));

    /* Rollback discards the sample. */
    fixture_path_into("diskstats_rollback.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(isnan(snap.disks[0].read_kbps));
    CHECK(isnan(snap.disks[0].write_kbps));
    CHECK(isnan(snap.disks[0].await_ms));
    CHECK(isnan(snap.disks[0].busy_pct));
    CHECK(isnan(snap.disk_read_kbps));
    CHECK(isnan(snap.io_busy_pct));

    /* Rebuild baseline from rollback sample, then valid rates again. */
    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 3900.0 * 512.0 / 1024.0));
    CHECK(near(snap.disks[0].write_kbps, 1950.0 * 512.0 / 1024.0));
    CHECK(near(snap.disks[0].await_ms, (1450.0 + 680.0) / 155.0));
    CHECK(near(snap.disks[0].svctm_ms, 1770.0 / 155.0));
    /* Raw busy would be 177%; busy% is clamped to 0..100 on both pages. */
    CHECK(near(snap.disks[0].busy_pct, 100.0));
    CHECK(near(snap.io_busy_pct, 100.0));
    CHECK(snap.disks[0].busy_pct >= 0.0 && snap.disks[0].busy_pct <= 100.0);

    /* Missing diskstats clears per-disk state. */
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats),
             "tests/fixtures/no_such_diskstats.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 0);
    CHECK(isnan(snap.disk_read_kbps));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_disk_read_clock(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    fixture_path_into("diskstats_a.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    /* Event tick timestamps (100/101) differ from diskstats read clock
     * (200/202): rates must use the read-time clock, so dt=2. */
    g_test_clock_value = 200.0;
    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    g_test_clock_value = 202.0;
    CHECK(collectors_ctx_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.disks[0].read_kbps, 500.0));
    CHECK(near(snap.disks[0].write_kbps, 250.0));
    CHECK(near(snap.disks[0].busy_pct, 30.0));
    CHECK(near(snap.fast_timestamp, 101.0));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_disk_io_overflow_sum(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dpath[1024];
    snprintf(dpath, sizeof(dpath), "%.900s/diskstats_overflow.txt", root);
    write_text_file(
        dpath,
        " 8 0 vda 0 0 1000 100 0 0 100 10 0 100 0 0 0 0 0 0 0\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats), "%.500s",
             dpath);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        /* Each delta passes its own rollback check but their unsigned sum
         * overflows to exactly 0; await/svctm must use double addition. */
        write_text_file(
            dpath,
            " 8 0 vda 18446744073709551615 0 2000 200 1 0 200 200 0 200 0 0 0 0 0 0 0\n");
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        const metrics_disk_io_t *d = find_disk_io(&snap, "vda");
        CHECK(d != NULL);
        if (d) {
            CHECK(isfinite(d->await_ms) && d->await_ms > 0.0);
            CHECK(isfinite(d->svctm_ms) && d->svctm_ms > 0.0);
            CHECK(near(d->busy_pct, 10.0));
        }
        CHECK(isfinite(snap.io_await_ms) && snap.io_await_ms > 0.0);
        CHECK(isfinite(snap.io_svctm_ms) && snap.io_svctm_ms > 0.0);
        collectors_ctx_destroy(ctx);
        usleep(20000);
    }
    remove_tree(root);
}

static const metrics_disk_usage_t *find_mount(const metrics_snapshot_t *snap,
                                              const char *key) {
    for (size_t i = 0; i < snap->disk_usage_count; i++) {
        if (strcmp(snap->disk_usages[i].mount_key, key) == 0) {
            return &snap->disk_usages[i];
        }
    }
    return NULL;
}

static void test_collectors_mount_probe_async(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    char mounts_one[1024], helper[1024], marker[1024], logpath[1024];
    snprintf(mounts_one, sizeof(mounts_one), "%.900s/mounts_one.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/helper.sh", root);
    snprintf(marker, sizeof(marker), "%.900s/hang_marker", root);
    snprintf(logpath, sizeof(logpath), "%.900s/helper.log", root);
    write_text_file(mounts_one, "/dev/vda2 / ext4 rw 0 0\n");
    char script[2048];
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ -f '%s' ]; then exec sleep 30; fi\n"
             "sleep 0.12\n"
             "printf 'OK 12345 1000 600 500 4096\\n'\n",
             marker);
    write_exec_script(helper, script);

    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_one);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];

        double t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(test_mono_s() - t0 < 0.05);
        CHECK(snap.disk_usage_count == 0);
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            const metrics_disk_usage_t *u = &snap.disk_usages[0];
            CHECK(strcmp(u->mount, "/") == 0);
            CHECK(strcmp(u->mount_key, "/") == 0);
            CHECK(u->stale == 0);
            CHECK(near(u->total_bytes, 1000.0 * 4096.0));
            CHECK(near(u->used_bytes, 400.0 * 4096.0));
            CHECK(near(u->avail_bytes, 500.0 * 4096.0));
            CHECK(near(u->use_pct, 400.0 / 900.0 * 100.0));
        }

        /* Helper hangs on next probe: event loop never waits, previous fresh
         * result stays until timeout marks the entry stale/unavailable. */
        write_text_file(marker, "1\n");
        t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
        CHECK(test_mono_s() - t0 < 0.05);
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
        CHECK(snap.disk_usage_count == 1 && snap.disk_usages[0].stale == 0);
        for (int i = 0; i < 5; i++) {
            t0 = test_mono_s();
            CHECK(test_collect_at(ctx, 105.1 + (double)i * 0.01, &snap, err,
                                  sizeof(err)) == 0);
            CHECK(test_mono_s() - t0 < 0.05);
            CHECK(snap.disk_usage_count == 1 &&
                  snap.disk_usages[0].stale == 0);
        }
        int stale_seen = 0;
        for (int i = 0; i < 150; i++) {
            usleep(10000);
            CHECK(test_collect_at(ctx, 105.4, &snap, err, sizeof(err)) == 0);
            if ((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0 &&
                snap.disk_usage_count == 1 && snap.disk_usages[0].stale) {
                stale_seen = 1;
                break;
            }
        }
        CHECK(stale_seen == 1);
        if (snap.disk_usage_count == 1) {
            CHECK(strcmp(snap.disk_usages[0].mount_key, "/") == 0);
            CHECK(isnan(snap.disk_usages[0].total_bytes));
            CHECK(isnan(snap.disk_usages[0].use_pct));
        }
        t0 = test_mono_s();
        collectors_ctx_destroy(ctx);
        CHECK(test_mono_s() - t0 < 0.05);
        usleep(30000);
    }

    /* Decoded mount path overflow (> PATH_MAX-1) is skipped before any
     * helper is spawned; healthy path still publishes normally. */
    char mounts_over[1024], over_script[2048];
    snprintf(mounts_over, sizeof(mounts_over), "%.900s/mounts_over.txt", root);
    char over_text[PATH_MAX + 128];
    int pos = snprintf(over_text, sizeof(over_text), "none /");
    for (int i = 0; i < PATH_MAX + 4 && pos < (int)sizeof(over_text) - 32;
         i++) {
        over_text[pos++] = 'a';
    }
    snprintf(over_text + pos, sizeof(over_text) - (size_t)pos,
             " ext4 rw 0 0\n/dev/vda2 / ext4 rw 0 0\n");
    write_text_file(mounts_over, over_text);
    snprintf(over_script, sizeof(over_script),
             "#!/bin/sh\n"
             "echo \"$2\" >> '%s'\n"
             "printf 'OK 7 100 50 40 4096\\n'\n",
             logpath);
    write_exec_script(helper, over_script);
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_over);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx2, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        CHECK(find_mount(&snap, "/") != NULL);
        CHECK(count_file_lines(logpath) == 1);
        char logtext[2048];
        CHECK(read_text_file_test(logpath, logtext, sizeof(logtext)) >= 0);
        CHECK(strstr(logtext, "aaaa") == NULL);
        collectors_ctx_destroy(ctx2);
        usleep(20000);
    }

    /* Magic mismatch: /proc recorded as ext4; real helper must reject it and
     * publish a stale/unavailable entry instead of procfs capacity. */
    char mounts_mismatch[1024];
    snprintf(mounts_mismatch, sizeof(mounts_mismatch),
             "%.900s/mounts_mismatch.txt", root);
    write_text_file(mounts_mismatch, "none /proc ext4 rw 0 0\n");
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s",
             mounts_mismatch);
    collectors_ctx_t *ctx3 = test_ctx_create(&cfg);
    CHECK(ctx3 != NULL);
    if (ctx3) {
        collectors_ctx_set_paths(ctx3, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx3, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx3, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            CHECK(strcmp(snap.disk_usages[0].mount_key, "/proc") == 0);
            CHECK(snap.disk_usages[0].stale == 1);
            CHECK(isnan(snap.disk_usages[0].total_bytes));
            CHECK(isnan(snap.disk_usages[0].use_pct));
        }
        collectors_ctx_destroy(ctx3);
        usleep(20000);
    }

    /* One hung mount must not block publication of healthy mounts; after
     * timeout the bad entry becomes stale while the healthy one stays fresh. */
    char mounts_two[1024], indep_script[2048];
    snprintf(mounts_two, sizeof(mounts_two), "%.900s/mounts_two.txt", root);
    write_text_file(mounts_two,
                    "/dev/vda2 / ext4 rw 0 0\n"
                    "/dev/vdb2 /mnt/ok ext4 rw 0 0\n");
    snprintf(indep_script, sizeof(indep_script),
             "#!/bin/sh\n"
             "case \"$2\" in\n"
             "  /) exec sleep 30 ;;\n"
             "  *) printf 'OK 222 2000 500 500 4096\\n' ;;\n"
             "esac\n");
    write_exec_script(helper, indep_script);
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_two);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx4 = test_ctx_create(&cfg);
    CHECK(ctx4 != NULL);
    if (ctx4) {
        collectors_ctx_set_paths(ctx4, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx4, 100.0, &snap, err, sizeof(err)) == 0);
        int healthy = 0;
        for (int i = 0; i < 100; i++) {
            usleep(5000);
            CHECK(test_collect_at(ctx4, 100.1, &snap, err, sizeof(err)) == 0);
            const metrics_disk_usage_t *ok = find_mount(&snap, "/mnt/ok");
            if (ok && !ok->stale && isfinite(ok->use_pct)) {
                healthy = 1;
                break;
            }
        }
        CHECK(healthy == 1);
        const metrics_disk_usage_t *ok = find_mount(&snap, "/mnt/ok");
        CHECK(ok != NULL && ok->stale == 0 &&
              near(ok->total_bytes, 2000.0 * 4096.0));
        int stale_seen = 0;
        for (int i = 0; i < 150; i++) {
            usleep(10000);
            CHECK(test_collect_at(ctx4, 100.2, &snap, err, sizeof(err)) == 0);
            const metrics_disk_usage_t *bad = find_mount(&snap, "/");
            ok = find_mount(&snap, "/mnt/ok");
            if (bad && bad->stale && ok && !ok->stale &&
                isfinite(ok->use_pct)) {
                stale_seen = 1;
                break;
            }
        }
        CHECK(stale_seen == 1);
        collectors_ctx_destroy(ctx4);
        usleep(30000);
    }
    remove_tree(root);
}

static void test_collectors_mount_probe_slots(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts_one[1024], helper[1024], logpath[1024], script[2048];
    snprintf(mounts_one, sizeof(mounts_one), "%.900s/mounts_one.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/slow_helper.sh", root);
    snprintf(logpath, sizeof(logpath), "%.900s/slow.log", root);
    write_text_file(mounts_one, "/dev/vda2 / ext4 rw 0 0\n");
    /* Ignores SIGTERM so reset/'r' must keep the occupied slot and not spawn
     * a second helper until timeout SIGKILL reaps the first one. */
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "echo \"$2\" >> '%s'\n"
             "trap '' TERM\n"
             "while :; do :; done\n",
             logpath);
    write_exec_script(helper, script);
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_one);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    for (int i = 0; i < 100 && count_file_lines(logpath) == 0; i++) {
        usleep(2000);
    }
    CHECK(count_file_lines(logpath) == 1);
    /* Next due while helper still running (before timeout) must not spawn a
     * second helper for the same mount. */
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    usleep(30000);
    CHECK(count_file_lines(logpath) == 1);
    double t0 = test_mono_s();
    collectors_ctx_reset(ctx);
    CHECK(test_mono_s() - t0 < 0.05);
    /* Reset sent SIGTERM only and did not wait; helper ignores TERM, so the
     * slot stays occupied and another due cycle still spawns nothing new. */
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    usleep(30000);
    CHECK(count_file_lines(logpath) == 1);
    /* Wait past the probe timeout: SIGKILL + nonblocking reap kills the
     * TERM-ignoring helper; the occupied slot still did not spawn a second
     * helper before the next due tick. */
    usleep(600000);
    CHECK(test_collect_at(ctx, 102.5, &snap, err, sizeof(err)) == 0);
    CHECK(count_file_lines(logpath) == 1);
    const metrics_disk_usage_t *u = find_mount(&snap, "/");
    CHECK(u != NULL && u->stale == 1);
    usleep(30000);
    /* After the reaped slot becomes free, a later due tick may retry. */
    for (int i = 0; i < 100 && count_file_lines(logpath) < 2; i++) {
        CHECK(test_collect_at(ctx, 104.0 + (double)i, &snap, err,
                              sizeof(err)) == 0);
        usleep(5000);
    }
    CHECK(count_file_lines(logpath) == 2);
    t0 = test_mono_s();
    collectors_ctx_destroy(ctx);
    CHECK(test_mono_s() - t0 < 0.05);
    usleep(30000);
    remove_tree(root);
}

static void test_collectors_mount_helper_shorter_response(void) {
    char *bad_args[] = {"mtrtool", "--mount-probe-helper",
                        "/no/such/mtrtool/mount", "ext4", "none", NULL};
    CHECK(collectors_mount_probe_helper_main(5, bad_args) != 0);
    char *short_args[] = {"mtrtool", "--mount-probe-helper", NULL};
    CHECK(collectors_mount_probe_helper_main(2, short_args) != 0);
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024], script[4096], countpath[1024];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/shorter.sh", root);
    snprintf(countpath, sizeof(countpath), "%.900s/count", root);
    write_text_file(mounts, "/dev/vda2 / ext4 rw 0 0\n");
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "c='%s'\n"
             "echo x >> \"$c\"\n"
             "n=$(wc -l < \"$c\")\n"
             "if [ \"$n\" -eq 1 ]; then "
             "printf 'OK 111 1000 600 500 4096\\n'; "
             "else printf 'OK 222 900 500 400 4096\\n'; fi\n",
             countpath);
    write_exec_script(helper, script);
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
        const metrics_disk_usage_t *u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0);
        if (u) {
            CHECK(strcmp(u->device, "/dev/vda2") == 0);
            CHECK(near(u->total_bytes, 1000.0 * 4096.0));
            CHECK(near(u->used_bytes, 400.0 * 4096.0));
            CHECK(near(u->use_pct, 400.0 / 900.0 * 100.0));
            CHECK(u->updated == 1 && near(u->timestamp, 100.0));
        }
        CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 105.0, &snap, err, sizeof(err)) == 1);
        u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0);
        if (u) {
            CHECK(strcmp(u->device, "/dev/vda2") == 0);
            CHECK(near(u->total_bytes, 900.0 * 4096.0));
            CHECK(near(u->used_bytes, 400.0 * 4096.0));
            CHECK(near(u->avail_bytes, 400.0 * 4096.0));
            CHECK(near(u->use_pct, 50.0));
            CHECK(u->updated == 1 && near(u->timestamp, 105.0));
        }
        CHECK(count_file_lines(countpath) == 2);
        collectors_ctx_destroy(ctx);
        usleep(20000);
    }
    remove_tree(root);
}

static void test_collectors_mount_identity_change(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/delayed.sh", root);
    write_text_file(mounts, "/dev/vda2 / ext4 rw 0 0\n");
    write_exec_script(helper,
                      "#!/bin/sh\nsleep 0.12\n"
                      "printf 'OK 333 800 400 400 4096\\n'\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 200.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 200.0, &snap, err, sizeof(err)) == 1);
        const metrics_disk_usage_t *u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0 &&
              near(u->total_bytes, 800.0 * 4096.0));
        write_text_file(mounts, "/dev/vdb2 / xfs rw 0 0\n");
        CHECK(test_collect_at(ctx, 205.0, &snap, err, sizeof(err)) == 0);
        u = find_mount(&snap, "/");
        CHECK(u != NULL);
        if (u) {
            CHECK(u->stale == 1);
            CHECK(strcmp(u->device, "/dev/vdb2") == 0);
            CHECK(strcmp(u->fstype, "xfs") == 0);
            CHECK(isnan(u->total_bytes) && isnan(u->use_pct));
            CHECK(u->updated == 1 && near(u->timestamp, 205.0));
        }
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
        int fresh = 0;
        for (int i = 0; i < 150; i++) {
            usleep(5000);
            CHECK(test_collect_at(ctx, 205.2, &snap, err, sizeof(err)) == 0);
            u = find_mount(&snap, "/");
            if (u && !u->stale && isfinite(u->total_bytes)) {
                fresh = 1;
                break;
            }
        }
        CHECK(fresh == 1);
        u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0);
        if (u) {
            CHECK(strcmp(u->device, "/dev/vdb2") == 0);
            CHECK(strcmp(u->fstype, "xfs") == 0);
            CHECK(near(u->total_bytes, 800.0 * 4096.0));
            CHECK(u->updated == 1 && near(u->timestamp, 205.2));
        }
        collectors_ctx_destroy(ctx);
        usleep(30000);
    }
    remove_tree(root);
}

static void test_collectors_mount_aliases_dedup(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024], content[4096];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts_alias.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/alias.sh", root);
    size_t pos = 0;
    for (int i = 0; i < 20; i++) {
        int n = snprintf(content + pos, sizeof(content) - pos,
                         "/dev/vda2 /mnt/a%02d ext4 rw 0 0\n", i);
        if (n < 0 || (size_t)n >= sizeof(content) - pos) break;
        pos += (size_t)n;
    }
    snprintf(content + pos, sizeof(content) - pos,
             "/dev/vdb2 /data xfs rw 0 0\n");
    write_text_file(mounts, content);
    write_exec_script(helper,
                      "#!/bin/sh\n"
                      "case \"$2\" in\n"
                      "  /data) printf 'OK 999 2000 1000 1000 4096\\n' ;;\n"
                      "  *) printf 'OK 555 5000 2500 2500 4096\\n' ;;\n"
                      "esac\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 300.0, &snap, err, sizeof(err)) == 0);
        int ready = 0;
        for (int i = 0; i < 200; i++) {
            usleep(5000);
            CHECK(test_collect_at(ctx, 300.2, &snap, err, sizeof(err)) == 0);
            const metrics_disk_usage_t *a00 = find_mount(&snap, "/mnt/a00");
            const metrics_disk_usage_t *data = find_mount(&snap, "/data");
            if (a00 && !a00->stale && isfinite(a00->total_bytes) && data &&
                !data->stale && isfinite(data->total_bytes)) {
                ready = 1;
                break;
            }
        }
        CHECK(ready == 1);
        CHECK(snap.disk_usage_count == 2);
        const metrics_disk_usage_t *a00 = find_mount(&snap, "/mnt/a00");
        const metrics_disk_usage_t *data = find_mount(&snap, "/data");
        CHECK(a00 != NULL && data != NULL);
        if (a00) CHECK(near(a00->total_bytes, 5000.0 * 4096.0));
        if (data) CHECK(near(data->total_bytes, 2000.0 * 4096.0));
        CHECK(find_mount(&snap, "/mnt/a15") == NULL);
        collectors_ctx_destroy(ctx);
        usleep(30000);
    }
    remove_tree(root);
}

static void test_collectors_disk_usage(void) {
    /* Fixed-count formula test (no dependency on live filesystem state). */
    double total = 0.0, used = 0.0, avail = 0.0, pct = 0.0;
    collectors_disk_usage_math(1000, 600, 500, 4096, &total, &used, &avail,
                               &pct);
    CHECK(near(total, 1000.0 * 4096.0));
    CHECK(near(used, 400.0 * 4096.0));
    CHECK(near(avail, 500.0 * 4096.0));
    double denom = used + avail;
    CHECK(near(pct, used / denom * 100.0));
    CHECK(near(pct, 400.0 / 900.0 * 100.0)); /* df-style used/(used+bavail) */
    collectors_disk_usage_math(100, 100, 0, 4096, &total, &used, &avail, &pct);
    CHECK(near(total, 100.0 * 4096.0));
    CHECK(near(used, 0.0));
    CHECK(isnan(pct));

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fixture_path_into("mounts.txt", paths.proc_mounts, sizeof(paths.proc_mounts));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
    CHECK(snap.disk_usage_count == 1);
    if (snap.disk_usage_count == 1) {
        const metrics_disk_usage_t *u = &snap.disk_usages[0];
        CHECK(strcmp(u->mount, "/") == 0);
        CHECK(strcmp(u->mount_key, "/") == 0);
        CHECK(strcmp(u->device, "/dev/vda2") == 0);
        CHECK(strcmp(u->fstype, "ext4") == 0);
        /* Deterministic injected helper reply, independent of host root fs. */
        CHECK(u->stale == 0);
        CHECK(near(u->total_bytes, 1000000.0 * 4096.0));
        CHECK(near(u->used_bytes, 400000.0 * 4096.0));
        CHECK(near(u->avail_bytes, 400000.0 * 4096.0));
        CHECK(near(u->use_pct, 50.0));
        CHECK(u->updated == 1);
        CHECK(near(u->timestamp, 100.0));
    }
    /* Disk usage is cached until disk_usage_seconds elapses. */
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_usage_count == 1);
    collectors_ctx_destroy(ctx);
}

static void test_collectors_mount_filter(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fixture_path_into("mounts_remote.txt", paths.proc_mounts,
                      sizeof(paths.proc_mounts));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
    /* nfs entry first used "/" as mountpoint; it must be skipped before
     * stat(), leaving the local ext4 "/" entry. */
    CHECK(snap.disk_usage_count == 1);
    if (snap.disk_usage_count == 1) {
        CHECK(strcmp(snap.disk_usages[0].mount, "/") == 0);
        CHECK(strcmp(snap.disk_usages[0].fstype, "ext4") == 0);
        CHECK(strcmp(snap.disk_usages[0].device, "/dev/vda2") == 0);
    }
    collectors_ctx_destroy(ctx);
}

static const metrics_service_t *find_service(const metrics_snapshot_t *snap,
                                             const char *name) {
    for (size_t i = 0; i < snap->service_count; i++) {
        if (strcmp(snap->services[i].name, name) == 0) return &snap->services[i];
    }
    return NULL;
}

static void write_cgroup_files(const char *root, const char *rel,
                               const char *pids, const char *mem,
                               const char *usage_usec, const char *io_stat) {
    char path[4096];
    if (pids) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/pids.current", root, rel);
        write_nested_file(path, pids);
    }
    if (mem) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/memory.current", root, rel);
        write_nested_file(path, mem);
    }
    if (usage_usec) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/cpu.stat", root, rel);
        write_nested_file(path, usage_usec);
    }
    if (io_stat) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/io.stat", root, rel);
        write_nested_file(path, io_stat);
    }
}

static int recreate_cgroup_with_new_inode(const char *root, const char *rel,
                                          const char *pids, const char *mem,
                                          const char *usage,
                                          const char *io_stat) {
    char path[1024];
    snprintf(path, sizeof(path), "%.700s/%.300s", root, rel);
    struct stat oldst;
    if (lstat(path, &oldst) != 0) return -1;
    remove_tree(path);
    for (int attempt = 0; attempt < 8; attempt++) {
        char filler[1024];
        snprintf(filler, sizeof(filler), "%.700s/system.slice/filler%d.service",
                 root, attempt);
        if (mkdir(filler, 0755) != 0 && errno != EEXIST) return -1;
        write_cgroup_files(root, rel, pids, mem, usage, io_stat);
        struct stat newst;
        int changed = (lstat(path, &newst) == 0 &&
                       (newst.st_ino != oldst.st_ino ||
                        newst.st_dev != oldst.st_dev));
        rmdir(filler);
        if (changed) return 0;
        remove_tree(path);
    }
    return -1;
}

static void test_collectors_services(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;

    const char *docker_rel =
        "system.slice/docker-5685cce13ad0537840bf414bf0e8c1dfc6168d58192c9732f8a22b67a14b2443.scope";
    const char *serve_rel = "system.slice/orca-serve.service";
    const char *mihomo_rel =
        "user.slice/user-1000.slice/user@1000.service/app.slice/mihomo.service";
    const char *daemon_rel =
        "user.slice/user-1000.slice/user@1000.service/app.slice/orca-daemon.scope";
    const char *empty_rel = "system.slice/empty.service";
    const char *emptyio_rel = "system.slice/emptyio.service";
    const char *malformed_rel = "system.slice/malformed.service";

    write_cgroup_files(root, serve_rel, "4\n", "104857600\n",
                       "usage_usec 1000000\nuser_usec 500000\n",
                       "8:0 rbytes=1000 wbytes=2000 rios=1 wios=2\n");
    write_cgroup_files(root, docker_rel, "2\n", "52428800\n",
                       "usage_usec 500000\n",
                       "8:0 rbytes=0 wbytes=500\n");
    write_cgroup_files(root, mihomo_rel, "9\n", "20971520\n",
                       "usage_usec 200000\n",
                       "8:0 rbytes=100 wbytes=200\n");
    write_cgroup_files(root, daemon_rel, "3\n", "1000\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    write_cgroup_files(root, empty_rel, "1\n", "1048576\n", NULL, NULL);
    write_cgroup_files(root, emptyio_rel, "2\n", "2048\n",
                       "usage_usec 100000\n", "");
    write_cgroup_files(root, malformed_rel, "1\n", "1024\n",
                       "usage_usec -1\n", "8:0 rbytes=-5 wbytes=10\n");
    write_cgroup_files(root, "system.slice/inter.slice", "99\n", NULL,
                       "usage_usec 100\n", NULL);
    write_cgroup_files(root, "system.slice/ssh.socket", "3\n", NULL, NULL, NULL);
    write_cgroup_files(root, "system.slice/zero.service", "0\n", NULL, NULL, NULL);
    write_cgroup_files(root, "system.slice/init.scope", "1\n", NULL, NULL, NULL);
    write_cgroup_files(root, "YunJing", "5\n", NULL, "usage_usec 100\n", NULL);

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 7);
    const metrics_service_t *s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(s->tasks == 4);
        CHECK(near(s->memory_bytes, 104857600.0));
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    const metrics_service_t *d = find_service(&snap, "docker:5685cce13ad0");
    CHECK(d != NULL);
    if (d) {
        CHECK(d->tasks == 2);
        CHECK(near(d->memory_bytes, 52428800.0));
        CHECK(isnan(d->cpu_pct));
        CHECK(isnan(d->input_bps));
        CHECK(isnan(d->output_bps));
    }
    const metrics_service_t *e = find_service(&snap, "empty.service");
    CHECK(e != NULL);
    if (e) {
        CHECK(e->tasks == 1);
        CHECK(near(e->memory_bytes, 1048576.0));
        CHECK(isnan(e->cpu_pct));
        CHECK(isnan(e->input_bps));
        CHECK(isnan(e->output_bps));
    }
    const metrics_service_t *eio = find_service(&snap, "emptyio.service");
    CHECK(eio != NULL);
    if (eio) {
        CHECK(eio->tasks == 2);
        CHECK(near(eio->memory_bytes, 2048.0));
        CHECK(isnan(eio->cpu_pct));
        CHECK(isnan(eio->input_bps));
        CHECK(isnan(eio->output_bps));
    }
    const metrics_service_t *bad = find_service(&snap, "malformed.service");
    CHECK(bad != NULL);
    if (bad) {
        CHECK(bad->tasks == 1);
        CHECK(near(bad->memory_bytes, 1024.0));
        CHECK(isnan(bad->cpu_pct));
        CHECK(isnan(bad->input_bps));
        CHECK(isnan(bad->output_bps));
    }
    CHECK(find_service(&snap, "mihomo.service") != NULL);
    CHECK(find_service(&snap, "orca-daemon.scope") != NULL);
    CHECK(find_service(&snap, "inter.slice") == NULL);
    CHECK(find_service(&snap, "ssh.socket") == NULL);
    CHECK(find_service(&snap, "zero.service") == NULL);
    CHECK(find_service(&snap, "init.scope") == NULL);
    CHECK(find_service(&snap, "YunJing") == NULL);

    /* Second sample: deltas over 2 s, one new cgroup, one disappeared. */
    write_cgroup_files(root, serve_rel, "4\n", "104857600\n",
                       "usage_usec 3000000\n",
                       "8:0 rbytes=5000 wbytes=10000\n");
    write_cgroup_files(root, docker_rel, "2\n", "52428800\n",
                       "usage_usec 1500000\n",
                       "8:0 rbytes=2000 wbytes=2500\n");
    write_cgroup_files(root, mihomo_rel, "9\n", "20971520\n",
                       "usage_usec 600000\n",
                       "8:0 rbytes=500 wbytes=700\n");
    write_cgroup_files(root, daemon_rel, "0\n", "1000\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    write_cgroup_files(root, emptyio_rel, NULL, NULL,
                       "usage_usec 300000\n", NULL);
    write_cgroup_files(root, "system.slice/new.service", "7\n", "4096\n",
                       "usage_usec 999999\n",
                       "8:0 rbytes=1234 wbytes=5678\n");

    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 7);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 100.0));
        CHECK(near(s->input_bps, 2000.0));
        CHECK(near(s->output_bps, 4000.0));
    }
    d = find_service(&snap, "docker:5685cce13ad0");
    CHECK(d != NULL);
    if (d) {
        CHECK(near(d->cpu_pct, 50.0));
        CHECK(near(d->input_bps, 1000.0));
        CHECK(near(d->output_bps, 1000.0));
    }
    const metrics_service_t *m = find_service(&snap, "mihomo.service");
    CHECK(m != NULL);
    if (m) {
        CHECK(near(m->cpu_pct, 20.0));
        CHECK(near(m->input_bps, 200.0));
        CHECK(near(m->output_bps, 250.0));
    }
    const metrics_service_t *nw = find_service(&snap, "new.service");
    CHECK(nw != NULL);
    if (nw) {
        CHECK(nw->tasks == 7);
        CHECK(near(nw->memory_bytes, 4096.0));
        CHECK(isnan(nw->cpu_pct));
        CHECK(isnan(nw->input_bps));
        CHECK(isnan(nw->output_bps));
    }
    CHECK(find_service(&snap, "orca-daemon.scope") == NULL);
    e = find_service(&snap, "empty.service");
    CHECK(e != NULL);
    if (e) {
        CHECK(isnan(e->cpu_pct));
        CHECK(isnan(e->input_bps));
    }
    /* Readable empty io.stat is valid zero traffic after the baseline. */
    eio = find_service(&snap, "emptyio.service");
    CHECK(eio != NULL);
    if (eio) {
        CHECK(near(eio->cpu_pct, 10.0));
        CHECK(near(eio->input_bps, 0.0));
        CHECK(near(eio->output_bps, 0.0));
    }
    /* Malformed files stay unavailable and never produce wrapped spikes. */
    bad = find_service(&snap, "malformed.service");
    CHECK(bad != NULL);
    if (bad) {
        CHECK(isnan(bad->cpu_pct));
        CHECK(isnan(bad->input_bps));
        CHECK(isnan(bad->output_bps));
    }

    /* Missing io.stat field: only that direction is unavailable. */
    write_cgroup_files(root, "system.slice/new.service", NULL, NULL, NULL,
                       "8:0 rbytes=2000\n");
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    nw = find_service(&snap, "new.service");
    CHECK(nw != NULL);
    if (nw) {
        CHECK(near(nw->input_bps, 383.0));
        CHECK(isnan(nw->output_bps));
    }

    /* Rollback: discard and rebuild baseline for that cgroup. */
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    CHECK(test_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 1100000\n",
                       "8:0 rbytes=510 wbytes=520\n");
    CHECK(test_collect_at(ctx, 108.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 50.0));
        CHECK(near(s->input_bps, 250.0));
        CHECK(near(s->output_bps, 250.0));
    }

    /* Cgroup deleted and recreated at the same path: identity change resets
     * baselines, so the first sample is unavailable (no pseudo rate). */
    int recreated = recreate_cgroup_with_new_inode(
        root, serve_rel, "4\n", "2048\n", "usage_usec 10000000\n",
        "8:0 rbytes=10000 wbytes=20000\n");
    CHECK(recreated == 0);
    CHECK(test_collect_at(ctx, 110.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(s->tasks == 4);
        CHECK(near(s->memory_bytes, 2048.0));
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 11000000\n",
                       "8:0 rbytes=10500 wbytes=21000\n");
    CHECK(test_collect_at(ctx, 112.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 50.0));
        CHECK(near(s->input_bps, 250.0));
        CHECK(near(s->output_bps, 500.0));
    }

    /* Nested cgroup relative path longer than 2047 bytes is still traversed
     * via openat and tracked by its full-path hash (no path_join truncation). */
    char deep_rel[4096];
    int pos = snprintf(deep_rel, sizeof(deep_rel), "system.slice");
    for (int i = 0; i < 14 && pos > 0 &&
                    (size_t)pos + 154 < sizeof(deep_rel);
         i++) {
        deep_rel[pos++] = '/';
        for (int k = 0; k < 150; k++) deep_rel[pos++] = 'a';
    }
    snprintf(deep_rel + pos, sizeof(deep_rel) - (size_t)pos, "/deep.service");
    CHECK(strlen(deep_rel) > 2047);
    write_cgroup_files(root, deep_rel, "2\n", "4096\n",
                       "usage_usec 1000000\n",
                       "8:0 rbytes=100 wbytes=200\n");
    CHECK(test_collect_at(ctx, 114.0, &snap, err, sizeof(err)) == 0);
    const metrics_service_t *deep = find_service(&snap, "deep.service");
    CHECK(deep != NULL);
    if (deep) {
        CHECK(deep->tasks == 2);
        CHECK(isnan(deep->cpu_pct));
        CHECK(isnan(deep->input_bps));
    }
    write_cgroup_files(root, deep_rel, NULL, NULL, "usage_usec 3000000\n",
                       "8:0 rbytes=1100 wbytes=2200\n");
    CHECK(test_collect_at(ctx, 116.0, &snap, err, sizeof(err)) == 0);
    deep = find_service(&snap, "deep.service");
    CHECK(deep != NULL);
    if (deep) {
        CHECK(near(deep->cpu_pct, 100.0));
        CHECK(near(deep->input_bps, 500.0));
        CHECK(near(deep->output_bps, 1000.0));
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_services_many(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 140;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n",
                           "usage_usec 100000\n", "8:0 rbytes=10 wbytes=20\n");
    }
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == (size_t)count);
    /* Only the last-scanned service becomes busy on the second sample. */
    write_cgroup_files(root, "system.slice/svc139.service", NULL, NULL,
                       "usage_usec 300000\n", NULL);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == (size_t)count);
    const metrics_service_t *busy = find_service(&snap, "svc139.service");
    CHECK(busy != NULL);
    if (busy) CHECK(near(busy->cpu_pct, 10.0));
    CHECK(snap.service_count > 0 &&
          strcmp(snap.services[0].name, "svc139.service") == 0);
    CHECK(find_service(&snap, "svc000.service") != NULL);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static size_t read_service_dir_order(const char *root, char names[][64],
                                      size_t max) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%.1000s/system.slice", root);
    DIR *dir = opendir(path);
    if (!dir) return 0;
    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max) {
        if (ent->d_name[0] == '.') continue;
        if (!strstr(ent->d_name, ".service")) continue;
        snprintf(names[count], 64, "%.63s", ent->d_name);
        count++;
    }
    closedir(dir);
    return count;
}

static void test_collectors_services_beyond_512(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 520;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n", NULL, NULL);
    }
    /* Pick the 513th entry in the actual readdir traversal order: the old
     * implementation truncated candidates at scan position 512, so choosing
     * by lexicographic name (e.g. svc519) was not guaranteed to catch it. */
    char names[520][64];
    size_t ordered = read_service_dir_order(root, names, count);
    CHECK(ordered == (size_t)count);
    char target[128] = "";
    if (ordered > 512) snprintf(target, sizeof(target), "%s", names[512]);
    CHECK(target[0] != '\0');
    if (target[0] != '\0') {
        snprintf(rel, sizeof(rel), "system.slice/%s", target);
        write_cgroup_files(root, rel, NULL, "2048\n",
                           "usage_usec 100000\n",
                           "8:0 rbytes=100 wbytes=200\n");
    }
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
          snap.service_count <= METRICS_MAX_SERVICES);
    if (target[0] != '\0') {
        snprintf(rel, sizeof(rel), "system.slice/%s", target);
        write_cgroup_files(root, rel, NULL, NULL, "usage_usec 300000\n", NULL);
    }
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
          snap.service_count <= METRICS_MAX_SERVICES);
    const metrics_service_t *busy = find_service(&snap, target);
    CHECK(busy != NULL);
    if (busy) CHECK(near(busy->cpu_pct, 10.0));
    CHECK(snap.service_count > 0 &&
          strcmp(snap.services[0].name, target) == 0);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_services_topk_union(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 520;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n", NULL, NULL);
    }
    char names[520][64];
    size_t ordered = read_service_dir_order(root, names, count);
    CHECK(ordered == (size_t)count && ordered >= 515);
    if (ordered < 515) {
        remove_tree(root);
        return;
    }
    char cpu_name[64], mem_name[64], io_name[64];
    snprintf(cpu_name, sizeof(cpu_name), "%.63s", names[512]);
    snprintf(mem_name, sizeof(mem_name), "%.63s", names[513]);
    snprintf(io_name, sizeof(io_name), "%.63s", names[514]);
    snprintf(rel, sizeof(rel), "system.slice/%s", cpu_name);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=1000000 wbytes=1000000\n");
    snprintf(rel, sizeof(rel), "system.slice/%s", mem_name);
    write_cgroup_files(root, rel, NULL, "1073741824\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=1000000 wbytes=1000000\n");
    snprintf(rel, sizeof(rel), "system.slice/%s", io_name);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=1000000 wbytes=1000000\n");

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    /* Second sample: CPU-heavy gets +10% CPU, IO-heavy +1 MB/s each way,
     * memory-heavy stays 1 GiB at 0% CPU and 0 IO/s. All three are beyond
     * readdir position 512 and must be retained via the per-key top-K union. */
    snprintf(rel, sizeof(rel), "system.slice/%s", cpu_name);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 300000\n", NULL);
    snprintf(rel, sizeof(rel), "system.slice/%s", io_name);
    write_cgroup_files(root, rel, NULL, NULL, NULL,
                       "8:0 rbytes=3000000 wbytes=3000000\n");
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    const metrics_service_t *c = find_service(&snap, cpu_name);
    const metrics_service_t *m = find_service(&snap, mem_name);
    const metrics_service_t *o = find_service(&snap, io_name);
    CHECK(c != NULL);
    CHECK(m != NULL);
    CHECK(o != NULL);
    if (c) CHECK(near(c->cpu_pct, 10.0));
    if (m) CHECK(near(m->memory_bytes, 1073741824.0));
    if (o) {
        CHECK(near(o->input_bps, 1000000.0));
        CHECK(near(o->output_bps, 1000000.0));
    }
    CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
          snap.service_count <= METRICS_MAX_SERVICES);
    metrics_service_t *copy = (metrics_service_t *)malloc(
        snap.service_count * sizeof(metrics_service_t));
    CHECK(copy != NULL);
    if (copy) {
        memcpy(copy, snap.services,
               snap.service_count * sizeof(metrics_service_t));
        metrics_sort_services(copy, snap.service_count, METRICS_SORT_CPU);
        CHECK(strcmp(copy[0].name, cpu_name) == 0);
        memcpy(copy, snap.services,
               snap.service_count * sizeof(metrics_service_t));
        metrics_sort_services(copy, snap.service_count, METRICS_SORT_MEMORY);
        CHECK(strcmp(copy[0].name, mem_name) == 0);
        memcpy(copy, snap.services,
               snap.service_count * sizeof(metrics_service_t));
        metrics_sort_services(copy, snap.service_count, METRICS_SORT_IO);
        CHECK(strcmp(copy[0].name, io_name) == 0);
        free(copy);
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_services_same_name_slices(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *rel_a = "system.slice/sliceA/worker.service";
    const char *rel_b = "system.slice/sliceB/worker.service";
    write_cgroup_files(root, rel_a, "1\n", "1024\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=1000 wbytes=1000\n");
    write_cgroup_files(root, rel_b, "1\n", "1024\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=1000 wbytes=1000\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 1;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        int count0 = 0;
        for (size_t i = 0; i < snap.service_count; i++) {
            if (strcmp(snap.services[i].name, "worker.service") == 0) count0++;
        }
        CHECK(count0 == 2);
        write_cgroup_files(root, rel_a, NULL, NULL, "usage_usec 300000\n",
                           NULL);
        write_cgroup_files(root, rel_b, NULL, "1073741824\n", NULL, NULL);
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        const metrics_service_t *high_cpu = NULL;
        const metrics_service_t *high_mem = NULL;
        int matches = 0;
        for (size_t i = 0; i < snap.service_count; i++) {
            const metrics_service_t *v = &snap.services[i];
            if (strcmp(v->name, "worker.service") != 0) continue;
            matches++;
            if (near(v->cpu_pct, 20.0) && near(v->memory_bytes, 1024.0)) {
                high_cpu = v;
            }
            if (near(v->cpu_pct, 0.0) &&
                near(v->memory_bytes, 1073741824.0)) {
                high_mem = v;
            }
        }
        CHECK(matches == 2);
        CHECK(high_cpu != NULL && high_mem != NULL);
        if (high_cpu && high_mem) {
            CHECK(high_cpu->path_hash != high_mem->path_hash);
            CHECK(strcmp(snap.services[0].name, "worker.service") == 0);
            CHECK(near(snap.services[0].cpu_pct, 20.0));
        }
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_collectors_services_many_refresh(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 700;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n", NULL, NULL);
    }
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 1;
    cfg.disk_usage_seconds = 10;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
              snap.service_count <= METRICS_MAX_SERVICES);
        double t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        double d1 = test_mono_s() - t0;
        t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
        double d2 = test_mono_s() - t0;
        CHECK(d1 < 1.5);
        CHECK(d2 < 1.5);
        CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
              snap.service_count <= METRICS_MAX_SERVICES);
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void build_large_io_stat(char *buf, size_t bufsz, size_t *len_out,
                                unsigned long long final_r,
                                unsigned long long final_w) {
    size_t pos = 0;
    int idx = 0;
    while (pos < 8191 - 64) {
        char line[128];
        int n = snprintf(line, sizeof(line), "8:%d rbytes=100 wbytes=200\n",
                         idx++);
        if (n <= 0 || (size_t)n >= sizeof(line)) break;
        if (pos + (size_t)n >= bufsz - 64) break;
        memcpy(buf + pos, line, (size_t)n);
        pos += (size_t)n;
    }
    /* Padding record line (trailing spaces are valid io.stat whitespace) makes
     * the first 8191 bytes end exactly at a record boundary. */
    char pad[128];
    int pn = snprintf(pad, sizeof(pad), "9:%d rbytes=100 wbytes=200", idx++);
    if (pn > 0 && (size_t)pn < sizeof(pad) && pos + (size_t)pn + 2 <= 8191) {
        memcpy(buf + pos, pad, (size_t)pn);
        pos += (size_t)pn;
        while (pos + 1 < 8191) buf[pos++] = ' ';
        buf[pos++] = '\n';
    }
    char tail[128];
    int tn = snprintf(tail, sizeof(tail),
                      "99:999 rbytes=%llu wbytes=%llu\n", final_r, final_w);
    if (tn > 0 && pos + (size_t)tn < bufsz) {
        memcpy(buf + pos, tail, (size_t)tn);
        pos += (size_t)tn;
    }
    buf[pos] = '\0';
    if (len_out) *len_out = pos;
}

static void test_collectors_services_io_stat_large(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *rel = "system.slice/large-io.service";
    write_cgroup_files(root, rel, "1\n", "4096\n", "usage_usec 100000\n", NULL);
    char path[2048];
    snprintf(path, sizeof(path), "%.1500s/%.300s/io.stat", root, rel);
    char *content = (char *)malloc(12000);
    CHECK(content != NULL);
    if (!content) {
        remove_tree(root);
        return;
    }
    size_t len = 0;
    build_large_io_stat(content, 12000, &len, 1000, 2000);
    CHECK(len > 8191);
    CHECK(len > 8191 && content[8191 - 1] == '\n');
    write_nested_file(path, content);

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        free(content);
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    const metrics_service_t *s = find_service(&snap, "large-io.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(s->tasks == 1);
        CHECK(isnan(s->input_bps) && isnan(s->output_bps));
    }
    /* Full streamed file must include the record beyond 8191 bytes; delta of
     * that final record is 100/200 bytes over dt=2 s. */
    build_large_io_stat(content, 12000, &len, 1100, 2200);
    write_nested_file(path, content);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "large-io.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->input_bps, 50.0));
        CHECK(near(s->output_bps, 100.0));
    }
    free(content);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_gpu_absent(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.gpu_present == 0);
    CHECK(isnan(snap.gpu_util_pct));
    CHECK(isnan(snap.gpu_mem_used_mb));
    CHECK(isnan(snap.gpu_temp_c));
    CHECK(collectors_monotonic_now() > 0.0);
    collectors_ctx_destroy(ctx);
}

static void test_collectors_malformed(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    metrics_snapshot_t snap;
    char err[128];

    /* CPU: negative, overflow and unparseable tokens are rejected and clear
     * the baseline instead of wrapping to ULLONG_MAX. */
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));
    const char *bad_cpu_files[] = {
        "proc_stat_negative.txt", "proc_stat_overflow.txt",
        "proc_stat_malformed.txt"
    };
    double t = 101.0;
    for (size_t i = 0; i < 3; i++) {
        fixture_path_into(bad_cpu_files[i], paths.proc_stat,
                          sizeof(paths.proc_stat));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, t, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.cpu_util_pct));
        t += 1.0;
    }
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));
    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.cpu_util_pct, 100.0 * 150.0 / 450.0));
    collectors_ctx_destroy(ctx);

    /* Memory: negative MemTotal rejected (Swap still parsed independently). */
    config_set_defaults(&cfg);
    set_missing_paths(&paths);
    fixture_path_into("meminfo_negative.txt", paths.proc_meminfo,
                      sizeof(paths.proc_meminfo));
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.mem_used_mb));
        CHECK(isnan(snap.mem_util_pct));
        CHECK(near(snap.swap_util_pct, 75.0));
        collectors_ctx_destroy(ctx);
    }

    /* Network: a "-1" tx token drops that interface sample (no spike) while
     * other valid interfaces still produce rates. */
    config_set_defaults(&cfg);
    set_missing_paths(&paths);
    fixture_path_into("net_dev_a.txt", paths.proc_net_dev,
                      sizeof(paths.proc_net_dev));
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        fixture_path_into("net_dev_negative.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(near(snap.net_internal_tx_mbps, 2.0));
        CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(near(snap.net_internal_tx_mbps, 0.0));
        fixture_path_into("net_dev_b.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
        CHECK(near(snap.net_public_tx_mbps, 0.0));
        collectors_ctx_destroy(ctx);
    }

    /* Disk IO: malformed line is ignored, then a fresh baseline is built. */
    config_set_defaults(&cfg);
    set_missing_paths(&paths);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    fixture_path_into("diskstats_negative.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.disk_io_count == 0);
        CHECK(isnan(snap.disk_read_kbps));
        fixture_path_into("diskstats_a.txt", paths.proc_diskstats,
                          sizeof(paths.proc_diskstats));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.disk_io_count == 1);
        CHECK(isnan(snap.disk_read_kbps));
        fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                          sizeof(paths.proc_diskstats));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
        CHECK(near(snap.disk_read_kbps, 1000.0));
        collectors_ctx_destroy(ctx);
    }
}

static void test_collectors_network_many(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char netpath[1024];
    snprintf(netpath, sizeof(netpath), "%.900s/net_dev_many.txt", root);
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_net_dev, sizeof(paths.proc_net_dev), "%.500s", netpath);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    for (int pass = 0; pass < 2; pass++) {
        FILE *fp = fopen(netpath, "w");
        CHECK(fp != NULL);
        if (!fp) {
            collectors_ctx_destroy(ctx);
            remove_tree(root);
            return;
        }
        fputs("Inter-|   Receive |  Transmit\n", fp);
        fputs(" face |bytes |bytes\n", fp);
        for (int i = 0; i < 70; i++) {
            fprintf(fp, "dummy%03d: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n", i);
        }
        unsigned long long eth_tx = pass == 0 ? 1000000ULL : 1500000ULL;
        unsigned long long ts_tx = pass == 0 ? 500000ULL : 750000ULL;
        fprintf(fp, "eth0: 100 10 0 0 0 0 0 0 %llu 10 0 0 0 0 0 0\n",
                eth_tx);
        fprintf(fp, "tailscale0: 100 10 0 0 0 0 0 0 %llu 10 0 0 0 0 0 0\n",
                ts_tx);
        fclose(fp);

        double now = pass == 0 ? 100.0 : 102.0;
        CHECK(test_collect_at(ctx, now, &snap, err, sizeof(err)) == 0);
        if (pass == 0) {
            CHECK(isnan(snap.net_public_tx_mbps));
            CHECK(isnan(snap.net_internal_tx_mbps));
        } else {
            CHECK(near(snap.net_public_tx_mbps, 2.0));
            CHECK(near(snap.net_internal_tx_mbps, 1.0));
        }
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_disk_multi(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    fixture_path_into("diskstats_multi_a.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 2);
    CHECK(find_disk_io(&snap, "vda") != NULL);
    CHECK(find_disk_io(&snap, "vdb") != NULL);

    fixture_path_into("diskstats_multi_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 2);
    const metrics_disk_io_t *vda = find_disk_io(&snap, "vda");
    const metrics_disk_io_t *vdb = find_disk_io(&snap, "vdb");
    CHECK(vda != NULL && vdb != NULL);
    if (vda) {
        CHECK(near(vda->read_kbps, 500.0));
        CHECK(near(vda->write_kbps, 250.0));
        CHECK(near(vda->await_ms, 35.0));
        CHECK(near(vda->svctm_ms, 30.0));
        CHECK(near(vda->busy_pct, 30.0));
    }
    if (vdb) {
        CHECK(near(vdb->read_kbps, 1000.0));
        CHECK(near(vdb->write_kbps, 500.0));
        CHECK(near(vdb->await_ms, 30.0));
        CHECK(near(vdb->svctm_ms, 40.0));
        CHECK(near(vdb->busy_pct, 80.0));
    }
    CHECK(near(snap.disk_read_kbps, 1500.0));
    CHECK(near(snap.disk_write_kbps, 750.0));
    CHECK(near(snap.io_await_ms, 1900.0 / 60.0));
    CHECK(near(snap.io_svctm_ms, 2200.0 / 60.0));
    /* Host-wide busy is the busiest disk's busy% (0..100), never the sum. */
    CHECK(near(snap.io_busy_pct, 80.0));
    CHECK(snap.io_busy_pct <= 100.0);
    collectors_ctx_destroy(ctx);
}

static void test_collectors_disk_many(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dpath[1024];
    snprintf(dpath, sizeof(dpath), "%.900s/diskstats_many.txt", root);
    const int disk_count = 20;

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats), "%.500s", dpath);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    for (int pass = 0; pass < 2; pass++) {
        FILE *fp = fopen(dpath, "w");
        CHECK(fp != NULL);
        if (!fp) break;
        for (int i = 0; i < disk_count; i++) {
            char letter = (char)('a' + i);
            if (pass == 0) {
                fprintf(fp,
                        " 8 %d sd%c 100 0 1000 100 10 0 100 10 0 100 0 0 0 0 0 0 0\n",
                        i, letter);
            } else {
                unsigned long long msio = (i == disk_count - 1) ? 1100ULL : 200ULL;
                fprintf(fp,
                        " 8 %d sd%c 110 0 2000 200 20 0 200 200 0 %llu 0 0 0 0 0 0 0\n",
                        i, letter, msio);
            }
        }
        fclose(fp);
        double now = pass == 0 ? 100.0 : 101.0;
        CHECK(test_collect_at(ctx, now, &snap, err, sizeof(err)) == 0);
        if (pass == 0) {
            /* Detail list is capped at 16; all-disk baselines still tracked. */
            CHECK(snap.disk_io_count == 16);
        } else {
            CHECK(snap.disk_io_count == 16);
            CHECK(find_disk_io(&snap, "sda") != NULL);
            CHECK(find_disk_io(&snap, "sdt") == NULL); /* 20th not in details */
            /* Aggregate covers all 20 physical disks, including busiest sdt. */
            CHECK(near(snap.disk_read_kbps, 10000.0));
            CHECK(near(snap.disk_write_kbps, 1000.0));
            CHECK(near(snap.io_busy_pct, 100.0));
            CHECK(snap.io_busy_pct >= 0.0 && snap.io_busy_pct <= 100.0);
            const metrics_disk_io_t *first = find_disk_io(&snap, "sda");
            if (first) {
                CHECK(near(first->busy_pct, 10.0));
                CHECK(near(first->read_kbps, 500.0));
            }
        }
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_disk_usage_long_and_dedup(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;

    /* Plain long path >127: full path kept in mount_key, label truncated. */
    char long_path[PATH_MAX];
    int pos = snprintf(long_path, sizeof(long_path), "%s", root);
    for (int i = 0; i < 7; i++) {
        pos += snprintf(long_path + pos, sizeof(long_path) - (size_t)pos,
                        "/longmountseg%03d", i);
    }
    CHECK(strlen(long_path) > 127);
    char dir_copy[PATH_MAX];
    snprintf(dir_copy, sizeof(dir_copy), "%s", long_path);
    CHECK(mkdir_path_parts(dir_copy) == 0);
    char mounts1[1024];
    snprintf(mounts1, sizeof(mounts1), "%.900s/mounts_long.txt", root);
    char content[PATH_MAX + 128];
    snprintf(content, sizeof(content), "none %s ext4 rw 0 0\n", long_path);
    write_text_file(mounts1, content);

    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts1);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            const metrics_disk_usage_t *u = &snap.disk_usages[0];
            CHECK(strlen(u->mount) == sizeof(u->mount) - 1);
            CHECK(strncmp(u->mount, long_path, sizeof(u->mount) - 1) == 0);
            CHECK(strcmp(u->mount_key, long_path) == 0);
            CHECK(u->total_bytes > 0.0);
            CHECK(isfinite(u->use_pct));
            double den = u->used_bytes + u->avail_bytes;
            CHECK(den > 0.0);
            CHECK(fabs(u->use_pct - u->used_bytes / den * 100.0) < 1e-6);
        }
        collectors_ctx_destroy(ctx);
    }

    /* Escaped mount record longer than 4096 bytes: /proc/mounts line is read
     * completely (getline) and octal escapes decode before stat/statvfs. */
    char escaped_path[PATH_MAX];
    pos = snprintf(escaped_path, sizeof(escaped_path), "%s", root);
    char seg[181];
    memset(seg, ' ', 180);
    seg[180] = '\0';
    for (int i = 0; i < 8; i++) {
        pos += snprintf(escaped_path + pos, sizeof(escaped_path) - (size_t)pos,
                        "/%s", seg);
    }
    CHECK(strlen(escaped_path) > 127 && strlen(escaped_path) < PATH_MAX);
    char escaped_copy[PATH_MAX];
    snprintf(escaped_copy, sizeof(escaped_copy), "%s", escaped_path);
    CHECK(mkdir_path_parts(escaped_copy) == 0);
    char escaped_token[PATH_MAX * 4];
    escape_mount_token(escaped_path, escaped_token, sizeof(escaped_token));
    CHECK(strlen(escaped_token) > 4096);
    char mounts_long[1024];
    snprintf(mounts_long, sizeof(mounts_long), "%.900s/mounts_escaped.txt", root);
    char *escaped_content = (char *)malloc(strlen(escaped_token) + 64);
    CHECK(escaped_content != NULL);
    if (escaped_content) {
        snprintf(escaped_content, strlen(escaped_token) + 64,
                 "none %s ext4 rw 0 0\n", escaped_token);
        write_text_file(mounts_long, escaped_content);
        free(escaped_content);
    }
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_long);
    collectors_ctx_t *ctx_esc = test_ctx_create(&cfg);
    CHECK(ctx_esc != NULL);
    if (ctx_esc) {
        collectors_ctx_set_paths(ctx_esc, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx_esc, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx_esc, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            const metrics_disk_usage_t *u = &snap.disk_usages[0];
            CHECK(strlen(u->mount) == sizeof(u->mount) - 1);
            CHECK(strncmp(u->mount, escaped_path, sizeof(u->mount) - 1) == 0);
            CHECK(strcmp(u->mount_key, escaped_path) == 0);
            CHECK(u->total_bytes > 0.0);
            CHECK(isfinite(u->use_pct));
            double den = u->used_bytes + u->avail_bytes;
            CHECK(den > 0.0 && fabs(u->use_pct - u->used_bytes / den * 100.0) < 1e-6);
        }
        collectors_ctx_destroy(ctx_esc);
    }

    /* Dedup by observed filesystem identity: "/" and "/." are the same fs
     * even though the source strings differ. */
    char mounts2[1024];
    snprintf(mounts2, sizeof(mounts2), "%.900s/mounts_dedup.txt", root);
    write_text_file(mounts2,
                    "/dev/vda2 / ext4 rw 0 0\n"
                    "/dev/alias /. ext4 rw 0 0\n");
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts2);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx2, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            CHECK(strcmp(snap.disk_usages[0].mount, "/") == 0);
            CHECK(strcmp(snap.disk_usages[0].mount_key, "/") == 0);
            CHECK(strcmp(snap.disk_usages[0].device, "/dev/vda2") == 0);
        }
        collectors_ctx_destroy(ctx2);
    }
    remove_tree(root);
}

static void test_collectors_schedule(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *rel = "system.slice/sched.service";
    write_cgroup_files(root, rel, "2\n", "4096\n",
                       "usage_usec 1000000\n", "8:0 rbytes=100 wbytes=200\n");

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 3;
    cfg.services_seconds = 2;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    fixture_path_into("mounts.txt", paths.proc_mounts, sizeof(paths.proc_mounts));
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 8) == 0);
    metrics_snapshot_t snap;
    char err[128];
    double arr[8];
    double tsarr[8];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_FAST) != 0);
    CHECK((snap.updated & METRICS_UPDATE_SERVICES) != 0);
    /* Mount probing is asynchronous: not published yet on the start tick. */
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
    CHECK(near(snap.fast_timestamp, 100.0));
    metrics_store_push(&store, &snap);
    const metric_ring_t *cpu =
        metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);
    CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
    CHECK(snap.disk_usage_count == 1);
    metrics_store_push(&store, &snap);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);
    CHECK(near(collectors_ctx_next_due(ctx), 102.0));
    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 3000000\n", NULL);

    /* Services due at 102 even though fast interval is 3 s. */
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_FAST) == 0);
    CHECK((snap.updated & METRICS_UPDATE_SERVICES) != 0);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
    CHECK(isnan(snap.cpu_util_pct));
    const metrics_service_t *s = find_service(&snap, "sched.service");
    CHECK(s != NULL);
    if (s) CHECK(near(s->cpu_pct, 100.0));
    CHECK(near(collectors_ctx_next_due(ctx), 103.0));
    /* Service-only wake must not append a duplicate CPU sample. */
    metrics_store_push(&store, &snap);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);

    /* Fast collector due at 103. */
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_FAST) != 0);
    CHECK(near(snap.cpu_util_pct, 100.0 * 150.0 / 450.0));
    CHECK(near(collectors_ctx_next_due(ctx), 104.0));
    metrics_store_push(&store, &snap);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 2);
    CHECK(metric_ring_window_timed(cpu, 200.0, 200.0, arr, tsarr, 8) == 2);
    CHECK(tsarr[0] == 100.0 && tsarr[1] == 103.0);

    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(collectors_ctx_next_due(ctx), 105.0));

    /* Disk usage due at 105 (5 s), fast next at 106, services at 106. */
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
    CHECK(snap.disk_usage_count == 1); /* previous result retained while probing */
    CHECK(wait_disk_usage_update(ctx, 105.0, &snap, err, sizeof(err)) == 1);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
    CHECK(snap.disk_usage_count == 1);
    CHECK(near(snap.disk_usage_timestamp, 105.0));
    CHECK(near(collectors_ctx_next_due(ctx), 106.0));
    metrics_store_free(&store);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_gpu_nvidia_fake(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024];
    char script[1024], na_script[1024], hang_script[1024];
    char multi_script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/fake_smi.sh", root);
    snprintf(na_script, sizeof(na_script), "%.900s/na_smi.sh", root);
    snprintf(hang_script, sizeof(hang_script), "%.900s/hang_smi.sh", root);
    snprintf(multi_script, sizeof(multi_script), "%.900s/multi_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script,
                          "#!/bin/sh\nprintf '42, 1024, 4096, 55\\n'\n") == 0);
    CHECK(write_text_file(na_script,
                          "#!/bin/sh\nprintf '[N/A], 1024, 4096, 55\\n'\n") == 0);
    CHECK(write_text_file(hang_script,
                          "#!/bin/sh\nprintf '42, 1024, 4096, 55\\n'\nexec sleep 5\n") == 0);
    CHECK(write_text_file(
              multi_script,
              "#!/bin/sh\nprintf '42, 1024, 4096, 55\\n'\n"
              "i=0\nwhile [ $i -lt 300 ]; do\n"
              "  echo '7, 8, 9, 10'\n  i=$((i+1))\ndone\n") == 0);
    CHECK(chmod(script, 0755) == 0);
    CHECK(chmod(na_script, 0755) == 0);
    CHECK(chmod(hang_script, 0755) == 0);
    CHECK(chmod(multi_script, 0755) == 0);

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s", script);

    /* Normal fake query completes asynchronously across event-loop polls;
     * each collect call returns without waiting for nvidia-smi. */
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double max_call = 0.0;
        CHECK(pump_gpu_until_update(ctx, 100.0, &snap, err, sizeof(err), 1.0,
                                    &max_call) == 1);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(near(snap.gpu_util_pct, 42.0));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(near(snap.gpu_mem_total_mb, 4096.0));
        CHECK(near(snap.gpu_temp_c, 55.0));
        collectors_ctx_destroy(ctx);
    }

    /* Per-field "[N/A]" (e.g. MIG utilization) must not discard the valid
     * memory/temperature fields. */
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             na_script);
    collectors_ctx_t *ctx_na = test_ctx_create(&cfg);
    CHECK(ctx_na != NULL);
    if (ctx_na) {
        collectors_ctx_set_paths(ctx_na, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double max_call = 0.0;
        CHECK(pump_gpu_until_update(ctx_na, 100.0, &snap, err, sizeof(err),
                                    1.0, &max_call) == 1);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(near(snap.gpu_mem_total_mb, 4096.0));
        CHECK(near(snap.gpu_temp_c, 55.0));
        collectors_ctx_destroy(ctx_na);
    }

    /* Multi-GPU output >255 bytes: first line retained, trailing lines are
     * drained with bounded scratch before checking child status. */
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             multi_script);
    collectors_ctx_t *ctx_multi = test_ctx_create(&cfg);
    CHECK(ctx_multi != NULL);
    if (ctx_multi) {
        collectors_ctx_set_paths(ctx_multi, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double max_call = 0.0;
        CHECK(pump_gpu_until_update(ctx_multi, 100.0, &snap, err,
                                    sizeof(err), 1.0, &max_call) == 1);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(near(snap.gpu_util_pct, 42.0));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(near(snap.gpu_mem_total_mb, 4096.0));
        CHECK(near(snap.gpu_temp_c, 55.0));
        collectors_ctx_destroy(ctx_multi);
    }

    /* A hanging nvidia-smi times out via nonblocking polling: the main loop
     * keeps returning promptly; no single collect call blocks for 500 ms. */
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             hang_script);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double t0 = test_mono_s();
        double max_call = 0.0;
        int got = pump_gpu_until_update(ctx2, 100.0, &snap, err, sizeof(err),
                                        1.5, &max_call);
        double elapsed = test_mono_s() - t0;
        CHECK(got == 1);
        CHECK(elapsed >= 0.4);
        CHECK(elapsed < 1.5);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(isnan(snap.gpu_mem_used_mb));
        CHECK(isnan(snap.gpu_temp_c));
        collectors_ctx_destroy(ctx2);
    }

    /* In-flight query schedules a short poll wake; signals/destroy do not
     * block the caller. */
    collectors_ctx_t *ctx3 = test_ctx_create(&cfg);
    CHECK(ctx3 != NULL);
    if (ctx3) {
        collectors_ctx_set_paths(ctx3, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        double a = test_mono_s();
        CHECK(test_collect_at(ctx3, base, &snap, err, sizeof(err)) == 0);
        double call_dur = test_mono_s() - a;
        CHECK(call_dur < 0.2);
        double wall_now = test_mono_s();
        double next_due = collectors_ctx_next_due(ctx3);
        CHECK(next_due > wall_now && next_due < wall_now + 0.3);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        struct sigaction sa;
        struct sigaction old;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = test_alarm_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        CHECK(sigaction(SIGALRM, &sa, &old) == 0);
        g_test_alarm = 0;
        struct itimerval it;
        memset(&it, 0, sizeof(it));
        it.it_value.tv_usec = 50000;
        CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
        usleep(120000);
        struct itimerval zero;
        memset(&zero, 0, sizeof(zero));
        (void)setitimer(ITIMER_REAL, &zero, NULL);
        sigaction(SIGALRM, &old, NULL);
        CHECK(g_test_alarm == 1);
        a = test_mono_s();
        CHECK(test_collect_at(ctx3, base + 0.1, &snap, err, sizeof(err)) == 0);
        CHECK(test_mono_s() - a < 0.2);
        a = test_mono_s();
        collectors_ctx_destroy(ctx3);
        CHECK(test_mono_s() - a < 0.2);
    }
    remove_tree(root);
}

static void test_collectors_gpu_pause_async(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024], script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/hang_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script, "#!/bin/sh\nexec sleep 5\n") == 0);
    CHECK(chmod(script, 0755) == 0);

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             script);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        CHECK(test_collect_at(ctx, base, &snap, err, sizeof(err)) == 0);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(collectors_ctx_has_async_work(ctx) == 1);

        /* Paused UI loop polls async work: timeout cancels the child and
         * reaps it without needing an unpaused collect/sample. */
        double t0 = test_mono_s();
        int captured = 0;
        for (int i = 0; i < 100; i++) {
            usleep(20000);
            if (collectors_ctx_poll_async(ctx)) {
                captured = 1;
                break;
            }
        }
        double elapsed = test_mono_s() - t0;
        CHECK(captured == 1);
        CHECK(elapsed >= 0.4 && elapsed < 1.5);
        double completion_seen = test_mono_s();
        for (int i = 0; i < 50 && collectors_ctx_has_async_work(ctx); i++) {
            usleep(10000);
            (void)collectors_ctx_poll_async(ctx);
        }
        CHECK(collectors_ctx_has_async_work(ctx) == 0);
        usleep(120000);
        double resume_at = collectors_monotonic_now();
        CHECK(resume_at > completion_seen + 0.1);

        /* Resume: captured timeout result publishes as a GPU update stamped
         * with the completion/timeout time, not the resume time. */
        CHECK(test_collect_at(ctx, resume_at, &snap, err, sizeof(err)) == 0);
        CHECK((snap.updated & METRICS_UPDATE_GPU) != 0);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(isnan(snap.gpu_mem_used_mb));
        CHECK(snap.gpu_timestamp <= completion_seen + 0.05);
        CHECK(snap.gpu_timestamp >= base + 0.4);
        CHECK(snap.gpu_timestamp < resume_at - 0.1);
        CHECK(near(snap.timestamp, resume_at));
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_collectors_gpu_pause_timestamp(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024], script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/slow_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script,
                          "#!/bin/sh\nsleep 0.15\n"
                          "printf '42, 1024, 4096, 55\\n'\n") == 0);
    CHECK(chmod(script, 0755) == 0);
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             script);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_store_t store;
        CHECK(metrics_store_init(&store, 16) == 0);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        CHECK(test_collect_at(ctx, base, &snap, err, sizeof(err)) == 0);
        CHECK(snap.gpu_present == 1);
        int captured = 0;
        for (int i = 0; i < 100; i++) {
            usleep(10000);
            if (collectors_ctx_poll_async(ctx)) {
                captured = 1;
                break;
            }
        }
        CHECK(captured == 1);
        double completion_seen = test_mono_s();
        usleep(220000);
        double resume_at = collectors_monotonic_now();
        CHECK(test_collect_at(ctx, resume_at, &snap, err, sizeof(err)) == 0);
        CHECK((snap.updated & METRICS_UPDATE_GPU) != 0);
        CHECK(near(snap.gpu_util_pct, 42.0));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(snap.gpu_timestamp >= base + 0.1);
        CHECK(snap.gpu_timestamp <= completion_seen + 0.05);
        CHECK(snap.gpu_timestamp < resume_at - 0.15);
        CHECK(near(snap.timestamp, resume_at));
        metrics_store_push(&store, &snap);
        const metric_ring_t *gpu =
            metrics_store_series(&store, METRICS_SERIES_GPU_UTIL_PCT);
        CHECK(gpu != NULL && metric_ring_count(gpu) >= 1);
        double val = 0.0, ts = 0.0;
        if (gpu && metric_ring_count(gpu) >= 1) {
            CHECK(metric_ring_get(gpu, metric_ring_count(gpu) - 1, &val,
                                  &ts) == 0);
            CHECK(near(ts, snap.gpu_timestamp));
            CHECK(fabs(ts - resume_at) > 0.15);
        }
        metrics_store_free(&store);
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_collectors_gpu_flood(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024], script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/flood_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script,
                          "#!/bin/sh\nexec yes '7, 8, 9, 10'\n") == 0);
    CHECK(chmod(script, 0755) == 0);
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             script);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        double max_call = 0.0;
        double t0 = test_mono_s();
        int got = pump_gpu_until_update(ctx, base, &snap, err, sizeof(err),
                                        1.5, &max_call);
        double elapsed = test_mono_s() - t0;
        CHECK(got == 1);
        CHECK(elapsed >= 0.4 && elapsed < 1.5);
        CHECK(max_call < 0.2);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(isnan(snap.gpu_mem_used_mb));
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

/* ---------------- metrics store and sorting ---------------- */

static void test_metrics_store_window_reset(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 10) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[16];
    double tsarr[16];

    for (int i = 1; i <= 15; i++) {
        snap.timestamp = (double)i;
        snap.cpu_util_pct = (double)i;
        snap.mem_used_mb = 100.0 + (double)i;
        metrics_snapshot_mark_all(&snap);
        metrics_store_push(&store, &snap);
    }
    const metric_ring_t *cpu = metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    CHECK(cpu != NULL);
    if (cpu) {
        CHECK(metric_ring_count(cpu) == 10);
        size_t n = metric_ring_window(cpu, 15.0, 5.0, arr, 16);
        CHECK(n == 6);
        CHECK(n == 6 && arr[0] == 10.0 && arr[5] == 15.0);
        n = metric_ring_window(cpu, 15.0, 1.0, arr, 16);
        CHECK(n == 2 && arr[0] == 14.0 && arr[1] == 15.0);
        n = metric_ring_window(cpu, 15.0, 5.0, arr, 3);
        CHECK(n == 3 && arr[0] == 13.0 && arr[1] == 14.0 && arr[2] == 15.0);
        n = metric_ring_window_timed(cpu, 15.0, 5.0, arr, tsarr, 16);
        CHECK(n == 6);
        CHECK(n == 6 && tsarr[0] == 10.0 && tsarr[5] == 15.0);
        CHECK(n == 6 && arr[0] == 10.0 && arr[5] == 15.0);
        CHECK(metric_ring_window_timed(cpu, 15.0, 5.0, NULL, tsarr, 16) == 6);
        CHECK(tsarr[0] == 10.0);
        CHECK(metric_ring_window_timed(cpu, 15.0, 5.0, arr, NULL, 16) == 6);
        CHECK(metric_ring_window_timed(cpu, 15.0, 5.0, NULL, NULL, 16) == 0);
        n = metric_ring_window(cpu, 100.0, 5.0, arr, 16);
        CHECK(n == 0);
        n = metric_ring_window(cpu, 15.0, 0.0, arr, 16);
        CHECK(n == 0);
        CHECK(metric_ring_window(NULL, 15.0, 5.0, arr, 16) == 0);
        CHECK(metric_ring_window(cpu, 15.0, 5.0, arr, 0) == 0);
    }
    metrics_store_clear(&store);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 0);
    CHECK(metric_ring_window(cpu, 15.0, 5.0, arr, 16) == 0);

    /* Mount and disk slots are matched by name; missing items become gaps. */
    metrics_store_t store2;
    CHECK(metrics_store_init(&store2, 5) == 0);
    metrics_snapshot_t s2;
    metrics_snapshot_init(&s2);
    s2.timestamp = 1.0;
    s2.disk_usage_count = 1;
    snprintf(s2.disk_usages[0].mount, sizeof(s2.disk_usages[0].mount), "/");
    snprintf(s2.disk_usages[0].mount_key, sizeof(s2.disk_usages[0].mount_key),
             "/");
    snprintf(s2.disk_usages[0].device, sizeof(s2.disk_usages[0].device), "/dev/vda2");
    snprintf(s2.disk_usages[0].fstype, sizeof(s2.disk_usages[0].fstype), "ext4");
    s2.disk_usages[0].used_bytes = 500.0;
    s2.disk_usages[0].total_bytes = 1000.0;
    s2.disk_usages[0].use_pct = 50.0;
    s2.disk_io_count = 1;
    snprintf(s2.disks[0].name, sizeof(s2.disks[0].name), "vda");
    s2.disks[0].read_kbps = 10.0;
    s2.disks[0].write_kbps = 20.0;
    s2.disks[0].await_ms = 1.0;
    s2.disks[0].svctm_ms = 2.0;
    s2.disks[0].busy_pct = 3.0;
    metrics_snapshot_mark_all(&s2);
    metrics_store_push(&store2, &s2);
    const metric_ring_t *mp = metrics_store_mount_series(&store2, "/", 0);
    const metric_ring_t *mu = metrics_store_mount_series(&store2, "/", 1);
    const metric_ring_t *dr = metrics_store_disk_series(&store2, "vda",
                                                        METRICS_DISK_SERIES_READ);
    CHECK(mp != NULL && mu != NULL && dr != NULL);
    CHECK(metric_ring_to_array(mp, arr, 16) == 1 && arr[0] == 50.0);
    CHECK(metric_ring_to_array(mu, arr, 16) == 1 && arr[0] == 500.0);
    CHECK(metric_ring_to_array(dr, arr, 16) == 1 && arr[0] == 10.0);
    CHECK(metrics_store_mount_series(&store2, "/nope", 0) == NULL);
    CHECK(metrics_store_disk_series(&store2, "nope", METRICS_DISK_SERIES_READ) == NULL);

    s2.timestamp = 2.0;
    s2.disk_usage_count = 0;
    s2.disk_io_count = 0;
    metrics_snapshot_mark_all(&s2);
    metrics_store_push(&store2, &s2);
    CHECK(metric_ring_window(mp, 2.0, 5.0, arr, 16) == 2);
    CHECK(isfinite(arr[0]) && isnan(arr[1]));
    CHECK(metric_ring_window(dr, 2.0, 5.0, arr, 16) == 2);
    CHECK(isfinite(arr[0]) && isnan(arr[1]));
    metrics_store_clear(&store2);
    CHECK(metric_ring_count(mp) == 0);
    CHECK(metrics_store_mount_series(&store2, "/", 0) == NULL);
    CHECK(metrics_store_disk_series(&store2, "vda",
                                    METRICS_DISK_SERIES_READ) == NULL);
    metrics_store_free(&store);
    metrics_store_free(&store2);
    CHECK(metrics_store_init(NULL, 5) == -1);
    CHECK(metrics_store_init(&store, 0) == -1);
}

static void test_metrics_store_recycling(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 4) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[8];

    for (int i = 0; i < 20; i++) {
        snap.timestamp = (double)(i + 1);
        snap.disk_usage_count = 1;
        snprintf(snap.disk_usages[0].mount, sizeof(snap.disk_usages[0].mount),
                 "m%02d", i);
        snprintf(snap.disk_usages[0].mount_key,
                 sizeof(snap.disk_usages[0].mount_key), "m%02d", i);
        snprintf(snap.disk_usages[0].fstype,
                 sizeof(snap.disk_usages[0].fstype), "ext4");
        snap.disk_usages[0].use_pct = (double)i;
        snap.disk_usages[0].used_bytes = (double)(i * 10);
        snap.disk_io_count = 1;
        snprintf(snap.disks[0].name, sizeof(snap.disks[0].name), "d%02d", i);
        snap.disks[0].read_kbps = (double)i;
        snap.disks[0].busy_pct = (double)i;
        metrics_snapshot_mark_all(&snap);
        metrics_store_push(&store, &snap);
    }
    const metric_ring_t *latest_m = metrics_store_mount_series(&store, "m19", 0);
    const metric_ring_t *latest_d =
        metrics_store_disk_series(&store, "d19", METRICS_DISK_SERIES_READ);
    CHECK(latest_m != NULL);
    CHECK(latest_d != NULL);
    if (latest_m) {
        CHECK(metric_ring_count(latest_m) == 1);
        CHECK(metric_ring_to_array(latest_m, arr, 8) == 1 &&
              arr[0] == 19.0);
    }
    if (latest_d) {
        CHECK(metric_ring_count(latest_d) == 1);
        CHECK(metric_ring_to_array(latest_d, arr, 8) == 1 &&
              arr[0] == 19.0);
    }
    /* Oldest names were recycled after all fixed slots were used. */
    CHECK(metrics_store_mount_series(&store, "m00", 0) == NULL);
    CHECK(metrics_store_disk_series(&store, "d00",
                                    METRICS_DISK_SERIES_READ) == NULL);

    /* Clear/reset releases slot names too, so names can be reused cleanly. */
    metrics_store_clear(&store);
    CHECK(metrics_store_mount_series(&store, "m19", 0) == NULL);
    CHECK(metrics_store_disk_series(&store, "d19",
                                    METRICS_DISK_SERIES_READ) == NULL);
    snap.timestamp = 30.0;
    snap.disk_usage_count = 1;
    snprintf(snap.disk_usages[0].mount, sizeof(snap.disk_usages[0].mount),
             "m19");
    snprintf(snap.disk_usages[0].mount_key, sizeof(snap.disk_usages[0].mount_key),
             "m19");
    snap.disk_usages[0].use_pct = 42.0;
    snap.disk_io_count = 1;
    snprintf(snap.disks[0].name, sizeof(snap.disks[0].name), "d19");
    snap.disks[0].read_kbps = 7.0;
    metrics_snapshot_mark_all(&snap);
    metrics_store_push(&store, &snap);
    latest_m = metrics_store_mount_series(&store, "m19", 0);
    latest_d = metrics_store_disk_series(&store, "d19",
                                         METRICS_DISK_SERIES_READ);
    CHECK(latest_m != NULL && metric_ring_count(latest_m) == 1);
    CHECK(latest_m && metric_ring_to_array(latest_m, arr, 8) == 1 &&
          arr[0] == 42.0);
    CHECK(latest_d != NULL && metric_ring_count(latest_d) == 1);
    metrics_store_free(&store);
}

static void test_metrics_store_identity_and_group_masks(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 5) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[8];
    double tsarr[8];

    /* Two long mount paths sharing the first 127 display bytes must not
     * collide: history uses the full mount_key, not the truncated label. */
    char prefix[160];
    memset(prefix, 'p', 130);
    prefix[130] = '\0';
    char key1[256], key2[256];
    snprintf(key1, sizeof(key1), "/%s/one", prefix);
    snprintf(key2, sizeof(key2), "/%s/two", prefix);
    snap.timestamp = 1.0;
    snap.disk_usage_count = 2;
    for (int i = 0; i < 2; i++) {
        const char *key = i == 0 ? key1 : key2;
        snprintf(snap.disk_usages[i].mount, sizeof(snap.disk_usages[i].mount),
                 "%.127s", key);
        snprintf(snap.disk_usages[i].mount_key,
                 sizeof(snap.disk_usages[i].mount_key), "%.255s", key);
        snprintf(snap.disk_usages[i].fstype,
                 sizeof(snap.disk_usages[i].fstype), "ext4");
        snap.disk_usages[i].use_pct = i == 0 ? 10.0 : 20.0;
        snap.disk_usages[i].used_bytes = i == 0 ? 100.0 : 200.0;
    }
    snap.cpu_util_pct = 5.0;
    metrics_snapshot_mark_all(&snap);
    metrics_store_push(&store, &snap);
    const metric_ring_t *m1 = metrics_store_mount_series(&store, key1, 0);
    const metric_ring_t *m2 = metrics_store_mount_series(&store, key2, 0);
    CHECK(m1 != NULL && m2 != NULL && m1 != m2);
    CHECK(metric_ring_to_array(m1, arr, 8) == 1 && arr[0] == 10.0);
    CHECK(metric_ring_to_array(m2, arr, 8) == 1 && arr[0] == 20.0);
    const metric_ring_t *cpu = metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);

    /* Services-only wake does not append duplicate fast scalar samples. */
    snap.timestamp = 2.0;
    snap.cpu_util_pct = 99.0;
    snap.updated = METRICS_UPDATE_SERVICES;
    snap.services_timestamp = 2.0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(cpu) == 1);
    CHECK(metric_ring_to_array(cpu, arr, 8) == 1 && arr[0] == 5.0);
    CHECK(metric_ring_count(m1) == 1);

    /* GPU-only wake only appends GPU series at its timestamp. */
    snap.timestamp = 3.0;
    snap.updated = METRICS_UPDATE_GPU;
    snap.gpu_timestamp = 3.5;
    snap.gpu_util_pct = 42.0;
    metrics_store_push(&store, &snap);
    const metric_ring_t *gpu =
        metrics_store_series(&store, METRICS_SERIES_GPU_UTIL_PCT);
    /* Initial mark_all snapshot pushed GPU NAN at t=1; GPU-only wake adds a
     * second point at gpu_timestamp=3.5 without touching other series. */
    CHECK(gpu != NULL && metric_ring_count(gpu) == 2);
    CHECK(metric_ring_get(gpu, 1, &arr[0], &tsarr[0]) == 0 &&
          arr[0] == 42.0 && tsarr[0] == 3.5);
    CHECK(metric_ring_count(cpu) == 1 && metric_ring_count(m1) == 1);

    /* Fast-only wake appends scalar/disk samples with fast_timestamp. */
    snap.timestamp = 4.0;
    snap.updated = METRICS_UPDATE_FAST;
    snap.fast_timestamp = 4.25;
    snap.cpu_util_pct = 50.0;
    snap.disk_usage_count = 0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(cpu) == 2);
    CHECK(metric_ring_window_timed(cpu, 10.0, 10.0, arr, tsarr, 8) == 2);
    CHECK(tsarr[0] == 1.0 && tsarr[1] == 4.25 && arr[1] == 50.0);
    CHECK(metric_ring_count(m1) == 1);

    /* Disk-usage-only wake appends mount history at disk_usage_timestamp. */
    snap.timestamp = 5.0;
    snap.updated = METRICS_UPDATE_DISK_USAGE;
    snap.disk_usage_timestamp = 5.5;
    snap.disk_usage_count = 1;
    snprintf(snap.disk_usages[0].mount, sizeof(snap.disk_usages[0].mount),
             "%.127s", key1);
    snprintf(snap.disk_usages[0].mount_key,
             sizeof(snap.disk_usages[0].mount_key), "%.255s", key1);
    snap.disk_usages[0].use_pct = 30.0;
    snap.disk_usages[0].updated = 1;
    snap.disk_usages[0].timestamp = 5.5;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(m1) == 2);
    CHECK(metric_ring_count(m2) == 2); /* disappeared -> NAN gap */
    CHECK(metric_ring_window(m1, 10.0, 10.0, arr, 8) == 2);
    CHECK(arr[0] == 10.0 && arr[1] == 30.0);
    CHECK(metric_ring_window_timed(m1, 10.0, 10.0, arr, tsarr, 8) == 2);
    CHECK(tsarr[0] == 1.0 && tsarr[1] == 5.5);
    CHECK(metric_ring_window(m2, 10.0, 10.0, arr, 8) == 2);
    CHECK(arr[0] == 20.0 && isnan(arr[1]));
    metrics_store_free(&store);
}

static void test_metrics_mount_per_update_timestamps(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 8) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double vals[8], ts[8];

    snap.timestamp = 20.0;
    snap.updated = METRICS_UPDATE_DISK_USAGE;
    snap.disk_usage_timestamp = 20.0;
    snap.disk_usage_count = 2;
    snprintf(snap.disk_usages[0].mount_key,
             sizeof(snap.disk_usages[0].mount_key), "/a");
    snap.disk_usages[0].use_pct = 11.0;
    snap.disk_usages[0].used_bytes = 110.0;
    snap.disk_usages[0].updated = 1;
    snap.disk_usages[0].timestamp = 10.0;
    snprintf(snap.disk_usages[1].mount_key,
             sizeof(snap.disk_usages[1].mount_key), "/b");
    snap.disk_usages[1].use_pct = 22.0;
    snap.disk_usages[1].used_bytes = 220.0;
    snap.disk_usages[1].updated = 0;
    snap.disk_usages[1].timestamp = 5.0;
    metrics_store_push(&store, &snap);
    const metric_ring_t *a = metrics_store_mount_series(&store, "/a", 0);
    const metric_ring_t *b = metrics_store_mount_series(&store, "/b", 0);
    CHECK(a != NULL && b != NULL);
    CHECK(metric_ring_to_array(a, vals, 8) == 1 && vals[0] == 11.0);
    CHECK(metric_ring_get(a, 0, &vals[0], &ts[0]) == 0 && ts[0] == 10.0);
    CHECK(metric_ring_count(b) == 0);

    snap.timestamp = 40.0;
    snap.disk_usage_timestamp = 40.0;
    snap.disk_usage_count = 2;
    snap.disk_usages[0].use_pct = 11.0;
    snap.disk_usages[0].updated = 0;
    snap.disk_usages[0].timestamp = 10.0;
    snap.disk_usages[1].use_pct = 33.0;
    snap.disk_usages[1].used_bytes = 330.0;
    snap.disk_usages[1].updated = 1;
    snap.disk_usages[1].timestamp = 30.0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(a) == 1);
    CHECK(metric_ring_count(b) == 1);
    CHECK(metric_ring_get(b, 0, &vals[0], &ts[0]) == 0 &&
          vals[0] == 33.0 && ts[0] == 30.0);

    snap.timestamp = 50.0;
    snap.disk_usage_timestamp = 50.0;
    snap.disk_usage_count = 1;
    snap.disk_usages[0].use_pct = 12.0;
    snap.disk_usages[0].used_bytes = 120.0;
    snap.disk_usages[0].updated = 1;
    snap.disk_usages[0].timestamp = 45.0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_window_timed(a, 100.0, 100.0, vals, ts, 8) == 2);
    CHECK(near(ts[0], 10.0) && near(ts[1], 45.0));
    CHECK(near(vals[0], 11.0) && near(vals[1], 12.0));
    CHECK(metric_ring_window_timed(b, 100.0, 100.0, vals, ts, 8) == 2);
    CHECK(near(ts[0], 30.0) && near(ts[1], 50.0));
    CHECK(near(vals[0], 33.0) && isnan(vals[1]));
    metrics_store_free(&store);
}

static void test_collectors_mount_pause_timestamp(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/pause_slow.sh", root);
    write_text_file(mounts, "/dev/vda2 / ext4 rw 0 0\n");
    write_exec_script(helper,
                      "#!/bin/sh\nsleep 0.15\n"
                      "printf 'OK 777 1200 600 500 4096\\n'\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = test_mono_s();
        CHECK(collectors_ctx_collect_at(ctx, base, &snap, err,
                                        sizeof(err)) == 0);
        CHECK(snap.disk_usage_count == 0);
        int looped = 0;
        for (int i = 0; i < 120; i++) {
            usleep(5000);
            (void)collectors_ctx_poll_async(ctx);
            if (test_mono_s() - base > 0.30) {
                looped = 1;
                break;
            }
        }
        CHECK(looped == 1);
        usleep(150000);
        double resume_at = collectors_monotonic_now();
        CHECK(resume_at > base + 0.35);
        CHECK(collectors_ctx_collect_at(ctx, resume_at, &snap, err,
                                        sizeof(err)) == 0);
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
        const metrics_disk_usage_t *u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0 && u->updated == 1);
        CHECK(near(snap.disk_usage_timestamp, resume_at));
        if (u) {
            CHECK(u->timestamp >= base + 0.1);
            CHECK(u->timestamp < resume_at - 0.08);
            metrics_store_t store;
            CHECK(metrics_store_init(&store, 8) == 0);
            metrics_store_push(&store, &snap);
            const metric_ring_t *mp =
                metrics_store_mount_series(&store, "/", 0);
            CHECK(mp != NULL && metric_ring_count(mp) == 1);
            double val = 0.0, ts = 0.0;
            if (mp && metric_ring_count(mp) == 1) {
                CHECK(metric_ring_get(mp, 0, &val, &ts) == 0);
                CHECK(near(ts, u->timestamp));
                CHECK(ts < resume_at - 0.08);
            }
            metrics_store_free(&store);
        }
        collectors_ctx_destroy(ctx);
        usleep(20000);
    }
    remove_tree(root);
}

static void test_metrics_history_capacity(void) {
    /* Required explicit case: fast interval 10 s with history 900 s must
     * still hold full 15-minute windows for GPU (2 s) and mount usage (5 s). */
    size_t cap = metrics_store_capacity_for_history(900.0, 10.0, 5.0, 2.0, 2.0);
    CHECK(cap >= 452); /* ceil(900/2)+2 boundary samples */
    CHECK(metrics_store_capacity_for_history(900.0, 10.0, 0.0, 0.0, 0.0) >=
          92); /* fast-only fallback */
    CHECK(metrics_store_capacity_for_history(60.0, 1.0, 5.0, 2.0, 2.0) >= 62);

    metrics_store_t store;
    CHECK(metrics_store_init(&store, cap) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double vals[512];
    double ts[512];

    /* Simulate a full 900 s history at fast=10 s, disk usage=5 s, GPU=2 s. */
    for (int i = 0; i < 450; i++) {
        double t = 2.0 + (double)i * 2.0;
        snap.timestamp = t;
        snap.updated = METRICS_UPDATE_GPU;
        snap.gpu_timestamp = t;
        snap.gpu_util_pct = (double)i;
        metrics_store_push(&store, &snap);
    }
    for (int i = 0; i < 180; i++) {
        double t = 5.0 + (double)i * 5.0;
        snap.timestamp = t;
        snap.updated = METRICS_UPDATE_DISK_USAGE;
        snap.disk_usage_timestamp = t;
        snap.disk_usage_count = 1;
        snprintf(snap.disk_usages[0].mount,
                 sizeof(snap.disk_usages[0].mount), "/");
        snprintf(snap.disk_usages[0].mount_key,
                 sizeof(snap.disk_usages[0].mount_key), "/");
        snap.disk_usages[0].use_pct = (double)i;
        snap.disk_usages[0].used_bytes = (double)i;
        snap.disk_usages[0].updated = 1;
        snap.disk_usages[0].timestamp = t;
        metrics_store_push(&store, &snap);
    }
    for (int i = 0; i < 90; i++) {
        double t = 10.0 + (double)i * 10.0;
        snap.timestamp = t;
        snap.updated = METRICS_UPDATE_FAST;
        snap.fast_timestamp = t;
        snap.cpu_util_pct = (double)i;
        metrics_store_push(&store, &snap);
    }
    const metric_ring_t *gpu =
        metrics_store_series(&store, METRICS_SERIES_GPU_UTIL_PCT);
    const metric_ring_t *cpu =
        metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    const metric_ring_t *mount =
        metrics_store_mount_series(&store, "/", 0);
    CHECK(gpu != NULL && metric_ring_count(gpu) == 450);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 90);
    CHECK(mount != NULL && metric_ring_count(mount) == 180);
    size_t n = metric_ring_window_timed(gpu, 900.0, 900.0, vals, ts, 512);
    CHECK(n == 450 && near(ts[0], 2.0) && near(ts[449], 900.0));
    n = metric_ring_window_timed(mount, 900.0, 900.0, vals, ts, 512);
    CHECK(n == 180 && near(ts[0], 5.0) && near(ts[179], 900.0));
    n = metric_ring_window_timed(cpu, 900.0, 900.0, vals, ts, 512);
    CHECK(n == 90 && near(ts[0], 10.0) && near(ts[89], 900.0));
    metrics_store_free(&store);
}

static void test_metrics_sort_services(void) {
    metrics_service_t src[4];
    memset(src, 0, sizeof(src));
    snprintf(src[0].name, sizeof(src[0].name), "a");
    src[0].cpu_pct = 50.0;
    src[0].memory_bytes = 10.0;
    src[0].input_bps = 100.0;
    src[0].output_bps = NAN;
    snprintf(src[1].name, sizeof(src[1].name), "b");
    src[1].cpu_pct = NAN;
    src[1].memory_bytes = 30.0;
    src[1].input_bps = NAN;
    src[1].output_bps = NAN;
    snprintf(src[2].name, sizeof(src[2].name), "c");
    src[2].cpu_pct = 10.0;
    src[2].memory_bytes = 20.0;
    src[2].input_bps = 50.0;
    src[2].output_bps = 50.0;
    snprintf(src[3].name, sizeof(src[3].name), "d");
    src[3].cpu_pct = 30.0;
    src[3].memory_bytes = NAN;
    src[3].input_bps = 10.0;
    src[3].output_bps = 100.0;

    metrics_service_t arr[4];
    memcpy(arr, src, sizeof(arr));
    metrics_sort_services(arr, 4, METRICS_SORT_CPU);
    CHECK(strcmp(arr[0].name, "a") == 0);
    CHECK(strcmp(arr[1].name, "d") == 0);
    CHECK(strcmp(arr[2].name, "c") == 0);
    CHECK(strcmp(arr[3].name, "b") == 0);

    memcpy(arr, src, sizeof(arr));
    metrics_sort_services(arr, 4, METRICS_SORT_MEMORY);
    CHECK(strcmp(arr[0].name, "b") == 0);
    CHECK(strcmp(arr[1].name, "c") == 0);
    CHECK(strcmp(arr[2].name, "a") == 0);
    CHECK(strcmp(arr[3].name, "d") == 0);

    memcpy(arr, src, sizeof(arr));
    metrics_sort_services(arr, 4, METRICS_SORT_IO);
    CHECK(strcmp(arr[0].name, "d") == 0);
    CHECK(strcmp(arr[1].name, "a") == 0);
    CHECK(strcmp(arr[2].name, "c") == 0);
    CHECK(strcmp(arr[3].name, "b") == 0);

    memcpy(arr, src, sizeof(arr));
    metrics_sort_services(arr, 4, METRICS_SORT_NAME);
    CHECK(strcmp(arr[0].name, "a") == 0);
    CHECK(strcmp(arr[1].name, "b") == 0);
    CHECK(strcmp(arr[2].name, "c") == 0);
    CHECK(strcmp(arr[3].name, "d") == 0);
    metrics_sort_services(NULL, 4, METRICS_SORT_CPU);
}

/* ---------------- i18n / width / chart extras ---------------- */

static void test_i18n_extra_keys(void) {
    static const char *const keys[] = {
        "label.mem_used", "label.mem_pct", "label.swap_used", "label.swap_pct",
        "page.overview", "page.services", "page.disk", "table.service",
        "status.paused", "status.running", "status.sort", "sort.memory",
        "keys.hint", "help.title", "help.key.page", "help.key.pause",
        "help.key.quit", "services.empty", "disk.empty", "mount.header",
        "label.gpu.none", "error.notty", "error.term_dumb",
        "label.io.busy.overview", "help.net.note", "help.disk.note",
        "mount.stale",
        "help.net.public_list", "help.net.internal_list",
        "error.no_utf8", "error.terminfo"
    };
    i18n_set_lang(I18N_LANG_ZH);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *zh = i18n_get(keys[i]);
        CHECK(zh != NULL && strcmp(zh, keys[i]) != 0 && zh[0] != '\0');
    }
    CHECK(strcmp(i18n_get("label.mem_used"), "\xE5\x86\x85\xE5\xAD\x98\xE4\xBD\xBF\xE7\x94\xA8\xE9\x87\x8F") == 0);
    CHECK(strcmp(i18n_get("status.paused"), "\xE5\xB7\xB2\xE6\x9A\x82\xE5\x81\x9C") == 0);
    i18n_set_lang(I18N_LANG_EN);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *en = i18n_get(keys[i]);
        CHECK(en != NULL && strcmp(en, keys[i]) != 0 && en[0] != '\0');
    }
    CHECK(strcmp(i18n_get("label.mem_used"), "Memory Used") == 0);
    CHECK(strcmp(i18n_get("status.paused"), "PAUSED") == 0);
    CHECK(strstr(i18n_get("keys.hint"), "Quit") != NULL);
    i18n_set_lang(I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("status.running"), "\xE8\xBF\x90\xE8\xA1\x8C\xE4\xB8\xAD") == 0);
}

static void test_utf8_truncate_width(void) {
    char buf[32];
    const char *mixed = "\xE4\xB8\xAD\xE6\x96\x87" "abc"; /* 中文abc */
    CHECK(utf8_truncate_to_width(mixed, 5, buf, sizeof(buf)) == 7);
    CHECK(strcmp(buf, "\xE4\xB8\xAD\xE6\x96\x87" "a") == 0);
    CHECK(utf8_display_width(buf) == 5);
    CHECK(utf8_truncate_to_width(mixed, 3, buf, sizeof(buf)) == 3);
    CHECK(strcmp(buf, "\xE4\xB8\xAD") == 0);
    CHECK(utf8_truncate_to_width(mixed, 0, buf, sizeof(buf)) == 0 && buf[0] == '\0');
    CHECK(utf8_truncate_to_width(NULL, 5, buf, sizeof(buf)) == 0 && buf[0] == '\0');
    CHECK(utf8_truncate_to_width(mixed, 10, buf, 4) == 3);
    CHECK(strcmp(buf, "\xE4\xB8\xAD") == 0);
    CHECK(utf8_truncate_to_width(mixed, 10, buf, 1) == 0 && buf[0] == '\0');
    CHECK(utf8_truncate_to_width(mixed, 4, NULL, 16) == 0);
    CHECK(utf8_truncate_to_width("abc", 2, buf, sizeof(buf)) == 2);
    CHECK(strcmp(buf, "ab") == 0);
}

static void test_locale_helpers(void) {
    char old_lcall[128] = "";
    char old_lang[128] = "";
    int had_lcall = 0;
    int had_lang = 0;
    const char *v = getenv("LC_ALL");
    if (v) {
        had_lcall = 1;
        snprintf(old_lcall, sizeof(old_lcall), "%s", v);
    }
    v = getenv("LANG");
    if (v) {
        had_lang = 1;
        snprintf(old_lang, sizeof(old_lang), "%s", v);
    }
    setenv("LC_ALL", "C", 1);
    CHECK(setlocale(LC_ALL, "") != NULL);
    CHECK(util_locale_is_utf8() == 0);
    const char *bad[] = {"xx_YY.invalid", "no_such.UTF-8"};
    CHECK(util_locale_ensure_utf8_candidates(bad, 2) == -1);
    CHECK(util_locale_is_utf8() == 0);
    CHECK(util_locale_ensure_utf8() == 0);
    CHECK(util_locale_is_utf8() != 0);
    const char *one_ok[] = {"C.UTF-8"};
    CHECK(util_locale_ensure_utf8_candidates(one_ok, 1) == 0);
    CHECK(util_locale_ensure_utf8_candidates(NULL, 0) == 0);
    if (had_lcall) {
        setenv("LC_ALL", old_lcall, 1);
    } else {
        unsetenv("LC_ALL");
    }
    if (had_lang) {
        setenv("LANG", old_lang, 1);
    } else {
        unsetenv("LANG");
    }
    setlocale(LC_ALL, "");
    CHECK(util_locale_ensure_utf8() == 0);
    CHECK(util_locale_is_utf8() != 0);
}

static int chart_col_has_dots(const char *out, int width, int height, int col) {
    size_t row_len = (size_t)width * 3u;
    for (int r = 0; r < height; r++) {
        const unsigned char *p =
            (const unsigned char *)(out + (size_t)r * (row_len + 1u) +
                                    (size_t)col * 3u);
        unsigned int mask = 0;
        if (!decode_braille_at(p, &mask)) return 0;
        if (mask != 0) return 1;
    }
    return 0;
}

static void test_braille_chart_extras(void) {
    char out[4096];
    int dots = 0;
    const double one[1] = {7.0};
    CHECK(braille_chart_render(one, 1, 1, 1, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 1, 1, &dots) == 1);
    CHECK(dots == 1);

    double neg[21];
    for (int i = 0; i < 21; i++) neg[i] = (double)(i - 10) * 2.5;
    CHECK(braille_chart_render(neg, 21, 20, 4, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 20, 4, &dots) == 1);
    CHECK(dots == 1);

    double big[4] = {1e12, 1e12 + 5e11, 1e12, 1e12 + 1e11};
    CHECK(braille_chart_render(big, 4, 12, 3, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 12, 3, &dots) == 1);
    CHECK(dots == 1);
}

static void test_braille_chart_timed(void) {
    char out[4096];
    int dots = 0;
    CHECK(braille_chart_render_timed(NULL, NULL, 0, 0.0, 60.0, 2.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);

    const double ts1[3] = {100.0, 102.0, 104.0};
    const double v1[3] = {1.0, 2.0, 3.0};
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 1);
    CHECK(chart_col_has_dots(out, 10, 3, 0) == 1);
    int any_right = 0;
    for (int c = 1; c < 10; c++) {
        if (chart_col_has_dots(out, 10, 3, c)) any_right = 1;
    }
    CHECK(any_right == 0);

    /* Pause/resume style gap must not draw a connecting segment. */
    const double ts2[4] = {100.0, 101.0, 150.0, 151.0};
    const double v2[4] = {10.0, 20.0, 30.0, 40.0};
    CHECK(braille_chart_render_timed(ts2, v2, 4, 100.0, 160.0, 1.8, 20, 4,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 20, 4, &dots) == 1);
    CHECK(dots == 1);
    for (int c = 3; c <= 13; c++) {
        CHECK(chart_col_has_dots(out, 20, 4, c) == 0);
    }
    CHECK(chart_col_has_dots(out, 20, 4, 16) == 1);

    /* Argument validation. */
    CHECK(braille_chart_render_timed(NULL, v1, 3, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, NULL, 3, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 160.0, 100.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 100.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, -1.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, 5.0, 0, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, 5.0, 10, 3,
                                     NULL, sizeof(out)) == -1);

    /* Out-of-window and all-NaN series render blank. */
    const double ts3[2] = {0.0, 10.0};
    const double v3[2] = {5.0, 6.0};
    CHECK(braille_chart_render_timed(ts3, v3, 2, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);
    const double vnan[2] = {NAN, NAN};
    CHECK(braille_chart_render_timed(ts1, vnan, 2, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);
}

static void test_braille_chart_thresholds(void) {
    char out[4096];
    char out2[4096];
    unsigned char flags[32 * 8];
    int dots = 0;
    const double ts[5] = {100.0, 101.0, 102.0, 103.0, 104.0};
    const double vals[5] = {10.0, 50.0, 90.0, 100.0, 20.0};
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 5, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 20, 6, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, 20, 6, &dots) == 1);
    CHECK(dots == 1);
    int data_cells = 0, warn_line = 0, crit_line = 0;
    int breach_warn = 0, breach_crit = 0;
    for (int i = 0; i < 20 * 6; i++) {
        if (flags[i] & BRAILLE_CELL_DATA) data_cells++;
        if (flags[i] & BRAILLE_CELL_WARN_LINE) warn_line++;
        if (flags[i] & BRAILLE_CELL_CRIT_LINE) crit_line++;
        if (flags[i] & BRAILLE_CELL_BREACH_WARN) breach_warn++;
        if (flags[i] & BRAILLE_CELL_BREACH_CRIT) breach_crit++;
    }
    CHECK(data_cells > 0);
    CHECK(warn_line > 8);
    CHECK(crit_line > 8);
    CHECK(breach_warn > 0); /* 90 >= warn 80, < crit 95 */
    CHECK(breach_crit > 0); /* 100 >= crit 95 */

    /* Below-threshold data still shows threshold lines, but no breach flags. */
    const double low_ts[4] = {100.0, 101.0, 102.0, 103.0};
    const double low_vals[4] = {10.0, 12.0, 11.0, 13.0};
    memset(flags, 0, sizeof(flags));
    CHECK(braille_chart_render_timed_thresholds(
              low_ts, low_vals, 4, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 20,
              6, out, sizeof(out), flags) == 0);
    CHECK(validate_chart(out, 20, 6, &dots) == 1);
    CHECK(dots == 1);
    int any_breach = 0, lines = 0;
    for (int i = 0; i < 20 * 6; i++) {
        if (flags[i] & (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) {
            any_breach = 1;
        }
        if (flags[i] & (BRAILLE_CELL_WARN_LINE | BRAILLE_CELL_CRIT_LINE)) {
            lines++;
        }
    }
    CHECK(any_breach == 0);
    CHECK(lines > 8);

    /* Without thresholds the output/flags match the plain timed renderer. */
    unsigned char flags2[20 * 6];
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 5, 100.0, 105.0, 2.7, 0, 0.0, 0, 0.0, 20, 6, out,
              sizeof(out), flags2) == 0);
    for (int i = 0; i < 20 * 6; i++) {
        CHECK((flags2[i] & ~BRAILLE_CELL_DATA) == 0);
    }
    CHECK(braille_chart_render_timed(ts, vals, 5, 100.0, 105.0, 2.7, 20, 6,
                                     out2, sizeof(out2)) == 0);
    CHECK(strcmp(out, out2) == 0);

    /* Empty data with thresholds still renders blank and no flags. */
    memset(flags, 0xAA, sizeof(flags));
    CHECK(braille_chart_render_timed_thresholds(
              NULL, NULL, 0, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 20, 6, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, 20, 6, &dots) == 1);
    CHECK(dots == 0);
    int any_flag = 0;
    for (int i = 0; i < 20 * 6; i++) {
        if (flags[i] != 0) any_flag = 1;
    }
    CHECK(any_flag == 0);
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 5, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 0, 6, out,
              sizeof(out), flags) == -1);
}

static void test_gpu_memory_format(void) {
    char out[128];
    ui_format_gpu_memory(1024.0, NAN, out, sizeof(out));
    CHECK(strstr(out, "/--") != NULL);
    CHECK(strncmp(out, "--/", 3) != 0);
    CHECK(strstr(out, "--/--") == NULL);
    ui_format_gpu_memory(NAN, 4096.0, out, sizeof(out));
    CHECK(strncmp(out, "--/", 3) == 0);
    CHECK(strstr(out, "/--") == NULL);
    CHECK(strstr(out, "GB") != NULL);
    ui_format_gpu_memory(1024.0, 4096.0, out, sizeof(out));
    CHECK(strchr(out, '/') != NULL);
    CHECK(strstr(out, "--") == NULL);
    ui_format_gpu_memory(NAN, NAN, out, sizeof(out));
    CHECK(strcmp(out, "--/--") == 0);
}

static void test_braille_chart_threshold_split(void) {
    const int w = 24, h = 6;
    unsigned char flags[24 * 6];
    char out[4096];
    int dots = 0;
    const double ts[2] = {100.0, 105.0};

    /* Rising 10 -> 100 with crit=95: only the tail near the high endpoint
     * may be marked crit; the normal 10 endpoint/cell must not be red. */
    const double rise[2] = {10.0, 100.0};
    CHECK(braille_chart_render_timed_thresholds(
              ts, rise, 2, 100.0, 105.0, 10.0, 0, 0.0, 1, 95.0, w, h, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, w, h, &dots) == 1);
    CHECK(dots == 1);
    int breach_left = 0, breach_right = 0;
    for (int r = 0; r < h; r++) {
        for (int c = 0; c < w; c++) {
            unsigned char f = flags[r * w + c];
            if (f & (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) {
                if (c < w / 2) breach_left++;
                if (c >= w - 2) breach_right++;
            }
        }
    }
    CHECK(breach_left == 0);
    CHECK(breach_right > 0);
    /* Low endpoint cell (bottom-left) has data but no breach flag. */
    CHECK((flags[(h - 1) * w + 0] & BRAILLE_CELL_DATA) != 0);
    CHECK((flags[(h - 1) * w + 0] &
           (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) == 0);

    /* Falling 100 -> 10: only the starting high side is crit; right endpoint
     * cell remains unmarked. */
    const double fall[2] = {100.0, 10.0};
    memset(flags, 0, sizeof(flags));
    CHECK(braille_chart_render_timed_thresholds(
              ts, fall, 2, 100.0, 105.0, 10.0, 0, 0.0, 1, 95.0, w, h, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, w, h, &dots) == 1);
    CHECK((flags[0 * w + 0] & BRAILLE_CELL_BREACH_CRIT) != 0);
    CHECK((flags[(h - 1) * w + (w - 1)] &
           (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) == 0);
}

static void test_chart_reference_line_class(void) {
    const int w = 24, h = 2;
    unsigned char flags[24 * 2];
    char out[4096];
    int dots = 0;
    const double ts[2] = {100.0, 105.0};
    const double vals[2] = {0.0, 84.0};
    /* With warn=85/crit=95 and a 2-row chart, the normal 84 sample endpoint
     * and the critical reference line land in the same Braille cell. */
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 2, 100.0, 105.0, 10.0, 1, 85.0, 1, 95.0, w, h, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, w, h, &dots) == 1);
    CHECK(dots == 1);
    unsigned char endpoint = flags[0 * w + (w - 1)];
    CHECK((endpoint & BRAILLE_CELL_DATA) != 0);
    CHECK((endpoint & BRAILLE_CELL_CRIT_LINE) != 0);
    CHECK((endpoint & (BRAILLE_CELL_BREACH_WARN |
                       BRAILLE_CELL_BREACH_CRIT)) == 0);
    /* Normal data in a reference-line cell must stay normal-colored. */
    CHECK(ui_chart_cell_class(endpoint) == 0);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_WARN_LINE) == 3);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_CRIT_LINE) == 4);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA | BRAILLE_CELL_WARN_LINE) == 0);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA |
                              BRAILLE_CELL_BREACH_WARN) == 1);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA |
                              BRAILLE_CELL_BREACH_WARN |
                              BRAILLE_CELL_CRIT_LINE) == 1);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA |
                              BRAILLE_CELL_BREACH_CRIT) == 2);
}

/* ---------------- stubs ---------------- */

static void test_stubs_not_implemented(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    char err[128];

    alert_rule_state_t state;
    memset(&state, 0, sizeof(state));
    alert_event_t event;
    memset(&event, 0, sizeof(event));
    CHECK(alerts_init_rule(&state, CONFIG_RULE_CPU, &cfg.rules[CONFIG_RULE_CPU]) ==
          MTRTOOL_ERR_NOT_IMPLEMENTED);
    CHECK(alerts_evaluate(&cfg.rules[CONFIG_RULE_CPU], &state, 90.0, 1.0, &event) ==
          MTRTOOL_ERR_NOT_IMPLEMENTED);
    CHECK(alerts_watch_run(&cfg) == MTRTOOL_ERR_NOT_IMPLEMENTED);

    feishu_alert_t alert;
    memset(&alert, 0, sizeof(alert));
    CHECK(feishu_build_payload(&alert, &cfg, err, sizeof(err)) ==
          MTRTOOL_ERR_NOT_IMPLEMENTED);
    CHECK(feishu_sign("1700000000", "secret", err, sizeof(err)) ==
          MTRTOOL_ERR_NOT_IMPLEMENTED);
    CHECK(feishu_send_alert(&cfg, &alert, err, sizeof(err)) ==
          MTRTOOL_ERR_NOT_IMPLEMENTED);
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) == MTRTOOL_ERR_NOT_IMPLEMENTED);

    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_NOT_IMPLEMENTED),
                 "not implemented") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_OK), "ok") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_NO_TTY),
                 "interactive terminal required") == 0);
    config_free(&cfg);
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--mount-probe-helper") == 0) {
        return collectors_mount_probe_helper_main(argc, argv);
    }
    (void)argc;
    (void)argv;
    /* Enable UTF-8 wcwidth behaviour for CJK width checks. */
    const char *loc = setlocale(LC_ALL, "C.UTF-8");
    if (!loc) loc = setlocale(LC_ALL, "C.utf8");
    if (!loc) loc = setlocale(LC_ALL, "");
    if (!loc) {
        fprintf(stderr, "WARNING: could not set a UTF-8 locale; width tests may fail\n");
    }

    printf("mtrtool unit tests\n");
    printf("locale: %s\n\n", loc ? loc : "(none)");

    run_test("i18n", test_i18n);
    run_test("config_defaults", test_config_defaults);
    run_test("config_load_full", test_config_load_full);
    run_test("config_comments_quotes", test_config_comments_quotes);
    run_test("config_errors", test_config_errors);
    run_test("config_unknown_keys", test_config_unknown_keys);
    run_test("example_config_matches_defaults", test_example_config_matches_defaults);
    run_test("config_env_override", test_config_env_override);
    run_test("utf8_width", test_utf8_width);
    run_test("format_helpers", test_format_helpers);
    run_test("metrics_snapshot", test_metrics_snapshot);
    run_test("ring_buffer", test_ring_buffer);
    run_test("counter_delta", test_counter_delta);
    run_test("braille_canvas", test_braille_canvas);
    run_test("braille_chart", test_braille_chart);
    run_test("collectors_cpu", test_collectors_cpu);
    run_test("collectors_memory", test_collectors_memory);
    run_test("collectors_network", test_collectors_network);
    run_test("collectors_disk_io", test_collectors_disk_io);
    run_test("collectors_disk_io_overflow_sum",
             test_collectors_disk_io_overflow_sum);
    run_test("collectors_disk_read_clock", test_collectors_disk_read_clock);
    run_test("collectors_mount_probe_async", test_collectors_mount_probe_async);
    run_test("collectors_mount_probe_slots", test_collectors_mount_probe_slots);
    run_test("collectors_mount_helper_shorter_response",
             test_collectors_mount_helper_shorter_response);
    run_test("collectors_mount_identity_change",
             test_collectors_mount_identity_change);
    run_test("collectors_mount_aliases_dedup",
             test_collectors_mount_aliases_dedup);
    run_test("collectors_mount_pause_timestamp",
             test_collectors_mount_pause_timestamp);
    run_test("collectors_disk_usage", test_collectors_disk_usage);
    run_test("collectors_mount_filter", test_collectors_mount_filter);
    run_test("collectors_services", test_collectors_services);
    run_test("collectors_services_many", test_collectors_services_many);
    run_test("collectors_services_beyond_512",
             test_collectors_services_beyond_512);
    run_test("collectors_services_topk_union",
             test_collectors_services_topk_union);
    run_test("collectors_services_same_name_slices",
             test_collectors_services_same_name_slices);
    run_test("collectors_services_many_refresh",
             test_collectors_services_many_refresh);
    run_test("collectors_services_io_stat_large",
             test_collectors_services_io_stat_large);
    run_test("collectors_gpu_absent", test_collectors_gpu_absent);
    run_test("collectors_malformed", test_collectors_malformed);
    run_test("collectors_network_many", test_collectors_network_many);
    run_test("collectors_disk_multi", test_collectors_disk_multi);
    run_test("collectors_disk_many", test_collectors_disk_many);
    run_test("collectors_disk_usage_long_and_dedup",
             test_collectors_disk_usage_long_and_dedup);
    run_test("collectors_schedule", test_collectors_schedule);
    run_test("collectors_gpu_nvidia_fake", test_collectors_gpu_nvidia_fake);
    run_test("collectors_gpu_pause_async", test_collectors_gpu_pause_async);
    run_test("collectors_gpu_pause_timestamp",
             test_collectors_gpu_pause_timestamp);
    run_test("collectors_gpu_flood", test_collectors_gpu_flood);
    run_test("metrics_store_window_reset", test_metrics_store_window_reset);
    run_test("metrics_store_recycling", test_metrics_store_recycling);
    run_test("metrics_store_identity_and_group_masks",
             test_metrics_store_identity_and_group_masks);
    run_test("metrics_mount_per_update_timestamps",
             test_metrics_mount_per_update_timestamps);
    run_test("metrics_history_capacity", test_metrics_history_capacity);
    run_test("metrics_sort_services", test_metrics_sort_services);
    run_test("i18n_extra_keys", test_i18n_extra_keys);
    run_test("utf8_truncate_width", test_utf8_truncate_width);
    run_test("locale_helpers", test_locale_helpers);
    run_test("gpu_memory_format", test_gpu_memory_format);
    run_test("braille_chart_extras", test_braille_chart_extras);
    run_test("braille_chart_timed", test_braille_chart_timed);
    run_test("braille_chart_thresholds", test_braille_chart_thresholds);
    run_test("braille_chart_threshold_split",
             test_braille_chart_threshold_split);
    run_test("chart_reference_line_class",
             test_chart_reference_line_class);
    run_test("stubs_not_implemented", test_stubs_not_implemented);

    printf("\n------------------------------------------------------------\n");
    printf("Total: %d tests, %d checks, %d failures\n", g_tests, g_checks, g_failures);
    printf("RESULT: %s\n", g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
