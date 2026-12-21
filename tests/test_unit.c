/*
 * mtrtool unit tests (self-contained, no external framework).
 * Run with: make test  (linked with ASan/UBSan when available)
 */

#include <locale.h>
#include <math.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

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
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%.1000s", path);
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
                char child[1024];
                snprintf(child, sizeof(child), "%.800s/%.200s", path,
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

static int error_has_line(const char *err, int line) {
    char needle[32];
    int n = snprintf(needle, sizeof(needle), ":%d:", line);
    if (n <= 0 || (size_t)n >= sizeof(needle)) return 0;
    return strstr(err, needle) != NULL;
}

static int near(double a, double b) {
    return fabs(a - b) < 1e-9;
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

    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == MTRTOOL_OK);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(isfinite(snap.cpu_util_pct));
    CHECK(fabs(snap.cpu_util_pct - 100.0 * 150.0 / 450.0) < 1e-6);

    /* Zero total delta: unavailable rather than divide by zero. */
    CHECK(collectors_ctx_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    /* Counter rollback discards the sample and rebuilds the baseline. */
    fixture_path_into("proc_stat_rollback.txt", paths.proc_stat,
                      sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    double expected = 100.0 * (1650.0 - 750.0) / (10450.0 - 5000.0);
    CHECK(isfinite(snap.cpu_util_pct));
    CHECK(fabs(snap.cpu_util_pct - expected) < 1e-6);

    /* Missing file degrades to unavailable and clears the baseline. */
    snprintf(paths.proc_stat, sizeof(paths.proc_stat),
             "tests/fixtures/no_such_stat.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 107.0, &snap, err, sizeof(err)) == 0);
    CHECK(fabs(snap.cpu_util_pct - 100.0 * 150.0 / 450.0) < 1e-6);

    CHECK(collectors_ctx_collect_at(NULL, 107.0, &snap, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    CHECK(collectors_ctx_collect_at(ctx, NAN, &snap, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    CHECK(collectors_ctx_collect_at(ctx, 108.0, NULL, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    collectors_ctx_destroy(ctx);
    CHECK(collectors_ctx_create(NULL) == NULL);
    collectors_ctx_destroy(NULL);
}

static void test_collectors_memory(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("meminfo.txt", paths.proc_meminfo, sizeof(paths.proc_meminfo));

    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.mem_total_mb, 4000000.0 / 1024.0));
    CHECK(near(snap.mem_used_mb, (4000000.0 - 1500000.0) / 1024.0));
    CHECK(near(snap.mem_util_pct, 62.5));
    CHECK(near(snap.swap_total_mb, 2000000.0 / 1024.0));
    CHECK(near(snap.swap_used_mb, 1500000.0 / 1024.0));
    CHECK(near(snap.swap_util_pct, 75.0));

    snprintf(paths.proc_meminfo, sizeof(paths.proc_meminfo),
             "tests/fixtures/no_such_meminfo.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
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

    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.net_internal_tx_mbps));

    fixture_path_into("net_dev_b.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.net_public_tx_mbps, 2.0));
    CHECK(near(snap.net_internal_tx_mbps, 1.0));

    /* Existing interfaces with zero delta report 0, not unavailable. */
    CHECK(collectors_ctx_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.net_public_tx_mbps, 0.0));
    CHECK(near(snap.net_internal_tx_mbps, 0.0));

    /* Counter rollback discards the sample and rebuilds baselines. */
    fixture_path_into("net_dev_rollback.txt", paths.proc_net_dev,
                      sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.net_internal_tx_mbps));

    fixture_path_into("net_dev_b.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    double pub_expected = ((1500000.0 - 100.0) + (2000000.0 - 100.0)) * 8.0 / 1e6;
    double int_expected = (750000.0 - 100.0) * 8.0 / 1e6;
    CHECK(near(snap.net_public_tx_mbps, pub_expected));
    CHECK(near(snap.net_internal_tx_mbps, int_expected));
    collectors_ctx_destroy(ctx);

    /* lo is ignored; missing interfaces degrade to unavailable. */
    config_set_defaults(&cfg);
    snprintf(cfg.public_interfaces, sizeof(cfg.public_interfaces), "lo");
    snprintf(cfg.internal_interfaces, sizeof(cfg.internal_interfaces), "eth99");
    collectors_ctx_t *ctx2 = collectors_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        set_missing_paths(&paths);
        fixture_path_into("net_dev_a.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx2, &paths);
        CHECK(collectors_ctx_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        fixture_path_into("net_dev_b.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx2, &paths);
        CHECK(collectors_ctx_collect_at(ctx2, 102.0, &snap, err, sizeof(err)) == 0);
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

    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(snap.disk_io_count == 1 && strcmp(snap.disks[0].name, "vda") == 0);
    CHECK(isnan(snap.disks[0].read_kbps));
    CHECK(isnan(snap.disk_read_kbps));
    CHECK(isnan(snap.io_busy_pct));

    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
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
    CHECK(collectors_ctx_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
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
    CHECK(collectors_ctx_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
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
    CHECK(collectors_ctx_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 3900.0 * 512.0 / 1024.0));
    CHECK(near(snap.disks[0].write_kbps, 1950.0 * 512.0 / 1024.0));
    CHECK(near(snap.disks[0].await_ms, (1450.0 + 680.0) / 155.0));
    CHECK(near(snap.disks[0].svctm_ms, 1770.0 / 155.0));
    CHECK(near(snap.disks[0].busy_pct, 177.0));

    /* Missing diskstats clears per-disk state. */
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats),
             "tests/fixtures/no_such_diskstats.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(collectors_ctx_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 0);
    CHECK(isnan(snap.disk_read_kbps));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_disk_usage(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("mounts.txt", paths.proc_mounts, sizeof(paths.proc_mounts));

    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_usage_count == 1);
    if (snap.disk_usage_count == 1) {
        const metrics_disk_usage_t *u = &snap.disk_usages[0];
        CHECK(strcmp(u->mount, "/") == 0);
        CHECK(strcmp(u->fstype, "ext4") == 0);
        CHECK(u->total_bytes > 0.0);
        CHECK(u->used_bytes >= 0.0 && u->used_bytes <= u->total_bytes);
        CHECK(isfinite(u->use_pct));
        CHECK(near(u->use_pct, u->used_bytes / u->total_bytes * 100.0));
        CHECK(u->use_pct >= 0.0 && u->use_pct <= 100.0);
    }
    /* Disk usage is cached until disk_usage_seconds elapses. */
    CHECK(collectors_ctx_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_usage_count == 1);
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
    char path[1024];
    if (pids) {
        snprintf(path, sizeof(path), "%.700s/%.200s/pids.current", root, rel);
        write_nested_file(path, pids);
    }
    if (mem) {
        snprintf(path, sizeof(path), "%.700s/%.200s/memory.current", root, rel);
        write_nested_file(path, mem);
    }
    if (usage_usec) {
        snprintf(path, sizeof(path), "%.700s/%.200s/cpu.stat", root, rel);
        write_nested_file(path, usage_usec);
    }
    if (io_stat) {
        snprintf(path, sizeof(path), "%.700s/%.200s/io.stat", root, rel);
        write_nested_file(path, io_stat);
    }
}

static void test_collectors_services(void) {
    char tmpl[] = "/tmp/mtrtool_cg_XXXXXX";
    char *root = mkdtemp(tmpl);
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

    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 5);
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
    write_cgroup_files(root, "system.slice/new.service", "7\n", "4096\n",
                       "usage_usec 999999\n",
                       "8:0 rbytes=1234 wbytes=5678\n");

    CHECK(collectors_ctx_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 5);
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

    /* Missing io.stat field: only that direction is unavailable. */
    write_cgroup_files(root, "system.slice/new.service", NULL, NULL, NULL,
                       "8:0 rbytes=2000\n");
    CHECK(collectors_ctx_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    nw = find_service(&snap, "new.service");
    CHECK(nw != NULL);
    if (nw) {
        CHECK(near(nw->input_bps, 383.0));
        CHECK(isnan(nw->output_bps));
    }

    /* Rollback: discard and rebuild baseline for that cgroup. */
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    CHECK(collectors_ctx_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 1100000\n",
                       "8:0 rbytes=510 wbytes=520\n");
    CHECK(collectors_ctx_collect_at(ctx, 108.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 50.0));
        CHECK(near(s->input_bps, 250.0));
        CHECK(near(s->output_bps, 250.0));
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_gpu_absent(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.gpu_present == 0);
    CHECK(isnan(snap.gpu_util_pct));
    CHECK(isnan(snap.gpu_mem_used_mb));
    CHECK(isnan(snap.gpu_temp_c));
    CHECK(collectors_monotonic_now() > 0.0);
    collectors_ctx_destroy(ctx);
}

/* ---------------- metrics store and sorting ---------------- */

static void test_metrics_store_window_reset(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 10) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[16];

    for (int i = 1; i <= 15; i++) {
        snap.timestamp = (double)i;
        snap.cpu_util_pct = (double)i;
        snap.mem_used_mb = 100.0 + (double)i;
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
    metrics_store_push(&store2, &s2);
    CHECK(metric_ring_window(mp, 2.0, 5.0, arr, 16) == 2);
    CHECK(isfinite(arr[0]) && isnan(arr[1]));
    CHECK(metric_ring_window(dr, 2.0, 5.0, arr, 16) == 2);
    CHECK(isfinite(arr[0]) && isnan(arr[1]));
    metrics_store_clear(&store2);
    CHECK(metric_ring_count(mp) == 0);
    metrics_store_free(&store);
    metrics_store_free(&store2);
    CHECK(metrics_store_init(NULL, 5) == -1);
    CHECK(metrics_store_init(&store, 0) == -1);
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
        "label.gpu.none", "error.notty", "error.term_dumb"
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

int main(void) {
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
    run_test("collectors_disk_usage", test_collectors_disk_usage);
    run_test("collectors_services", test_collectors_services);
    run_test("collectors_gpu_absent", test_collectors_gpu_absent);
    run_test("metrics_store_window_reset", test_metrics_store_window_reset);
    run_test("metrics_sort_services", test_metrics_sort_services);
    run_test("i18n_extra_keys", test_i18n_extra_keys);
    run_test("utf8_truncate_width", test_utf8_truncate_width);
    run_test("braille_chart_extras", test_braille_chart_extras);
    run_test("stubs_not_implemented", test_stubs_not_implemented);

    printf("\n------------------------------------------------------------\n");
    printf("Total: %d tests, %d checks, %d failures\n", g_tests, g_checks, g_failures);
    printf("RESULT: %s\n", g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
