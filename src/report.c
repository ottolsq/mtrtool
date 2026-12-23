#define _GNU_SOURCE
#include "report.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "feishu.h"
#include "history.h"
#include "util.h"

/*
 * mtrtool v0.4a daily health report.
 * Architecture reference: docs/architecture-v0.4.md section 5.
 */

/* ---------------- growable report buffer ---------------- */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int oom;
} rbuf_t;

static void rb_init(rbuf_t *b) {
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static void rb_free(rbuf_t *b) {
    free(b->buf);
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

static void rb_append_n(rbuf_t *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 512;
        while (ncap < b->len + n + 1) ncap *= 2;
        char *nb = realloc(b->buf, ncap);
        if (!nb) {
            b->oom = 1;
            return;
        }
        b->buf = nb;
        b->cap = ncap;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void rb_puts(rbuf_t *b, const char *s) {
    if (!s) return;
    rb_append_n(b, s, strlen(s));
}

static void rb_putc(rbuf_t *b, char c) {
    rb_append_n(b, &c, 1);
}

static void rb_line(rbuf_t *b, i18n_lang_t lang, const char *key, ...) {
    const char *fmt = i18n_get_for(lang, key);
    va_list ap;
    va_start(ap, key);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    char *tmp = malloc((size_t)need + 1);
    if (!tmp) {
        va_end(ap2);
        b->oom = 1;
        return;
    }
    vsnprintf(tmp, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    rb_puts(b, tmp);
    rb_putc(b, '\n');
    free(tmp);
}

/* ---------------- formatting helpers ---------------- */

static void fmt_num_unit(char *out, size_t outsz, double v, const char *fmt,
                         const char *unit) {
    if (!out || outsz == 0) return;
    if (!isfinite(v)) {
        snprintf(out, outsz, "--");
        return;
    }
    char num[64];
    snprintf(num, sizeof(num), fmt, v);
    size_t o = 0;
    size_t nlen = strlen(num);
    if (nlen > outsz - 1) nlen = outsz - 1;
    memcpy(out, num, nlen);
    o = nlen;
    if (unit) {
        for (const char *p = unit; *p && o + 1 < outsz; p++) {
            out[o++] = *p;
        }
    }
    out[o] = '\0';
}

static void fmt_plain(char *out, size_t outsz, double v, const char *fmt) {
    if (!out || outsz == 0) return;
    if (!isfinite(v)) {
        snprintf(out, outsz, "--");
        return;
    }
    snprintf(out, outsz, fmt, v);
}

static void fmt_uptime(double seconds, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    if (!isfinite(seconds) || seconds < 0.0) {
        snprintf(out, outsz, "--");
        return;
    }
    long long total = (long long)seconds;
    long long days = total / 86400;
    long long rem = total % 86400;
    long long hh = rem / 3600;
    long long mm = (rem % 3600) / 60;
    long long ss = rem % 60;
    if (days > 0) {
        snprintf(out, outsz, "%lldd %02lld:%02lld:%02lld", days, hh, mm, ss);
    } else {
        snprintf(out, outsz, "%02lld:%02lld:%02lld", hh, mm, ss);
    }
}

static double read_uptime_seconds(void) {
    FILE *fp = fopen("/proc/uptime", "rb");
    if (!fp) return NAN;
    char buf[128];
    double up = NAN;
    if (fgets(buf, sizeof(buf), fp) != NULL) {
        char *end = NULL;
        double v = util_parse_double_c(buf, &end);
        if (end != buf && isfinite(v)) up = v;
    }
    fclose(fp);
    return up;
}

static void hostname_str(char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    char tmp[256];
    if (gethostname(tmp, sizeof(tmp) - 1) == 0) {
        tmp[sizeof(tmp) - 1] = '\0';
        snprintf(out, outsz, "%s", tmp);
    } else {
        snprintf(out, outsz, "unknown");
    }
}

/* ---------------- host summary ---------------- */

typedef struct {
    history_stat_t stats[HISTORY_HOST_METRIC_COUNT];
    size_t count;
    int64_t first_epoch;
    int64_t last_epoch;
    int have_last;
    double last_load1;
    double last_load5;
    double last_load15;
} host_summary_t;

static int host_summary_cb(const storage_host_record_t *rec, void *user) {
    host_summary_t *hs = (host_summary_t *)user;
    hs->count++;
    if (hs->count == 1 || rec->epoch < hs->first_epoch) {
        hs->first_epoch = rec->epoch;
    }
    if (!hs->have_last || rec->epoch >= hs->last_epoch) {
        hs->have_last = 1;
        hs->last_epoch = rec->epoch;
        hs->last_load1 = rec->load1;
        hs->last_load5 = rec->load5;
        hs->last_load15 = rec->load15;
    }
    const double values[HISTORY_HOST_METRIC_COUNT] = {
        rec->cpu_pct,           rec->mem_used_mb,
        rec->mem_total_mb,      rec->mem_util_pct,
        rec->swap_used_mb,      rec->swap_total_mb,
        rec->swap_util_pct,     rec->net_public_tx_mbps,
        rec->net_internal_tx_mbps, rec->disk_read_kbps,
        rec->disk_write_kbps,   rec->io_await_ms,
        rec->io_svctm_ms,       rec->io_busy_pct,
        rec->load1,             rec->load5,
        rec->load15
    };
    for (int i = 0; i < HISTORY_HOST_METRIC_COUNT; i++) {
        history_stat_add(&hs->stats[i], values[i]);
    }
    return 0;
}

/* ---------------- mount summary ---------------- */

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char key[STORAGE_MOUNT_KEY_MAX];
    char mount[STORAGE_MOUNT_LABEL_MAX];
    int has_current;
    int64_t current_epoch;
    int last_stale;
    double cur_used;
    double cur_total;
    double cur_use_pct;
    history_stat_t peak_use_pct;
    history_stat_t prev_peak_use_pct;
    int compare_ok;
} mount_entry_t;

typedef struct {
    mount_entry_t *items;
    size_t count;
    size_t cap;
} mount_list_t;

/*
 * Mount scan needs separate current/previous peaks, so use an explicit
 * per-mount context with two history_stat_t accumulators.
 */
typedef struct {
    int64_t cur_start;
    int64_t prev_start;
    int64_t prev_end;
    int64_t cur_first;
    int64_t cur_last;
    int64_t prev_first;
    int64_t prev_last;
    int64_t cur_prev_epoch;
    int64_t prev_prev_epoch;
    int64_t cur_max_gap;
    int64_t prev_max_gap;
    int has_current;
    int64_t current_epoch;
    int last_stale;
    double cur_used;
    double cur_total;
    double cur_use_pct;
    history_stat_t cur_peak;
    history_stat_t prev_peak;
} mount_scan_ctx_t;

static int mount_scan2_cb(const storage_mount_record_t *rec, void *user) {
    mount_scan_ctx_t *ctx = (mount_scan_ctx_t *)user;
    int stale = (rec->flags & STORAGE_MOUNT_FLAG_STALE) ? 1 : 0;
    double pct = stale ? NAN : rec->use_pct;
    if (isfinite(pct)) {
        if (rec->epoch >= ctx->cur_start) {
            if (ctx->cur_peak.count > 0 && rec->epoch > ctx->cur_prev_epoch) {
                int64_t gap = rec->epoch - ctx->cur_prev_epoch;
                if (gap > ctx->cur_max_gap) ctx->cur_max_gap = gap;
            }
            if (ctx->cur_peak.count == 0 || rec->epoch > ctx->cur_prev_epoch) {
                ctx->cur_prev_epoch = rec->epoch;
            }
            if (ctx->cur_peak.count == 0 || rec->epoch < ctx->cur_first) {
                ctx->cur_first = rec->epoch;
            }
            if (ctx->cur_peak.count == 0 || rec->epoch > ctx->cur_last) {
                ctx->cur_last = rec->epoch;
            }
        } else if (rec->epoch >= ctx->prev_start &&
                   rec->epoch <= ctx->prev_end) {
            if (ctx->prev_peak.count > 0 && rec->epoch > ctx->prev_prev_epoch) {
                int64_t gap = rec->epoch - ctx->prev_prev_epoch;
                if (gap > ctx->prev_max_gap) ctx->prev_max_gap = gap;
            }
            if (ctx->prev_peak.count == 0 || rec->epoch > ctx->prev_prev_epoch) {
                ctx->prev_prev_epoch = rec->epoch;
            }
            if (ctx->prev_peak.count == 0 || rec->epoch < ctx->prev_first) {
                ctx->prev_first = rec->epoch;
            }
            if (ctx->prev_peak.count == 0 || rec->epoch > ctx->prev_last) {
                ctx->prev_last = rec->epoch;
            }
        }
    }
    if (rec->epoch < ctx->cur_start) {
        if (rec->epoch >= ctx->prev_start) {
            history_stat_add(&ctx->prev_peak, pct);
        }
        return 0;
    }
    history_stat_add(&ctx->cur_peak, pct);
    if (!ctx->has_current || rec->epoch >= ctx->current_epoch) {
        ctx->has_current = 1;
        ctx->current_epoch = rec->epoch;
        ctx->last_stale = stale;
        ctx->cur_used = rec->used_bytes;
        ctx->cur_total = rec->total_bytes;
        ctx->cur_use_pct = pct;
    }
    return 0;
}

static int mount_entry_cmp(const void *a, const void *b) {
    const mount_entry_t *ma = (const mount_entry_t *)a;
    const mount_entry_t *mb = (const mount_entry_t *)b;
    int c = strcmp(ma->key, mb->key);
    if (c != 0) return c;
    return strcmp(ma->hash, mb->hash);
}

/* ---------------- service summary ---------------- */

#define REPORT_TOP_SERVICES 5

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char name[STORAGE_SERVICE_NAME_MAX];
    double peak_mem;
    double peak_cpu;
} service_entry_t;

typedef struct {
    double peak_mem;
    double peak_cpu;
    size_t records;
} service_scan_ctx_t;

static int service_scan_cb(const storage_service_record_t *rec, void *user) {
    service_scan_ctx_t *ctx = (service_scan_ctx_t *)user;
    ctx->records++;
    if (isfinite(rec->memory_bytes) &&
        (!isfinite(ctx->peak_mem) || rec->memory_bytes > ctx->peak_mem)) {
        ctx->peak_mem = rec->memory_bytes;
    }
    if (isfinite(rec->cpu_pct) &&
        (!isfinite(ctx->peak_cpu) || rec->cpu_pct > ctx->peak_cpu)) {
        ctx->peak_cpu = rec->cpu_pct;
    }
    return 0;
}

static int service_entry_cmp(const void *a, const void *b) {
    const service_entry_t *sa = (const service_entry_t *)a;
    const service_entry_t *sb = (const service_entry_t *)b;
    int am = isfinite(sa->peak_mem);
    int bm = isfinite(sb->peak_mem);
    if (am != bm) return am ? -1 : 1;
    if (am && sa->peak_mem != sb->peak_mem) {
        return sa->peak_mem > sb->peak_mem ? -1 : 1;
    }
    int ac = isfinite(sa->peak_cpu);
    int bc = isfinite(sb->peak_cpu);
    if (ac != bc) return ac ? -1 : 1;
    if (ac && sa->peak_cpu != sb->peak_cpu) {
        return sa->peak_cpu > sb->peak_cpu ? -1 : 1;
    }
    return strcmp(sa->name, sb->name);
}

typedef struct {
    const config_t *cfg;
    int64_t effective_start;
    int64_t now_epoch;
    service_entry_t *top;
    size_t *top_count;
    size_t *service_total;
    int rc;
} service_enum_ctx_t;

static int service_enum_cb(const char *hash, void *user) {
    service_enum_ctx_t *c = (service_enum_ctx_t *)user;
    service_scan_ctx_t scan;
    memset(&scan, 0, sizeof(scan));
    scan.peak_mem = NAN;
    scan.peak_cpu = NAN;
    int rc = storage_read_service_range(c->cfg->storage_dir, hash,
                                        c->effective_start, c->now_epoch,
                                        service_scan_cb, &scan, NULL);
    if (rc != STORAGE_OK) {
        c->rc = rc;
        return rc;
    }
    if (scan.records == 0 ||
        (!isfinite(scan.peak_mem) && !isfinite(scan.peak_cpu))) {
        return 0;
    }
    (*c->service_total)++;
    service_entry_t cand;
    memset(&cand, 0, sizeof(cand));
    snprintf(cand.hash, sizeof(cand.hash), "%s", hash);
    snprintf(cand.name, sizeof(cand.name), "%s", cand.hash);
    cand.peak_mem = scan.peak_mem;
    cand.peak_cpu = scan.peak_cpu;
    if (*c->top_count < REPORT_TOP_SERVICES) {
        c->top[(*c->top_count)++] = cand;
        if (*c->top_count == REPORT_TOP_SERVICES) {
            qsort(c->top, *c->top_count, sizeof(service_entry_t),
                  service_entry_cmp);
        }
    } else if (service_entry_cmp(&cand,
                                 &c->top[REPORT_TOP_SERVICES - 1]) < 0) {
        c->top[REPORT_TOP_SERVICES - 1] = cand;
        qsort(c->top, REPORT_TOP_SERVICES, sizeof(service_entry_t),
              service_entry_cmp);
    }
    return 0;
}

/* ---------------- event summary ---------------- */

typedef struct {
    size_t alert_triggered;
    size_t alert_escalated;
    size_t alert_recovered;
    size_t alert_send_failed;
    size_t sampling_gaps;
    size_t report_sent;
    size_t report_failed;
    int64_t start;
    int64_t end;
} event_counts_t;

static const char *event_json_value(const char *line, const char *key) {
    /* Find "key" followed by optional whitespace, ':' and whitespace. */
    char pat[64];
    int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pat)) return NULL;
    const char *p = line;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + n;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t') q++;
            return q;
        }
        p += n;
    }
    return NULL;
}

static int event_extract_string(const char *line, const char *key, char *out,
                                size_t outsz) {
    const char *v = event_json_value(line, key);
    if (!v || *v != '"') return 0;
    v++;
    size_t o = 0;
    while (*v && *v != '"' && o + 1 < outsz) {
        if (*v == '\\' && v[1]) {
            if (o + 2 >= outsz) break;
            out[o++] = *v++;
            out[o++] = *v++;
        } else {
            out[o++] = *v++;
        }
    }
    out[o] = '\0';
    return *v == '"' ? 1 : 0;
}

static int event_extract_int(const char *line, const char *key, int64_t *out) {
    const char *v = event_json_value(line, key);
    if (!v) return 0;
    if (*v != '-' && !isdigit((unsigned char)*v)) return 0;
    errno = 0;
    char *end = NULL;
    long long parsed = strtoll(v, &end, 10);
    if (errno != 0 || end == v) return 0;
    *out = (int64_t)parsed;
    return 1;
}

static int event_line_cb(const char *line, void *user) {
    event_counts_t *c = (event_counts_t *)user;
    int64_t ts = 0;
    if (!event_extract_int(line, "ts", &ts)) return 0;
    if (ts < c->start || ts > c->end) return 0;
    char type[64];
    if (!event_extract_string(line, "type", type, sizeof(type))) return 0;
    if (strcmp(type, "alert_triggered") == 0) {
        c->alert_triggered++;
    } else if (strcmp(type, "alert_escalated") == 0) {
        c->alert_escalated++;
    } else if (strcmp(type, "alert_recovered") == 0) {
        c->alert_recovered++;
    } else if (strcmp(type, "alert_send_failed") == 0) {
        c->alert_send_failed++;
    } else if (strcmp(type, "sampling_gap") == 0) {
        c->sampling_gaps++;
    } else if (strcmp(type, "report_sent") == 0) {
        c->report_sent++;
    } else if (strcmp(type, "report_failed") == 0) {
        c->report_failed++;
    }
    return 0;
}

/* ---------------- report generation ---------------- */

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} hash_list_t;

static void hash_list_free(hash_list_t *l) {
    for (size_t i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static int hash_list_push(hash_list_t *l, const char *s) {
    if (l->count == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 16;
        char **n = realloc(l->items, ncap * sizeof(char *));
        if (!n) return STORAGE_ERR_NOMEM;
        l->items = n;
        l->cap = ncap;
    }
    char *copy = strdup(s);
    if (!copy) return STORAGE_ERR_NOMEM;
    l->items[l->count++] = copy;
    return 0;
}

static int collect_hash_cb(const char *name, void *user) {
    return hash_list_push((hash_list_t *)user, name);
}

int report_generate(const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
                    int64_t window_seconds, char **out_text,
                    report_meta_t *meta) {
    if (out_text) *out_text = NULL;
    if (!cfg || !out_text || now_epoch < 0 || window_seconds <= 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    report_meta_t m;
    memset(&m, 0, sizeof(m));
    int64_t start = now_epoch - window_seconds;
    if (start < 0) start = 0;
    m.requested_start = start;
    m.window_end = now_epoch;
    m.window_start = start;

    host_summary_t hs;
    memset(&hs, 0, sizeof(hs));
    for (int i = 0; i < HISTORY_HOST_METRIC_COUNT; i++) {
        history_stat_init(&hs.stats[i]);
    }
    storage_read_stats_t rstats;
    storage_read_stats_reset(&rstats);
    int rc = storage_read_host_range(cfg->storage_dir, start, now_epoch,
                                     host_summary_cb, &hs, &rstats);
    if (rc != STORAGE_OK) return rc;
    for (int i = 0; i < HISTORY_HOST_METRIC_COUNT; i++) {
        history_stat_finalize(&hs.stats[i]);
    }
    int raw_interval = cfg->raw_interval_seconds > 0 ? cfg->raw_interval_seconds
                                                     : 5;
    /* Fast samples are persisted at most one per fast collector interval as
       well as one per raw tick, so host coverage uses the effective sampling
       interval max(raw_interval_seconds, interval_seconds). */
    int host_interval = raw_interval;
    if (cfg->interval_seconds > host_interval) {
        host_interval = cfg->interval_seconds;
    }
    m.host_records = hs.count;
    m.has_data = hs.count > 0 ? 1 : 0;
    if (m.has_data) {
        int64_t first = hs.first_epoch;
        int64_t last = hs.last_epoch;
        m.first_epoch = first;
        m.last_epoch = last;
        if (first > start + (int64_t)host_interval * 2) {
            m.data_less_than_window = 1;
            m.window_start = first;
        }
        int64_t span = now_epoch - m.window_start;
        if (span < 0) span = 0;
        m.expected_records = (size_t)(span / host_interval) + 1;
        m.avg_cpu_pct = hs.stats[HISTORY_HOST_CPU_PCT].avg;
        m.peak_cpu_pct = hs.stats[HISTORY_HOST_CPU_PCT].max;
        m.avg_mem_used_mb = hs.stats[HISTORY_HOST_MEM_USED_MB].avg;
        m.peak_mem_used_mb = hs.stats[HISTORY_HOST_MEM_USED_MB].max;
        m.avg_mem_util_pct = hs.stats[HISTORY_HOST_MEM_UTIL_PCT].avg;
        m.peak_mem_util_pct = hs.stats[HISTORY_HOST_MEM_UTIL_PCT].max;
    } else {
        m.window_start = start;
        m.expected_records = 0;
    }
    int64_t effective_start = m.window_start;

    /* Mounts: scan [effective_start - window, now] for current/peak/prev. */
    mount_list_t mounts;
    memset(&mounts, 0, sizeof(mounts));
    hash_list_t mount_hashes;
    memset(&mount_hashes, 0, sizeof(mount_hashes));
    rc = storage_list_series(cfg->storage_dir, STORAGE_KIND_MOUNT,
                             collect_hash_cb, &mount_hashes);
    if (rc == STORAGE_OK) {
        for (size_t i = 0; i < mount_hashes.count; i++) {
            mount_scan_ctx_t scan;
            memset(&scan, 0, sizeof(scan));
            scan.cur_start = effective_start;
            scan.prev_start = effective_start - window_seconds;
            if (scan.prev_start < 0) scan.prev_start = 0;
            scan.prev_end = effective_start;
            history_stat_init(&scan.cur_peak);
            history_stat_init(&scan.prev_peak);
            rc = storage_read_mount_range(cfg->storage_dir,
                                          mount_hashes.items[i],
                                          scan.prev_start, now_epoch,
                                          mount_scan2_cb, &scan, NULL);
            if (rc != STORAGE_OK) break;
            history_stat_finalize(&scan.cur_peak);
            history_stat_finalize(&scan.prev_peak);
            if (scan.cur_peak.count == 0 && !scan.has_current &&
                scan.prev_peak.count == 0) {
                continue;
            }
            if (mounts.count == mounts.cap) {
                size_t ncap = mounts.cap ? mounts.cap * 2 : 8;
                mount_entry_t *ni =
                    realloc(mounts.items, ncap * sizeof(mount_entry_t));
                if (!ni) {
                    rc = STORAGE_ERR_NOMEM;
                    break;
                }
                mounts.items = ni;
                mounts.cap = ncap;
            }
            mount_entry_t *me = &mounts.items[mounts.count];
            memset(me, 0, sizeof(*me));
            snprintf(me->hash, sizeof(me->hash), "%s",
                     mount_hashes.items[i]);
            storage_mount_meta_t meta_m;
            memset(&meta_m, 0, sizeof(meta_m));
            if (storage_meta_lookup_mount(cfg->storage_dir,
                                          mount_hashes.items[i],
                                          &meta_m) > 0) {
                snprintf(me->key, sizeof(me->key), "%s", meta_m.key);
                snprintf(me->mount, sizeof(me->mount), "%s", meta_m.mount);
            }
            if (me->key[0] == '\0') {
                snprintf(me->key, sizeof(me->key), "%s",
                         mount_hashes.items[i]);
            }
            me->has_current = scan.has_current;
            me->current_epoch = scan.current_epoch;
            me->last_stale = scan.last_stale;
            me->cur_used = scan.cur_used;
            me->cur_total = scan.cur_total;
            me->cur_use_pct = scan.cur_use_pct;
            me->peak_use_pct = scan.cur_peak;
            me->prev_peak_use_pct = scan.prev_peak;
            /* Effective persisted mount cadence is max(raw history interval,
               mount probe interval): probes may run faster than raw ticks,
               but history only persists at most one row per raw tick. */
            int64_t probe_cadence = cfg->disk_usage_seconds > 0
                                        ? cfg->disk_usage_seconds
                                        : 5;
            int64_t cadence = raw_interval > probe_cadence
                                  ? raw_interval
                                  : probe_cadence;
            int64_t tol = cadence * 2;
            int64_t cur_len = now_epoch - effective_start;
            if (cur_len < 0) cur_len = 0;
            int64_t cur_expected = cur_len / cadence + 1;
            int64_t prev_len = scan.prev_end - scan.prev_start;
            int64_t prev_expected = prev_len / cadence + 1;
            int cur_cov = scan.cur_peak.count > 0 &&
                          scan.cur_first <= effective_start + tol &&
                          scan.cur_last >= now_epoch - tol &&
                          (int64_t)scan.cur_peak.count * 10 >=
                              cur_expected * 9 &&
                          scan.cur_max_gap <= cadence * 3;
            int prev_cov = scan.prev_peak.count > 0 &&
                           scan.prev_start >= 0 &&
                           effective_start >= window_seconds &&
                           scan.prev_first <= scan.prev_start + tol &&
                           scan.prev_last >= scan.prev_end - tol &&
                           (int64_t)scan.prev_peak.count * 10 >=
                               prev_expected * 9 &&
                           scan.prev_max_gap <= cadence * 3;
            me->compare_ok =
                (!m.data_less_than_window && cur_cov && prev_cov) ? 1 : 0;
            mounts.count++;
        }
    }
    hash_list_free(&mount_hashes);

    /* Services: enumerate directly into a bounded top-5 plus total count
       (no full hash list copy and no 4 KiB path per service). */
    service_entry_t top_services[REPORT_TOP_SERVICES];
    memset(top_services, 0, sizeof(top_services));
    size_t top_service_count = 0;
    size_t service_total = 0;
    if (rc == STORAGE_OK) {
        service_enum_ctx_t sctx;
        memset(&sctx, 0, sizeof(sctx));
        sctx.cfg = cfg;
        sctx.effective_start = effective_start;
        sctx.now_epoch = now_epoch;
        sctx.top = top_services;
        sctx.top_count = &top_service_count;
        sctx.service_total = &service_total;
        rc = storage_list_series(cfg->storage_dir, STORAGE_KIND_SERVICE,
                                 service_enum_cb, &sctx);
        if (rc == STORAGE_OK && sctx.rc != STORAGE_OK) rc = sctx.rc;
    }
    /* Resolve meta names only for the selected top <=5 via streaming lookup. */
    for (size_t i = 0; i < top_service_count; i++) {
        storage_service_meta_t sm;
        memset(&sm, 0, sizeof(sm));
        if (storage_meta_lookup_service(cfg->storage_dir, top_services[i].hash,
                                        &sm) > 0 &&
            sm.name[0] != '\0') {
            snprintf(top_services[i].name, sizeof(top_services[i].name), "%s",
                     sm.name);
        }
    }
    if (top_service_count > 1) {
        qsort(top_services, top_service_count, sizeof(service_entry_t),
              service_entry_cmp);
    }

    /* Events. */
    event_counts_t counts;
    memset(&counts, 0, sizeof(counts));
    counts.start = effective_start;
    counts.end = now_epoch;
    if (rc == STORAGE_OK) {
        storage_read_stats_t est;
        storage_read_stats_reset(&est);
        rc = storage_read_event_lines(cfg->storage_dir, effective_start,
                                      now_epoch, event_line_cb, &counts, &est);
    }
    if (rc != STORAGE_OK) {
        free(mounts.items);
        return rc;
    }
    m.mount_count = mounts.count;
    m.service_count = service_total;
    m.alert_triggered = counts.alert_triggered;
    m.alert_escalated = counts.alert_escalated;
    m.alert_recovered = counts.alert_recovered;
    m.alert_send_failed = counts.alert_send_failed;
    m.sampling_gaps = counts.sampling_gaps;
    m.report_sent = counts.report_sent;
    m.report_failed = counts.report_failed;
    if (meta) *meta = m;

    /* Build text. */
    rbuf_t rb;
    rb_init(&rb);
    char host[256];
    hostname_str(host, sizeof(host));
    char tbuf[64];
    util_format_local_datetime(m.window_end, tbuf, sizeof(tbuf));
    char wstart[64];
    util_format_local_datetime(m.window_start, wstart, sizeof(wstart));
    char hours[32];
    snprintf(hours, sizeof(hours), "%.1f", (double)(m.window_end - m.window_start) / 3600.0);
    char duration[64];
    i18n_format_for(lang, duration, sizeof(duration), "report.duration_fmt",
                    hours);

    rb_puts(&rb, i18n_get_for(lang, "report.title"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.host", host);
    rb_line(&rb, lang, "report.time", tbuf);
    rb_line(&rb, lang, "report.window", wstart, tbuf, duration);
    if (m.data_less_than_window) {
        rb_puts(&rb, i18n_get_for(lang, "report.partial_note"));
        rb_putc(&rb, '\n');
    }
    rb_putc(&rb, '\n');

    /* Runtime / load. */
    char up_str[64];
    fmt_uptime(read_uptime_seconds(), up_str, sizeof(up_str));
    rb_puts(&rb, i18n_get_for(lang, "report.section.load"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.uptime", up_str);
    char l1c[32], l1p[32], l5c[32], l5p[32], l15c[32], l15p[32];
    fmt_plain(l1c, sizeof(l1c), hs.have_last ? hs.last_load1 : NAN, "%.2f");
    fmt_plain(l1p, sizeof(l1p), hs.stats[HISTORY_HOST_LOAD1].max, "%.2f");
    fmt_plain(l5c, sizeof(l5c), hs.have_last ? hs.last_load5 : NAN, "%.2f");
    fmt_plain(l5p, sizeof(l5p), hs.stats[HISTORY_HOST_LOAD5].max, "%.2f");
    fmt_plain(l15c, sizeof(l15c), hs.have_last ? hs.last_load15 : NAN, "%.2f");
    fmt_plain(l15p, sizeof(l15p), hs.stats[HISTORY_HOST_LOAD15].max, "%.2f");
    rb_line(&rb, lang, "report.load", l1c, l1p, l5c, l5p, l15c, l15p);
    rb_putc(&rb, '\n');

    /* CPU. */
    char cpu_avg[32], cpu_peak[32];
    fmt_num_unit(cpu_avg, sizeof(cpu_avg),
                 hs.stats[HISTORY_HOST_CPU_PCT].avg, "%.2f", "%");
    fmt_num_unit(cpu_peak, sizeof(cpu_peak),
                 hs.stats[HISTORY_HOST_CPU_PCT].max, "%.2f", "%");
    rb_puts(&rb, i18n_get_for(lang, "report.section.cpu"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.cpu", cpu_avg, cpu_peak);
    rb_putc(&rb, '\n');

    /* Memory / swap. */
    char mem_avg_mb[32], mem_avg_pct[32], mem_peak_mb[32], mem_peak_pct[32];
    fmt_num_unit(mem_avg_mb, sizeof(mem_avg_mb),
                 hs.stats[HISTORY_HOST_MEM_USED_MB].avg, "%.1f", " MB");
    fmt_num_unit(mem_avg_pct, sizeof(mem_avg_pct),
                 hs.stats[HISTORY_HOST_MEM_UTIL_PCT].avg, "%.2f", "%");
    fmt_num_unit(mem_peak_mb, sizeof(mem_peak_mb),
                 hs.stats[HISTORY_HOST_MEM_USED_MB].max, "%.1f", " MB");
    fmt_num_unit(mem_peak_pct, sizeof(mem_peak_pct),
                 hs.stats[HISTORY_HOST_MEM_UTIL_PCT].max, "%.2f", "%");
    rb_puts(&rb, i18n_get_for(lang, "report.section.memory"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.memory", mem_avg_mb, mem_avg_pct, mem_peak_mb,
            mem_peak_pct);
    char swap_avg_mb[32], swap_avg_pct[32], swap_peak_mb[32], swap_peak_pct[32];
    fmt_num_unit(swap_avg_mb, sizeof(swap_avg_mb),
                 hs.stats[HISTORY_HOST_SWAP_USED_MB].avg, "%.1f", " MB");
    fmt_num_unit(swap_avg_pct, sizeof(swap_avg_pct),
                 hs.stats[HISTORY_HOST_SWAP_UTIL_PCT].avg, "%.2f", "%");
    fmt_num_unit(swap_peak_mb, sizeof(swap_peak_mb),
                 hs.stats[HISTORY_HOST_SWAP_USED_MB].max, "%.1f", " MB");
    fmt_num_unit(swap_peak_pct, sizeof(swap_peak_pct),
                 hs.stats[HISTORY_HOST_SWAP_UTIL_PCT].max, "%.2f", "%");
    rb_line(&rb, lang, "report.swap", swap_avg_mb, swap_avg_pct, swap_peak_mb,
            swap_peak_pct);
    rb_putc(&rb, '\n');

    /* Mounts. */
    rb_puts(&rb, i18n_get_for(lang, "report.section.mounts"));
    rb_putc(&rb, '\n');
    if (mounts.count == 0) {
        rb_puts(&rb, "  ");
        rb_puts(&rb, i18n_get_for(lang, "report.no_data"));
        rb_putc(&rb, '\n');
    } else {
        qsort(mounts.items, mounts.count, sizeof(mount_entry_t),
              mount_entry_cmp);
        for (size_t i = 0; i < mounts.count; i++) {
            mount_entry_t *me = &mounts.items[i];
            char label[STORAGE_MOUNT_KEY_MAX + STORAGE_MOUNT_LABEL_MAX + 8];
            if (me->mount[0] != '\0' && strcmp(me->mount, me->key) != 0) {
                snprintf(label, sizeof(label), "%s (%s)", me->mount, me->key);
            } else {
                snprintf(label, sizeof(label), "%s",
                         me->key[0] ? me->key : me->hash);
            }
            char cur_pct[32], used_str[32], total_str[32], peak_str[32];
            fmt_num_unit(cur_pct, sizeof(cur_pct),
                         me->has_current ? me->cur_use_pct : NAN, "%.1f", "%");
            char used_buf[32], total_buf[32];
            format_bytes(me->has_current ? me->cur_used : NAN, used_buf,
                         sizeof(used_buf));
            format_bytes(me->has_current ? me->cur_total : NAN, total_buf,
                         sizeof(total_buf));
            snprintf(used_str, sizeof(used_str), "%s", used_buf);
            snprintf(total_str, sizeof(total_str), "%s", total_buf);
            fmt_num_unit(peak_str, sizeof(peak_str),
                         me->peak_use_pct.count > 0 ? me->peak_use_pct.max : NAN,
                         "%.1f", "%");
            const char *stale_str =
                me->last_stale ? i18n_get_for(lang, "report.mount_stale") : "";
            char delta_str[64];
            if (me->compare_ok && me->prev_peak_use_pct.count > 0 &&
                me->peak_use_pct.count > 0) {
                double delta = me->peak_use_pct.max -
                               me->prev_peak_use_pct.max;
                i18n_format_for(lang, delta_str, sizeof(delta_str),
                                "report.mount_delta", delta);
            } else {
                snprintf(delta_str, sizeof(delta_str), "%s",
                         i18n_get_for(lang, "report.mount_no_compare"));
            }
            rb_line(&rb, lang, "report.mount", label, cur_pct, used_str,
                    total_str, stale_str, peak_str, delta_str);
        }
    }
    rb_putc(&rb, '\n');

    /* Disk IO. */
    char dr_avg[32], dr_peak[32], dw_avg[32], dw_peak[32];
    fmt_num_unit(dr_avg, sizeof(dr_avg),
                 hs.stats[HISTORY_HOST_DISK_READ_KBPS].avg, "%.1f", " KB/s");
    fmt_num_unit(dr_peak, sizeof(dr_peak),
                 hs.stats[HISTORY_HOST_DISK_READ_KBPS].max, "%.1f", " KB/s");
    fmt_num_unit(dw_avg, sizeof(dw_avg),
                 hs.stats[HISTORY_HOST_DISK_WRITE_KBPS].avg, "%.1f", " KB/s");
    fmt_num_unit(dw_peak, sizeof(dw_peak),
                 hs.stats[HISTORY_HOST_DISK_WRITE_KBPS].max, "%.1f",
                 " KB/s");
    rb_puts(&rb, i18n_get_for(lang, "report.section.diskio"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.disk_rw", dr_avg, dr_peak, dw_avg, dw_peak);
    char aw_peak[32], busy_peak[32];
    fmt_num_unit(aw_peak, sizeof(aw_peak),
                 hs.stats[HISTORY_HOST_IO_AWAIT_MS].max, "%.2f", " ms");
    fmt_num_unit(busy_peak, sizeof(busy_peak),
                 hs.stats[HISTORY_HOST_IO_BUSY_PCT].max, "%.1f", "%");
    rb_line(&rb, lang, "report.disk_lat", aw_peak, busy_peak);
    rb_putc(&rb, '\n');

    /* Network TX. */
    char pub_avg[32], pub_peak[32], int_avg[32], int_peak[32];
    fmt_num_unit(pub_avg, sizeof(pub_avg),
                 hs.stats[HISTORY_HOST_NET_PUBLIC_TX_MBPS].avg, "%.2f",
                 " Mbps");
    fmt_num_unit(pub_peak, sizeof(pub_peak),
                 hs.stats[HISTORY_HOST_NET_PUBLIC_TX_MBPS].max, "%.2f",
                 " Mbps");
    fmt_num_unit(int_avg, sizeof(int_avg),
                 hs.stats[HISTORY_HOST_NET_INTERNAL_TX_MBPS].avg, "%.2f",
                 " Mbps");
    fmt_num_unit(int_peak, sizeof(int_peak),
                 hs.stats[HISTORY_HOST_NET_INTERNAL_TX_MBPS].max, "%.2f",
                 " Mbps");
    rb_puts(&rb, i18n_get_for(lang, "report.section.net"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.net_public", pub_avg, pub_peak);
    rb_line(&rb, lang, "report.net_internal", int_avg, int_peak);
    rb_putc(&rb, '\n');

    /* Services Top 5. */
    rb_puts(&rb, i18n_get_for(lang, "report.section.services"));
    rb_putc(&rb, '\n');
    if (service_total == 0 || top_service_count == 0) {
        rb_line(&rb, lang, "report.services_none");
    } else {
        for (size_t i = 0; i < top_service_count; i++) {
            service_entry_t *se = &top_services[i];
            char mem_str[32], cpu_str[32];
            if (isfinite(se->peak_mem)) {
                format_bytes(se->peak_mem, mem_str, sizeof(mem_str));
            } else {
                snprintf(mem_str, sizeof(mem_str), "--");
            }
            fmt_num_unit(cpu_str, sizeof(cpu_str), se->peak_cpu, "%.2f", "%");
            rb_line(&rb, lang, "report.service", (int)(i + 1), se->name,
                    mem_str, cpu_str);
        }
    }
    rb_putc(&rb, '\n');

    /* Alerts summary. */
    rb_puts(&rb, i18n_get_for(lang, "report.section.alert"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.alert_summary", counts.alert_triggered,
            counts.alert_escalated, counts.alert_recovered,
            counts.alert_send_failed);
    rb_putc(&rb, '\n');

    /* Sampling integrity. */
    char coverage[32];
    if (m.expected_records > 0) {
        double pct = (double)m.host_records / (double)m.expected_records *
                     100.0;
        snprintf(coverage, sizeof(coverage), "%.1f%%", pct);
    } else {
        snprintf(coverage, sizeof(coverage), "--");
    }
    rb_puts(&rb, i18n_get_for(lang, "report.section.integrity"));
    rb_putc(&rb, '\n');
    rb_line(&rb, lang, "report.integrity", m.host_records, m.expected_records,
            coverage, counts.sampling_gaps);

    free(mounts.items);
    if (rb.oom) {
        rb_free(&rb);
        return MTRTOOL_ERR_NOMEM;
    }
    if (!rb.buf) {
        rb_puts(&rb, "");
    }
    if (rb.oom || !rb.buf) {
        rb_free(&rb);
        return MTRTOOL_ERR_NOMEM;
    }
    *out_text = rb.buf;
    return MTRTOOL_OK;
}

/* ---------------- state / scheduler / attempt ---------------- */

void report_daily_time_hm(const config_t *cfg, int *hour, int *minute) {
    int hh = 10, mm = 0;
    if (cfg && config_parse_hhmm(cfg->report_daily_time, &hh, &mm) != 0) {
        hh = 10;
        mm = 0;
    }
    if (hour) *hour = hh;
    if (minute) *minute = mm;
}

static void format_today_date(int64_t now_epoch, char out[16]) {
    char date8[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, date8);
    if (strlen(date8) == 8) {
        snprintf(out, 16, "%.4s-%.2s-%.2s", date8, date8 + 4, date8 + 6);
    } else {
        out[0] = '\0';
    }
}

int report_should_attempt(const storage_state_t *state, int64_t now_epoch,
                          int daily_hour, int daily_min,
                          int retry_interval_seconds, int max_attempts,
                          char today_date[16], int *out_is_retry) {
    if (out_is_retry) *out_is_retry = 0;
    if (!state || now_epoch < 0 || daily_hour < 0 || daily_hour > 23 ||
        daily_min < 0 || daily_min > 59 || retry_interval_seconds < 0 ||
        max_attempts < 1) {
        return 0;
    }
    char today[16];
    format_today_date(now_epoch, today);
    if (today_date) {
        memcpy(today_date, today, 16);
    }
    if (today[0] == '\0') return 0;
    /* Non-decreasing high-water mark: suppress today and any earlier date
       (e.g. after a clock rollback) once a report has been sent. */
    if (state->last_report_date[0] != '\0' &&
        strcmp(today, state->last_report_date) <= 0) {
        return 0;
    }
    int hh = 0, mm = 0;
    if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0) return 0;
    if (strcmp(state->pending_report_date, today) == 0) {
        if (state->report_fail_count >= max_attempts) return 0;
        if (state->report_last_attempt_epoch > 0) {
            int64_t elapsed = now_epoch - state->report_last_attempt_epoch;
            if (elapsed < retry_interval_seconds) return 0;
        }
        if (out_is_retry) *out_is_retry = 1;
        return 1;
    }
    if (hh * 60 + mm < daily_hour * 60 + daily_min) return 0;
    return 1;
}

static int write_all_fd(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

#define REPORT_PREP_MAGIC 0x4d545250u
#define REPORT_PHASE_NONE 0
#define REPORT_PHASE_PREP 1
#define REPORT_PHASE_SEND 2
#define REPORT_PHASE_FINALIZE 3
#define REPORT_FINALIZE_MAGIC 0x4d545246u
#define REPORT_MODE_REPORT 0
#define REPORT_MODE_RECONCILE 1
#define REPORT_FINALIZE_SENT 0
#define REPORT_FINALIZE_SEND_FAILED 1
#define REPORT_FINALIZE_PREP_FAILED 2
#define REPORT_FINALIZE_SKIPPED 3

typedef struct {
    uint32_t magic;
    int32_t rc;
    int32_t has_data;
    int32_t archived;
    uint32_t text_len;
    int32_t mode;
    int32_t already_sent;
    int32_t not_due;
    int32_t reconcile_incomplete;
    int32_t lock_failed;
    int32_t lock_held;
    int32_t state_save_failed;
    int32_t pending_unconfirmed;
    int32_t attempt_num;
    int64_t attempt_ts;
    char pending_date[16];
    int32_t has_state;
    report_meta_t meta;
    storage_state_t state;
    int64_t now_epoch;
    char today_date[16];
    char archive_path[STORAGE_PATH_MAX];
    char error[CONFIG_STR_MAX];
    char state_error[CONFIG_STR_MAX];
} report_prep_msg_t;

typedef struct {
    pid_t pid;
    int fd;
    int control_fd;
    report_prep_msg_t msg;
    size_t header_got;
    char *text;
    size_t text_got;
    size_t text_need;
    int have_header;
    int done_reading;
    int failed;
    int exited;
    int status;
} report_prep_t;

typedef struct {
    uint32_t magic;
    int32_t stage; /* 1 = durable proof/state ready, 2 = final result */
    int32_t outcome;
    int32_t success_sent;
    int32_t skipped;
    int32_t proof_failed;
    int32_t state_save_failed;
    int32_t state_dirty;
    int32_t has_state;
    storage_state_t state;
    char error[CONFIG_STR_MAX];
    char detail[CONFIG_STR_MAX];
} report_finalize_msg_t;

typedef struct {
    pid_t pid;
    int fd;
    report_finalize_msg_t msg;
    size_t got;
    int done;
    int failed;
    int exited;
    int status;
    int proof_ready;
    report_finalize_msg_t proof_msg;
    int persist_failed;
    int persist_reported;
    char persist_detail[CONFIG_STR_MAX];
    int attempt_num;
    int64_t attempt_ts;
    int launch_pending;
    int32_t outcome;
    int64_t now_epoch;
    char today_date[16];
    char archive_path[STORAGE_PATH_MAX];
    char reason[CONFIG_STR_MAX];
    storage_state_t state;
} report_finalize_t;

/* Atomic write relative to a validated storage root or subdirectory dirfd.
 * A final symlink entry is replaced by renameat (the symlink target is never
 * followed/truncated). */
static int storage_write_atomic_in(const char *storage_dir,
                                   const char *subdir, const char *name,
                                   const char *data, size_t len,
                                   char *path_out, size_t path_sz,
                                   char *errbuf, size_t errbuf_sz) {
    char errdetail[256];
    if (storage_ensure_dirs(storage_dir, errdetail, sizeof(errdetail)) !=
        STORAGE_OK) {
        snprintf(errbuf, errbuf_sz, "%s", errdetail);
        return STORAGE_ERR_IO;
    }
    int rootfd = storage_open_root(storage_dir);
    if (rootfd < 0) {
        snprintf(errbuf, errbuf_sz, "%.200s: %.200s", storage_dir,
                 strerror(errno));
        return STORAGE_ERR_IO;
    }
    int rfd = rootfd;
    if (subdir) {
        rfd = openat(rootfd, subdir,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int saved = errno;
        close(rootfd);
        if (rfd < 0) {
            snprintf(errbuf, errbuf_sz, "%.200s/%s: %.200s", storage_dir,
                     subdir, strerror(saved));
            return STORAGE_ERR_IO;
        }
    }
    struct stat st;
    if (fstat(rfd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        close(rfd);
        snprintf(errbuf, errbuf_sz, "%.200s: not a directory", storage_dir);
        return STORAGE_ERR_IO;
    }
    static unsigned long seq = 0;
    char tmp[256];
    int fd = -1;
    const char *forced = getenv("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME");
    for (int attempt = 0; attempt < 128; attempt++) {
        if (attempt == 0 && forced && forced[0] != '\0') {
            if (snprintf(tmp, sizeof(tmp), "%s", forced) >=
                (int)sizeof(tmp)) {
                close(rfd);
                snprintf(errbuf, errbuf_sz, "temporary name too long");
                return STORAGE_ERR_INVALID;
            }
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int tn = snprintf(tmp, sizeof(tmp), ".tmp-%s-%ld-%lu-%ld-%d",
                              name, (long)getpid(), ++seq,
                              (long)ts.tv_nsec, attempt);
            if (tn < 0 || (size_t)tn >= sizeof(tmp)) {
                close(rfd);
                snprintf(errbuf, errbuf_sz, "temporary name too long");
                return STORAGE_ERR_INVALID;
            }
        }
        fd = openat(rfd, tmp,
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                    0600);
        if (fd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (fd < 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        close(rfd);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    if (write_all_fd(fd, data, len) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        rc = STORAGE_ERR_IO;
    } else if (fsync(fd) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        rc = STORAGE_ERR_IO;
    }
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK && renameat(rfd, tmp, rfd, name) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) {
        (void)unlinkat(rfd, tmp, 0);
        close(rfd);
        return rc;
    }
    int frc = fsync(rfd);
    int saved = errno;
    close(rfd);
    if (frc != 0 && saved != EINVAL && saved != EROFS && saved != EBADF) {
        return STORAGE_ERR_IO;
    }
    if (path_out && path_sz > 0) {
        int n = snprintf(path_out, path_sz, "%s/%s%s%s", storage_dir,
                         subdir ? subdir : "", subdir ? "/" : "", name);
        if (n < 0 || (size_t)n >= path_sz) {
            snprintf(errbuf, errbuf_sz, "output path too long");
            return STORAGE_ERR_INVALID;
        }
    }
    return STORAGE_OK;
}

static int reports_dir_write_atomic(const char *storage_dir,
                                    const char *name, const char *data,
                                    size_t len, char *path_out, size_t path_sz,
                                    char *errbuf, size_t errbuf_sz) {
    return storage_write_atomic_in(storage_dir, "reports", name, data, len,
                                   path_out, path_sz, errbuf, errbuf_sz);
}

static int report_archive_write(const char *storage_dir, int64_t now_epoch,
                                const char *text, char *path_out,
                                size_t path_sz, char *errbuf,
                                size_t errbuf_sz) {
    char date8[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, date8);
    int hh = 0, mm = 0;
    if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0 ||
        !util_date_valid(date8)) {
        snprintf(errbuf, errbuf_sz, "invalid local time");
        return STORAGE_ERR_INVALID;
    }
    char name[128];
    snprintf(name, sizeof(name), "report-%s-%02d%02d.txt", date8, hh, mm);
    return reports_dir_write_atomic(storage_dir, name, text, strlen(text),
                                    path_out, path_sz, errbuf, errbuf_sz);
}

static int report_event_ret(const config_t *cfg, i18n_lang_t lang,
                            int64_t now_epoch, const char *type,
                            const char *level, const char *message_key,
                            const char *reason) {
    if (!cfg->storage_enabled) return STORAGE_OK;
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    if (reason) {
        extra.has_reason = 1;
        extra.reason = reason;
    }
    return storage_event_append(cfg->storage_dir, now_epoch, type, level,
                                i18n_get_for(lang, message_key), &extra);
}

static void report_event(const config_t *cfg, i18n_lang_t lang,
                         int64_t now_epoch, const char *type,
                         const char *level, const char *message_key,
                         const char *reason) {
    (void)report_event_ret(cfg, lang, now_epoch, type, level, message_key,
                           reason);
}

static void report_state_save_error_event(const config_t *cfg,
                                          i18n_lang_t lang,
                                          int64_t now_epoch,
                                          const char *detail) {
    if (!cfg->storage_enabled) return;
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.has_reason = 1;
    extra.reason = detail ? detail : "";
    (void)storage_event_append(cfg->storage_dir, now_epoch, "storage_error",
                               "error",
                               i18n_get_for(lang, "event.storage_error"),
                               &extra);
}

#define REPORT_RECEIPT_NAME "report.receipt"

static int storage_read_file_in(const char *storage_dir, const char *subdir,
                                const char *name, char *buf, size_t bufsz) {
    if (!storage_dir || !name || !buf || bufsz == 0) return -1;
    buf[0] = '\0';
    int rootfd = storage_open_root(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? 0 : -1;
    int rfd = rootfd;
    if (subdir) {
        rfd = openat(rootfd, subdir,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int re = errno;
        close(rootfd);
        if (rfd < 0) return re == ENOENT ? 0 : -1;
    }
    int fd = openat(rfd, name,
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int fe = errno;
    close(rfd);
    if (fd < 0) return fe == ENOENT ? 0 : -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    size_t total = 0;
    while (total + 1 < bufsz) {
        ssize_t r = read(fd, buf + total, bufsz - 1 - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    close(fd);
    buf[total] = '\0';
    return 1;
}

static int report_valid_dash_date(const char *s) {
    if (!s || strlen(s) != 10) return 0;
    if (s[4] != '-' || s[7] != '-') return 0;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        if (!isdigit((unsigned char)s[i])) return 0;
    }
    int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 +
            (s[3] - '0');
    int m = (s[5] - '0') * 10 + (s[6] - '0');
    int d = (s[8] - '0') * 10 + (s[9] - '0');
    if (y < 1 || m < 1 || m > 12 || d < 1) return 0;
    static const int mdays[12] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
    int dim = mdays[m - 1];
    if (m == 2) {
        int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
        if (leap) dim = 29;
    }
    return d <= dim;
}

/* Strict JSON token scanning for report_sent delivery records. Only a
 * complete top-level JSON object with valid field types/calendar dates is
 * accepted as delivery proof. */
static int json_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    *pp = p;
    return 0;
}

static int json_utf8_advance(const unsigned char *s, size_t *adv) {
    unsigned char c = s[0];
    if (c < 0x80) {
        *adv = 1;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        if (!s[1] || (s[1] & 0xC0) != 0x80) return 0;
        *adv = 2;
        return 1;
    }
    if (c == 0xE0) {
        if (!s[1] || !s[2] || s[1] < 0xA0 || s[1] > 0xBF ||
            (s[2] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
        if (!s[1] || !s[2] || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xED) {
        if (!s[1] || !s[2] || s[1] < 0x80 || s[1] > 0x9F ||
            (s[2] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xF0) {
        if (!s[1] || !s[2] || !s[3] || s[1] < 0x90 || s[1] > 0xBF ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c >= 0xF1 && c <= 0xF3) {
        if (!s[1] || !s[2] || !s[3] || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c == 0xF4) {
        if (!s[1] || !s[2] || !s[3] || s[1] < 0x80 || s[1] > 0x8F ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    return 0;
}

static int json_hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        unsigned d;
        if (c >= '0' && c <= '9') {
            d = (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (unsigned)(c - 'A' + 10);
        } else {
            return 0;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 1;
}

/* Parse a JSON string. When out is non-NULL the decoded ASCII bytes are
 * written (non-ASCII decoded escapes become '?', which fails date/hash/type
 * comparisons); overlong decoded values are rejected. With out==NULL the
 * string is fully validated only. */
static int json_parse_string(const char **pp, char *out, size_t outsz) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            if (out) {
                if (o >= outsz) return 0;
                out[o] = '\0';
            }
            *pp = p + 1;
            return 1;
        }
        if (c < 0x20) return 0;
        if (c == '\\') {
            p++;
            char esc = *p;
            if (!esc) return 0;
            char decoded = 0;
            if (esc == '"' || esc == '\\' || esc == '/') {
                decoded = esc;
                p++;
            } else if (esc == 'b') {
                decoded = '\b';
                p++;
            } else if (esc == 'f') {
                decoded = '\f';
                p++;
            } else if (esc == 'n') {
                decoded = '\n';
                p++;
            } else if (esc == 'r') {
                decoded = '\r';
                p++;
            } else if (esc == 't') {
                decoded = '\t';
                p++;
            } else if (esc == 'u') {
                unsigned cp = 0;
                if (!json_hex4(p + 1, &cp)) return 0;
                p += 5;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (p[0] != '\\' || p[1] != 'u') return 0;
                    unsigned lo = 0;
                    if (!json_hex4(p + 2, &lo) || lo < 0xDC00 ||
                        lo > 0xDFFF) {
                        return 0;
                    }
                    p += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return 0;
                }
                decoded = (cp >= 0x20 && cp < 0x7F) ? (char)cp : '?';
            } else {
                return 0;
            }
            if (out) {
                if (decoded == '\0') return 0;
                if (o + 1 >= outsz) return 0;
                out[o++] = decoded;
            }
            continue;
        }
        if (c >= 0x80) {
            size_t adv = 0;
            if (!json_utf8_advance((const unsigned char *)p, &adv)) return 0;
            if (out) {
                if (o + 1 >= outsz) return 0;
                out[o++] = '?';
            }
            p += adv;
            continue;
        }
        if (out) {
            if (o + 1 >= outsz) return 0;
            out[o++] = (char)c;
        }
        p++;
    }
    return 0;
}

static int json_parse_number(const char **pp, int want_int, int64_t *out_val) {
    const char *p = *pp;
    const char *start = p;
    int neg = 0;
    if (*p == '-') {
        neg = 1;
        p++;
    }
    if (*p == '0') {
        p++;
        if (*p >= '0' && *p <= '9') return 0;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return 0;
    }
    int is_int = 1;
    if (*p == '.') {
        is_int = 0;
        p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        is_int = 0;
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (want_int) {
        if (!is_int) return 0;
        size_t digits = (size_t)(p - start - (neg ? 1 : 0));
        if (digits > 18) return 0;
        int64_t v = 0;
        for (const char *q = start + (neg ? 1 : 0); q < p; q++) {
            v = v * 10 + (*q - '0');
        }
        if (neg) v = -v;
        if (out_val) *out_val = v;
    }
    *pp = p;
    return 1;
}

static int json_skip_value(const char **pp, int depth) {
    if (depth > 16) return 0;
    json_skip_ws(pp);
    const char *p = *pp;
    if (*p == '"') return json_parse_string(pp, NULL, 0);
    if (*p == '{') {
        p++;
        *pp = p;
        json_skip_ws(pp);
        if (**pp == '}') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            json_skip_ws(pp);
            if (!json_parse_string(pp, NULL, 0)) return 0;
            json_skip_ws(pp);
            if (**pp != ':') return 0;
            (*pp)++;
            if (!json_skip_value(pp, depth + 1)) return 0;
            json_skip_ws(pp);
            if (**pp == ',') {
                (*pp)++;
                continue;
            }
            if (**pp == '}') {
                (*pp)++;
                return 1;
            }
            return 0;
        }
    }
    if (*p == '[') {
        p++;
        *pp = p;
        json_skip_ws(pp);
        if (**pp == ']') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            if (!json_skip_value(pp, depth + 1)) return 0;
            json_skip_ws(pp);
            if (**pp == ',') {
                (*pp)++;
                continue;
            }
            if (**pp == ']') {
                (*pp)++;
                return 1;
            }
            return 0;
        }
    }
    if (strncmp(p, "true", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (strncmp(p, "false", 5) == 0) {
        *pp = p + 5;
        return 1;
    }
    if (strncmp(p, "null", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        return json_parse_number(pp, 0, NULL);
    }
    return 0;
}

/* Return 1 if line is a complete, valid top-level report_sent JSON object;
 * date_out receives report_date (or legacy local date of integer ts). */
static int report_parse_sent_line(const char *line, char date_out[16]) {
    const char *p = line;
    json_skip_ws(&p);
    if (*p != '{') return 0;
    p++;
    int has_type = 0, has_ts = 0, has_time = 0, has_level = 0,
        has_message = 0, has_rd = 0;
    int64_t ts = 0;
    char typebuf[64], datebuf[16];
    json_skip_ws(&p);
    if (*p == '}') {
        p++;
    } else {
        for (;;) {
            json_skip_ws(&p);
            char key[64];
            if (!json_parse_string(&p, key, sizeof(key))) return 0;
            json_skip_ws(&p);
            if (*p != ':') return 0;
            p++;
            json_skip_ws(&p);
            if (strcmp(key, "type") == 0) {
                if (has_type) return 0;
                if (!json_parse_string(&p, typebuf, sizeof(typebuf))) {
                    return 0;
                }
                has_type = 1;
            } else if (strcmp(key, "ts") == 0) {
                if (has_ts) return 0;
                if (!json_parse_number(&p, 1, &ts)) return 0;
                has_ts = 1;
            } else if (strcmp(key, "time") == 0 ||
                       strcmp(key, "level") == 0 ||
                       strcmp(key, "message") == 0) {
                int *flag = strcmp(key, "time") == 0
                                ? &has_time
                                : (strcmp(key, "level") == 0 ? &has_level
                                                             : &has_message);
                if (*flag) return 0;
                if (!json_parse_string(&p, NULL, 0)) return 0;
                *flag = 1;
            } else if (strcmp(key, "report_date") == 0) {
                if (has_rd) return 0;
                if (!json_parse_string(&p, datebuf, sizeof(datebuf))) {
                    return 0;
                }
                if (!report_valid_dash_date(datebuf)) return 0;
                has_rd = 1;
            } else {
                if (!json_skip_value(&p, 1)) return 0;
            }
            json_skip_ws(&p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == '}') {
                p++;
                break;
            }
            return 0;
        }
    }
    json_skip_ws(&p);
    if (*p != '\0') return 0;
    if (!has_type || !has_ts || !has_time || !has_level || !has_message) {
        return 0;
    }
    if (strcmp(typebuf, "report_sent") != 0) return 0;
    if (ts < 0) return 0;
    if (has_rd) {
        snprintf(date_out, 16, "%s", datebuf);
    } else {
        char date8[STORAGE_DATE_LEN];
        util_format_local_date(ts, date8);
        if (strlen(date8) != 8) return 0;
        snprintf(date_out, 16, "%.4s-%.2s-%.2s", date8, date8 + 4,
                 date8 + 6);
        if (!report_valid_dash_date(date_out)) return 0;
    }
    return 1;
}

static int report_receipt_read_date(const config_t *cfg, char date[16]) {
    date[0] = '\0';
    if (!cfg || !cfg->storage_enabled) return 0;
    char buf[STORAGE_PATH_MAX + 256];
    int r = storage_read_file_in(cfg->storage_dir, NULL,
                                 REPORT_RECEIPT_NAME, buf, sizeof(buf));
    if (r <= 0) return r;
    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "date=", 5) == 0 &&
            report_valid_dash_date(line + 5)) {
            snprintf(date, 16, "%s", line + 5);
            return 1;
        }
        if (!nl) break;
        line = nl + 1;
    }
    return 0;
}

static int report_receipt_write(const config_t *cfg, const char *today_date,
                                int64_t now_epoch, const char *archive_path,
                                char *errbuf, size_t errbuf_sz) {
    char content[STORAGE_PATH_MAX + 128];
    int n = snprintf(content, sizeof(content),
                     "date=%s\nts=%lld\narchive=%s\n", today_date,
                     (long long)now_epoch,
                     archive_path ? archive_path : "");
    if (n < 0 || (size_t)n >= sizeof(content)) {
        snprintf(errbuf, errbuf_sz, "receipt content too long");
        return STORAGE_ERR_INVALID;
    }
    {
        const char *bdir = getenv("MTRTOOL_TEST_RECEIPT_BARRIER");
        if (bdir && *bdir) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", bdir);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (bfd >= 0) close(bfd);
            }
        }
        const char *dms = getenv("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        long ms = dms && *dms ? strtol(dms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
    return storage_write_atomic_in(cfg->storage_dir, NULL,
                                   REPORT_RECEIPT_NAME, content, (size_t)n,
                                   NULL, 0, errbuf, errbuf_sz);
}

#define REPORT_PENDING_NAME "report.pending"

typedef struct {
    char date[16];
    int attempt;
    int64_t attempt_ts;
    char status[16]; /* attempt | failed | delivered */
} report_pending_t;

/* Return 1 valid pending record, 0 absent, -1 unreadable/malformed (callers
 * treat errors conservatively as an unconfirmed attempt). */
static int report_pending_read(const config_t *cfg, report_pending_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!cfg || !cfg->storage_enabled) return 0;
    char buf[STORAGE_PATH_MAX + 256];
    int r = storage_read_file_in(cfg->storage_dir, NULL, REPORT_PENDING_NAME,
                                 buf, sizeof(buf));
    if (r == 0) return 0;
    if (r < 0) return -1;
    char date[16] = "", status[16] = "";
    int attempt = 0;
    int64_t ats = -1;
    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        size_t ll = strlen(line);
        while (ll > 0 && line[ll - 1] == '\r') line[--ll] = '\0';
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            const char *key = line;
            const char *val = eq + 1;
            if (strcmp(key, "date") == 0) {
                snprintf(date, sizeof(date), "%s", val);
            } else if (strcmp(key, "status") == 0) {
                snprintf(status, sizeof(status), "%s", val);
            } else if (strcmp(key, "attempt") == 0) {
                char *end = NULL;
                errno = 0;
                long v = strtol(val, &end, 10);
                if (errno == 0 && end != val && *end == '\0' && v >= 1 &&
                    v <= 1000000) {
                    attempt = (int)v;
                }
            } else if (strcmp(key, "attempt_ts") == 0) {
                char *end = NULL;
                errno = 0;
                long long v = strtoll(val, &end, 10);
                if (errno == 0 && end != val && *end == '\0' && v >= 0) {
                    ats = (int64_t)v;
                }
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
    if (!report_valid_dash_date(date) || attempt < 1 || ats < 0 ||
        (strcmp(status, "attempt") != 0 &&
         strcmp(status, "failed") != 0 &&
         strcmp(status, "delivered") != 0)) {
        return -1;
    }
    snprintf(out->date, sizeof(out->date), "%s", date);
    out->attempt = attempt;
    out->attempt_ts = ats;
    snprintf(out->status, sizeof(out->status), "%s", status);
    return 1;
}

static int report_pending_write_raw(const config_t *cfg, const char *date,
                                    int64_t attempt_ts, int attempt,
                                    const char *status, char *errbuf,
                                    size_t errbuf_sz) {
    if (!cfg || !date || !status) return STORAGE_ERR_INVALID;
    char content[256];
    int n = snprintf(content, sizeof(content),
                     "date=%s\nattempt_ts=%lld\nattempt=%d\nstatus=%s\n",
                     date, (long long)attempt_ts, attempt, status);
    if (n < 0 || (size_t)n >= sizeof(content)) {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "pending too long");
        return STORAGE_ERR_INVALID;
    }
    return storage_write_atomic_in(cfg->storage_dir, NULL, REPORT_PENDING_NAME,
                                   content, (size_t)n, NULL, 0, errbuf,
                                   errbuf_sz);
}

static int report_pending_update_status(const config_t *cfg,
                                        const char *fallback_date,
                                        int64_t fallback_ts,
                                        int fallback_attempt,
                                        const char *status, char *errbuf,
                                        size_t errbuf_sz) {
    report_pending_t p;
    int r = report_pending_read(cfg, &p);
    if (r == 1) {
        return report_pending_write_raw(cfg, p.date, p.attempt_ts, p.attempt,
                                        status, errbuf, errbuf_sz);
    }
    if (fallback_date && report_valid_dash_date(fallback_date) &&
        fallback_attempt >= 1 && fallback_ts >= 0) {
        return report_pending_write_raw(cfg, fallback_date, fallback_ts,
                                        fallback_attempt, status, errbuf,
                                        errbuf_sz);
    }
    if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "pending invalid");
    return STORAGE_ERR_INVALID;
}

static int report_pending_clear(const config_t *cfg) {
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = STORAGE_OK;
    if (unlinkat(rootfd, REPORT_PENDING_NAME, 0) != 0 && errno != ENOENT) {
        rc = STORAGE_ERR_IO;
    } else {
        (void)fsync(rootfd);
    }
    close(rootfd);
    return rc;
}

typedef struct {
    char best[16];
} report_sent_scan_t;

static int report_sent_scan_cb(const char *line, void *user) {
    report_sent_scan_t *sc = (report_sent_scan_t *)user;
    if (!line) return 0;
    char dash[16];
    if (!report_parse_sent_line(line, dash)) return 0;
    if (strcmp(dash, sc->best) > 0) {
        snprintf(sc->best, sizeof(sc->best), "%s", dash);
    }
    return 0;
}

static int report_save_state_checked(const config_t *cfg, i18n_lang_t lang,
                                     int64_t now_epoch,
                                     const storage_state_t *state,
                                     char *detail, size_t detail_sz);

/*
 * Reconcile delivery proof (receipt file + report_sent events) into state
 * under report.lock. Sets state->last_report_date to the newest proven sent
 * date and attempts to persist it; a failed save is reported through
 * *out_save_failed but the in-memory watermark is still updated so the
 * caller never resends a delivered report.
 */
static void report_reconcile_locked(const config_t *cfg, i18n_lang_t lang,
                                    storage_state_t *state, int64_t now_epoch,
                                    int *out_save_failed, char *detail,
                                    size_t detail_sz, int *out_incomplete) {
    if (out_save_failed) *out_save_failed = 0;
    if (out_incomplete) *out_incomplete = 0;
    if (detail && detail_sz) detail[0] = '\0';
    if (!cfg || !state) return;
    report_sent_scan_t sc;
    memset(&sc, 0, sizeof(sc));
    int incomplete = 0;
    int rr = report_receipt_read_date(cfg, sc.best);
    if (rr < 0) {
        incomplete = 1;
        if (cfg->storage_enabled) {
            report_state_save_error_event(cfg, lang, now_epoch,
                                          "receipt read: failed");
        }
    }
    if (cfg->storage_enabled) {
        int scan_days = cfg->event_retention_days > 0
                            ? cfg->event_retention_days
                            : 30;
        if (scan_days > 366) scan_days = 366;
        int64_t start = now_epoch - (int64_t)scan_days * 86400;
        if (start < 0) start = 0;
        storage_read_stats_t est;
        storage_read_stats_reset(&est);
        int erc = storage_read_event_lines(cfg->storage_dir, start,
                                           now_epoch + 86400,
                                           report_sent_scan_cb, &sc, &est);
        if (erc != STORAGE_OK) {
            incomplete = 1;
            report_state_save_error_event(cfg, lang, now_epoch,
                                          "event log scan incomplete");
        }
    }
    if (out_incomplete) *out_incomplete = incomplete;
    if (sc.best[0] == '\0') return;
    if (state->last_report_date[0] != '\0' &&
        strcmp(sc.best, state->last_report_date) <= 0) {
        return;
    }
    snprintf(state->last_report_date, sizeof(state->last_report_date), "%s",
             sc.best);
    if (state->pending_report_date[0] != '\0' &&
        strcmp(state->pending_report_date, sc.best) <= 0) {
        state->pending_report_date[0] = '\0';
        state->report_fail_count = 0;
        state->report_last_attempt_epoch = 0;
    }
    char det[64];
    if (report_save_state_checked(cfg, lang, now_epoch, state, det,
                                  sizeof(det)) != STORAGE_OK) {
        if (out_save_failed) *out_save_failed = 1;
        if (detail && detail_sz) snprintf(detail, detail_sz, "%s", det);
    }
}

static void report_state_mark_sent(storage_state_t *state,
                                   const char *today_date) {
    /* Never move the sent-date watermark backwards. */
    if (state->last_report_date[0] == '\0' ||
        strcmp(today_date, state->last_report_date) > 0) {
        snprintf(state->last_report_date, sizeof(state->last_report_date),
                 "%s", today_date);
    }
    state->pending_report_date[0] = '\0';
    state->report_fail_count = 0;
    state->report_last_attempt_epoch = 0;
}

static void report_state_mark_failed(storage_state_t *state,
                                     const char *today_date,
                                     int64_t now_epoch) {
    if (strcmp(state->pending_report_date, today_date) != 0) {
        state->report_fail_count = 0;
    }
    snprintf(state->pending_report_date, sizeof(state->pending_report_date),
             "%s", today_date);
    if (state->report_fail_count < 1000000) state->report_fail_count++;
    state->report_last_attempt_epoch = now_epoch;
}

/* Save state and record an explicit storage_error event on failure. */
static int report_save_state_checked(const config_t *cfg, i18n_lang_t lang,
                                     int64_t now_epoch,
                                     const storage_state_t *state,
                                     char *detail, size_t detail_sz) {
    int rc = storage_state_save(cfg->storage_dir, state);
    if (rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "%s", storage_strerror(rc));
        report_state_save_error_event(cfg, lang, now_epoch, detail);
    }
    return rc;
}

/* Test-only signal: confirms finalize reached the point after receipt/state
 * were persisted (success) or before the failure event append. */
static void report_finalize_test_barrier(void) {
    const char *dir = getenv("MTRTOOL_TEST_FINALIZE_BARRIER");
    if (!dir || dir[0] == '\0') return;
    char path[STORAGE_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/ready", dir);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) close(fd);
}

/* Append the report_sent event (last, after durable receipt/state proof). */
static int report_delivery_event(const config_t *cfg, i18n_lang_t lang,
                                 int64_t now_epoch, const char *today_date,
                                 char *detail, size_t detail_sz) {
    if (!cfg->storage_enabled) return STORAGE_OK;
    storage_event_extra_t evx;
    memset(&evx, 0, sizeof(evx));
    evx.has_report_date = 1;
    evx.report_date = today_date;
    int ev_rc = storage_event_append(cfg->storage_dir, now_epoch,
                                     "report_sent", "info",
                                     i18n_get_for(lang, "event.report_sent"),
                                     &evx);
    if (ev_rc != STORAGE_OK && detail && detail_sz) {
        snprintf(detail, detail_sz, "report_sent event: %s",
                 storage_strerror(ev_rc));
    }
    return ev_rc;
}

/* Durable delivery proof step: receipt -> state watermark, without any
 * potentially blocking event append. Returns codes/errors for diagnostics. */
static void report_persist_delivery_proof_raw(
    const config_t *cfg, int64_t now_epoch, const char *today_date,
    const char *archive_path, storage_state_t *state, int *out_rec_rc,
    char *rec_detail, size_t rec_detail_sz, int *out_sav_rc,
    char *state_detail, size_t state_detail_sz) {
    if (rec_detail && rec_detail_sz) rec_detail[0] = '\0';
    if (state_detail && state_detail_sz) state_detail[0] = '\0';
    int rec_rc = report_receipt_write(cfg, today_date, now_epoch, archive_path,
                                      rec_detail, rec_detail_sz);
    report_state_mark_sent(state, today_date);
    int sav_rc = storage_state_save(cfg->storage_dir, state);
    if (sav_rc != STORAGE_OK && state_detail && state_detail_sz) {
        snprintf(state_detail, state_detail_sz, "%s",
                 storage_strerror(sav_rc));
    }
    if (out_rec_rc) *out_rec_rc = rec_rc;
    if (out_sav_rc) *out_sav_rc = sav_rc;
}

static void report_finalize_detail(int rec_rc, const char *rec_err,
                                   int sav_rc, const char *state_err,
                                   int ev_rc, const char *ev_detail,
                                   char *detail, size_t detail_sz) {
    if (!detail || detail_sz == 0) return;
    detail[0] = '\0';
    if (sav_rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "%s",
                 state_err && state_err[0] ? state_err
                                           : storage_strerror(sav_rc));
    } else if (rec_rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "receipt: %.200s",
                 rec_err && rec_err[0] ? rec_err
                                       : storage_strerror(rec_rc));
    } else if (ev_rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "%s",
                 ev_detail && ev_detail[0] ? ev_detail
                                           : storage_strerror(ev_rc));
    }
}

/* Sync report path: receipt -> state -> report_sent, then diagnostic events.
 * (The async finalize child uses the split raw proof helper + stage protocol.) */
static int report_deliver_and_persist(const config_t *cfg, i18n_lang_t lang,
                                      int64_t now_epoch,
                                      const char *today_date,
                                      const char *archive_path,
                                      storage_state_t *state, int barrier,
                                      char *detail, size_t detail_sz,
                                      int *out_state_save_failed,
                                      int *out_proof_persisted) {
    if (detail && detail_sz) detail[0] = '\0';
    if (out_state_save_failed) *out_state_save_failed = 0;
    if (out_proof_persisted) *out_proof_persisted = 0;
    char rec_err[CONFIG_STR_MAX], state_err[64];
    int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
    report_persist_delivery_proof_raw(cfg, now_epoch, today_date,
                                      archive_path, state, &rec_rc, rec_err,
                                      sizeof(rec_err), &sav_rc, state_err,
                                      sizeof(state_err));
    if (barrier) report_finalize_test_barrier();
    char ev_detail[CONFIG_STR_MAX];
    ev_detail[0] = '\0';
    int ev_rc = report_delivery_event(cfg, lang, now_epoch, today_date,
                                      ev_detail, sizeof(ev_detail));
    int proof_ok = (rec_rc == STORAGE_OK || ev_rc == STORAGE_OK);
    int ssf = (sav_rc != STORAGE_OK || !proof_ok) ? 1 : 0;
    report_finalize_detail(rec_rc, rec_err, sav_rc, state_err, ev_rc,
                           ev_detail, detail, detail_sz);
    if (rec_rc != STORAGE_OK || ev_rc != STORAGE_OK ||
        sav_rc != STORAGE_OK) {
        char errtmp[CONFIG_STR_MAX];
        snprintf(errtmp, sizeof(errtmp), "%s",
                 detail && detail[0] ? detail
                                     : "delivery proof event write failed");
        report_state_save_error_event(cfg, lang, now_epoch, errtmp);
    }
    if (out_state_save_failed) *out_state_save_failed = ssf;
    if (out_proof_persisted) {
        *out_proof_persisted = (rec_rc == STORAGE_OK || sav_rc == STORAGE_OK);
    }
    return ssf ? STORAGE_ERR_IO : STORAGE_OK;
}

static void report_sync_pending_finish(const config_t *cfg,
                                       const char *today_date, int64_t ts,
                                       int attempt, int state_saved) {
    if (state_saved) {
        (void)report_pending_clear(cfg);
    } else {
        char perr[64];
        (void)report_pending_update_status(
            cfg, today_date, ts, attempt > 0 ? attempt : 1, "failed", perr,
            sizeof(perr));
    }
}

static void report_fill_result_common(report_attempt_result_t *res,
                                      int64_t now_epoch) {
    memset(res, 0, sizeof(*res));
    res->now_epoch = now_epoch;
    res->window_end = now_epoch;
    res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
    if (res->window_start < 0) res->window_start = 0;
    format_today_date(now_epoch, res->today_date);
    res->attempted = 1;
}

/*
 * Core attempt logic; caller must hold report.lock and pass fresh state.
 * use_async starts the Feishu send asynchronously (in_flight=1) and leaves
 * state update/event emission for report_async_poll().
 */
static int report_core_begin(const config_t *cfg, i18n_lang_t lang,
                             int64_t now_epoch, storage_state_t *state,
                             int manual, int use_async,
                             report_attempt_result_t *res,
                             report_async_t *ctx) {
    (void)manual;
    report_fill_result_common(res, now_epoch);
    int attempt_num =
        (strcmp(state->pending_report_date, res->today_date) == 0)
            ? state->report_fail_count + 1
            : 1;
    if (attempt_num < 1) attempt_num = 1;
    int64_t attempt_ts = now_epoch;
    char *text = NULL;
    int rc = report_generate(cfg, lang, now_epoch,
                             REPORT_DEFAULT_WINDOW_SECONDS, &text, &res->meta);
    if (rc != STORAGE_OK || !text) {
        snprintf(res->error, sizeof(res->error), "%s", storage_strerror(rc));
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", res->error);
        report_state_mark_failed(state, res->today_date, now_epoch);
        char detail[64];
        detail[0] = '\0';
        int saved_ok = report_save_state_checked(cfg, lang, now_epoch, state,
                                                 detail, sizeof(detail)) ==
                       STORAGE_OK;
        if (!saved_ok) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s", detail);
        }
        report_sync_pending_finish(cfg, res->today_date, attempt_ts,
                                   attempt_num, saved_ok);
        free(text);
        return rc != STORAGE_OK ? rc : STORAGE_ERR_IO;
    }
    res->window_start = res->meta.window_start;
    res->window_end = res->meta.window_end;
    if (!res->meta.has_data) {
        /* No data: skip without marking the date as sent so a restart/later
           catch-up can still send once data exists. */
        report_event(cfg, lang, now_epoch, "report_skipped", "info",
                     "event.report_skipped", NULL);
        res->no_data = 1;
        free(text);
        return STORAGE_OK;
    }

    char arch_err[CONFIG_STR_MAX];
    arch_err[0] = '\0';
    if (report_archive_write(cfg->storage_dir, now_epoch, text,
                             res->archive_path, sizeof(res->archive_path),
                             arch_err, sizeof(arch_err)) != STORAGE_OK) {
        res->archived = 0;
        snprintf(res->error, sizeof(res->error), "%s", arch_err);
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", res->error);
        report_state_mark_failed(state, res->today_date, now_epoch);
        char detail[64];
        detail[0] = '\0';
        int saved_ok = report_save_state_checked(cfg, lang, now_epoch, state,
                                                 detail, sizeof(detail)) ==
                       STORAGE_OK;
        if (!saved_ok) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s", detail);
        }
        report_sync_pending_finish(cfg, res->today_date, attempt_ts,
                                   attempt_num, saved_ok);
        free(text);
        return STORAGE_OK;
    }
    res->archived = 1;

    /* Persist durable pending send intent before contacting Feishu; without
       it storage failure after confirmation could permit a duplicate resend. */
    {
        char perr[CONFIG_STR_MAX];
        perr[0] = '\0';
        if (report_pending_write_raw(cfg, res->today_date, attempt_ts,
                                     attempt_num, "attempt", perr,
                                     sizeof(perr)) != STORAGE_OK) {
            res->sent = 0;
            snprintf(res->error, sizeof(res->error),
                     "cannot persist report attempt intent: %.400s",
                     perr[0] ? perr : "storage error");
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            report_state_mark_failed(state, res->today_date, now_epoch);
            char detail[64];
            detail[0] = '\0';
            int saved_ok = report_save_state_checked(
                               cfg, lang, now_epoch, state, detail,
                               sizeof(detail)) == STORAGE_OK;
            if (!saved_ok) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         detail);
            }
            report_sync_pending_finish(cfg, res->today_date, attempt_ts,
                                       attempt_num, saved_ok);
            free(text);
            return STORAGE_OK;
        }
    }

    char send_err[CONFIG_STR_MAX];
    send_err[0] = '\0';
    if (use_async) {
        int src = feishu_send_text_async(cfg, text, send_err,
                                         sizeof(send_err));
        free(text);
        if (src == MTRTOOL_OK) {
            res->in_flight = 1;
            if (ctx) {
                ctx->state = *state;
                ctx->now_epoch = now_epoch;
                snprintf(ctx->today_date, sizeof(ctx->today_date), "%s",
                         res->today_date);
                snprintf(ctx->archive_path, sizeof(ctx->archive_path), "%s",
                         res->archive_path);
            }
            return STORAGE_OK;
        }
        res->sent = 0;
        snprintf(res->error, sizeof(res->error), "%s",
                 send_err[0] ? send_err
                             : mtrtool_status_str((mtrtool_status_t)src));
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", res->error);
        report_state_mark_failed(state, res->today_date, now_epoch);
        char detail[64];
        detail[0] = '\0';
        int saved_ok = report_save_state_checked(cfg, lang, now_epoch, state,
                                                 detail, sizeof(detail)) ==
                       STORAGE_OK;
        if (!saved_ok) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s", detail);
        }
        report_sync_pending_finish(cfg, res->today_date, attempt_ts,
                                   attempt_num, saved_ok);
        return STORAGE_OK;
    }

    int src = feishu_send_text(cfg, text, send_err, sizeof(send_err));
    free(text);
    if (src == MTRTOOL_OK) {
        res->sent = 1;
        char pdet[64];
        pdet[0] = '\0';
        (void)report_pending_update_status(cfg, res->today_date, attempt_ts,
                                           attempt_num, "delivered", pdet,
                                           sizeof(pdet));
        char detail[CONFIG_STR_MAX];
        detail[0] = '\0';
        int ssf = 0;
        int proof_persisted = 0;
        int drc = report_deliver_and_persist(
            cfg, lang, now_epoch, res->today_date, res->archive_path, state,
            0, detail, sizeof(detail), &ssf, &proof_persisted);
        if (proof_persisted) (void)report_pending_clear(cfg);
        if (drc != STORAGE_OK || ssf) {
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error), "%s", detail);
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     detail);
        }
        return STORAGE_OK;
    }
    res->sent = 0;
    snprintf(res->error, sizeof(res->error), "%s",
             send_err[0] ? send_err : mtrtool_status_str((mtrtool_status_t)src));
    report_event(cfg, lang, now_epoch, "report_failed", "error",
                 "event.report_failed", res->error);
    report_state_mark_failed(state, res->today_date, now_epoch);
    char detail[64];
    detail[0] = '\0';
    int saved_ok = report_save_state_checked(cfg, lang, now_epoch, state,
                                             detail, sizeof(detail)) ==
                   STORAGE_OK;
    if (!saved_ok) {
        res->state_save_failed = 1;
        snprintf(res->state_error, sizeof(res->state_error), "%s", detail);
    }
    report_sync_pending_finish(cfg, res->today_date, attempt_ts, attempt_num,
                               saved_ok);
    return STORAGE_OK;
}

static void report_release_lock(report_async_t *ctx) {
    if (!ctx) return;
    if (ctx->lock_holder_fd >= 0) {
        close(ctx->lock_holder_fd);
        ctx->lock_holder_fd = -1;
    }
    if (ctx->lock_holder_pid > 0) {
        int st = 0;
        pid_t r = 0;
        for (int i = 0; i < 50; i++) {
            r = waitpid(ctx->lock_holder_pid, &st, WNOHANG);
            if (r == ctx->lock_holder_pid || (r < 0 && errno == ECHILD)) {
                ctx->lock_holder_pid = 0;
                break;
            }
            usleep(1000);
        }
        if (ctx->lock_holder_pid > 0) {
            kill(ctx->lock_holder_pid, SIGKILL);
            do {
                r = waitpid(ctx->lock_holder_pid, &st, 0);
            } while (r < 0 && errno == EINTR);
            ctx->lock_holder_pid = 0;
        }
    }
    if (ctx->lock_sock >= 0) {
        close(ctx->lock_sock);
        ctx->lock_sock = -1;
    }
    if (ctx->lock_fd >= 0) {
        close(ctx->lock_fd);
        ctx->lock_fd = -1;
    }
    if (ctx->lock_held) {
        ctx->lock_held = 0;
    }
    if (ctx->lock.fd >= 0) storage_lock_release(&ctx->lock);
}

/* Transfer a locked report.lock fd to the daemon main process so child death
 * (including SIGTERM from a control-group stop) cannot drop the lock while
 * delivery proof/failure state is still being persisted. */
static int report_send_lock_fd(int sock, int fd) {
    char byte = 'L';
    struct iovec iov;
    iov.iov_base = &byte;
    iov.iov_len = 1;
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    ssize_t r;
    do {
        r = sendmsg(sock, &mh, MSG_NOSIGNAL);
    } while (r < 0 && errno == EINTR);
    return r == 1 ? 0 : -1;
}

static void report_try_recv_lock_fd(report_async_t *ctx) {
    if (!ctx || ctx->lock_sock < 0 || ctx->lock_fd >= 0) return;
    for (int attempt = 0; attempt < 4; attempt++) {
        char byte = 0;
        struct iovec iov;
        iov.iov_base = &byte;
        iov.iov_len = 1;
        char cbuf[CMSG_SPACE(sizeof(int))];
        memset(cbuf, 0, sizeof(cbuf));
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = cbuf;
        mh.msg_controllen = sizeof(cbuf);
        ssize_t r = recvmsg(ctx->lock_sock, &mh,
                            MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) {
            close(ctx->lock_sock);
            ctx->lock_sock = -1;
            break;
        }
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        if (c && c->cmsg_level == SOL_SOCKET &&
            c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len >= CMSG_LEN(sizeof(int))) {
            int fd = -1;
            memcpy(&fd, CMSG_DATA(c), sizeof(int));
            if (fd >= 0) {
                if (ctx->lock_fd < 0) {
                    ctx->lock_fd = fd;
                    ctx->lock_held = 1;
                    close(ctx->lock_sock);
                    ctx->lock_sock = -1;
                    break;
                }
                close(fd);
            }
        }
    }
}

static void report_prep_free(report_prep_t *pr) {
    if (!pr) return;
    if (pr->fd >= 0) close(pr->fd);
    if (pr->control_fd >= 0) close(pr->control_fd);
    free(pr->text);
    free(pr);
}

static void report_prep_read(report_prep_t *pr) {
    if (!pr || pr->fd < 0 || pr->done_reading || pr->failed) return;
    size_t budget = 8192;
    while (budget > 0 && !pr->done_reading && !pr->failed) {
        if (!pr->have_header) {
            size_t need = sizeof(pr->msg) - pr->header_got;
            ssize_t r = read(pr->fd, ((char *)&pr->msg) + pr->header_got,
                             need);
            if (r > 0) {
                pr->header_got += (size_t)r;
                budget -= (size_t)r;
                if (pr->header_got == sizeof(pr->msg)) {
                    if (pr->msg.magic != REPORT_PREP_MAGIC ||
                        pr->msg.text_len > 4u * 1024u * 1024u) {
                        pr->failed = 1;
                        break;
                    }
                    pr->have_header = 1;
                    if (pr->msg.text_len > 0) {
                        pr->text = calloc((size_t)pr->msg.text_len + 1, 1);
                        if (!pr->text) {
                            pr->failed = 1;
                            break;
                        }
                        pr->text_need = pr->msg.text_len;
                    } else {
                        pr->done_reading = 1;
                        break;
                    }
                }
            } else if (r == 0) {
                pr->failed = 1;
                break;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                pr->failed = 1;
                break;
            }
        } else if (pr->text_got < pr->text_need) {
            size_t rem = pr->text_need - pr->text_got;
            if (rem > budget) rem = budget;
            ssize_t r = read(pr->fd, pr->text + pr->text_got, rem);
            if (r > 0) {
                pr->text_got += (size_t)r;
                budget -= (size_t)r;
                if (pr->text_got == pr->text_need) {
                    pr->done_reading = 1;
                    break;
                }
            } else if (r == 0) {
                pr->failed = 1;
                break;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                pr->failed = 1;
                break;
            }
        } else {
            pr->done_reading = 1;
            break;
        }
    }
    if ((pr->failed || pr->done_reading) && pr->fd >= 0) {
        close(pr->fd);
        pr->fd = -1;
    }
}

static int report_prep_step(report_prep_t *pr) {
    if (!pr) return 1;
    report_prep_read(pr);
    if (pr->pid > 0) {
        int st = 0;
        pid_t r = waitpid(pr->pid, &st, WNOHANG);
        if (r == pr->pid) {
            pr->pid = 0;
            pr->exited = 1;
            pr->status = st;
        } else if (r < 0 && errno == ECHILD) {
            pr->pid = 0;
            pr->exited = 1;
            pr->status = 1;
        } else if (r < 0 && errno != EINTR) {
            pr->pid = 0;
            pr->exited = 1;
            pr->status = 1;
        }
    }
    if (pr->failed) {
        if (pr->pid > 0) {
            int st = 0;
            pid_t r;
            do {
                r = waitpid(pr->pid, &st, 0);
            } while (r < 0 && errno == EINTR);
            pr->pid = 0;
            pr->exited = 1;
            pr->status = st;
        }
        return 1;
    }
    if (pr->done_reading) {
        if (pr->have_header && pr->msg.lock_held) return 1;
        return (pr->exited || pr->pid <= 0) ? 1 : 0;
    }
    return 0;
}

static int write_all_fd(int fd, const char *buf, size_t len);

/* Arm parent-death and close every inherited fd except keep_fd (moved to 3).
 * Children never inherit daemon instance/report lock fds or log files. */
static int report_child_sanitize_fds(int keep_fd, pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    /* Report workers are parent-controlled: ignore terminal signals so a
       systemd control-group stop (or process-group SIGTERM) cannot kill a
       finalizer/lock worker before delivery proof/state is persisted. */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int out_fd = -1;
    if (keep_fd >= 0) {
        if (keep_fd != 3) {
            if (dup2(keep_fd, 3) < 0) _exit(1);
            close(keep_fd);
        }
        out_fd = 3;
    }
    close(0);
    close(1);
    close(2);
    unsigned int first = keep_fd >= 0 ? 4u : 3u;
#ifdef SYS_close_range
    if (syscall(SYS_close_range, first, ~0u, 0u) == 0) {
        return out_fd;
    }
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (unsigned int fd = first; fd < (unsigned int)maxfd; fd++) {
        close((int)fd);
    }
    return out_fd;
}

/* Sanitize a child keeping two fds (result write -> 3, control read -> 4). */
static int report_child_sanitize_fds2(int keep1, int keep2, pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int f1 = fcntl(keep1, F_DUPFD_CLOEXEC, 7);
    int f2 = fcntl(keep2, F_DUPFD_CLOEXEC, 8);
    if (f1 < 0 || f2 < 0) {
        if (f1 >= 0) close(f1);
        if (f2 >= 0) close(f2);
        _exit(1);
    }
    close(0);
    close(1);
    close(2);
    if (dup2(f1, 3) < 0 || dup2(f2, 4) < 0) _exit(1);
    close(f1);
    close(f2);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 5u, ~0u, 0u) == 0) return 0;
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 5; fd < (int)maxfd; fd++) close(fd);
    return 0;
}

/* Sanitize a child keeping three fds: result write -> 3, control read -> 4,
 * lock-fd transfer socket -> 5. */
static int report_child_sanitize_fds3(int keep1, int keep2, int keep3,
                                      pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int f1 = fcntl(keep1, F_DUPFD_CLOEXEC, 8);
    int f2 = fcntl(keep2, F_DUPFD_CLOEXEC, 9);
    int f3 = fcntl(keep3, F_DUPFD_CLOEXEC, 10);
    if (f1 < 0 || f2 < 0 || f3 < 0) {
        if (f1 >= 0) close(f1);
        if (f2 >= 0) close(f2);
        if (f3 >= 0) close(f3);
        _exit(1);
    }
    close(0);
    close(1);
    close(2);
    if (dup2(f1, 3) < 0 || dup2(f2, 4) < 0 || dup2(f3, 5) < 0) _exit(1);
    close(f1);
    close(f2);
    close(f3);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 6u, ~0u, 0u) == 0) return 0;
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 6; fd < (int)maxfd; fd++) close(fd);
    return 0;
}

static void report_state_merge(const storage_state_t *disk,
                               const storage_state_t *mem,
                               storage_state_t *out) {
    *out = *disk;
    if (mem->last_report_date[0] != '\0' &&
        (out->last_report_date[0] == '\0' ||
         strcmp(mem->last_report_date, out->last_report_date) > 0)) {
        snprintf(out->last_report_date, sizeof(out->last_report_date), "%s",
                 mem->last_report_date);
    }
    int take_mem = 0;
    if (mem->pending_report_date[0] != '\0') {
        if (out->pending_report_date[0] == '\0') {
            take_mem = 1;
        } else {
            int64_t me = mem->report_last_attempt_epoch;
            int64_t de = out->report_last_attempt_epoch;
            if (me > de ||
                (me == de &&
                 strcmp(mem->pending_report_date,
                        out->pending_report_date) >= 0)) {
                take_mem = 1;
            }
        }
    }
    if (take_mem) {
        snprintf(out->pending_report_date, sizeof(out->pending_report_date),
                 "%s", mem->pending_report_date);
        out->report_fail_count = mem->report_fail_count;
        out->report_last_attempt_epoch = mem->report_last_attempt_epoch;
    }
    if (out->pending_report_date[0] != '\0' &&
        out->last_report_date[0] != '\0' &&
        strcmp(out->pending_report_date, out->last_report_date) <= 0) {
        out->pending_report_date[0] = '\0';
        out->report_fail_count = 0;
        out->report_last_attempt_epoch = 0;
    }
}

static void report_note_dirty(report_async_t *ctx, const storage_state_t *st,
                              const char *detail) {
    if (st) ctx->state = *st;
    ctx->state_dirty = 1;
    ctx->state_retry = 1;
    ctx->state_generation++;
    ctx->next_save_epoch = 0;
    if (detail && *detail) {
        (void)detail;
    }
}

static void report_mark_clean(report_async_t *ctx) {
    ctx->state_dirty = 0;
    ctx->state_retry = 0;
    ctx->state_generation++;
}

static void report_prep_write_msg(int fd, const report_prep_msg_t *msg) {
    (void)write_all_fd(fd, (const char *)msg, sizeof(*msg));
}

static void report_prep_child_exit_msg(int out_fd, int ctl_fd,
                                       storage_lock_t *lock,
                                       const report_prep_msg_t *msg,
                                       int release_lock) {
    report_prep_write_msg(out_fd, msg);
    close(out_fd);
    if (ctl_fd >= 0) close(ctl_fd);
    if (release_lock && lock) storage_lock_release(lock);
    _exit(0);
}

static void report_prep_child_run(const config_t *cfg, i18n_lang_t lang,
                                  int64_t now_epoch, int fd, int control_fd,
                                  int lock_sock_fd, pid_t parent_pid, int mode,
                                  const storage_state_t *seed_state,
                                  int seed_dirty, int seed_load_failed,
                                  int daily_hour, int daily_min,
                                  int retry_interval_seconds, int max_attempts,
                                  int manual) {
    (void)seed_load_failed;
    int out_fd = -1;
    int ctl_fd = -1;
    int lock_sock_out = -1;
    if (control_fd >= 0 && lock_sock_fd >= 0) {
        if (report_child_sanitize_fds3(fd, control_fd, lock_sock_fd,
                                       parent_pid) != 0) {
            _exit(1);
        }
        out_fd = 3;
        ctl_fd = 4;
        lock_sock_out = 5;
    } else if (control_fd >= 0) {
        if (report_child_sanitize_fds2(fd, control_fd, parent_pid) != 0) {
            _exit(1);
        }
        out_fd = 3;
        ctl_fd = 4;
    } else {
        out_fd = report_child_sanitize_fds(fd, parent_pid);
        if (out_fd < 0) _exit(1);
    }
    report_prep_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_PREP_MAGIC;
    msg.mode = mode;
    msg.now_epoch = now_epoch;
    format_today_date(now_epoch, msg.today_date);

    if (mode == REPORT_MODE_RECONCILE) {
        storage_lock_t lock;
        storage_lock_init(&lock);
        int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lock);
        if (lrc != STORAGE_OK) {
            msg.rc = lrc == STORAGE_ERR_LOCKED ? STORAGE_ERR_LOCKED
                                               : STORAGE_ERR_IO;
            report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
        }
        storage_state_t st;
        storage_state_init(&st);
        if (storage_state_load(cfg->storage_dir, &st) != STORAGE_OK) {
            storage_state_init(&st);
        }
        int save_failed = 0, incomplete = 0;
        char detail[CONFIG_STR_MAX];
        detail[0] = '\0';
        report_reconcile_locked(cfg, lang, &st, now_epoch, &save_failed,
                                detail, sizeof(detail), &incomplete);
        storage_lock_release(&lock);
        msg.rc = STORAGE_OK;
        msg.has_state = 1;
        msg.state = st;
        msg.reconcile_incomplete = incomplete;
        msg.state_save_failed = save_failed;
        snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }

    /* REPORT_MODE_REPORT: open/write PID on report.lock, load/merge state,
       reconcile receipt/events and decide due-ness entirely in this worker. */
    storage_lock_t lock;
    storage_lock_init(&lock);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lock);
    if (lrc != STORAGE_OK) {
        msg.lock_failed = 1;
        msg.lock_held = 0;
        msg.rc = lrc;
        if (lock_sock_out >= 0) close(lock_sock_out);
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    /* Hand the locked fd (same open file description) to the daemon main
       process; then drop this child's copy so only the parent controls the
       lock lifetime. */
    if (lock_sock_out < 0 ||
        report_send_lock_fd(lock_sock_out, lock.fd) != 0) {
        if (lock_sock_out >= 0) close(lock_sock_out);
        storage_lock_release(&lock);
        msg.lock_failed = 1;
        msg.lock_held = 0;
        msg.rc = STORAGE_ERR_IO;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    close(lock_sock_out);
    storage_lock_release(&lock);
    storage_state_t disk;
    storage_state_init(&disk);
    int load_failed = 0;
    if (storage_state_load(cfg->storage_dir, &disk) != STORAGE_OK) {
        storage_state_init(&disk);
        load_failed = 1;
    }
    storage_state_t combined;
    report_state_merge(&disk, seed_state, &combined);
    int effective_seed_dirty =
        (seed_dirty && memcmp(&combined, &disk, sizeof(combined)) != 0) ? 1
                                                                         : 0;
    if (load_failed) {
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    const char *delay = getenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
    if (delay && *delay) {
        long ms = strtol(delay, NULL, 10);
        if (ms > 0) {
            if (ms > 30000) ms = 30000;
            usleep((useconds_t)ms * 1000u);
        }
    }
    int save_failed = 0, incomplete = 0;
    char detail[CONFIG_STR_MAX];
    detail[0] = '\0';
    report_reconcile_locked(cfg, lang, &combined, now_epoch, &save_failed,
                            detail, sizeof(detail), &incomplete);
    if (effective_seed_dirty && !save_failed) {
        char sdet[64];
        if (report_save_state_checked(cfg, lang, now_epoch, &combined, sdet,
                                      sizeof(sdet)) != STORAGE_OK) {
            save_failed = 1;
            snprintf(detail, sizeof(detail), "%s", sdet);
        }
    }
    /* Durable pending/attempt intent record handling. */
    report_pending_t pend;
    int pend_rc = report_pending_read(cfg, &pend);
    if (pend_rc == 1 && combined.last_report_date[0] != '\0' &&
        strcmp(combined.last_report_date, msg.today_date) >= 0 &&
        strcmp(pend.date, combined.last_report_date) <= 0) {
        (void)report_pending_clear(cfg);
        pend_rc = 0;
    }
    if (pend_rc < 0) {
        msg.has_state = 1;
        msg.state = combined;
        msg.state_save_failed = save_failed;
        msg.reconcile_incomplete = incomplete;
        snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
        msg.pending_unconfirmed = 1;
        snprintf(msg.pending_date, sizeof(msg.pending_date), "%s",
                 msg.today_date);
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (pend_rc == 1 && strcmp(pend.date, msg.today_date) >= 0) {
        if (strcmp(pend.status, "failed") == 0) {
            int already =
                strcmp(combined.pending_report_date, pend.date) == 0 &&
                combined.report_fail_count >= pend.attempt &&
                combined.report_last_attempt_epoch >= pend.attempt_ts;
            if (!already) {
                snprintf(combined.pending_report_date,
                         sizeof(combined.pending_report_date), "%s",
                         pend.date);
                if (combined.report_fail_count < pend.attempt) {
                    combined.report_fail_count = pend.attempt;
                }
                if (combined.report_last_attempt_epoch < pend.attempt_ts) {
                    combined.report_last_attempt_epoch = pend.attempt_ts;
                }
                int src_p = storage_state_save(cfg->storage_dir, &combined);
                if (src_p == STORAGE_OK) {
                    (void)report_pending_clear(cfg);
                } else if (!save_failed) {
                    save_failed = 1;
                    snprintf(detail, sizeof(detail), "%s",
                             storage_strerror(src_p));
                }
            } else {
                (void)report_pending_clear(cfg);
            }
        } else {
            /* attempt/delivered pending record means delivery is unconfirmed:
               conservatively refuse to resend until manual confirmation. */
            msg.has_state = 1;
            msg.state = combined;
            msg.state_save_failed = save_failed;
            msg.reconcile_incomplete = incomplete;
            snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
            msg.pending_unconfirmed = 1;
            snprintf(msg.pending_date, sizeof(msg.pending_date), "%s",
                     pend.date);
            msg.rc = STORAGE_OK;
            msg.lock_held = 0;
            report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
        }
    }
    msg.has_state = 1;
    msg.state = combined;
    msg.state_save_failed = save_failed;
    msg.reconcile_incomplete = incomplete;
    snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
    if (combined.last_report_date[0] != '\0' &&
        strcmp(msg.today_date, combined.last_report_date) <= 0) {
        msg.already_sent = 1;
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (!manual) {
        char tbuf[16];
        int is_retry = 0;
        if (!report_should_attempt(&combined, now_epoch, daily_hour,
                                   daily_min, retry_interval_seconds,
                                   max_attempts, tbuf, &is_retry)) {
            msg.not_due = 1;
            msg.rc = STORAGE_OK;
            msg.lock_held = 0;
            report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
        }
    }
    if (incomplete) {
        /* Never treat an incomplete delivery-evidence scan as proof of "not
           sent": keep the report lock result non-sending for a retry interval
           and let the daemon continue sampling. */
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    msg.attempt_ts = now_epoch;
    msg.attempt_num =
        (strcmp(combined.pending_report_date, msg.today_date) == 0)
            ? combined.report_fail_count + 1
            : 1;
    if (msg.attempt_num < 1) msg.attempt_num = 1;
    char *text = NULL;
    report_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    int rc = report_generate(cfg, lang, now_epoch,
                             REPORT_DEFAULT_WINDOW_SECONDS, &text, &meta);
    msg.rc = rc;
    msg.meta = meta;
    if (rc != STORAGE_OK || !text) {
        msg.rc = rc != STORAGE_OK ? rc : STORAGE_ERR_IO;
        snprintf(msg.error, sizeof(msg.error), "%s", storage_strerror(msg.rc));
    } else {
        msg.has_data = meta.has_data ? 1 : 0;
        if (msg.has_data) {
            char err[CONFIG_STR_MAX];
            err[0] = '\0';
            if (report_archive_write(cfg->storage_dir, now_epoch, text,
                                     msg.archive_path,
                                     sizeof(msg.archive_path), err,
                                     sizeof(err)) != STORAGE_OK) {
                msg.archived = 0;
                snprintf(msg.error, sizeof(msg.error), "%.500s",
                         err[0] ? err : "archive failed");
            } else {
                msg.archived = 1;
                size_t tl = strlen(text);
                if (tl > 4u * 1024u * 1024u) {
                    msg.rc = STORAGE_ERR_INVALID;
                    msg.has_data = 0;
                    msg.archived = 0;
                    snprintf(msg.error, sizeof(msg.error), "report too large");
                } else {
                    msg.text_len = (uint32_t)tl;
                }
            }
        }
    }
    if (msg.rc == STORAGE_OK && msg.has_data && msg.archived &&
        msg.text_len > 0) {
        char perr[CONFIG_STR_MAX];
        perr[0] = '\0';
        if (report_pending_write_raw(cfg, msg.today_date, msg.attempt_ts,
                                     msg.attempt_num, "attempt", perr,
                                     sizeof(perr)) != STORAGE_OK) {
            msg.rc = STORAGE_ERR_IO;
            msg.has_data = 0;
            msg.archived = 0;
            msg.text_len = 0;
            snprintf(msg.error, sizeof(msg.error),
                     "cannot persist report attempt intent: %.400s",
                     perr[0] ? perr : "storage error");
        }
    }
    /* Keep report.lock held by this child while the parent sends/finalizes;
       the parent releases it via the control pipe (EOF). */
    msg.lock_held = 1;
    report_prep_write_msg(out_fd, &msg);
    if (msg.rc == STORAGE_OK && msg.has_data && msg.archived &&
        msg.text_len > 0 && text) {
        (void)write_all_fd(out_fd, text, msg.text_len);
    }
    free(text);
    close(out_fd);
    /* Wait for parent release signal/EOF (bounded only by parent lifetime
       via PR_SET_PDEATHSIG). */
    char c;
    ssize_t rr;
    do {
        rr = read(ctl_fd, &c, 1);
    } while (rr < 0 && errno == EINTR);
    close(ctl_fd);
    _exit(0);
}

static void report_finalize_free(report_finalize_t *fz) {
    if (!fz) return;
    if (fz->fd >= 0) close(fz->fd);
    free(fz);
}

static void report_finalize_send_msg(int fd, const report_finalize_msg_t *msg) {
    (void)write_all_fd(fd, (const char *)msg, sizeof(*msg));
}

static void report_finalize_child_run(const config_t *cfg, i18n_lang_t lang,
                                      int64_t now_epoch, int outcome,
                                      const char *reason,
                                      const char *today_date,
                                      const char *archive_path,
                                      const storage_state_t *state_in,
                                      int attempt_num, int64_t attempt_ts,
                                      int fd, pid_t parent_pid) {
    int out_fd = report_child_sanitize_fds(fd, parent_pid);
    if (out_fd < 0) _exit(1);
    report_finalize_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_FINALIZE_MAGIC;
    msg.stage = 1;
    msg.outcome = outcome;
    storage_state_t st;
    if (state_in) {
        st = *state_in;
    } else {
        storage_state_init(&st);
    }
    if (outcome == REPORT_FINALIZE_SENT) {
        int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
        char rec_err[CONFIG_STR_MAX], state_err[64];
        char persist_fail_detail[CONFIG_STR_MAX];
        int persist_reported = 0;
        int had_retry = 0;
        int pending_marked = 0;
        int f_attempt = attempt_num > 0 ? attempt_num : 1;
        int64_t f_ts = attempt_ts > 0 ? attempt_ts : now_epoch;
        persist_fail_detail[0] = '\0';
        for (;;) {
            if (!pending_marked) {
                char perr[64];
                if (report_pending_update_status(
                        cfg, today_date, f_ts, f_attempt, "delivered", perr,
                        sizeof(perr)) == STORAGE_OK) {
                    pending_marked = 1;
                }
            }
            rec_err[0] = '\0';
            state_err[0] = '\0';
            report_persist_delivery_proof_raw(
                cfg, now_epoch, today_date, archive_path, &st, &rec_rc,
                rec_err, sizeof(rec_err), &sav_rc, state_err,
                sizeof(state_err));
            if (rec_rc == STORAGE_OK || sav_rc == STORAGE_OK) break;
            had_retry = 1;
            char tmpdetail[CONFIG_STR_MAX];
            report_finalize_detail(rec_rc, rec_err, sav_rc, state_err,
                                   STORAGE_OK, NULL, tmpdetail,
                                   sizeof(tmpdetail));
            if (tmpdetail[0] == '\0') {
                snprintf(tmpdetail, sizeof(tmpdetail), "%s",
                         storage_strerror(rec_rc));
            }
            snprintf(persist_fail_detail, sizeof(persist_fail_detail), "%s",
                     tmpdetail);
            if (!persist_reported) {
                report_finalize_msg_t pmsg;
                memset(&pmsg, 0, sizeof(pmsg));
                pmsg.magic = REPORT_FINALIZE_MAGIC;
                pmsg.stage = 3;
                pmsg.outcome = outcome;
                pmsg.success_sent = 1;
                pmsg.has_state = 1;
                pmsg.state = st;
                pmsg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
                pmsg.state_dirty = 1;
                pmsg.proof_failed = 1;
                snprintf(pmsg.detail, sizeof(pmsg.detail), "%s",
                         tmpdetail);
                snprintf(pmsg.error, sizeof(pmsg.error),
                         "delivery proof not persisted: %.200s", tmpdetail);
                report_finalize_send_msg(out_fd, &pmsg);
                persist_reported = 1;
            }
            usleep(50000);
        }
        /* Proof is durable: pending intent may now be cleared. If removal
           itself fails a later reconciliation clears it from proof. */
        (void)report_pending_clear(cfg);
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 1;
        msg.outcome = outcome;
        msg.success_sent = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        if (sav_rc != STORAGE_OK) {
            snprintf(msg.detail, sizeof(msg.detail), "%s", state_err);
        } else if (rec_rc != STORAGE_OK) {
            snprintf(msg.detail, sizeof(msg.detail), "receipt: %.200s",
                     rec_err[0] ? rec_err : storage_strerror(rec_rc));
        }
        /* Durable stage: at least receipt or state watermark is on disk
           before any potentially blocking event-log append can run. */
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        char ev_detail[CONFIG_STR_MAX];
        ev_detail[0] = '\0';
        int ev_rc = report_delivery_event(cfg, lang, now_epoch, today_date,
                                          ev_detail, sizeof(ev_detail));
        int proof_ok = (rec_rc == STORAGE_OK || ev_rc == STORAGE_OK);
        int ssf = (sav_rc != STORAGE_OK || !proof_ok) ? 1 : 0;
        char final_detail[CONFIG_STR_MAX];
        report_finalize_detail(rec_rc, rec_err, sav_rc, state_err, ev_rc,
                               ev_detail, final_detail, sizeof(final_detail));
        if (rec_rc != STORAGE_OK || ev_rc != STORAGE_OK ||
            sav_rc != STORAGE_OK || had_retry) {
            char errtmp[CONFIG_STR_MAX];
            snprintf(errtmp, sizeof(errtmp), "%s",
                     final_detail[0]
                         ? final_detail
                         : (persist_fail_detail[0]
                                ? persist_fail_detail
                                : "delivery proof event write failed"));
            report_state_save_error_event(cfg, lang, now_epoch, errtmp);
        }
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 2;
        msg.outcome = outcome;
        msg.success_sent = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = ssf;
        msg.state_dirty = ssf;
        msg.proof_failed = (rec_rc != STORAGE_OK && sav_rc != STORAGE_OK)
                               ? 1
                               : 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", final_detail);
        if (ssf) {
            snprintf(msg.error, sizeof(msg.error), "%s",
                     final_detail[0] ? final_detail : persist_fail_detail);
        }
        report_finalize_send_msg(out_fd, &msg);
    } else if (outcome == REPORT_FINALIZE_SKIPPED) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 1;
        msg.outcome = outcome;
        msg.skipped = 1;
        msg.success_sent = 0;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = 0;
        msg.state_dirty = 0;
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        report_event(cfg, lang, now_epoch, "report_skipped", "info",
                     "event.report_skipped", NULL);
        msg.stage = 2;
        msg.skipped = 1;
        msg.success_sent = 0;
        report_finalize_send_msg(out_fd, &msg);
    } else {
        snprintf(msg.error, sizeof(msg.error), "%s",
                 reason && reason[0]
                     ? reason
                     : (outcome == REPORT_FINALIZE_PREP_FAILED
                            ? "report preparation failed"
                            : "report send failed"));
        /* Persist failure/backoff state BEFORE any diagnostic event append so
           SIGTERM while the event lock is held cannot lose retry accounting;
           only announce durable stage after state actually persists. */
        report_state_mark_failed(&st, today_date, now_epoch);
        int sav_rc = STORAGE_ERR_IO;
        char sd[64];
        char last_fail[CONFIG_STR_MAX];
        int persist_reported = 0;
        int had_retry = 0;
        int f_attempt = attempt_num > 0 ? attempt_num : 1;
        int64_t f_ts = attempt_ts > 0 ? attempt_ts : now_epoch;
        if (st.pending_report_date[0] != '\0' &&
            strcmp(st.pending_report_date, today_date) == 0 &&
            st.report_fail_count > f_attempt) {
            f_attempt = st.report_fail_count;
        }
        sd[0] = '\0';
        last_fail[0] = '\0';
        for (;;) {
            sav_rc = storage_state_save(cfg->storage_dir, &st);
            sd[0] = '\0';
            if (sav_rc != STORAGE_OK) {
                snprintf(sd, sizeof(sd), "%s", storage_strerror(sav_rc));
            }
            if (sav_rc == STORAGE_OK) break;
            had_retry = 1;
            snprintf(last_fail, sizeof(last_fail), "%s", sd);
            {
                char perr[64];
                (void)report_pending_update_status(
                    cfg, today_date, f_ts, f_attempt, "failed", perr,
                    sizeof(perr));
            }
            if (!persist_reported) {
                report_finalize_msg_t pmsg;
                memset(&pmsg, 0, sizeof(pmsg));
                pmsg.magic = REPORT_FINALIZE_MAGIC;
                pmsg.stage = 3;
                pmsg.outcome = outcome;
                pmsg.has_state = 1;
                pmsg.state = st;
                pmsg.state_save_failed = 1;
                pmsg.state_dirty = 1;
                pmsg.proof_failed = 0;
                snprintf(pmsg.error, sizeof(pmsg.error), "%s", msg.error);
                snprintf(pmsg.detail, sizeof(pmsg.detail), "%s", sd);
                report_finalize_send_msg(out_fd, &pmsg);
                persist_reported = 1;
            }
            usleep(50000);
        }
        /* Failure/backoff state is durable in state; pending attempt no
           longer needed (a lingering failed copy is reconciled/cleared). */
        (void)report_pending_clear(cfg);
        msg.stage = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = 0;
        msg.state_dirty = 0;
        msg.detail[0] = '\0';
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", msg.error);
        if (had_retry) {
            report_state_save_error_event(cfg, lang, now_epoch, last_fail);
        }
        msg.stage = 2;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = 0;
        msg.state_dirty = 0;
        msg.detail[0] = '\0';
        report_finalize_send_msg(out_fd, &msg);
    }
    close(out_fd);
    _exit(0);
}

static void report_finalize_read(report_finalize_t *fz) {
    if (!fz || fz->fd < 0 || fz->done || fz->failed) return;
    size_t budget = 8192;
    while (budget > 0 && !fz->done && !fz->failed) {
        size_t need = sizeof(fz->msg) - fz->got;
        size_t want = need < budget ? need : budget;
        ssize_t r = read(fz->fd, ((char *)&fz->msg) + fz->got, want);
        if (r > 0) {
            fz->got += (size_t)r;
            budget -= (size_t)r;
            if (fz->got == sizeof(fz->msg)) {
                if (fz->msg.magic != REPORT_FINALIZE_MAGIC ||
                    (fz->msg.stage != 1 && fz->msg.stage != 2 &&
                     fz->msg.stage != 3)) {
                    fz->failed = 1;
                    break;
                }
                if (fz->msg.stage == 1) {
                    fz->proof_msg = fz->msg;
                    fz->proof_ready = 1;
                    memset(&fz->msg, 0, sizeof(fz->msg));
                    fz->got = 0;
                    continue;
                }
                if (fz->msg.stage == 3) {
                    fz->persist_failed = 1;
                    snprintf(fz->persist_detail,
                             sizeof(fz->persist_detail), "%s",
                             fz->msg.detail[0] ? fz->msg.detail
                                               : fz->msg.error);
                    memset(&fz->msg, 0, sizeof(fz->msg));
                    fz->got = 0;
                    continue;
                }
                fz->done = 1;
                break;
            }
        } else if (r == 0) {
            fz->failed = 1;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            fz->failed = 1;
        }
    }
    if ((fz->done || fz->failed) && fz->fd >= 0) {
        close(fz->fd);
        fz->fd = -1;
    }
}

static void report_finalize_note_persist_failure(report_finalize_t *fz,
                                                i18n_lang_t lang) {
    if (!fz || !fz->persist_failed || fz->persist_reported) return;
    fz->persist_reported = 1;
    char msg[1024];
    i18n_format_for(lang, msg, sizeof(msg), "report.err.persist_retry",
                    fz->persist_detail[0] ? fz->persist_detail
                                          : "storage unavailable");
    fputs(msg, stderr);
    fflush(stderr);
}

static int report_finalize_step(report_finalize_t *fz) {
    if (!fz) return 1;
    report_finalize_read(fz);
    if (fz->pid > 0) {
        int st = 0;
        pid_t r = waitpid(fz->pid, &st, WNOHANG);
        if (r == fz->pid) {
            fz->pid = 0;
            fz->exited = 1;
            fz->status = st;
        } else if (r < 0 && errno == ECHILD) {
            fz->pid = 0;
            fz->exited = 1;
            fz->status = 1;
        } else if (r < 0 && errno != EINTR) {
            fz->pid = 0;
            fz->exited = 1;
            fz->status = 1;
        }
    }
    if (fz->failed) {
        if (fz->pid > 0) {
            kill(fz->pid, SIGKILL);
            int st = 0;
            pid_t r;
            do {
                r = waitpid(fz->pid, &st, 0);
            } while (r < 0 && errno == EINTR);
            fz->pid = 0;
            fz->exited = 1;
            fz->status = st;
        }
        return 1;
    }
    if (fz->done) return (fz->exited || fz->pid <= 0) ? 1 : 0;
    return 0;
}

static void report_finalize_reap_kill(report_finalize_t *fz) {
    if (!fz) return;
    if (fz->pid > 0) {
        kill(fz->pid, SIGKILL);
        for (int i = 0; i < 20; i++) {
            int st = 0;
            pid_t r = waitpid(fz->pid, &st, WNOHANG);
            if (r == fz->pid || (r < 0 && errno == ECHILD)) break;
            usleep(1000);
        }
        fz->pid = 0;
    }
}

static int report_test_fail_launch_once(void) {
    const char *e = getenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
    static int used = 0;
    if (!e || e[0] == '\0') {
        used = 0;
        return 0;
    }
    long n = strtol(e, NULL, 10);
    if (n > 0 && used < n) {
        used++;
        return 1;
    }
    return 0;
}

static int report_finalize_launch(const config_t *cfg, i18n_lang_t lang,
                                  report_finalize_t *fz) {
    if (!cfg || !fz) return -1;
    if (report_test_fail_launch_once()) return -1;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        report_finalize_child_run(cfg, lang, fz->now_epoch, fz->outcome,
                                  fz->reason, fz->today_date, fz->archive_path,
                                  &fz->state, fz->attempt_num, fz->attempt_ts,
                                  pfd[1], parent_pid);
        _exit(1);
    }
    close(pfd[1]);
    fz->pid = pid;
    fz->fd = pfd[0];
    fz->got = 0;
    fz->done = 0;
    fz->failed = 0;
    fz->exited = 0;
    fz->status = 0;
    fz->launch_pending = 0;
    return 0;
}

static int report_finalize_start_ex(const config_t *cfg, i18n_lang_t lang,
                                    int64_t now_epoch, int outcome,
                                    const char *reason,
                                    report_async_t *ctx) {
    if (!cfg || !ctx) return -1;
    report_finalize_t *fz = calloc(1, sizeof(*fz));
    if (!fz) return -1;
    fz->pid = 0;
    fz->fd = -1;
    fz->launch_pending = 1;
    fz->outcome = outcome;
    fz->now_epoch = now_epoch;
    snprintf(fz->today_date, sizeof(fz->today_date), "%s", ctx->today_date);
    snprintf(fz->archive_path, sizeof(fz->archive_path), "%s",
             ctx->archive_path);
    if (reason) snprintf(fz->reason, sizeof(fz->reason), "%s", reason);
    fz->attempt_num = ctx->attempt_num > 0 ? ctx->attempt_num : 1;
    fz->attempt_ts = ctx->attempt_ts >= 0 ? ctx->attempt_ts : now_epoch;
    fz->state = ctx->state;
    ctx->finalize = fz;
    ctx->phase = REPORT_PHASE_FINALIZE;
    if (report_finalize_launch(cfg, lang, fz) != 0) {
        fz->launch_pending = 1;
    }
    return 0;
}

void report_async_init(report_async_t *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    storage_lock_init(&ctx->lock);
    storage_state_init(&ctx->state);
    ctx->phase = REPORT_PHASE_NONE;
    ctx->prep = NULL;
    ctx->finalize = NULL;
    ctx->bg_reconcile = NULL;
    ctx->lock_holder_fd = -1;
    ctx->lock_fd = -1;
    ctx->lock_sock = -1;
}

int report_async_begin(const config_t *cfg, i18n_lang_t lang,
                       int64_t now_epoch, int daily_hour, int daily_min,
                       int retry_interval_seconds, int max_attempts,
                       int manual, report_async_t *ctx,
                       report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || now_epoch < 0) {
        return STORAGE_ERR_INVALID;
    }
    memset(res, 0, sizeof(*res));
    if (ctx->in_flight) return 0;
    if (ctx->scan_incomplete_until > now_epoch) return 0;
    if (ctx->scan_incomplete_until != 0 &&
        ctx->scan_incomplete_until <= now_epoch) {
        ctx->scan_incomplete_until = 0;
    }
    if (ctx->pending_unconfirmed_until > now_epoch) return 0;
    if (ctx->pending_unconfirmed_until != 0 &&
        ctx->pending_unconfirmed_until <= now_epoch) {
        ctx->pending_unconfirmed_until = 0;
    }
    if (ctx->next_begin_epoch > 0 && now_epoch < ctx->next_begin_epoch) {
        return 0;
    }
    if (feishu_has_async()) return 0;
    /* Cheap, entirely local due check using the cached state/time. This is
       the sampling-loop fast path: no report.lock open/PID write, no state
       read/merge, no receipt/event reconciliation and no storage I/O. The
       async preparation worker repeats the check under report.lock. */
    if (!manual) {
        char tbuf[16];
        int is_retry = 0;
        if (!report_should_attempt(&ctx->state, now_epoch, daily_hour,
                                   daily_min, retry_interval_seconds,
                                   max_attempts, tbuf, &is_retry)) {
            return 0;
        }
    }
    char today[16];
    format_today_date(now_epoch, today);
    int pfd[2], cpipe[2], lsock[2];
    if (pipe(pfd) != 0) return STORAGE_ERR_IO;
    if (pipe(cpipe) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return STORAGE_ERR_IO;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lsock) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        close(cpipe[0]);
        close(cpipe[1]);
        return STORAGE_ERR_IO;
    }
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    int sfl = fcntl(lsock[0], F_GETFL, 0);
    if (sfl >= 0) (void)fcntl(lsock[0], F_SETFL, sfl | O_NONBLOCK);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(cpipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(cpipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(lsock[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(lsock[1], F_SETFD, FD_CLOEXEC);
    pid_t parent_pid = getpid();
    int seed_dirty = ctx->state_dirty ? 1 : 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        close(cpipe[0]);
        close(cpipe[1]);
        close(lsock[0]);
        close(lsock[1]);
        return STORAGE_ERR_IO;
    }
    if (pid == 0) {
        close(pfd[0]);
        close(cpipe[1]);
        close(lsock[0]);
        report_prep_child_run(cfg, lang, now_epoch, pfd[1], cpipe[0],
                              lsock[1], parent_pid, REPORT_MODE_REPORT,
                              &ctx->state, seed_dirty, 0, daily_hour,
                              daily_min, retry_interval_seconds, max_attempts,
                              manual);
        _exit(1);
    }
    close(pfd[1]);
    close(cpipe[0]);
    close(lsock[1]);
    report_prep_t *pr = calloc(1, sizeof(*pr));
    if (!pr) {
        kill(pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        close(pfd[0]);
        close(cpipe[1]);
        close(lsock[0]);
        return STORAGE_ERR_NOMEM;
    }
    ctx->lock_sock = lsock[0];
    pr->pid = pid;
    pr->fd = pfd[0];
    pr->control_fd = cpipe[1];
    ctx->prep = pr;
    ctx->phase = REPORT_PHASE_PREP;
    ctx->now_epoch = now_epoch;
    snprintf(ctx->today_date, sizeof(ctx->today_date), "%s", today);
    ctx->last_state_error_epoch = 0;
    ctx->next_begin_epoch = 0;
    ctx->in_flight = 1;
    res->attempted = 1;
    res->in_flight = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s", today);
    return STORAGE_OK;
}

static void report_async_apply_finalize_state(
    report_async_t *ctx, const report_finalize_msg_t *msg) {
    if (!msg->has_state) return;
    ctx->state = msg->state;
    if (msg->state_save_failed || msg->state_dirty) {
        report_note_dirty(ctx, &ctx->state, msg->detail);
    } else {
        report_mark_clean(ctx);
    }
}

static int report_async_queue_finalize(const config_t *cfg,
                                       i18n_lang_t lang, int64_t now_epoch,
                                       report_async_t *ctx,
                                       report_attempt_result_t *res,
                                       int outcome, const char *reason) {
    if (report_finalize_start_ex(cfg, lang, now_epoch, outcome, reason,
                                 ctx) == 0) {
        return 0;
    }
    report_fill_result_common(res, now_epoch);
    res->sent = 0;
    snprintf(res->error, sizeof(res->error), "%s",
             "report finalization queue failed");
    ctx->in_flight = 0;
    ctx->phase = REPORT_PHASE_NONE;
    report_release_lock(ctx);
    return 1;
}

int report_async_poll(const config_t *cfg, i18n_lang_t lang,
                      int64_t now_epoch, report_async_t *ctx,
                      report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || !ctx->in_flight) return 0;
    report_try_recv_lock_fd(ctx);
    if (ctx->phase == REPORT_PHASE_PREP) {
        report_prep_t *pr = (report_prep_t *)ctx->prep;
        if (!pr) {
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_PREP_FAILED,
                "report preparation failed");
        }
        if (!report_prep_step(pr)) return 0;
        /* If an alert owns the single in-flight Feishu job, keep the
           prepared result and wait for it to be polled/finished; never
           attempt the report send while BUSY (which would consume an
           attempt). The daemon still polls the alert job while we are in
           preparation. */
        if (feishu_has_async()) return 0;
        report_fill_result_common(res, now_epoch);
        snprintf(res->today_date, sizeof(res->today_date), "%s",
                 ctx->today_date);
        if (pr->failed || !pr->have_header) {
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_PREP_FAILED,
                "report preparation failed");
        }
        report_prep_msg_t *pm = &pr->msg;
        if (pm->attempt_num > 0) ctx->attempt_num = pm->attempt_num;
        if (pm->attempt_ts > 0) ctx->attempt_ts = pm->attempt_ts;
        if (pm->lock_held) {
            ctx->lock_holder_pid = pr->pid;
            ctx->lock_holder_fd = pr->control_fd;
            pr->pid = 0;
            pr->control_fd = -1;
            ctx->lock_held = 1;
        }
        if (pm->has_state) {
            ctx->state = pm->state;
            if (pm->state_save_failed) {
                report_note_dirty(ctx, &ctx->state, pm->state_error);
            } else {
                report_mark_clean(ctx);
            }
        }
        if (pm->lock_failed) {
            res->attempted = 0;
            if (pm->rc == STORAGE_ERR_LOCKED) {
                ctx->next_begin_epoch = now_epoch + 1;
            } else {
                res->error_code = pm->rc != STORAGE_OK ? pm->rc : STORAGE_ERR_IO;
                snprintf(res->error, sizeof(res->error), "%s",
                         storage_strerror(pm->rc));
                ctx->next_begin_epoch = now_epoch + 1;
            }
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            ctx->state_retry = ctx->state_dirty ? 1 : 0;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->not_due) {
            res->attempted = 0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            ctx->state_retry = ctx->state_dirty ? 1 : 0;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->already_sent) {
            res->already_sent = 1;
            res->attempted = 0;
            if (pm->state_save_failed) {
                res->state_save_failed = 1;
                snprintf(res->error, sizeof(res->error), "%s",
                         pm->state_error);
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         pm->state_error);
            }
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            ctx->state_retry = ctx->state_dirty ? 1 : 0;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->pending_unconfirmed) {
            res->attempted = 0;
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     pm->pending_date[0] ? pm->pending_date
                                         : ctx->today_date);
            snprintf(res->error, sizeof(res->error), "%s",
                     "pending report delivery requires manual confirmation");
            ctx->pending_unconfirmed_until = now_epoch + 60;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            ctx->state_retry = ctx->state_dirty ? 1 : 0;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->reconcile_incomplete) {
            res->attempted = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     "delivery evidence scan incomplete");
            ctx->scan_incomplete_until = now_epoch + 300;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            ctx->state_retry = ctx->state_dirty ? 1 : 0;
            report_release_lock(ctx);
            return 1;
        }
        res->meta = pm->meta;
        res->window_start = pm->meta.window_start;
        res->window_end = pm->meta.window_end;
        if (pm->rc != STORAGE_OK) {
            char err[CONFIG_STR_MAX];
            snprintf(err, sizeof(err), "%s",
                     pm->error[0] ? pm->error : storage_strerror(pm->rc));
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_PREP_FAILED,
                err);
        }
        if (!pm->has_data) {
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_SKIPPED, NULL);
        }
        if (!pm->archived) {
            char err[CONFIG_STR_MAX];
            snprintf(err, sizeof(err), "%s",
                     pm->error[0] ? pm->error : "archive failed");
            res->archived = 0;
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_PREP_FAILED,
                err);
        }
        res->archived = 1;
        snprintf(res->archive_path, sizeof(res->archive_path), "%s",
                 pm->archive_path);
        snprintf(ctx->archive_path, sizeof(ctx->archive_path), "%s",
                 pm->archive_path);
        char send_err[CONFIG_STR_MAX];
        send_err[0] = '\0';
        char *text = pr->text;
        pr->text = NULL;
        int src = feishu_send_text_async(cfg, text ? text : "", send_err,
                                         sizeof(send_err));
        free(text);
        report_prep_free(pr);
        ctx->prep = NULL;
        if (src != MTRTOOL_OK) {
            char err[CONFIG_STR_MAX];
            snprintf(err, sizeof(err), "%s",
                     send_err[0]
                         ? send_err
                         : mtrtool_status_str((mtrtool_status_t)src));
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_SEND_FAILED,
                err);
        }
        ctx->phase = REPORT_PHASE_SEND;
        return 0;
    }
    if (ctx->phase == REPORT_PHASE_FINALIZE) {
        report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
        if (!fz) {
            report_fill_result_common(res, now_epoch);
            res->archived = 1;
            snprintf(res->error, sizeof(res->error), "%s",
                     "report finalization failed");
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (fz->launch_pending) {
            if (report_finalize_launch(cfg, lang, fz) != 0) {
                fz->launch_pending = 1;
                return 0;
            }
        }
        if (!report_finalize_step(fz)) {
            report_finalize_note_persist_failure(fz, lang);
            return 0;
        }
        report_finalize_note_persist_failure(fz, lang);
        if (fz->failed && !fz->done && !fz->proof_ready) {
            /* Finalizer died before a durable stage: relaunch it rather than
               releasing report.lock without proof/retry state. */
            fz->failed = 0;
            fz->exited = 0;
            fz->got = 0;
            fz->fd = -1;
            fz->pid = 0;
            fz->launch_pending = 1;
            if (report_finalize_launch(cfg, lang, fz) != 0) {
                fz->launch_pending = 1;
            }
            return 0;
        }
        report_fill_result_common(res, now_epoch);
        const report_finalize_msg_t *rm = NULL;
        if (fz->done) {
            rm = &fz->msg;
        } else if (fz->proof_ready) {
            rm = &fz->proof_msg;
        }
        int outcome = rm ? rm->outcome : REPORT_FINALIZE_SEND_FAILED;
        res->archived =
            (outcome == REPORT_FINALIZE_SENT ||
             outcome == REPORT_FINALIZE_SEND_FAILED)
                ? 1
                : 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s",
                 ctx->today_date);
        snprintf(res->archive_path, sizeof(res->archive_path), "%s",
                 ctx->archive_path);
        if (!rm) {
            res->sent = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     "report finalization failed");
        } else if (outcome == REPORT_FINALIZE_SENT) {
            if (rm->has_state) {
                report_async_apply_finalize_state(ctx, rm);
            }
            res->sent = 1;
            if (rm->state_save_failed) {
                res->state_save_failed = 1;
                snprintf(res->error, sizeof(res->error), "%s", rm->detail);
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         rm->detail);
                ctx->last_state_error_epoch = now_epoch;
            }
        } else if (outcome == REPORT_FINALIZE_SKIPPED) {
            if (rm->has_state) ctx->state = rm->state;
            res->no_data = 1;
            res->sent = 0;
        } else {
            if (rm->has_state) report_async_apply_finalize_state(ctx, rm);
            res->sent = 0;
            snprintf(res->error, sizeof(res->error), "%s", rm->error);
            if (rm->state_save_failed) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         rm->detail);
            }
        }
        report_finalize_free(fz);
        ctx->finalize = NULL;
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        ctx->state_retry = ctx->state_dirty ? 1 : 0;
        report_release_lock(ctx);
        return 1;
    }
    if (ctx->phase != REPORT_PHASE_SEND) return 0;
    if (feishu_has_async()) {
        if (!feishu_poll_async()) return 0;
    }
    report_fill_result_common(res, now_epoch);
    res->archived = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s",
             ctx->today_date);
    snprintf(res->archive_path, sizeof(res->archive_path), "%s",
             ctx->archive_path);
    int send_success = (feishu_async_state() == FEISHU_ASYNC_SUCCESS);
    char reason[CONFIG_STR_MAX];
    reason[0] = '\0';
    if (!send_success) {
        const char *r = feishu_async_message();
        snprintf(reason, sizeof(reason), "%s",
                 r && r[0] ? r : mtrtool_status_str(MTRTOOL_ERR_IO));
    }
    int outcome = send_success ? REPORT_FINALIZE_SENT
                               : REPORT_FINALIZE_SEND_FAILED;
    if (report_finalize_start_ex(cfg, lang, now_epoch, outcome,
                                 send_success ? NULL : reason, ctx) != 0) {
        res->sent = 0;
        snprintf(res->error, sizeof(res->error), "%s",
                 "report finalization queue failed");
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
        return 1;
    }
    return 0;
}

int report_async_retry_state(const config_t *cfg, i18n_lang_t lang,
                             int64_t now_epoch, report_async_t *ctx,
                             report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || (!ctx->state_retry && !ctx->state_dirty)) {
        return 0;
    }
    report_fill_result_common(res, now_epoch);
    res->attempted = 1;
    res->archived = 1;
    res->sent = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s",
             ctx->today_date);
    snprintf(res->archive_path, sizeof(res->archive_path), "%s",
             ctx->archive_path);
    storage_lock_t local;
    storage_lock_init(&local);
    int have_local = 0;
    if (!ctx->lock_held) {
        int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &local);
        if (lrc == STORAGE_ERR_LOCKED) return 0;
        if (lrc != STORAGE_OK) return 0;
        have_local = 1;
    }
    storage_state_t disk;
    storage_state_init(&disk);
    (void)storage_state_load(cfg->storage_dir, &disk);
    storage_state_t merged;
    report_state_merge(&disk, &ctx->state, &merged);
    int sav = storage_state_save(cfg->storage_dir, &merged);
    if (have_local) storage_lock_release(&local);
    if (sav == STORAGE_OK) {
        ctx->state = merged;
        report_mark_clean(ctx);
        return 1;
    }
    res->state_save_failed = 1;
    if (ctx->last_state_error_epoch == 0 ||
        now_epoch - ctx->last_state_error_epoch >= 60) {
        ctx->last_state_error_epoch = now_epoch;
        snprintf(res->error, sizeof(res->error), "%s", storage_strerror(sav));
        report_state_save_error_event(cfg, lang, now_epoch, res->error);
    }
    return 0;
}

static void report_bg_reap_kill(int *pid) {
    if (!pid || *pid <= 0) return;
    int st = 0;
    pid_t r = waitpid(*pid, &st, WNOHANG);
    if (r == *pid || (r < 0 && errno == ECHILD)) {
        *pid = 0;
        return;
    }
    kill(*pid, SIGKILL);
    for (int i = 0; i < 20; i++) {
        r = waitpid(*pid, &st, WNOHANG);
        if (r == *pid || (r < 0 && errno == ECHILD)) break;
        usleep(1000);
    }
    *pid = 0;
}

static int report_finalize_poll_budget(report_finalize_t *fz, int budget_ms) {
    if (!fz) return 1;
    int loops = budget_ms / 5;
    if (loops < 1) loops = 1;
    for (int i = 0; i < loops; i++) {
        if (report_finalize_step(fz)) return 1;
        if (fz->pid <= 0 && !fz->done && !fz->failed) return 1;
        usleep(5000);
    }
    return report_finalize_step(fz);
}

static int report_finalize_apply_cancel_ctx(report_async_t *ctx,
                                           const report_finalize_msg_t *msg) {
    if (!ctx || !msg) return STORAGE_ERR_IO;
    int outcome = msg->outcome;
    int rc = STORAGE_OK;
    if (outcome == REPORT_FINALIZE_SENT && msg->proof_failed) {
        rc = STORAGE_ERR_IO;
    }
    if ((outcome == REPORT_FINALIZE_SEND_FAILED ||
         outcome == REPORT_FINALIZE_PREP_FAILED) &&
        msg->state_save_failed) {
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) return rc;
    if (outcome == REPORT_FINALIZE_SENT ||
        outcome == REPORT_FINALIZE_SEND_FAILED ||
        outcome == REPORT_FINALIZE_PREP_FAILED) {
        if (msg->has_state) report_async_apply_finalize_state(ctx, msg);
    } else if (outcome == REPORT_FINALIZE_SKIPPED && msg->has_state) {
        ctx->state = msg->state;
    }
    return STORAGE_OK;
}

/* Synchronous shutdown fallback when no finalizer worker could be launched or
 * it died before publishing its durable stage. Persists receipt+state (or
 * failure/backoff state) without blocking on any diagnostic event append. */
static int report_cancel_sync_finalize(const config_t *cfg, int64_t now_epoch,
                                       report_async_t *ctx,
                                       report_finalize_t *fz) {
    report_finalize_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_FINALIZE_MAGIC;
    msg.outcome = fz->outcome;
    msg.has_state = 1;
    storage_state_t st = fz->state;
    if (fz->outcome == REPORT_FINALIZE_SENT) {
        int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
        char rec_err[CONFIG_STR_MAX], state_err[64];
        rec_err[0] = '\0';
        state_err[0] = '\0';
        report_persist_delivery_proof_raw(cfg, fz->now_epoch, fz->today_date,
                                          fz->archive_path, &st, &rec_rc,
                                          rec_err, sizeof(rec_err), &sav_rc,
                                          state_err, sizeof(state_err));
        msg.success_sent = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed =
            (rec_rc != STORAGE_OK && sav_rc != STORAGE_OK) ? 1 : 0;
        report_finalize_detail(rec_rc, rec_err, sav_rc, state_err,
                               STORAGE_OK, NULL, msg.detail,
                               sizeof(msg.detail));
    } else if (fz->outcome == REPORT_FINALIZE_SKIPPED) {
        msg.skipped = 1;
        msg.state = st;
        msg.state_save_failed = 0;
        msg.state_dirty = 0;
    } else {
        snprintf(msg.error, sizeof(msg.error), "%s",
                 fz->reason[0] ? fz->reason : "report failed");
        report_state_mark_failed(&st, fz->today_date, fz->now_epoch);
        int sav_rc = storage_state_save(cfg->storage_dir, &st);
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        if (sav_rc != STORAGE_OK) {
            snprintf(msg.detail, sizeof(msg.detail), "%s",
                     storage_strerror(sav_rc));
        }
    }
    (void)now_epoch;
    int rc = report_finalize_apply_cancel_ctx(ctx, &msg);
    if (rc != STORAGE_OK) {
        fz->persist_failed = 1;
        snprintf(fz->persist_detail, sizeof(fz->persist_detail), "%s",
                 msg.detail[0] ? msg.detail
                               : (msg.error[0] ? msg.error
                                               : "storage unavailable"));
    }
    return rc;
}

#define REPORT_FINALIZE_PERSIST_WAIT_MS 3000

static int report_cancel_finish_finalize(const config_t *cfg,
                                         i18n_lang_t lang, int64_t now_epoch,
                                         report_async_t *ctx,
                                         report_finalize_t *fz,
                                         int event_budget_ms) {
    if (!fz) return STORAGE_OK;
    if (fz->launch_pending && cfg) {
        if (report_finalize_launch(cfg, lang, fz) == 0) {
            fz->launch_pending = 0;
        } else {
            fz->launch_pending = 1;
        }
    }
    int waited_ms = 0;
    if (!fz->launch_pending) {
        while (!fz->proof_ready && !fz->done && !fz->failed &&
               waited_ms < REPORT_FINALIZE_PERSIST_WAIT_MS) {
            report_try_recv_lock_fd(ctx);
            (void)report_finalize_step(fz);
            report_finalize_note_persist_failure(fz, lang);
            if (fz->proof_ready || fz->done || fz->failed) break;
            usleep(5000);
            waited_ms += 5;
        }
    }
    /* Only a stage that confirmed required persistence (or a completed
       skipped/durable result) may be used to abandon the event append and
       release report.lock. Otherwise retry required persistence in the
       parent until the bounded deadline. */
    for (;;) {
        if (fz->proof_ready || fz->done) break;
        int s_rc = report_cancel_sync_finalize(cfg, now_epoch, ctx, fz);
        report_finalize_note_persist_failure(fz, lang);
        if (s_rc == STORAGE_OK) {
            report_finalize_reap_kill(fz);
            return STORAGE_OK;
        }
        if (waited_ms >= REPORT_FINALIZE_PERSIST_WAIT_MS) {
            return s_rc; /* keep finalizer/lock state for explicit failure */
        }
        if (!fz->launch_pending && !fz->failed) {
            report_try_recv_lock_fd(ctx);
            (void)report_finalize_step(fz);
            report_finalize_note_persist_failure(fz, lang);
            if (fz->proof_ready || fz->done) break;
        }
        usleep(50000);
        waited_ms += 50;
    }
    int rc = STORAGE_OK;
    if (fz->proof_ready) {
        if (!fz->done && !fz->failed && event_budget_ms > 0) {
            (void)report_finalize_poll_budget(fz, event_budget_ms);
        }
        const report_finalize_msg_t *rm =
            fz->done ? &fz->msg : &fz->proof_msg;
        rc = report_finalize_apply_cancel_ctx(ctx, rm);
        if (!fz->done) report_finalize_reap_kill(fz);
    } else if (fz->done) {
        rc = report_finalize_apply_cancel_ctx(ctx, &fz->msg);
        if (fz->pid > 0) report_finalize_reap_kill(fz);
    } else {
        int s_rc = report_cancel_sync_finalize(cfg, now_epoch, ctx, fz);
        if (s_rc == STORAGE_OK) {
            report_finalize_reap_kill(fz);
            rc = STORAGE_OK;
        } else {
            report_finalize_note_persist_failure(fz, lang);
            rc = s_rc; /* keep finalizer/lock state */
        }
    }
    return rc;
}

int report_async_cancel_at(const config_t *cfg, i18n_lang_t lang,
                           int64_t now_epoch, report_async_t *ctx) {
    if (!ctx) return STORAGE_OK;
    int cancel_rc = STORAGE_OK;
    int retain_finalize = 0;
    report_try_recv_lock_fd(ctx);
    if (ctx->phase == REPORT_PHASE_PREP) {
        report_prep_t *pr = (report_prep_t *)ctx->prep;
        if (pr) {
            if (pr->fd >= 0) close(pr->fd);
            pr->fd = -1;
            if (pr->pid > 0) {
                kill(pr->pid, SIGKILL);
                for (int i = 0; i < 20; i++) {
                    int st = 0;
                    pid_t r = waitpid(pr->pid, &st, WNOHANG);
                    if (r == pr->pid || (r < 0 && errno == ECHILD)) {
                        pr->pid = 0;
                        break;
                    }
                    usleep(1000);
                }
            }
            report_prep_free(pr);
            ctx->prep = NULL;
        }
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
    } else if (ctx->phase == REPORT_PHASE_SEND) {
        int completed = 0;
        if (feishu_has_async()) {
            for (int i = 0; i < 8; i++) {
                if (feishu_poll_async()) {
                    completed = 1;
                    break;
                }
                if (!feishu_has_async()) break;
                usleep(1000);
            }
            if (!completed && !feishu_has_async()) {
                feishu_async_state_t st = feishu_async_state();
                if (st == FEISHU_ASYNC_SUCCESS ||
                    st == FEISHU_ASYNC_FAILED) {
                    completed = 1;
                }
            }
        } else {
            feishu_async_state_t st = feishu_async_state();
            if (st == FEISHU_ASYNC_SUCCESS || st == FEISHU_ASYNC_FAILED) {
                completed = 1;
            }
        }
        int success = completed && feishu_async_state() == FEISHU_ASYNC_SUCCESS;
        char reason[CONFIG_STR_MAX];
        reason[0] = '\0';
        if (!completed) {
            feishu_cancel_async();
            snprintf(reason, sizeof(reason), "%s", "canceled");
        } else if (!success) {
            const char *r = feishu_async_message();
            snprintf(reason, sizeof(reason), "%s",
                     r && r[0] ? r : mtrtool_status_str(MTRTOOL_ERR_IO));
        }
        if (cfg && report_finalize_start_ex(
                       cfg, lang, now_epoch,
                       success ? REPORT_FINALIZE_SENT
                               : REPORT_FINALIZE_SEND_FAILED,
                       success ? NULL : reason, ctx) == 0) {
            report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
            int frc = report_cancel_finish_finalize(cfg, lang, now_epoch, ctx,
                                                    fz, 300);
            if (frc != STORAGE_OK) {
                cancel_rc = frc;
                retain_finalize = 1;
            } else {
                report_finalize_free(fz);
                ctx->finalize = NULL;
            }
        } else if (cfg) {
            cancel_rc = STORAGE_ERR_IO;
        }
        if (!retain_finalize) {
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
        }
    } else if (ctx->phase == REPORT_PHASE_FINALIZE) {
        report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
        if (fz) {
            int frc = report_cancel_finish_finalize(cfg, lang, now_epoch, ctx,
                                                    fz, 250);
            if (frc != STORAGE_OK) {
                cancel_rc = frc;
                retain_finalize = 1;
            } else {
                report_finalize_free(fz);
                ctx->finalize = NULL;
            }
        }
        if (!retain_finalize) {
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
        }
    }
    report_bg_reap_kill(&ctx->reconcile_pid);
    if (ctx->bg_reconcile) {
        report_prep_t *pr = (report_prep_t *)ctx->bg_reconcile;
        if (pr->fd >= 0) close(pr->fd);
        pr->fd = -1;
        report_prep_free(pr);
        ctx->bg_reconcile = NULL;
    }
    report_bg_reap_kill(&ctx->save_pid);
    ctx->state_retry = ctx->state_dirty ? 1 : 0;
    if (!retain_finalize) report_release_lock(ctx);
    if (cancel_rc != STORAGE_OK) {
        char emsg[512];
        i18n_format_for(lang, emsg, sizeof(emsg), "report.err.cancel_state",
                        storage_strerror(cancel_rc));
        fputs(emsg, stderr);
        fflush(stderr);
    }
    return cancel_rc;
}

int report_async_cancel(const config_t *cfg, i18n_lang_t lang,
                        report_async_t *ctx) {
    return report_async_cancel_at(cfg, lang, util_now_epoch(), ctx);
}

static int report_bg_start_reconcile(const config_t *cfg, i18n_lang_t lang,
                                     int64_t now_epoch, report_async_t *ctx) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        report_prep_child_run(cfg, lang, now_epoch, pfd[1], -1, -1,
                              parent_pid, REPORT_MODE_RECONCILE, NULL, 0, 0,
                              0, 0, 0, 1, 0);
        _exit(1);
    }
    close(pfd[1]);
    report_prep_t *pr = calloc(1, sizeof(*pr));
    if (!pr) {
        kill(pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        close(pfd[0]);
        return -1;
    }
    pr->pid = pid;
    pr->fd = pfd[0];
    pr->control_fd = -1;
    ctx->bg_reconcile = pr;
    ctx->reconcile_pid = pid;
    return 0;
}

static void report_bg_state_saver_child(const config_t *cfg,
                                        const storage_state_t *snapshot,
                                        pid_t parent_pid) {
    (void)report_child_sanitize_fds(-1, parent_pid);
    storage_lock_t lock;
    storage_lock_init(&lock);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lock);
    if (lrc == STORAGE_ERR_LOCKED) _exit(2);
    if (lrc != STORAGE_OK) _exit(1);
    storage_state_t disk;
    storage_state_init(&disk);
    (void)storage_state_load(cfg->storage_dir, &disk);
    storage_state_t merged;
    report_state_merge(&disk, snapshot, &merged);
    int rc = storage_state_save(cfg->storage_dir, &merged);
    storage_lock_release(&lock);
    _exit(rc == STORAGE_OK ? 0 : 1);
}

static int report_bg_start_save(const config_t *cfg, report_async_t *ctx) {
    pid_t parent_pid = getpid();
    storage_state_t snapshot = ctx->state;
    uint64_t gen = ctx->state_generation;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        report_bg_state_saver_child(cfg, &snapshot, parent_pid);
        _exit(1);
    }
    ctx->save_pid = (int)pid;
    ctx->save_generation = gen;
    return 0;
}

void report_async_maintenance(const config_t *cfg, i18n_lang_t lang,
                              int64_t now_epoch, report_async_t *ctx) {
    if (!cfg || !ctx || !cfg->storage_enabled) return;
    if (!ctx->reconcile_started && !ctx->in_flight) {
        ctx->reconcile_started = 1;
        if (report_bg_start_reconcile(cfg, lang, now_epoch, ctx) != 0) {
            ctx->next_reconcile_epoch = now_epoch + 1;
        }
    } else if (ctx->reconcile_started && !ctx->reconcile_done &&
               !ctx->bg_reconcile &&
               !ctx->in_flight && now_epoch >= ctx->next_reconcile_epoch) {
        if (report_bg_start_reconcile(cfg, lang, now_epoch, ctx) != 0) {
            ctx->next_reconcile_epoch = now_epoch + 1;
        }
    }
    if (ctx->bg_reconcile) {
        report_prep_t *pr = (report_prep_t *)ctx->bg_reconcile;
        if (report_prep_step(pr)) {
            if (!pr->failed && pr->have_header) {
                report_prep_msg_t *pm = &pr->msg;
                if (pm->rc == STORAGE_OK && pm->has_state) {
                    storage_state_t merged;
                    report_state_merge(&pm->state, &ctx->state, &merged);
                    ctx->state = merged;
                    if (pm->state_save_failed) {
                        report_note_dirty(ctx, &ctx->state, pm->state_error);
                    } else if (ctx->state_dirty) {
                        /* keep dirty; background saver persists merged */
                    } else {
                        report_mark_clean(ctx);
                    }
                    if (pm->reconcile_incomplete) {
                        ctx->scan_incomplete_until = now_epoch + 300;
                    }
                    ctx->reconcile_done = 1;
                } else if (pm->rc == STORAGE_ERR_LOCKED) {
                    ctx->next_reconcile_epoch = now_epoch + 1;
                } else {
                    ctx->next_reconcile_epoch = now_epoch + 1;
                }
            } else {
                ctx->next_reconcile_epoch = now_epoch + 1;
            }
            report_prep_free(pr);
            ctx->bg_reconcile = NULL;
            ctx->reconcile_pid = 0;
        }
    }
    if (ctx->save_pid > 0) {
        int st = 0;
        pid_t r = waitpid(ctx->save_pid, &st, WNOHANG);
        if (r == ctx->save_pid) {
            ctx->save_pid = 0;
            int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            if (ok) {
                if (ctx->state_generation == ctx->save_generation) {
                    report_mark_clean(ctx);
                } else {
                    ctx->next_save_epoch = now_epoch;
                }
            } else {
                ctx->next_save_epoch = now_epoch + 1;
            }
        } else if (r < 0 && errno == ECHILD) {
            ctx->save_pid = 0;
            ctx->next_save_epoch = now_epoch + 1;
        }
    }
    if (ctx->state_dirty && ctx->save_pid <= 0 && !ctx->in_flight &&
        now_epoch >= ctx->next_save_epoch) {
        if (report_bg_start_save(cfg, ctx) != 0) {
            ctx->next_save_epoch = now_epoch + 1;
        }
    }
}

int report_async_sending(const report_async_t *ctx) {
    return ctx && ctx->in_flight && ctx->phase == REPORT_PHASE_SEND;
}

int report_reconcile_startup(const config_t *cfg, i18n_lang_t lang,
                             int64_t now_epoch) {
    if (!cfg || !cfg->storage_enabled || now_epoch < 0) return STORAGE_OK;
    storage_lock_t lock;
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 1000, &lock);
    if (lrc == STORAGE_ERR_LOCKED) return STORAGE_OK;
    if (lrc != STORAGE_OK) return lrc;
    storage_state_t fresh;
    storage_state_init(&fresh);
    int loadrc = storage_state_load(cfg->storage_dir, &fresh);
    if (loadrc != STORAGE_OK) {
        storage_state_init(&fresh);
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    int save_failed = 0, incomplete = 0;
    char detail[64];
    report_reconcile_locked(cfg, lang, &fresh, now_epoch, &save_failed,
                            detail, sizeof(detail), &incomplete);
    storage_lock_release(&lock);
    return STORAGE_OK;
}

int report_attempt(const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
                   storage_state_t *state, int manual,
                   report_attempt_result_t *res) {
    if (!cfg || !state || !res || now_epoch < 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    /* Serialize all report sends (daemon or manual) and reload fresh state
       under the same lock so concurrent processes cannot lose updates or
       resend the same day. */
    storage_lock_t lock;
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 5000, &lock);
    if (lrc != STORAGE_OK) return lrc;
    storage_state_t fresh;
    storage_state_init(&fresh);
    int loadrc = storage_state_load(cfg->storage_dir, &fresh);
    if (loadrc != STORAGE_OK) {
        storage_state_init(&fresh);
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    int rec_save_failed = 0, rec_incomplete = 0;
    char rec_detail[64];
    report_reconcile_locked(cfg, lang, &fresh, now_epoch, &rec_save_failed,
                            rec_detail, sizeof(rec_detail), &rec_incomplete);
    char today[16];
    format_today_date(now_epoch, today);
    report_pending_t mpend;
    int mprc = report_pending_read(cfg, &mpend);
    if (mprc == 1 && fresh.last_report_date[0] != '\0' &&
        strcmp(fresh.last_report_date, today) >= 0 &&
        strcmp(mpend.date, fresh.last_report_date) <= 0) {
        (void)report_pending_clear(cfg);
        mprc = 0;
    }
    if (fresh.last_report_date[0] != '\0' &&
        strcmp(today, fresh.last_report_date) <= 0) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        res->already_sent = 1;
        res->attempted = 0;
        if (rec_save_failed) {
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error), "%s", rec_detail);
        }
        *state = fresh;
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (mprc < 0) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s", today);
        res->attempted = 0;
        res->pending_unconfirmed = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "report.pending unreadable/corrupt");
        *state = fresh;
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (mprc == 1 && strcmp(mpend.date, today) >= 0) {
        if (strcmp(mpend.status, "failed") == 0) {
            int already_merge =
                strcmp(fresh.pending_report_date, mpend.date) == 0 &&
                fresh.report_fail_count >= mpend.attempt &&
                fresh.report_last_attempt_epoch >= mpend.attempt_ts;
            if (!already_merge) {
                snprintf(fresh.pending_report_date,
                         sizeof(fresh.pending_report_date), "%s",
                         mpend.date);
                if (fresh.report_fail_count < mpend.attempt) {
                    fresh.report_fail_count = mpend.attempt;
                }
                if (fresh.report_last_attempt_epoch < mpend.attempt_ts) {
                    fresh.report_last_attempt_epoch = mpend.attempt_ts;
                }
                int msave = storage_state_save(cfg->storage_dir, &fresh);
                if (msave == STORAGE_OK) {
                    (void)report_pending_clear(cfg);
                } else {
                    rec_save_failed = 1;
                    snprintf(rec_detail, sizeof(rec_detail), "%s",
                             storage_strerror(msave));
                }
            } else {
                (void)report_pending_clear(cfg);
            }
            int in_backoff =
                fresh.report_last_attempt_epoch > 0 &&
                now_epoch >= fresh.report_last_attempt_epoch &&
                now_epoch - fresh.report_last_attempt_epoch <
                    REPORT_RETRY_INTERVAL_SECONDS;
            if (fresh.report_fail_count >= REPORT_RETRY_MAX_ATTEMPTS ||
                in_backoff) {
                memset(res, 0, sizeof(*res));
                res->now_epoch = now_epoch;
                res->window_end = now_epoch;
                res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
                if (res->window_start < 0) res->window_start = 0;
                snprintf(res->today_date, sizeof(res->today_date), "%s",
                         today);
                snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                         mpend.date);
                res->attempted = 0;
                res->pending_backoff = 1;
                snprintf(res->error, sizeof(res->error), "%s",
                         "pending failure retry backoff or max attempts");
                *state = fresh;
                storage_lock_release(&lock);
                return STORAGE_OK;
            }
        } else {
            memset(res, 0, sizeof(*res));
            res->now_epoch = now_epoch;
            res->window_end = now_epoch;
            res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
            if (res->window_start < 0) res->window_start = 0;
            snprintf(res->today_date, sizeof(res->today_date), "%s", today);
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     mpend.date);
            res->attempted = 0;
            res->pending_unconfirmed = 1;
            snprintf(res->error, sizeof(res->error), "%s",
                     "pending report delivery requires manual confirmation");
            *state = fresh;
            storage_lock_release(&lock);
            return STORAGE_OK;
        }
    }
    {
        int state_retry = fresh.pending_report_date[0] != '\0' &&
                          strcmp(fresh.pending_report_date, today) == 0;
        int state_cap = state_retry &&
                        fresh.report_fail_count >= REPORT_RETRY_MAX_ATTEMPTS;
        int state_backoff =
            state_retry && fresh.report_last_attempt_epoch > 0 &&
            now_epoch >= fresh.report_last_attempt_epoch &&
            now_epoch - fresh.report_last_attempt_epoch <
                REPORT_RETRY_INTERVAL_SECONDS;
        if (state_cap || state_backoff) {
            memset(res, 0, sizeof(*res));
            res->now_epoch = now_epoch;
            res->window_end = now_epoch;
            res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
            if (res->window_start < 0) res->window_start = 0;
            snprintf(res->today_date, sizeof(res->today_date), "%s", today);
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     today);
            res->attempted = 0;
            res->pending_backoff = 1;
            snprintf(res->error, sizeof(res->error), "%s",
                     "failure retry backoff or max attempts");
            *state = fresh;
            storage_lock_release(&lock);
            return STORAGE_OK;
        }
    }
    if (rec_incomplete) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        res->attempted = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "delivery evidence scan incomplete");
        if (rec_save_failed) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rec_detail);
        }
        *state = fresh;
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    int rc = report_core_begin(cfg, lang, now_epoch, &fresh, manual, 0, res,
                               NULL);
    *state = fresh;
    storage_lock_release(&lock);
    return rc;
}

int report_cli_run(const config_t *cfg, int send) {
    if (!cfg) return 1;
    i18n_lang_t lang = strcmp(cfg->language, "en") == 0 ? I18N_LANG_EN
                                                        : I18N_LANG_ZH;
    if (!cfg->storage_enabled) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.storage_disabled");
        fputs(msg, stderr);
        return 1;
    }
    int64_t now = util_now_epoch();
    if (!send) {
        char *text = NULL;
        report_meta_t meta;
        int rc = report_generate(cfg, lang, now,
                                 REPORT_DEFAULT_WINDOW_SECONDS, &text, &meta);
        if (rc != STORAGE_OK || !text) {
            char msg[512];
            i18n_format_for(lang, msg, sizeof(msg), "report.err.generate",
                            storage_strerror(rc));
            fputs(msg, stderr);
            return 1;
        }
        if (!meta.has_data) {
            char msg[512];
            i18n_format_for(lang, msg, sizeof(msg), "report.err.no_data");
            fputs(msg, stderr);
            free(text);
            return 1;
        }
        fputs(text, stdout);
        if (text[0] == '\0' || text[strlen(text) - 1] != '\n') {
            fputc('\n', stdout);
        }
        fflush(stdout);
        free(text);
        return 0;
    }
    char errdetail[256];
    if (storage_ensure_dirs(cfg->storage_dir, errdetail, sizeof(errdetail)) !=
        STORAGE_OK) {
        char msg[768];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.storage_init",
                        errdetail);
        fputs(msg, stderr);
        return 1;
    }
    storage_state_t state;
    storage_state_init(&state);
    report_attempt_result_t res;
    int rc = report_attempt(cfg, lang, now, &state, 1, &res);
    if (rc != STORAGE_OK) {
        if (rc == STORAGE_ERR_LOCKED) {
            char msg[512];
            i18n_format_for(lang, msg, sizeof(msg), "report.err.locked");
            fputs(msg, stderr);
            return 1;
        }
        char msg[768];
        i18n_format_for(lang, msg, sizeof(msg), "report.failed",
                        storage_strerror(rc));
        fputs(msg, stderr);
        return 1;
    }
    if (res.no_data) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.no_data");
        fputs(msg, stderr);
        return 1;
    }
    if (res.pending_unconfirmed) {
        char msg[STORAGE_PATH_MAX + 1024];
        i18n_format_for(lang, msg, sizeof(msg),
                        "report.err.pending_unconfirmed",
                        res.pending_date[0] ? res.pending_date
                                            : res.today_date,
                        cfg->storage_dir);
        fputs(msg, stderr);
        return 1;
    }
    if (res.pending_backoff) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.pending_backoff",
                        res.pending_date[0] ? res.pending_date
                                            : res.today_date);
        fputs(msg, stderr);
        return 1;
    }
    if (res.already_sent) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.already_sent");
        fputs(msg, stderr);
        return 1;
    }
    if (!res.sent && res.state_save_failed) {
        char msg[2048];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.failed_state",
                        res.error, res.state_error);
        fputs(msg, stderr);
        return 1;
    }
    if (res.sent && res.state_save_failed) {
        char msg[1024];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.state_save",
                        res.error);
        fputs(msg, stderr);
        return 1;
    }
    if (!res.sent) {
        char msg[1024];
        i18n_format_for(lang, msg, sizeof(msg), "report.failed", res.error);
        fputs(msg, stderr);
        return 1;
    }
    char msg[STORAGE_PATH_MAX + 128];
    i18n_format_for(lang, msg, sizeof(msg), "report.sent",
                    res.archive_path);
    fputs(msg, stdout);
    fflush(stdout);
    return 0;
}
