#include "report.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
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
    double up = NAN;
    if (fscanf(fp, "%lf", &up) != 1) up = NAN;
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
            if (ctx->cur_peak.count == 0 || rec->epoch < ctx->cur_first) {
                ctx->cur_first = rec->epoch;
            }
            if (ctx->cur_peak.count == 0 || rec->epoch > ctx->cur_last) {
                ctx->cur_last = rec->epoch;
            }
        } else if (rec->epoch >= ctx->prev_start &&
                   rec->epoch <= ctx->prev_end) {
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

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char name[STORAGE_SERVICE_NAME_MAX];
    char path[STORAGE_SERVICE_PATH_MAX];
    double peak_mem;
    double peak_cpu;
    size_t records;
} service_entry_t;

typedef struct {
    service_entry_t *items;
    size_t count;
    size_t cap;
} service_list_t;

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
    m.host_records = hs.count;
    m.has_data = hs.count > 0 ? 1 : 0;
    if (m.has_data) {
        int64_t first = hs.first_epoch;
        int64_t last = hs.last_epoch;
        m.first_epoch = first;
        m.last_epoch = last;
        if (first > start + (int64_t)raw_interval * 2) {
            m.data_less_than_window = 1;
            m.window_start = first;
        }
        int64_t span = now_epoch - m.window_start;
        if (span < 0) span = 0;
        m.expected_records = (size_t)(span / raw_interval) + 1;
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
            int64_t tol = (int64_t)raw_interval * 2;
            int cur_cov = scan.cur_peak.count > 0 &&
                          scan.cur_first <= effective_start + tol &&
                          scan.cur_last >= now_epoch - tol;
            int prev_cov = scan.prev_peak.count > 0 &&
                           scan.prev_start >= 0 &&
                           scan.prev_first <= scan.prev_start + tol &&
                           scan.prev_last >= scan.prev_end - tol;
            me->compare_ok =
                (!m.data_less_than_window && cur_cov && prev_cov) ? 1 : 0;
            mounts.count++;
        }
    }
    hash_list_free(&mount_hashes);

    /* Services. */
    service_list_t services;
    memset(&services, 0, sizeof(services));
    hash_list_t svc_hashes;
    memset(&svc_hashes, 0, sizeof(svc_hashes));
    if (rc == STORAGE_OK) {
        rc = storage_list_series(cfg->storage_dir, STORAGE_KIND_SERVICE,
                                 collect_hash_cb, &svc_hashes);
    }
    if (rc == STORAGE_OK) {
        for (size_t i = 0; i < svc_hashes.count; i++) {
            service_scan_ctx_t scan;
            memset(&scan, 0, sizeof(scan));
            scan.peak_mem = NAN;
            scan.peak_cpu = NAN;
            rc = storage_read_service_range(cfg->storage_dir,
                                            svc_hashes.items[i], effective_start,
                                            now_epoch, service_scan_cb, &scan,
                                            NULL);
            if (rc != STORAGE_OK) break;
            if (scan.records == 0 ||
                (!isfinite(scan.peak_mem) && !isfinite(scan.peak_cpu))) {
                continue;
            }
            if (services.count == services.cap) {
                size_t ncap = services.cap ? services.cap * 2 : 16;
                service_entry_t *ni =
                    realloc(services.items, ncap * sizeof(service_entry_t));
                if (!ni) {
                    rc = STORAGE_ERR_NOMEM;
                    break;
                }
                services.items = ni;
                services.cap = ncap;
            }
            service_entry_t *se = &services.items[services.count];
            memset(se, 0, sizeof(*se));
            snprintf(se->hash, sizeof(se->hash), "%s", svc_hashes.items[i]);
            storage_service_meta_t sm;
            memset(&sm, 0, sizeof(sm));
            if (storage_meta_lookup_service(cfg->storage_dir,
                                            svc_hashes.items[i], &sm) > 0) {
                snprintf(se->path, sizeof(se->path), "%s", sm.path);
                snprintf(se->name, sizeof(se->name), "%s", sm.name);
            }
            if (se->name[0] == '\0') {
                snprintf(se->name, sizeof(se->name), "%s", se->hash);
            }
            se->peak_mem = scan.peak_mem;
            se->peak_cpu = scan.peak_cpu;
            se->records = scan.records;
            services.count++;
        }
    }
    hash_list_free(&svc_hashes);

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
        free(services.items);
        return rc;
    }
    m.mount_count = mounts.count;
    m.service_count = services.count;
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
    if (services.count == 0) {
        rb_line(&rb, lang, "report.services_none");
    } else {
        qsort(services.items, services.count, sizeof(service_entry_t),
              service_entry_cmp);
        size_t top = services.count < 5 ? services.count : 5;
        for (size_t i = 0; i < top; i++) {
            service_entry_t *se = &services.items[i];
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
    free(services.items);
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

static int report_archive_write(const char *storage_dir, int64_t now_epoch,
                                const char *text, char *path_out,
                                size_t path_sz, char *errbuf,
                                size_t errbuf_sz) {
    char errdetail[256];
    if (storage_ensure_dirs(storage_dir, errdetail, sizeof(errdetail)) !=
        STORAGE_OK) {
        snprintf(errbuf, errbuf_sz, "%s", errdetail);
        return STORAGE_ERR_IO;
    }
    char date8[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, date8);
    int hh = 0, mm = 0;
    if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0 ||
        !util_date_valid(date8)) {
        snprintf(errbuf, errbuf_sz, "invalid local time");
        return STORAGE_ERR_INVALID;
    }
    char rel[128];
    snprintf(rel, sizeof(rel), "reports/report-%s-%02d%02d.txt", date8, hh,
             mm);
    char path[STORAGE_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", storage_dir, rel);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        snprintf(errbuf, errbuf_sz, "path too long");
        return STORAGE_ERR_INVALID;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        snprintf(errbuf, errbuf_sz, "%.200s: %.200s", path, strerror(errno));
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    if (write_all_fd(fd, text, strlen(text)) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s: %.200s", path, strerror(errno));
        rc = STORAGE_ERR_IO;
    } else if (fsync(fd) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s: %.200s", path, strerror(errno));
        rc = STORAGE_ERR_IO;
    }
    if (close(fd) != 0 && rc == STORAGE_OK) {
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && path_out && path_sz > 0) {
        snprintf(path_out, path_sz, "%s", path);
    }
    return rc;
}

static void report_event(const config_t *cfg, i18n_lang_t lang,
                         int64_t now_epoch, const char *type,
                         const char *level, const char *message_key,
                         const char *reason) {
    if (!cfg->storage_enabled) return;
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    if (reason) {
        extra.has_reason = 1;
        extra.reason = reason;
    }
    (void)storage_event_append(cfg->storage_dir, now_epoch, type, level,
                               i18n_get_for(lang, message_key), &extra);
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
    char *text = NULL;
    int rc = report_generate(cfg, lang, now_epoch,
                             REPORT_DEFAULT_WINDOW_SECONDS, &text, &res->meta);
    if (rc != STORAGE_OK || !text) {
        snprintf(res->error, sizeof(res->error), "%s", storage_strerror(rc));
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", res->error);
        report_state_mark_failed(state, res->today_date, now_epoch);
        char detail[64];
        if (report_save_state_checked(cfg, lang, now_epoch, state, detail,
                                      sizeof(detail)) != STORAGE_OK) {
            res->state_save_failed = 1;
        }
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
        if (report_save_state_checked(cfg, lang, now_epoch, state, detail,
                                      sizeof(detail)) != STORAGE_OK) {
            res->state_save_failed = 1;
        }
        free(text);
        return STORAGE_OK;
    }
    res->archived = 1;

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
        if (report_save_state_checked(cfg, lang, now_epoch, state, detail,
                                      sizeof(detail)) != STORAGE_OK) {
            res->state_save_failed = 1;
        }
        return STORAGE_OK;
    }

    int src = feishu_send_text(cfg, text, send_err, sizeof(send_err));
    free(text);
    if (src == MTRTOOL_OK) {
        res->sent = 1;
        report_event(cfg, lang, now_epoch, "report_sent", "info",
                     "event.report_sent", NULL);
        report_state_mark_sent(state, res->today_date);
        char detail[64];
        if (report_save_state_checked(cfg, lang, now_epoch, state, detail,
                                      sizeof(detail)) != STORAGE_OK) {
            /* Delivered but state did not persist: report explicitly and do
               not silently treat it as a clean success. */
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error), "%s", detail);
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
    if (report_save_state_checked(cfg, lang, now_epoch, state, detail,
                                  sizeof(detail)) != STORAGE_OK) {
        res->state_save_failed = 1;
    }
    return STORAGE_OK;
}

void report_async_init(report_async_t *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    storage_lock_init(&ctx->lock);
}

int report_async_begin(const config_t *cfg, i18n_lang_t lang,
                       int64_t now_epoch, int daily_hour, int daily_min,
                       int retry_interval_seconds, int max_attempts,
                       int manual, report_async_t *ctx,
                       report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || now_epoch < 0) return STORAGE_ERR_INVALID;
    memset(res, 0, sizeof(*res));
    if (ctx->in_flight || ctx->state_retry) return 0;
    if (feishu_has_async()) return 0; /* an alert send is in flight */
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &ctx->lock);
    if (lrc == STORAGE_ERR_LOCKED) return 0;
    if (lrc != STORAGE_OK) return lrc;
    ctx->lock_held = 1;
    storage_state_t fresh;
    storage_state_init(&fresh);
    int loadrc = storage_state_load(cfg->storage_dir, &fresh);
    if (loadrc != STORAGE_OK) {
        storage_state_init(&fresh);
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    if (!manual) {
        char today[16];
        int is_retry = 0;
        if (!report_should_attempt(&fresh, now_epoch, daily_hour, daily_min,
                                   retry_interval_seconds, max_attempts,
                                   today, &is_retry)) {
            storage_lock_release(&ctx->lock);
            ctx->lock_held = 0;
            return 0;
        }
    }
    int rc = report_core_begin(cfg, lang, now_epoch, &fresh, manual, 1, res,
                               ctx);
    if (rc != STORAGE_OK || !res->in_flight) {
        storage_lock_release(&ctx->lock);
        ctx->lock_held = 0;
        return rc;
    }
    ctx->in_flight = 1;
    ctx->last_state_error_epoch = 0;
    return STORAGE_OK;
}

int report_async_poll(const config_t *cfg, i18n_lang_t lang,
                      int64_t now_epoch, report_async_t *ctx,
                      report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || !ctx->in_flight) return 0;
    if (feishu_has_async()) {
        if (!feishu_poll_async()) return 0;
    }
    report_fill_result_common(res, now_epoch);
    res->archived = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s",
             ctx->today_date);
    snprintf(res->archive_path, sizeof(res->archive_path), "%s",
             ctx->archive_path);
    if (feishu_async_state() == FEISHU_ASYNC_SUCCESS) {
        res->sent = 1;
        report_event(cfg, lang, now_epoch, "report_sent", "info",
                     "event.report_sent", NULL);
        report_state_mark_sent(&ctx->state, ctx->today_date);
        ctx->in_flight = 0;
        int sav = storage_state_save(cfg->storage_dir, &ctx->state);
        if (sav == STORAGE_OK) {
            ctx->state_retry = 0;
            if (ctx->lock_held) {
                storage_lock_release(&ctx->lock);
                ctx->lock_held = 0;
            }
            return 1;
        }
        res->state_save_failed = 1;
        snprintf(res->error, sizeof(res->error), "%s", storage_strerror(sav));
        report_state_save_error_event(cfg, lang, now_epoch, res->error);
        ctx->state_retry = 1;
        ctx->last_state_error_epoch = now_epoch;
        return 1;
    }
    const char *reason = feishu_async_message();
    res->sent = 0;
    snprintf(res->error, sizeof(res->error), "%s",
             reason && reason[0] ? reason
                                 : mtrtool_status_str(MTRTOOL_ERR_IO));
    report_event(cfg, lang, now_epoch, "report_failed", "error",
                 "event.report_failed", res->error);
    report_state_mark_failed(&ctx->state, ctx->today_date, now_epoch);
    ctx->in_flight = 0;
    char detail[64];
    if (report_save_state_checked(cfg, lang, now_epoch, &ctx->state, detail,
                                  sizeof(detail)) != STORAGE_OK) {
        res->state_save_failed = 1;
    }
    ctx->state_retry = 0;
    if (ctx->lock_held) {
        storage_lock_release(&ctx->lock);
        ctx->lock_held = 0;
    }
    return 1;
}

int report_async_retry_state(const config_t *cfg, i18n_lang_t lang,
                             int64_t now_epoch, report_async_t *ctx,
                             report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || !ctx->state_retry) return 0;
    report_fill_result_common(res, now_epoch);
    res->attempted = 1;
    res->archived = 1;
    res->sent = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s",
             ctx->today_date);
    snprintf(res->archive_path, sizeof(res->archive_path), "%s",
             ctx->archive_path);
    int sav = storage_state_save(cfg->storage_dir, &ctx->state);
    if (sav == STORAGE_OK) {
        ctx->state_retry = 0;
        if (ctx->lock_held) {
            storage_lock_release(&ctx->lock);
            ctx->lock_held = 0;
        }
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

void report_async_cancel(const config_t *cfg, i18n_lang_t lang,
                         report_async_t *ctx) {
    if (!ctx) return;
    if (ctx->in_flight) {
        feishu_cancel_async();
        if (cfg) {
            report_event(cfg, lang, ctx->now_epoch, "report_failed", "error",
                         "event.report_failed", "canceled");
            report_state_mark_failed(&ctx->state, ctx->today_date,
                                     ctx->now_epoch);
            (void)storage_state_save(cfg->storage_dir, &ctx->state);
        }
        ctx->in_flight = 0;
        ctx->state_retry = 0;
    } else if (ctx->state_retry) {
        if (cfg) (void)storage_state_save(cfg->storage_dir, &ctx->state);
        ctx->state_retry = 0;
    }
    if (ctx->lock_held) {
        storage_lock_release(&ctx->lock);
        ctx->lock_held = 0;
    }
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
    if (res.state_save_failed) {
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
