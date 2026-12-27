#ifndef MTRTOOL_CONFIG_H
#define MTRTOOL_CONFIG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mtrtool configuration.
 *
 * Architecture reference: docs/architecture.md section 8.
 * Config path: ~/.config/mtrtool/config.ini (overridable with --config).
 * Precedence: command line > environment > config file > built-in defaults.
 */

#define CONFIG_STR_MAX 512
#define CONFIG_MAX_INTERFACES 16
#define CONFIG_INTERFACE_NAME_MAX 32
#define CONFIG_LINE_MAX 16384

/* History range selector for [ui] default_range and `mtrtool export`. */
typedef enum {
    CONFIG_RANGE_1H = 0,
    CONFIG_RANGE_24H,
    CONFIG_RANGE_7D,
    CONFIG_RANGE_COUNT
} config_range_t;

/* Rule indices; section names match the keys below. */
enum {
    CONFIG_RULE_CPU = 0,
    CONFIG_RULE_MEMORY,
    CONFIG_RULE_SWAP,
    CONFIG_RULE_DISK,
    CONFIG_RULE_IO_BUSY,
    CONFIG_RULE_AWAIT,
    CONFIG_RULE_COUNT
};

typedef struct {
    int enabled;
    double warn;
    double crit;
    int for_seconds;
    int cooldown_seconds;
} config_rule_t;

typedef struct {
    /* [general] */
    char language[8];

    /* [sampling] */
    int interval_seconds;
    int history_seconds;
    int disk_usage_seconds;
    int services_seconds;

    /* [network] Comma-separated interface lists, stored as configured. */
    char public_interfaces[CONFIG_STR_MAX];
    char internal_interfaces[CONFIG_STR_MAX];

    /* [alerts] */
    int alerts_enabled;

    /* [alerts.feishu] */
    char feishu_webhook[CONFIG_STR_MAX];
    char feishu_secret[CONFIG_STR_MAX];
    int feishu_timeout_seconds;

    /* [rules.cpu], [rules.memory], [rules.swap], [rules.disk],
     * [rules.io_busy], [rules.await] */
    config_rule_t rules[CONFIG_RULE_COUNT];

    /* [storage] (v0.4a) */
    int storage_enabled;
    char storage_dir[CONFIG_STR_MAX];
    int raw_interval_seconds;
    int raw_retention_days;
    int event_retention_days;
    int report_retention_days;

    /* [report] (v0.4a); daily_time is a strict HH:MM local-time value. */
    int report_enabled;
    char report_daily_time[8];

    /* [ui] (v0.4a; used by the v0.4b TUI) */
    config_range_t ui_default_range;
} config_t;

/* Fill cfg with the built-in defaults from architecture section 8. */
void config_set_defaults(config_t *cfg);

/*
 * Load configuration from path.
 *
 * The function resets cfg to built-in defaults, parses the file, applies the
 * environment overrides MTRTOOL_FEISHU_WEBHOOK, MTRTOOL_FEISHU_SECRET and
 * MTRTOOL_STORAGE_DIR (when non-empty), validates the result, and warns when a
 * config file containing a webhook/secret is readable by group or others.
 *
 * Returns 0 on success. On failure returns -1 and writes a diagnostic
 * (including "path:line:" for line-level parse/validation errors) to errbuf.
 */
int config_load(const char *path, config_t *cfg, char *errbuf, size_t errbuf_sz);

/*
 * Apply non-empty MTRTOOL_FEISHU_WEBHOOK, MTRTOOL_FEISHU_SECRET and
 * MTRTOOL_STORAGE_DIR environment overrides to cfg, exactly as config_load()
 * does after parsing a file. Used by config_load() and by the runtime fallback
 * when no default config file exists. Returns 0 on success, -1 on error (e.g. a
 * value too long or a non-absolute storage directory), writing a diagnostic to
 * errbuf.
 */
int config_apply_env_overrides(config_t *cfg, char *errbuf, size_t errbuf_sz);

/* Reset cfg to all-zero; safe on NULL. Fixed-size fields mean no heap to free. */
void config_free(config_t *cfg);

/* Return the section-style rule name ("cpu", "memory", "swap", ...) or NULL. */
const char *config_rule_name(int rule_index);

/*
 * Split a comma-separated interface list into trimmed interface names.
 *
 * Returns 0 on success and stores the number of names in *out_count, or -1
 * for invalid/empty lists, too many names, over-long or whitespace-containing
 * names. out may be NULL when only validation is needed.
 */
int config_split_interfaces(const char *value,
                            char out[][CONFIG_INTERFACE_NAME_MAX],
                            size_t max_count, size_t *out_count);

/*
 * Enable/disable parser and permission warnings (default: enabled). Intended
 * for tests and quiet callers; errors are still reported via errbuf.
 */
void config_set_warnings_enabled(int enabled);

/*
 * Parse a strict local-time HH:MM value (00:00-23:59). Returns 0 on success
 * and stores the parsed hour/minute, -1 otherwise.
 */
int config_parse_hhmm(const char *value, int *hour, int *minute);

/* Return the canonical range name ("1h", "24h", "7d") or NULL. */
const char *config_range_name(config_range_t range);

/* Parse "1h"/"24h"/"7d"; returns 0 on success, -1 otherwise. */
int config_range_from_string(const char *value, config_range_t *out);

/* Range length in seconds (3600, 86400, 604800), or 0 when invalid. */
int config_range_seconds(config_range_t range);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_CONFIG_H */
