#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "i18n.h"
#include "util.h"

static int g_warnings_enabled = 1;

void config_set_warnings_enabled(int enabled) {
    g_warnings_enabled = enabled ? 1 : 0;
}

static void set_error(char *errbuf, size_t errbuf_sz, const char *fmt, ...) {
    if (!errbuf || errbuf_sz == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(errbuf, errbuf_sz, fmt, ap);
    va_end(ap);
}

static void warn_msg(const char *fmt, ...) {
    if (!g_warnings_enabled) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void copy_literal(char *dst, size_t dst_sz, const char *src) {
    size_t len = strlen(src);
    if (len >= dst_sz) len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* ---- small string helpers ---- */

static char *trim_left(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    return s;
}

static void trim_right(char *s) {
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static char *trim(char *s) {
    s = trim_left(s);
    trim_right(s);
    return s;
}

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/*
 * Remove a trailing comment introduced by '#' or ';'. A comment marker only
 * starts a comment at the beginning of the string or after whitespace, and
 * is ignored inside single/double quotes ("where safe").
 */
static void strip_trailing_comment(char *s) {
    char quote = '\0';
    for (size_t i = 0; s[i] != '\0'; i++) {
        char c = s[i];
        if (quote != '\0') {
            if (c == quote) quote = '\0';
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (c == '#' || c == ';') {
            if (i == 0 || isspace((unsigned char)s[i - 1])) {
                s[i] = '\0';
                trim_right(s);
                return;
            }
        }
    }
}

/* ---- sections ---- */

typedef enum {
    SEC_NONE = 0,
    SEC_GENERAL,
    SEC_SAMPLING,
    SEC_NETWORK,
    SEC_ALERTS,
    SEC_ALERTS_FEISHU,
    SEC_RULES_CPU,
    SEC_RULES_MEMORY,
    SEC_RULES_SWAP,
    SEC_RULES_DISK,
    SEC_RULES_IO_BUSY,
    SEC_RULES_AWAIT,
    SEC_STORAGE,
    SEC_REPORT,
    SEC_UI,
    SEC_UNKNOWN
} section_id_t;

static section_id_t section_from_name(const char *name) {
    if (strcmp(name, "general") == 0) return SEC_GENERAL;
    if (strcmp(name, "sampling") == 0) return SEC_SAMPLING;
    if (strcmp(name, "network") == 0) return SEC_NETWORK;
    if (strcmp(name, "alerts") == 0) return SEC_ALERTS;
    if (strcmp(name, "alerts.feishu") == 0) return SEC_ALERTS_FEISHU;
    if (strcmp(name, "rules.cpu") == 0) return SEC_RULES_CPU;
    if (strcmp(name, "rules.memory") == 0) return SEC_RULES_MEMORY;
    if (strcmp(name, "rules.swap") == 0) return SEC_RULES_SWAP;
    if (strcmp(name, "rules.disk") == 0) return SEC_RULES_DISK;
    if (strcmp(name, "rules.io_busy") == 0) return SEC_RULES_IO_BUSY;
    if (strcmp(name, "rules.await") == 0) return SEC_RULES_AWAIT;
    if (strcmp(name, "storage") == 0) return SEC_STORAGE;
    if (strcmp(name, "report") == 0) return SEC_REPORT;
    if (strcmp(name, "ui") == 0) return SEC_UI;
    return SEC_UNKNOWN;
}

static const char *section_display_name(section_id_t sec) {
    switch (sec) {
    case SEC_GENERAL:
        return "general";
    case SEC_SAMPLING:
        return "sampling";
    case SEC_NETWORK:
        return "network";
    case SEC_ALERTS:
        return "alerts";
    case SEC_ALERTS_FEISHU:
        return "alerts.feishu";
    case SEC_RULES_CPU:
        return "rules.cpu";
    case SEC_RULES_MEMORY:
        return "rules.memory";
    case SEC_RULES_SWAP:
        return "rules.swap";
    case SEC_RULES_DISK:
        return "rules.disk";
    case SEC_RULES_IO_BUSY:
        return "rules.io_busy";
    case SEC_RULES_AWAIT:
        return "rules.await";
    case SEC_STORAGE:
        return "storage";
    case SEC_REPORT:
        return "report";
    case SEC_UI:
        return "ui";
    case SEC_NONE:
        return "";
    case SEC_UNKNOWN:
        return "unknown";
    }
    return "unknown";
}

static int rule_from_section(section_id_t sec) {
    switch (sec) {
    case SEC_RULES_CPU:
        return CONFIG_RULE_CPU;
    case SEC_RULES_MEMORY:
        return CONFIG_RULE_MEMORY;
    case SEC_RULES_SWAP:
        return CONFIG_RULE_SWAP;
    case SEC_RULES_DISK:
        return CONFIG_RULE_DISK;
    case SEC_RULES_IO_BUSY:
        return CONFIG_RULE_IO_BUSY;
    case SEC_RULES_AWAIT:
        return CONFIG_RULE_AWAIT;
    default:
        return -1;
    }
}

const char *config_rule_name(int rule_index) {
    static const char *const k_names[CONFIG_RULE_COUNT] = {
        "cpu", "memory", "swap", "disk", "io_busy", "await"
    };
    if (rule_index < 0 || rule_index >= CONFIG_RULE_COUNT) return NULL;
    return k_names[rule_index];
}

/* ---- value parsing / validation helpers ---- */

static int parse_positive_int(const char *s, int *out) {
    if (!s || *s == '\0') return -1;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return -1;
    if (v <= 0 || v > INT_MAX) return -1;
    *out = (int)v;
    return 0;
}

static int parse_bool(const char *s, int *out) {
    if (!s) return -1;
    if (str_ieq(s, "true") || str_ieq(s, "yes") || str_ieq(s, "on") ||
        strcmp(s, "1") == 0) {
        *out = 1;
        return 0;
    }
    if (str_ieq(s, "false") || str_ieq(s, "no") || str_ieq(s, "off") ||
        strcmp(s, "0") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int parse_nonneg_double(const char *s, double *out) {
    if (!s || *s == '\0') return -1;
    errno = 0;
    char *end = NULL;
    double v = util_parse_double_c(s, &end);
    if (errno != 0 || end == s || *end != '\0') return -1;
    if (!isfinite(v) || v < 0.0) return -1;
    *out = v;
    return 0;
}

static int set_string_field(char *dst, size_t dst_sz, const char *src,
                            const char *path, int lineno, const char *key,
                            char *errbuf, size_t errbuf_sz) {
    size_t len = strlen(src);
    if (len >= dst_sz) {
        set_error(errbuf, errbuf_sz, "%s:%d: %s is too long (max %zu characters)",
                  path, lineno, key, dst_sz - 1);
        return -1;
    }
    memcpy(dst, src, len + 1);
    return 0;
}

static int set_int_field(const char *val, int *dst, const char *path, int lineno,
                         const char *key, char *errbuf, size_t errbuf_sz) {
    int parsed = 0;
    if (parse_positive_int(val, &parsed) != 0) {
        set_error(errbuf, errbuf_sz,
                  "%s:%d: %s must be a positive integer (got '%s')",
                  path, lineno, key, val);
        return -1;
    }
    *dst = parsed;
    return 0;
}

static int set_int_range_field(const char *val, int *dst, int min_value,
                               int max_value, const char *path, int lineno,
                               const char *key, char *errbuf,
                               size_t errbuf_sz) {
    int parsed = 0;
    if (parse_positive_int(val, &parsed) != 0 || parsed < min_value ||
        parsed > max_value) {
        i18n_format(errbuf, errbuf_sz, "config.err.int_range", path, lineno,
                    key, min_value, max_value, val);
        return -1;
    }
    *dst = parsed;
    return 0;
}

int config_parse_hhmm(const char *value, int *hour, int *minute) {
    if (!value) return -1;
    size_t len = strlen(value);
    if (len != 5) return -1;
    if (!isdigit((unsigned char)value[0]) ||
        !isdigit((unsigned char)value[1]) || value[2] != ':' ||
        !isdigit((unsigned char)value[3]) ||
        !isdigit((unsigned char)value[4])) {
        return -1;
    }
    int hh = (value[0] - '0') * 10 + (value[1] - '0');
    int mm = (value[3] - '0') * 10 + (value[4] - '0');
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return -1;
    if (hour) *hour = hh;
    if (minute) *minute = mm;
    return 0;
}

const char *config_range_name(config_range_t range) {
    switch (range) {
    case CONFIG_RANGE_1H:
        return "1h";
    case CONFIG_RANGE_24H:
        return "24h";
    case CONFIG_RANGE_7D:
        return "7d";
    case CONFIG_RANGE_COUNT:
    default:
        return NULL;
    }
}

int config_range_from_string(const char *value, config_range_t *out) {
    if (!value || !out) return -1;
    if (strcmp(value, "1h") == 0) {
        *out = CONFIG_RANGE_1H;
        return 0;
    }
    if (strcmp(value, "24h") == 0) {
        *out = CONFIG_RANGE_24H;
        return 0;
    }
    if (strcmp(value, "7d") == 0) {
        *out = CONFIG_RANGE_7D;
        return 0;
    }
    return -1;
}

int config_range_seconds(config_range_t range) {
    switch (range) {
    case CONFIG_RANGE_1H:
        return 3600;
    case CONFIG_RANGE_24H:
        return 86400;
    case CONFIG_RANGE_7D:
        return 604800;
    case CONFIG_RANGE_COUNT:
    default:
        return 0;
    }
}

static int set_bool_field(const char *val, int *dst, const char *path, int lineno,
                          const char *key, char *errbuf, size_t errbuf_sz) {
    int parsed = 0;
    if (parse_bool(val, &parsed) != 0) {
        set_error(errbuf, errbuf_sz,
                  "%s:%d: %s must be true or false (got '%s')",
                  path, lineno, key, val);
        return -1;
    }
    *dst = parsed;
    return 0;
}

static int set_bool_field_localized(const char *val, int *dst,
                                    const char *path, int lineno,
                                    const char *key, char *errbuf,
                                    size_t errbuf_sz) {
    int parsed = 0;
    if (parse_bool(val, &parsed) != 0) {
        i18n_format(errbuf, errbuf_sz, "config.err.bool_value", path, lineno,
                    key, val);
        return -1;
    }
    *dst = parsed;
    return 0;
}

static int set_double_field(const char *val, double *dst, const char *path,
                            int lineno, const char *key,
                            char *errbuf, size_t errbuf_sz) {
    double parsed = 0.0;
    if (parse_nonneg_double(val, &parsed) != 0) {
        set_error(errbuf, errbuf_sz,
                  "%s:%d: %s must be a non-negative number (got '%s')",
                  path, lineno, key, val);
        return -1;
    }
    *dst = parsed;
    return 0;
}

int config_split_interfaces(const char *value,
                            char out[][CONFIG_INTERFACE_NAME_MAX],
                            size_t max_count, size_t *out_count) {
    if (out_count) *out_count = 0;
    if (!value || max_count == 0) return -1;
    const char *p = value;
    size_t count = 0;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        size_t start = 0;
        size_t end = len;
        while (start < end && isspace((unsigned char)p[start])) start++;
        while (end > start && isspace((unsigned char)p[end - 1])) end--;
        if (end == start) return -1;
        size_t token_len = end - start;
        if (token_len >= CONFIG_INTERFACE_NAME_MAX) return -1;
        for (size_t k = start; k < end; k++) {
            if (isspace((unsigned char)p[k])) return -1;
        }
        if (count >= max_count) return -1;
        if (out) {
            memcpy(out[count], p + start, token_len);
            out[count][token_len] = '\0';
        }
        count++;
        if (!comma) break;
        p = comma + 1;
    }
    if (count == 0) return -1;
    if (out_count) *out_count = count;
    return 0;
}

static int set_interfaces_field(const char *val, char *dst, size_t dst_sz,
                                const char *path, int lineno, const char *key,
                                char *errbuf, size_t errbuf_sz) {
    char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
    size_t count = 0;
    if (config_split_interfaces(val, tokens, CONFIG_MAX_INTERFACES, &count) != 0) {
        set_error(errbuf, errbuf_sz,
                  "%s:%d: invalid comma-separated interface list for %s: '%s'",
                  path, lineno, key, val);
        return -1;
    }
    return set_string_field(dst, dst_sz, val, path, lineno, key, errbuf, errbuf_sz);
}

/*
 * Apply one key/value pair. Sets *recognized to 0 for unknown keys (caller
 * warns) and returns -1 on invalid values (caller reports).
 */
static int apply_value(section_id_t sec, const char *key, const char *val,
                       config_t *cfg, const char *path, int lineno,
                       char *errbuf, size_t errbuf_sz, int *recognized) {
    *recognized = 1;

    int rule_idx = rule_from_section(sec);
    if (rule_idx >= 0) {
        config_rule_t *rule = &cfg->rules[rule_idx];
        if (strcmp(key, "enabled") == 0) {
            return set_bool_field(val, &rule->enabled, path, lineno, key,
                                  errbuf, errbuf_sz);
        }
        if (strcmp(key, "warn") == 0) {
            return set_double_field(val, &rule->warn, path, lineno, key,
                                    errbuf, errbuf_sz);
        }
        if (strcmp(key, "crit") == 0) {
            return set_double_field(val, &rule->crit, path, lineno, key,
                                    errbuf, errbuf_sz);
        }
        if (strcmp(key, "for_seconds") == 0) {
            return set_int_field(val, &rule->for_seconds, path, lineno, key,
                                 errbuf, errbuf_sz);
        }
        if (strcmp(key, "cooldown_seconds") == 0) {
            return set_int_field(val, &rule->cooldown_seconds, path, lineno, key,
                                 errbuf, errbuf_sz);
        }
        *recognized = 0;
        return 0;
    }

    switch (sec) {
    case SEC_GENERAL:
        if (strcmp(key, "language") == 0) {
            if (strcmp(val, "zh") != 0 && strcmp(val, "en") != 0) {
                set_error(errbuf, errbuf_sz,
                          "%s:%d: invalid language '%s' (expected zh or en)",
                          path, lineno, val);
                return -1;
            }
            return set_string_field(cfg->language, sizeof(cfg->language), val,
                                    path, lineno, key, errbuf, errbuf_sz);
        }
        break;

    case SEC_SAMPLING:
        if (strcmp(key, "interval_seconds") == 0) {
            return set_int_field(val, &cfg->interval_seconds, path, lineno, key,
                                 errbuf, errbuf_sz);
        }
        if (strcmp(key, "history_seconds") == 0) {
            return set_int_field(val, &cfg->history_seconds, path, lineno, key,
                                 errbuf, errbuf_sz);
        }
        if (strcmp(key, "disk_usage_seconds") == 0) {
            return set_int_field(val, &cfg->disk_usage_seconds, path, lineno, key,
                                 errbuf, errbuf_sz);
        }
        if (strcmp(key, "services_seconds") == 0) {
            return set_int_field(val, &cfg->services_seconds, path, lineno, key,
                                 errbuf, errbuf_sz);
        }
        break;

    case SEC_NETWORK:
        if (strcmp(key, "public_interfaces") == 0) {
            return set_interfaces_field(val, cfg->public_interfaces,
                                        sizeof(cfg->public_interfaces),
                                        path, lineno, key, errbuf, errbuf_sz);
        }
        if (strcmp(key, "internal_interfaces") == 0) {
            return set_interfaces_field(val, cfg->internal_interfaces,
                                        sizeof(cfg->internal_interfaces),
                                        path, lineno, key, errbuf, errbuf_sz);
        }
        break;

    case SEC_ALERTS:
        if (strcmp(key, "enabled") == 0) {
            return set_bool_field(val, &cfg->alerts_enabled, path, lineno, key,
                                  errbuf, errbuf_sz);
        }
        break;

    case SEC_ALERTS_FEISHU:
        if (strcmp(key, "webhook") == 0) {
            return set_string_field(cfg->feishu_webhook,
                                    sizeof(cfg->feishu_webhook), val,
                                    path, lineno, key, errbuf, errbuf_sz);
        }
        if (strcmp(key, "secret") == 0) {
            return set_string_field(cfg->feishu_secret,
                                    sizeof(cfg->feishu_secret), val,
                                    path, lineno, key, errbuf, errbuf_sz);
        }
        if (strcmp(key, "timeout_seconds") == 0) {
            return set_int_field(val, &cfg->feishu_timeout_seconds, path,
                                 lineno, key, errbuf, errbuf_sz);
        }
        break;

    case SEC_STORAGE:
        if (strcmp(key, "enabled") == 0) {
            return set_bool_field_localized(val, &cfg->storage_enabled, path,
                                            lineno, key, errbuf, errbuf_sz);
        }
        if (strcmp(key, "dir") == 0) {
            if (val[0] != '/' || val[0] == '\0') {
                i18n_format(errbuf, errbuf_sz, "config.err.storage_dir", path,
                            lineno, val);
                return -1;
            }
            return set_string_field(cfg->storage_dir,
                                    sizeof(cfg->storage_dir), val, path,
                                    lineno, key, errbuf, errbuf_sz);
        }
        if (strcmp(key, "raw_interval_seconds") == 0) {
            return set_int_range_field(val, &cfg->raw_interval_seconds, 1,
                                       300, path, lineno, key, errbuf,
                                       errbuf_sz);
        }
        if (strcmp(key, "raw_retention_days") == 0) {
            return set_int_range_field(val, &cfg->raw_retention_days, 1,
                                       3650, path, lineno, key, errbuf,
                                       errbuf_sz);
        }
        if (strcmp(key, "event_retention_days") == 0) {
            return set_int_range_field(val, &cfg->event_retention_days, 1,
                                       3650, path, lineno, key, errbuf,
                                       errbuf_sz);
        }
        if (strcmp(key, "report_retention_days") == 0) {
            return set_int_range_field(val, &cfg->report_retention_days, 1,
                                       3650, path, lineno, key, errbuf,
                                       errbuf_sz);
        }
        break;

    case SEC_REPORT:
        if (strcmp(key, "enabled") == 0) {
            return set_bool_field_localized(val, &cfg->report_enabled, path,
                                            lineno, key, errbuf, errbuf_sz);
        }
        if (strcmp(key, "daily_time") == 0) {
            if (config_parse_hhmm(val, NULL, NULL) != 0) {
                i18n_format(errbuf, errbuf_sz, "config.err.daily_time", path,
                            lineno, val);
                return -1;
            }
            return set_string_field(cfg->report_daily_time,
                                    sizeof(cfg->report_daily_time), val, path,
                                    lineno, key, errbuf, errbuf_sz);
        }
        break;

    case SEC_UI:
        if (strcmp(key, "default_range") == 0) {
            config_range_t range;
            if (config_range_from_string(val, &range) != 0) {
                i18n_format(errbuf, errbuf_sz, "config.err.default_range",
                            path, lineno, val);
                return -1;
            }
            cfg->ui_default_range = range;
            return 0;
        }
        break;

    default:
        break;
    }

    *recognized = 0;
    return 0;
}

/* ---- file parsing ---- */

static int parse_stream(FILE *fp, const char *path, config_t *cfg,
                        char *errbuf, size_t errbuf_sz) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int lineno = 0;
    section_id_t section = SEC_NONE;

    /*
     * Duplicate sections and duplicate keys use last-value-wins semantics:
     * a later assignment overwrites the earlier value. Lines longer than
     * CONFIG_LINE_MAX and lines containing an embedded NUL byte are rejected
     * as a whole (never silently truncated). String values are additionally
     * bounded by CONFIG_STR_MAX in set_string_field()/env overrides.
     */
    while ((nread = getline(&line, &cap, fp)) != -1) {
        lineno++;
        if ((size_t)nread > CONFIG_LINE_MAX) {
            set_error(errbuf, errbuf_sz,
                      "%s:%d: line is too long (max %d bytes)", path, lineno,
                      CONFIG_LINE_MAX);
            free(line);
            return -1;
        }
        if (memchr(line, '\0', (size_t)nread) != NULL) {
            set_error(errbuf, errbuf_sz,
                      "%s:%d: line contains an embedded NUL byte", path,
                      lineno);
            free(line);
            return -1;
        }
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }

        char *s = trim(line);
        if (*s == '\0' || *s == '#' || *s == ';') continue;

        if (*s == '[') {
            char *close = strchr(s, ']');
            if (!close) {
                set_error(errbuf, errbuf_sz, "%s:%d: unterminated section header",
                          path, lineno);
                free(line);
                return -1;
            }
            char *after = trim_left(close + 1);
            if (*after != '\0' && *after != '#' && *after != ';') {
                set_error(errbuf, errbuf_sz,
                          "%s:%d: unexpected characters after section header",
                          path, lineno);
                free(line);
                return -1;
            }
            size_t slen = (size_t)(close - (s + 1));
            if (slen >= 128) {
                set_error(errbuf, errbuf_sz, "%s:%d: section name is too long",
                          path, lineno);
                free(line);
                return -1;
            }
            char secname[128];
            memcpy(secname, s + 1, slen);
            secname[slen] = '\0';
            char *sn = trim(secname);
            if (*sn == '\0') {
                set_error(errbuf, errbuf_sz, "%s:%d: empty section name",
                          path, lineno);
                free(line);
                return -1;
            }
            section = section_from_name(sn);
            if (section == SEC_UNKNOWN) {
                warn_msg("mtrtool: warning: %s:%d: unknown section [%s] ignored\n",
                         path, lineno, sn);
            }
            continue;
        }

        strip_trailing_comment(s);
        trim_right(s);
        if (*s == '\0') continue;

        char *eq = strchr(s, '=');
        if (!eq) {
            set_error(errbuf, errbuf_sz,
                      "%s:%d: expected 'key = value' or '[section]'", path, lineno);
            free(line);
            return -1;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);
        if (*key == '\0') {
            set_error(errbuf, errbuf_sz, "%s:%d: empty key", path, lineno);
            free(line);
            return -1;
        }
        for (char *p = key; *p != '\0'; p++) {
            if (isspace((unsigned char)*p)) {
                set_error(errbuf, errbuf_sz, "%s:%d: invalid key '%s'",
                          path, lineno, key);
                free(line);
                return -1;
            }
        }

        /* Strip optional matching single/double quotes around the value. */
        size_t vlen = strlen(val);
        if (vlen >= 2 &&
            ((val[0] == '"' && val[vlen - 1] == '"') ||
             (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }

        if (section == SEC_NONE) {
            set_error(errbuf, errbuf_sz,
                      "%s:%d: key '%s' is outside of any section",
                      path, lineno, key);
            free(line);
            return -1;
        }
        if (section == SEC_UNKNOWN) continue;

        int recognized = 0;
        if (apply_value(section, key, val, cfg, path, lineno,
                        errbuf, errbuf_sz, &recognized) != 0) {
            free(line);
            return -1;
        }
        if (!recognized) {
            warn_msg("mtrtool: warning: %s:%d: unknown key '%s' in section [%s]\n",
                     path, lineno, key, section_display_name(section));
        }
    }

    int read_err = ferror(fp);
    int saved_errno = errno;
    free(line);
    if (read_err) {
        set_error(errbuf, errbuf_sz, "%s: read error: %s", path,
                  strerror(saved_errno));
        return -1;
    }
    return 0;
}

static int apply_env_overrides(config_t *cfg, char *errbuf, size_t errbuf_sz) {
    const char *webhook = getenv("MTRTOOL_FEISHU_WEBHOOK");
    if (webhook && webhook[0] != '\0') {
        size_t len = strlen(webhook);
        if (len >= sizeof(cfg->feishu_webhook)) {
            set_error(errbuf, errbuf_sz,
                      "MTRTOOL_FEISHU_WEBHOOK is too long (max %zu characters)",
                      sizeof(cfg->feishu_webhook) - 1);
            return -1;
        }
        memcpy(cfg->feishu_webhook, webhook, len + 1);
    }
    const char *secret = getenv("MTRTOOL_FEISHU_SECRET");
    if (secret && secret[0] != '\0') {
        size_t len = strlen(secret);
        if (len >= sizeof(cfg->feishu_secret)) {
            set_error(errbuf, errbuf_sz,
                      "MTRTOOL_FEISHU_SECRET is too long (max %zu characters)",
                      sizeof(cfg->feishu_secret) - 1);
            return -1;
        }
        memcpy(cfg->feishu_secret, secret, len + 1);
    }
    const char *storage_dir = getenv("MTRTOOL_STORAGE_DIR");
    if (storage_dir && storage_dir[0] != '\0') {
        size_t len = strlen(storage_dir);
        if (len >= sizeof(cfg->storage_dir)) {
            i18n_format(errbuf, errbuf_sz, "config.err.storage_env_too_long",
                        sizeof(cfg->storage_dir) - 1);
            return -1;
        }
        if (storage_dir[0] != '/') {
            i18n_format(errbuf, errbuf_sz, "config.err.storage_env_abs",
                        storage_dir);
            return -1;
        }
        memcpy(cfg->storage_dir, storage_dir, len + 1);
    }
    return 0;
}

int config_apply_env_overrides(config_t *cfg, char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    if (!cfg) {
        set_error(errbuf, errbuf_sz, "invalid argument to config_apply_env_overrides");
        return -1;
    }
    return apply_env_overrides(cfg, errbuf, errbuf_sz);
}

static int validate_config(const config_t *cfg, const char *path,
                           char *errbuf, size_t errbuf_sz) {
    if (strcmp(cfg->language, "zh") != 0 && strcmp(cfg->language, "en") != 0) {
        set_error(errbuf, errbuf_sz, "%s: invalid language '%s'", path,
                  cfg->language);
        return -1;
    }
    if (cfg->interval_seconds <= 0 || cfg->history_seconds <= 0 ||
        cfg->disk_usage_seconds <= 0 || cfg->services_seconds <= 0 ||
        cfg->feishu_timeout_seconds <= 0) {
        set_error(errbuf, errbuf_sz, "%s: sampling and timeout values must be positive",
                  path);
        return -1;
    }

    if (cfg->storage_dir[0] != '/' ||
        cfg->raw_interval_seconds < 1 || cfg->raw_interval_seconds > 300 ||
        cfg->raw_retention_days < 1 || cfg->raw_retention_days > 3650 ||
        cfg->event_retention_days < 1 || cfg->event_retention_days > 3650 ||
        cfg->report_retention_days < 1 || cfg->report_retention_days > 3650) {
        i18n_format(errbuf, errbuf_sz, "config.err.validate_storage", path);
        return -1;
    }
    if (config_parse_hhmm(cfg->report_daily_time, NULL, NULL) != 0) {
        i18n_format(errbuf, errbuf_sz, "config.err.validate_daily_time", path,
                    cfg->report_daily_time);
        return -1;
    }
    if (cfg->ui_default_range < CONFIG_RANGE_1H ||
        cfg->ui_default_range >= CONFIG_RANGE_COUNT) {
        i18n_format(errbuf, errbuf_sz, "config.err.validate_range", path);
        return -1;
    }

    char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
    if (config_split_interfaces(cfg->public_interfaces, tokens,
                                CONFIG_MAX_INTERFACES, NULL) != 0) {
        set_error(errbuf, errbuf_sz, "%s: invalid public_interfaces list", path);
        return -1;
    }
    if (config_split_interfaces(cfg->internal_interfaces, tokens,
                                CONFIG_MAX_INTERFACES, NULL) != 0) {
        set_error(errbuf, errbuf_sz, "%s: invalid internal_interfaces list", path);
        return -1;
    }

    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        const config_rule_t *rule = &cfg->rules[i];
        if (rule->for_seconds <= 0 || rule->cooldown_seconds <= 0) {
            set_error(errbuf, errbuf_sz,
                      "%s: rules.%s: for_seconds and cooldown_seconds must be positive",
                      path, config_rule_name(i));
            return -1;
        }
        if (rule->warn < 0.0 || rule->crit < 0.0 || !(rule->warn < rule->crit)) {
            set_error(errbuf, errbuf_sz,
                      "%s: rules.%s: warn (%.2f) must be less than crit (%.2f)",
                      path, config_rule_name(i), rule->warn, rule->crit);
            return -1;
        }
    }
    return 0;
}

static void warn_if_loose_permissions(const char *path, int file_has_credentials,
                                      const struct stat *fst) {
    if (!g_warnings_enabled || !file_has_credentials || !fst) return;
    if ((fst->st_mode & (mode_t)077) != 0) {
        fprintf(stderr,
                "mtrtool: warning: %s contains a Feishu webhook/secret and is "
                "readable by group/others; consider chmod 600 (not modified)\n",
                path);
    }
}

void config_set_defaults(config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    copy_literal(cfg->language, sizeof(cfg->language), "zh");

    cfg->interval_seconds = 1;
    cfg->history_seconds = 900;
    cfg->disk_usage_seconds = 5;
    cfg->services_seconds = 2;

    copy_literal(cfg->public_interfaces, sizeof(cfg->public_interfaces), "eth0");
    copy_literal(cfg->internal_interfaces, sizeof(cfg->internal_interfaces),
                 "tailscale0");

    cfg->alerts_enabled = 0;
    cfg->feishu_webhook[0] = '\0';
    cfg->feishu_secret[0] = '\0';
    cfg->feishu_timeout_seconds = 5;

    cfg->storage_enabled = 1;
    copy_literal(cfg->storage_dir, sizeof(cfg->storage_dir),
                 "/var/lib/mtrtool");
    cfg->raw_interval_seconds = 5;
    cfg->raw_retention_days = 7;
    cfg->event_retention_days = 30;
    cfg->report_retention_days = 30;

    cfg->report_enabled = 1;
    copy_literal(cfg->report_daily_time, sizeof(cfg->report_daily_time),
                 "10:00");

    cfg->ui_default_range = CONFIG_RANGE_1H;

    static const config_rule_t k_rule_defaults[CONFIG_RULE_COUNT] = {
        /* enabled, warn, crit, for_seconds, cooldown_seconds */
        {1, 85.0, 95.0, 60, 900},  /* [rules.cpu] */
        {1, 85.0, 92.0, 30, 900},  /* [rules.memory] */
        {1, 80.0, 90.0, 60, 900},  /* [rules.swap] */
        {1, 85.0, 90.0, 60, 900},  /* [rules.disk] */
        {1, 85.0, 95.0, 60, 900},  /* [rules.io_busy] */
        {1, 100.0, 500.0, 60, 900} /* [rules.await] */
    };
    memcpy(cfg->rules, k_rule_defaults, sizeof(k_rule_defaults));
}

int config_load(const char *path, config_t *cfg, char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    if (!path || !cfg) {
        set_error(errbuf, errbuf_sz, "invalid argument to config_load");
        return -1;
    }
    config_set_defaults(cfg);

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        set_error(errbuf, errbuf_sz, "%s: cannot open: %s", path, strerror(errno));
        return -1;
    }
    struct stat fst;
    int have_fst = (fstat(fd, &fst) == 0);
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        int saved = errno;
        close(fd);
        set_error(errbuf, errbuf_sz, "%s: cannot open: %s", path,
                  strerror(saved));
        return -1;
    }
    int rc = parse_stream(fp, path, cfg, errbuf, errbuf_sz);
    fclose(fp);
    if (rc != 0) return -1;

    /* Capture whether the *file itself* carries credentials before environment
     * overrides are applied, and use fstat() of the actually opened file for
     * permissions so env-only credentials are not misattributed to the file. */
    int file_has_credentials =
        cfg->feishu_webhook[0] != '\0' || cfg->feishu_secret[0] != '\0';
    if (apply_env_overrides(cfg, errbuf, errbuf_sz) != 0) return -1;
    if (validate_config(cfg, path, errbuf, errbuf_sz) != 0) return -1;
    warn_if_loose_permissions(path, file_has_credentials,
                              have_fst ? &fst : NULL);
    return 0;
}

void config_free(config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
}
