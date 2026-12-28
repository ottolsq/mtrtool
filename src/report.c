#define _GNU_SOURCE
#include "report.h"

#include <ctype.h>
#include <dirent.h>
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

static void report_diag(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

/* Temporary CI diagnostics: append one line to the file named by
 * MTRTOOL_TEST_REPORT_DIAG when test hooks are enabled. */
static void report_diag(const char *fmt, ...) {
    const char *path = util_test_env("MTRTOOL_TEST_REPORT_DIAG");
    if (!path || !path[0]) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    char buf[1400];
    int n = snprintf(buf, sizeof(buf), "[pid=%ld] ", (long)getpid());
    if (n < 0) n = 0;
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    size_t len = (size_t)n;
    if (m > 0) {
        len += (size_t)m;
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    }
    if (len > 0 && buf[len - 1] != '\n' && len + 1 < sizeof(buf)) {
        buf[len++] = '\n';
    }
    ssize_t wr = write(fd, buf, len);
    (void)wr;
    close(fd);
}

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
    int fd = open("/proc/uptime", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NAN;
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return NAN;
    }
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
    char clean[256 * 3 + 1];
    if (gethostname(tmp, sizeof(tmp) - 1) == 0) {
        tmp[sizeof(tmp) - 1] = '\0';
        util_sanitize_display(tmp, clean, sizeof(clean));
        size_t n = strlen(clean);
        if (n >= outsz) n = outsz - 1;
        memcpy(out, clean, n);
        out[n] = '\0';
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
            util_sanitize_display(sm.name, top_services[i].name,
                                  sizeof(top_services[i].name));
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
            char raw_label[STORAGE_MOUNT_KEY_MAX + STORAGE_MOUNT_LABEL_MAX +
                           8];
            if (me->mount[0] != '\0' && strcmp(me->mount, me->key) != 0) {
                snprintf(raw_label, sizeof(raw_label), "%s (%s)", me->mount,
                         me->key);
            } else {
                snprintf(raw_label, sizeof(raw_label), "%s",
                         me->key[0] ? me->key : me->hash);
            }
            char label[(STORAGE_MOUNT_KEY_MAX + STORAGE_MOUNT_LABEL_MAX + 8) *
                           3 + 1];
            util_sanitize_display(raw_label, label, sizeof(label));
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

static double report_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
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
#define REPORT_FINALIZE_UNKNOWN 4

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
    int32_t state_corrupt;
    int32_t intent_failed;
    int32_t attempt_num;
    int64_t attempt_ts;
    uint64_t attempt_token;
    int32_t prev_attempt;
    int64_t prev_started_ts;
    int64_t prev_updated_ts;
    char pending_date[16];
    char corrupt_entry[128];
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
    uint64_t attempt_token;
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
    const char *forced = util_test_env("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME");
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
        const char *bdir = util_test_env("MTRTOOL_TEST_RECEIPT_BARRIER");
        if (bdir && *bdir) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", bdir);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (bfd >= 0) close(bfd);
            }
        }
        const char *dms = util_test_env("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        long ms = dms && *dms ? strtol(dms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
    return storage_write_atomic_in(cfg->storage_dir, NULL,
                                   REPORT_RECEIPT_NAME, content, (size_t)n,
                                   NULL, 0, errbuf, errbuf_sz);
}

#define REPORT_RECORDS_DIR "report-state"
#define REPORT_RECORD_VERSION 1
#define REPORT_RECORD_MAX_BYTES 512

/* Per-report-date durable state machine records. Each date has its own file
 * <storage>/report-state/YYYY-MM-DD, so D+1 writes can never overwrite or
 * remove D's evidence. Canonical record fields:
 *   version=1
 *   date=YYYY-MM-DD
 *   status=intent|unknown|failed|delivered
 *   attempt=<1..N>          initiated attempts for this date
 *   started_ts=<epoch>      when the attempt was prepared/started
 *   updated_ts=<epoch>      for failed: failure completion time; for
 *                           delivered/unknown: confirmation/transition time
 *   token=<u64>             attempt-generation nonce for pre-send cancel
 *   prev_attempt/prev_started_ts/prev_updated_ts
 *                           failed attempt metadata preserved across intent so
 *                           cancelling before curl startup restores it without
 *                           consuming an attempt.
 * Status semantics: intent/unknown never auto-resend (manual decision needed);
 * failed retains attempt count + 5 min backoff (completion timestamp) and
 * daily 3-attempt cap; delivered is durable delivery proof independent of the
 * legacy state watermark cache. */
typedef struct {
    char date[16];
    int status; /* see REPORT_REC_* status enum below */
    int attempt;
    int64_t started_ts;
    int64_t updated_ts;
    uint64_t token;
    int prev_attempt;
    int64_t prev_started_ts;
    int64_t prev_updated_ts;
} report_date_record_t;

#define REPORT_REC_STATUS_INTENT 1
#define REPORT_REC_STATUS_UNKNOWN 2
#define REPORT_REC_STATUS_FAILED 3
#define REPORT_REC_STATUS_DELIVERED 4

#define REPORT_REC_OK 0
#define REPORT_REC_NONE 1
#define REPORT_REC_CORRUPT 2
#define REPORT_REC_IO 3

static int write_all_fd(int fd, const char *buf, size_t len);

static const char *report_record_status_str(int status) {
    switch (status) {
    case REPORT_REC_STATUS_INTENT: return "intent";
    case REPORT_REC_STATUS_UNKNOWN: return "unknown";
    case REPORT_REC_STATUS_FAILED: return "failed";
    case REPORT_REC_STATUS_DELIVERED: return "delivered";
    default: return NULL;
    }
}

static int report_record_status_parse(const char *s) {
    if (!s) return 0;
    if (strcmp(s, "intent") == 0) return REPORT_REC_STATUS_INTENT;
    if (strcmp(s, "unknown") == 0) return REPORT_REC_STATUS_UNKNOWN;
    if (strcmp(s, "failed") == 0) return REPORT_REC_STATUS_FAILED;
    if (strcmp(s, "delivered") == 0) return REPORT_REC_STATUS_DELIVERED;
    return 0;
}

static uint64_t report_record_token_new(int64_t now_epoch) {
    static uint64_t seq = 0;
    seq++;
    uint64_t v = ((uint64_t)(uint32_t)getpid() << 32) ^
                 (uint64_t)(now_epoch < 0 ? 0 : now_epoch) ^
                 (seq * 0x9e3779b97f4a7c15ULL);
    if (v == 0) v = 1;
    return v;
}

/* Open <storage>/report-state with validated-root + no-follow semantics. When
 * create=0 a missing directory returns STORAGE_OK with *out_fd=-1. Directory
 * creation requires a successful strict fsync of the storage root. */
static int report_records_dir_open(const config_t *cfg, int create,
                                   int *out_fd) {
    if (out_fd) *out_fd = -1;
    if (!cfg || !cfg->storage_enabled || !out_fd) return STORAGE_ERR_INVALID;
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0) {
        int e = errno;
        if (e != ENOENT) {
            report_diag("records_dir_open root_fail dir=%s errno=%d(%s)",
                        cfg->storage_dir, e, strerror(e));
        }
        return e == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    int dfd = openat(rootfd, REPORT_RECORDS_DIR,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0 && errno == ENOENT && create) {
        if (mkdirat(rootfd, REPORT_RECORDS_DIR, 0700) != 0 && errno != EEXIST) {
            int e = errno;
            report_diag("records_dir_open mkdir_fail dir=%s errno=%d(%s)",
                        cfg->storage_dir, e, strerror(e));
            close(rootfd);
            return STORAGE_ERR_IO;
        }
        if (fsync(rootfd) != 0) {
            int e = errno;
            report_diag("records_dir_open fsync_fail dir=%s errno=%d(%s)",
                        cfg->storage_dir, e, strerror(e));
            close(rootfd);
            return STORAGE_ERR_IO;
        }
        dfd = openat(rootfd, REPORT_RECORDS_DIR,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    }
    int saved = errno;
    close(rootfd);
    if (dfd < 0) {
        if (saved != ENOENT) {
            report_diag("records_dir_open open_fail dir=%s create=%d "
                        "errno=%d(%s)",
                        cfg->storage_dir, create, saved, strerror(saved));
        }
        return saved == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    *out_fd = dfd;
    return STORAGE_OK;
}

static int report_record_parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s || s[0] == '-' || s[0] == '+') return -1;
    /* Canonical decimal: reject leading zeros such as "01"/"00". */
    if (s[0] == '0' && s[1] != '\0') return -1;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int report_record_parse_i64(const char *s, int64_t *out) {
    if (!s || !*s || s[0] == '-' || s[0] == '+') return -1;
    if (s[0] == '0' && s[1] != '\0') return -1;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' ||
        v > (unsigned long long)INT64_MAX) {
        return -1;
    }
    *out = (int64_t)v;
    return 0;
}

static int report_record_encode(const report_date_record_t *rec, char *buf,
                                size_t bufsz) {
    if (!rec || !buf || bufsz == 0) return -1;
    const char *st = report_record_status_str(rec->status);
    if (!st || !report_valid_dash_date(rec->date) || rec->attempt < 1 ||
        rec->attempt > 1000000 || rec->started_ts < 0 ||
        rec->updated_ts < rec->started_ts || rec->prev_attempt < 0 ||
        rec->prev_attempt > 1000000) {
        return -1;
    }
    if (rec->prev_attempt == 0) {
        if (rec->prev_started_ts != 0 || rec->prev_updated_ts != 0) return -1;
    } else if (rec->prev_started_ts <= 0 ||
               rec->prev_updated_ts < rec->prev_started_ts) {
        return -1;
    }
    if ((rec->status == REPORT_REC_STATUS_FAILED ||
         rec->status == REPORT_REC_STATUS_DELIVERED) &&
        rec->prev_attempt != 0) {
        return -1;
    }
    int n = snprintf(buf, bufsz,
                     "version=%d\n"
                     "date=%s\n"
                     "status=%s\n"
                     "attempt=%d\n"
                     "started_ts=%lld\n"
                     "updated_ts=%lld\n"
                     "token=%llu\n"
                     "prev_attempt=%d\n"
                     "prev_started_ts=%lld\n"
                     "prev_updated_ts=%lld\n",
                     REPORT_RECORD_VERSION, rec->date, st, rec->attempt,
                     (long long)rec->started_ts, (long long)rec->updated_ts,
                     (unsigned long long)rec->token, rec->prev_attempt,
                     (long long)rec->prev_started_ts,
                     (long long)rec->prev_updated_ts);
    if (n < 0 || (size_t)n >= bufsz) return -1;
    return n;
}

/* Strict canonical parser: exact field order, no duplicate/unknown/extra
 * lines, final newline required, embedded NUL rejected, trailing/truncated
 * bytes rejected. */
static int report_record_decode(const char *buf, size_t len,
                                const char *expect_date,
                                report_date_record_t *out) {
    if (!buf || !out || len == 0 || len > REPORT_RECORD_MAX_BYTES) return -1;
    if (memchr(buf, '\0', len) != NULL) return -1;
    if (buf[len - 1] != '\n') return -1;
    char tmp[REPORT_RECORD_MAX_BYTES + 1];
    memcpy(tmp, buf, len);
    tmp[len] = '\0';
    static const char *const keys[10] = {
        "version", "date", "status", "attempt", "started_ts", "updated_ts",
        "token", "prev_attempt", "prev_started_ts", "prev_updated_ts"};
    char vals[10][24];
    memset(vals, 0, sizeof(vals));
    char *p = tmp;
    int line_no = 0;
    while (*p) {
        if (line_no >= 10) return -1;
        char *nl = strchr(p, '\n');
        if (!nl) return -1;
        *nl = '\0';
        size_t ll = (size_t)(nl - p);
        if (ll == 0) return -1;
        char *eq = strchr(p, '=');
        if (!eq || strchr(eq + 1, '=') != NULL) return -1;
        *eq = '\0';
        if (strcmp(p, keys[line_no]) != 0) return -1;
        const char *v = eq + 1;
        size_t vl = (size_t)(nl - v);
        if (vl == 0 || vl >= sizeof(vals[0])) return -1;
        memcpy(vals[line_no], v, vl);
        vals[line_no][vl] = '\0';
        line_no++;
        p = nl + 1;
    }
    if (line_no != 10) return -1;
    uint64_t version = 0;
    if (report_record_parse_u64(vals[0], &version) != 0 ||
        version != REPORT_RECORD_VERSION) {
        return -1;
    }
    report_date_record_t r;
    memset(&r, 0, sizeof(r));
    if (!report_valid_dash_date(vals[1])) return -1;
    memcpy(r.date, vals[1], 10);
    r.date[10] = '\0';
    if (expect_date && strcmp(r.date, expect_date) != 0) return -1;
    r.status = report_record_status_parse(vals[2]);
    if (!r.status) return -1;
    uint64_t attempt = 0;
    if (report_record_parse_u64(vals[3], &attempt) != 0 || attempt < 1 ||
        attempt > 1000000) {
        return -1;
    }
    r.attempt = (int)attempt;
    if (report_record_parse_i64(vals[4], &r.started_ts) != 0 ||
        report_record_parse_i64(vals[5], &r.updated_ts) != 0 ||
        r.updated_ts < r.started_ts) {
        return -1;
    }
    if (report_record_parse_u64(vals[6], &r.token) != 0) return -1;
    uint64_t pattempt = 0;
    if (report_record_parse_u64(vals[7], &pattempt) != 0 ||
        pattempt > 1000000) {
        return -1;
    }
    r.prev_attempt = (int)pattempt;
    if (report_record_parse_i64(vals[8], &r.prev_started_ts) != 0 ||
        report_record_parse_i64(vals[9], &r.prev_updated_ts) != 0) {
        return -1;
    }
    if (r.prev_attempt == 0) {
        if (r.prev_started_ts != 0 || r.prev_updated_ts != 0) return -1;
    } else if (r.prev_started_ts <= 0 ||
               r.prev_updated_ts < r.prev_started_ts) {
        return -1;
    }
    if ((r.status == REPORT_REC_STATUS_FAILED ||
         r.status == REPORT_REC_STATUS_DELIVERED) &&
        r.prev_attempt != 0) {
        return -1;
    }
    *out = r;
    return 0;
}

static int report_record_read_at(int dirfd, const char *name,
                                 report_date_record_t *out, int *found) {
    if (found) *found = 0;
    if (!dirfd || !name || !out) return REPORT_REC_IO;
    int fd = openat(dirfd, name,
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT) {
            report_diag("record_read open_fail name=%s errno=%d(%s)", name,
                        e, strerror(e));
        }
        return e == ENOENT ? REPORT_REC_NONE : REPORT_REC_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        st.st_uid != geteuid() || (st.st_mode & (mode_t)0022) != 0 ||
        st.st_size <= 0 || st.st_size > REPORT_RECORD_MAX_BYTES) {
        int fe = errno;
        report_diag("record_read meta_reject name=%s fstat_errno=%d "
                    "mode=%o nlink=%ld uid=%ld euid=%ld size=%lld",
                    name, fe, (unsigned)(st.st_mode & 07777),
                    (long)st.st_nlink, (long)st.st_uid, (long)geteuid(),
                    (long long)st.st_size);
        close(fd);
        return REPORT_REC_CORRUPT;
    }
    char buf[REPORT_RECORD_MAX_BYTES];
    size_t total = 0;
    size_t want = (size_t)st.st_size;
    while (total < want && total < sizeof(buf)) {
        ssize_t r = read(fd, buf + total, sizeof(buf) - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            report_diag("record_read read_fail name=%s errno=%d(%s)", name,
                        errno, strerror(errno));
            close(fd);
            return REPORT_REC_IO;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    char extra;
    ssize_t er = read(fd, &extra, 1);
    int close_rc = close(fd);
    if (er < 0 && errno != EINTR) {
        report_diag("record_read extra_read_fail name=%s errno=%d(%s)", name,
                    errno, strerror(errno));
        return REPORT_REC_IO;
    }
    if (er > 0 || total != want || close_rc != 0) {
        report_diag("record_read short_reject name=%s er=%zd total=%zu "
                    "want=%zu close_rc=%d",
                    name, er, total, want, close_rc);
        return REPORT_REC_CORRUPT;
    }
    if (report_record_decode(buf, total, name, out) != 0) {
        char esc[REPORT_RECORD_MAX_BYTES * 2];
        size_t eo = 0;
        for (size_t i = 0; i < total && eo + 2 < sizeof(esc); i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c == '\n') {
                esc[eo++] = '\\';
                esc[eo++] = 'n';
            } else if (c >= 0x20 && c < 0x7f) {
                esc[eo++] = (char)c;
            } else {
                eo += (size_t)snprintf(esc + eo, sizeof(esc) - eo, "\\x%02x",
                                       c);
            }
        }
        esc[eo] = '\0';
        report_diag("record_read decode_reject name=%s len=%zu content=%s",
                    name, total, esc);
        return REPORT_REC_CORRUPT;
    }
    if (found) *found = 1;
    return REPORT_REC_OK;
}

static int report_record_load(const config_t *cfg, const char *date,
                              report_date_record_t *out, int *found) {
    if (found) *found = 0;
    if (!cfg || !date || !report_valid_dash_date(date)) return REPORT_REC_CORRUPT;
    int dfd = -1;
    int rc = report_records_dir_open(cfg, 0, &dfd);
    if (rc != STORAGE_OK) return REPORT_REC_IO;
    if (dfd < 0) return REPORT_REC_NONE;
    int r = report_record_read_at(dfd, date, out, found);
    close(dfd);
    return r;
}

/* Strict date-record write: full-byte write + fsync(file) + close + renameat
 * + fsync(directory), with no ignored fsync error codes. */
static int report_record_write(const config_t *cfg,
                               const report_date_record_t *rec, char *errbuf,
                               size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    if (!cfg || !rec) return STORAGE_ERR_INVALID;
    char content[REPORT_RECORD_MAX_BYTES];
    int n = report_record_encode(rec, content, sizeof(content));
    if (n <= 0) {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "record invalid");
        report_diag("record_write encode_fail dir=%s date=%s status=%d "
                    "attempt=%d started=%lld updated=%lld token=%llu "
                    "prev=%d prev_start=%lld prev_upd=%lld",
                    cfg->storage_dir, rec->date, rec->status, rec->attempt,
                    (long long)rec->started_ts, (long long)rec->updated_ts,
                    (unsigned long long)rec->token, rec->prev_attempt,
                    (long long)rec->prev_started_ts,
                    (long long)rec->prev_updated_ts);
        return STORAGE_ERR_INVALID;
    }
    int dfd = -1;
    if (report_records_dir_open(cfg, 1, &dfd) != STORAGE_OK || dfd < 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state directory open failed: %s",
                     strerror(errno));
        }
        return STORAGE_ERR_IO;
    }
    char tmp[96];
    int tfd = -1;
    for (int i = 0; i < 16; i++) {
        snprintf(tmp, sizeof(tmp), ".tmp-%s-%d-%d", rec->date, (int)getpid(),
                 i);
        tfd = openat(dfd, tmp,
                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                     0600);
        if (tfd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (tfd < 0) {
        int e = errno;
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state temp create failed: %s",
                     strerror(errno));
        }
        report_diag("record_write temp_fail dir=%s date=%s errno=%d(%s)",
                    cfg->storage_dir, rec->date, e, strerror(e));
        close(dfd);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    if (write_all_fd(tfd, content, (size_t)n) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state write failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && fsync(tfd) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state file fsync failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (close(tfd) != 0 && rc == STORAGE_OK) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state close failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && renameat(dfd, tmp, dfd, rec->date) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state rename failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) (void)unlinkat(dfd, tmp, 0);
    if (rc == STORAGE_OK) {
        const char *fe = util_test_env("MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO");
        int ferc = 0;
        if (fe && *fe) {
            errno = atoi(fe);
            ferc = -1;
        } else {
            ferc = fsync(dfd);
        }
        if (ferc != 0) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "state directory fsync failed: %s",
                         strerror(errno));
            }
            rc = STORAGE_ERR_IO;
        }
    }
    if (rc != STORAGE_OK) {
        report_diag("record_write fail dir=%s date=%s reason=%s errno=%d(%s)",
                    cfg->storage_dir, rec->date,
                    errbuf && errbuf[0] ? errbuf : "?", errno,
                    strerror(errno));
    }
    close(dfd);
    return rc;
}

static int report_record_remove(const config_t *cfg, const char *date,
                                char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    if (!cfg || !date || !report_valid_dash_date(date))
        return STORAGE_ERR_INVALID;
    int dfd = -1;
    if (report_records_dir_open(cfg, 0, &dfd) != STORAGE_OK)
        return STORAGE_ERR_IO;
    if (dfd < 0) return STORAGE_OK;
    int rc = STORAGE_OK;
    if (unlinkat(dfd, date, 0) != 0 && errno != ENOENT) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state remove failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && fsync(dfd) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state directory fsync failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    close(dfd);
    return rc;
}

static void report_corrupt_append(char *dst, size_t dstsz, const char *name) {
    if (!dst || dstsz == 0 || !name || !name[0]) return;
    char clean[80];
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name;
         *p && o + 1 < sizeof(clean); p++) {
        clean[o++] = (*p < 0x20 || *p == 0x7f) ? '?' : (char)*p;
    }
    clean[o] = '\0';
    size_t cur = strlen(dst);
    size_t need = strlen(clean) + (cur ? 2 : 0);
    if (cur + need + 1 > dstsz) return;
    if (cur) {
        dst[cur++] = ',';
        dst[cur++] = ' ';
        dst[cur] = '\0';
    }
    memcpy(dst + cur, clean, strlen(clean) + 1);
}

/* Scan all date records: capture today's record, maximum delivered date,
 * detect any corrupt/unreadable/unknown entries conservatively, and record
 * the actual failing entry names (not the caller's today filename). */
static int report_record_scan(const config_t *cfg, const char *today,
                              report_date_record_t *today_rec,
                              int *today_found, char max_delivered[16],
                              int *any_corrupt, char *corrupt_entry,
                              size_t corrupt_entry_sz, int *io_error) {
    if (today_found) *today_found = 0;
    if (max_delivered) max_delivered[0] = '\0';
    if (any_corrupt) *any_corrupt = 0;
    if (corrupt_entry && corrupt_entry_sz) corrupt_entry[0] = '\0';
    if (io_error) *io_error = 0;
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    int dfd = -1;
    if (report_records_dir_open(cfg, 0, &dfd) != STORAGE_OK) {
        report_diag("scan dir_open_fail dir=%s errno=%d(%s)",
                    cfg->storage_dir, errno, strerror(errno));
        if (io_error) *io_error = 1;
        return STORAGE_ERR_IO;
    }
    if (dfd < 0) return STORAGE_OK;
    int dupfd = dup(dfd);
    if (dupfd < 0) {
        report_diag("scan dup_fail dir=%s errno=%d(%s)", cfg->storage_dir,
                    errno, strerror(errno));
        close(dfd);
        if (io_error) *io_error = 1;
        return STORAGE_ERR_IO;
    }
    DIR *dir = fdopendir(dupfd);
    if (!dir) {
        report_diag("scan fdopendir_fail dir=%s errno=%d(%s)",
                    cfg->storage_dir, errno, strerror(errno));
        close(dupfd);
        close(dfd);
        if (io_error) *io_error = 1;
        return STORAGE_ERR_IO;
    }
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) {
            if (errno != 0) {
                report_diag("scan readdir_err dir=%s errno=%d(%s)",
                            cfg->storage_dir, errno, strerror(errno));
            }
            if (errno != 0 && io_error) *io_error = 1;
            break;
        }
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (strncmp(name, ".tmp-", 5) == 0) continue;
        if (strlen(name) != 10 || !report_valid_dash_date(name)) {
            report_diag("scan invalid_name dir=%s len=%zu name=%s",
                        cfg->storage_dir, strlen(name), name);
            if (any_corrupt) *any_corrupt = 1;
            if (corrupt_entry) {
                report_corrupt_append(corrupt_entry, corrupt_entry_sz, name);
            }
            continue;
        }
        report_date_record_t rec;
        int found = 0;
        errno = 0;
        int r = report_record_read_at(dfd, name, &rec, &found);
        report_diag("scan read dir=%s name=%s r=%d found=%d errno=%d(%s)",
                    cfg->storage_dir, name, r, found, errno,
                    strerror(errno));
        if (r != REPORT_REC_OK || !found) {
            if (any_corrupt) *any_corrupt = 1;
            if (corrupt_entry) {
                report_corrupt_append(corrupt_entry, corrupt_entry_sz, name);
            }
            continue;
        }
        if (today_rec && today && strcmp(name, today) == 0) {
            *today_rec = rec;
            if (today_found) *today_found = 1;
        }
        if (rec.status == REPORT_REC_STATUS_DELIVERED && max_delivered &&
            (max_delivered[0] == '\0' ||
             strcmp(rec.date, max_delivered) > 0)) {
            snprintf(max_delivered, 16, "%s", rec.date);
        }
    }
    report_diag("scan done dir=%s corrupt=%d io=%d today_found=%d max=%s",
                cfg->storage_dir, any_corrupt ? *any_corrupt : -1,
                io_error ? *io_error : -1,
                today_found ? *today_found : -1,
                max_delivered ? max_delivered : "");
    closedir(dir);
    close(dfd);
    return STORAGE_OK;
}

static int report_record_restore_cancelled_intent(const config_t *cfg,
                                                  const char *date,
                                                  uint64_t token,
                                                  char *errbuf,
                                                  size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    report_date_record_t rec;
    int found = 0;
    int r = report_record_load(cfg, date, &rec, &found);
    if (r == REPORT_REC_NONE || (r == REPORT_REC_OK && !found)) {
        return STORAGE_OK;
    }
    if (r != REPORT_REC_OK) return STORAGE_ERR_IO;
    if (rec.status != REPORT_REC_STATUS_INTENT || rec.token != token) {
        return STORAGE_OK; /* unexpected/pre-existing record: leave intact */
    }
    if (rec.prev_attempt > 0) {
        report_date_record_t prev;
        memset(&prev, 0, sizeof(prev));
        snprintf(prev.date, sizeof(prev.date), "%s", rec.date);
        prev.status = REPORT_REC_STATUS_FAILED;
        prev.attempt = rec.prev_attempt;
        prev.started_ts = rec.prev_started_ts;
        prev.updated_ts = rec.prev_updated_ts;
        prev.token = rec.token;
        return report_record_write(cfg, &prev, errbuf, errbuf_sz);
    }
    return report_record_remove(cfg, date, errbuf, errbuf_sz);
}

/* Transition a date to failed, conservatively merging with any existing
 * stronger record. A delivered/unknown record is never downgraded; a newer
 * attempt is never overwritten; when protect_intent is set an existing intent
 * record is preserved too (a prep worker may have persisted it before dying
 * without returning a usable header). *out_applied is set to 1 only when a
 * failed record was actually written. */
static int report_record_transition_failed(const config_t *cfg,
                                           const char *date, int attempt,
                                           int64_t started_ts,
                                           int64_t updated_ts, uint64_t token,
                                           int protect_intent, int *out_applied,
                                           char *errbuf, size_t errbuf_sz) {
    if (out_applied) *out_applied = 0;
    if (updated_ts < started_ts) updated_ts = started_ts;
    report_date_record_t cur;
    int found = 0;
    int lr = report_record_load(cfg, date, &cur, &found);
    if (lr == REPORT_REC_CORRUPT || lr == REPORT_REC_IO) {
        /* Existing evidence is unreadable: never overwrite it with a
           retryable failure; the corrupt record already blocks sends. */
        return STORAGE_OK;
    }
    if (lr == REPORT_REC_OK && found) {
        if (cur.status == REPORT_REC_STATUS_DELIVERED ||
            cur.status == REPORT_REC_STATUS_UNKNOWN ||
            (protect_intent && cur.status == REPORT_REC_STATUS_INTENT)) {
            return STORAGE_OK;
        }
        if (cur.attempt > attempt ||
            (cur.attempt == attempt && cur.updated_ts > updated_ts)) {
            return STORAGE_OK;
        }
    }
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_FAILED;
    rec.attempt = attempt > 0 ? attempt : 1;
    rec.started_ts = started_ts >= 0 ? started_ts : updated_ts;
    rec.updated_ts = updated_ts;
    rec.token = token;
    int wrc = report_record_write(cfg, &rec, errbuf, errbuf_sz);
    if (wrc == STORAGE_OK && out_applied) *out_applied = 1;
    return wrc;
}

static int report_record_transition_delivered(const config_t *cfg,
                                              const char *date, int attempt,
                                              int64_t started_ts,
                                              int64_t updated_ts,
                                              uint64_t token, char *errbuf,
                                              size_t errbuf_sz) {
    if (updated_ts < started_ts) updated_ts = started_ts;
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_DELIVERED;
    rec.attempt = attempt > 0 ? attempt : 1;
    rec.started_ts = started_ts >= 0 ? started_ts : updated_ts;
    rec.updated_ts = updated_ts;
    rec.token = token;
    return report_record_write(cfg, &rec, errbuf, errbuf_sz);
}

/* Ambiguous/cancelled in-flight send: preserve durable intent/unknown, never
 * downgrade to failed or delete. */
static int report_record_transition_unknown(const config_t *cfg,
                                            const char *date, int attempt,
                                            int64_t started_ts,
                                            int64_t updated_ts, uint64_t token,
                                            char *errbuf, size_t errbuf_sz) {
    if (updated_ts < started_ts) updated_ts = started_ts;
    report_date_record_t cur;
    int found = 0;
    int r = report_record_load(cfg, date, &cur, &found);
    if (r == REPORT_REC_CORRUPT || r == REPORT_REC_IO)
        return STORAGE_ERR_IO;
    if (r == REPORT_REC_OK && found) {
        if (cur.status == REPORT_REC_STATUS_DELIVERED ||
            cur.status == REPORT_REC_STATUS_FAILED) {
            return STORAGE_OK; /* a definite transition already won */
        }
        cur.status = REPORT_REC_STATUS_UNKNOWN;
        if (updated_ts > cur.updated_ts) cur.updated_ts = updated_ts;
        return report_record_write(cfg, &cur, errbuf, errbuf_sz);
    }
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_UNKNOWN;
    rec.attempt = attempt > 0 ? attempt : 1;
    rec.started_ts = started_ts >= 0 ? started_ts : updated_ts;
    rec.updated_ts = updated_ts;
    rec.token = token;
    return report_record_write(cfg, &rec, errbuf, errbuf_sz);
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
                                    size_t detail_sz, int *out_incomplete,
                                    char out_receipt_date[16],
                                    char out_event_best[16]) {
    if (out_save_failed) *out_save_failed = 0;
    if (out_incomplete) *out_incomplete = 0;
    if (out_receipt_date) out_receipt_date[0] = '\0';
    if (out_event_best) out_event_best[0] = '\0';
    if (detail && detail_sz) detail[0] = '\0';
    if (!cfg || !state) return;
    report_sent_scan_t sc;
    memset(&sc, 0, sizeof(sc));
    report_sent_scan_t evsc;
    memset(&evsc, 0, sizeof(evsc));
    int incomplete = 0;
    int rr = report_receipt_read_date(cfg, sc.best);
    if (rr > 0 && out_receipt_date) {
        snprintf(out_receipt_date, 16, "%s", sc.best);
    }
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
                                           report_sent_scan_cb, &evsc, &est);
        if (erc != STORAGE_OK) {
            incomplete = 1;
            report_state_save_error_event(cfg, lang, now_epoch,
                                          "event log scan incomplete");
        }
        if (out_event_best) {
            snprintf(out_event_best, 16, "%s", evsc.best);
        }
        if (evsc.best[0] != '\0' &&
            (sc.best[0] == '\0' || strcmp(evsc.best, sc.best) > 0)) {
            snprintf(sc.best, sizeof(sc.best), "%s", evsc.best);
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

/* Sync legacy state cache from an authoritative per-date failed record. */
static void report_state_set_failed_exact(storage_state_t *state,
                                          const char *date, int attempt,
                                          int64_t failed_ts) {
    if (strcmp(state->pending_report_date, date) != 0) {
        state->report_fail_count = 0;
    }
    snprintf(state->pending_report_date, sizeof(state->pending_report_date),
             "%s", date);
    state->report_fail_count = attempt > 0 ? attempt : 1;
    state->report_last_attempt_epoch = failed_ts;
    if (state->last_report_date[0] != '\0' &&
        strcmp(state->pending_report_date, state->last_report_date) <= 0) {
        state->pending_report_date[0] = '\0';
        state->report_fail_count = 0;
        state->report_last_attempt_epoch = 0;
    }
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
    const char *dir = util_test_env("MTRTOOL_TEST_FINALIZE_BARRIER");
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
typedef struct {
    int corrupt;
    int state_io;
    int already_sent;
    int unconfirmed;
    int backoff;
    int not_due;
    int eligible;
    int is_retry;
    int attempt_num;
    int prev_attempt;
    int64_t prev_started_ts;
    int64_t prev_updated_ts;
    char record_date[16];
    char corrupt_entry[128];
    int state_save_failed;
    char state_error[CONFIG_STR_MAX];
    char detail[CONFIG_STR_MAX];
} report_record_decision_t;

static void report_decision_save_state(const config_t *cfg,
                                       storage_state_t *state,
                                       report_record_decision_t *d) {
    int rc = storage_state_save(cfg->storage_dir, state);
    if (rc != STORAGE_OK && !d->state_save_failed) {
        d->state_save_failed = 1;
        snprintf(d->state_error, sizeof(d->state_error), "%s",
                 storage_strerror(rc));
    }
}

/* Legacy pre-date-keyed storage (<dir>/report.pending, written by version
 * a5e9326). Old daemons recorded status=attempt before contacting Feishu, so
 * a leftover attempt/delivered marker can represent a delivery that may have
 * succeeded. On upgrade, migrate uncertain legacy attempts to a date-keyed
 * unknown record (conservative refusal with manual operator handling),
 * failed markers to a failed record (preserving backoff/cap), and delivered
 * markers to delivered proof. */
#define REPORT_LEGACY_PENDING_NAME "report.pending"

typedef struct {
    char date[16];
    int attempt;
    int64_t attempt_ts;
    int status; /* REPORT_REC_* status value */
} report_legacy_pending_t;

/* 1 valid, 0 absent, -1 unreadable/malformed. */
static int report_legacy_pending_read(const config_t *cfg,
                                      report_legacy_pending_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!cfg || !cfg->storage_enabled || !out) return 0;
    char buf[1024];
    int r = storage_read_file_in(cfg->storage_dir, NULL,
                                 REPORT_LEGACY_PENDING_NAME, buf, sizeof(buf));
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
    if (!report_valid_dash_date(date) || attempt < 1 || ats < 0) return -1;
    int st = 0;
    if (strcmp(status, "attempt") == 0) {
        st = REPORT_REC_STATUS_UNKNOWN;
    } else if (strcmp(status, "failed") == 0) {
        st = REPORT_REC_STATUS_FAILED;
    } else if (strcmp(status, "delivered") == 0) {
        st = REPORT_REC_STATUS_DELIVERED;
    } else {
        return -1;
    }
    snprintf(out->date, sizeof(out->date), "%s", date);
    out->attempt = attempt;
    out->attempt_ts = ats;
    out->status = st;
    return 1;
}

static uint64_t report_legacy_pending_token(int attempt, int64_t ts) {
    uint64_t v = ((uint64_t)(uint32_t)attempt << 32) ^
                 (uint64_t)(ts < 0 ? 0 : ts) ^ 0x9e3779b97f4a7c15ULL;
    return v ? v : 1;
}

static int report_legacy_pending_clear(const config_t *cfg) {
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = STORAGE_OK;
    if (unlinkat(rootfd, REPORT_LEGACY_PENDING_NAME, 0) != 0 &&
        errno != ENOENT) {
        rc = STORAGE_ERR_IO;
    } else if (fsync(rootfd) != 0 && errno != EINVAL && errno != EROFS) {
        rc = STORAGE_ERR_IO;
    }
    close(rootfd);
    return rc;
}

/* Backfill a delivered date record for a legacy proof date when the
 * date-keyed record is absent (REPORT_REC_NONE or OK/!found). Existing
 * records (including corrupt ones) are left untouched. */
static void report_legacy_backfill_date(const config_t *cfg, const char *date,
                                        int64_t now_epoch) {
    if (!cfg || !cfg->storage_enabled || !date ||
        !report_valid_dash_date(date) || now_epoch < 0) {
        return;
    }
    report_date_record_t cur;
    int found = 0;
    int r = report_record_load(cfg, date, &cur, &found);
    if (!(r == REPORT_REC_NONE || (r == REPORT_REC_OK && !found))) return;
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_DELIVERED;
    rec.attempt = 1;
    rec.started_ts = now_epoch;
    rec.updated_ts = now_epoch;
    rec.token = 0;
    char pe[64];
    (void)report_record_write(cfg, &rec, pe, sizeof(pe));
}

static void report_legacy_backfill_proofs(const config_t *cfg,
                                          const storage_state_t *state,
                                          const char *receipt_date,
                                          const char *event_best_date,
                                          int64_t now_epoch) {
    if (!cfg || !cfg->storage_enabled) return;
    if (state && state->last_report_date[0] != '\0') {
        report_legacy_backfill_date(cfg, state->last_report_date, now_epoch);
    }
    if (receipt_date && receipt_date[0] != '\0') {
        report_legacy_backfill_date(cfg, receipt_date, now_epoch);
    }
    if (event_best_date && event_best_date[0] != '\0') {
        report_legacy_backfill_date(cfg, event_best_date, now_epoch);
    }
}

/* Migrate <dir>/report.pending into report-state before the scan/decision.
 * Returns 1 when the caller must conservatively refuse sending this run
 * (migration write failed), 0 otherwise. Sets *dirty if legacy state was
 * already superseded and the pending marker was cleared. */
static int report_legacy_pending_migrate(const config_t *cfg,
                                         int64_t now_epoch,
                                         storage_state_t *state,
                                         report_record_decision_t *d) {
    report_legacy_pending_t lp;
    int lpr = report_legacy_pending_read(cfg, &lp);
    if (lpr == 0) return 0;
    char today[16];
    format_today_date(now_epoch, today);
    int proven_today =
        state && state->last_report_date[0] != '\0' && today[0] != '\0' &&
        strcmp(state->last_report_date, today) >= 0;
    if (lpr < 0) {
        if (proven_today) {
            (void)report_legacy_pending_clear(cfg);
            return 0;
        }
        /* Malformed legacy marker: conservatively block today as unknown. */
        report_date_record_t cur;
        int found = 0;
        int lr = report_record_load(cfg, today, &cur, &found);
        if (lr == REPORT_REC_OK && found) {
            if (cur.status == REPORT_REC_STATUS_DELIVERED ||
                cur.status == REPORT_REC_STATUS_UNKNOWN ||
                cur.status == REPORT_REC_STATUS_INTENT) {
                (void)report_legacy_pending_clear(cfg);
                return 0;
            }
        } else if (lr != REPORT_REC_NONE && lr != REPORT_REC_OK) {
            d->corrupt = 1;
            d->state_io = 1;
            snprintf(d->corrupt_entry, sizeof(d->corrupt_entry),
                     "report.pending");
            return 1;
        }
        report_date_record_t rec;
        memset(&rec, 0, sizeof(rec));
        snprintf(rec.date, sizeof(rec.date), "%s", today);
        rec.status = REPORT_REC_STATUS_UNKNOWN;
        rec.attempt = 1;
        rec.started_ts = now_epoch;
        rec.updated_ts = now_epoch;
        rec.token = report_legacy_pending_token(1, now_epoch);
        char pe[CONFIG_STR_MAX];
        pe[0] = '\0';
        if (report_record_write(cfg, &rec, pe, sizeof(pe)) != STORAGE_OK) {
            d->corrupt = 1;
            d->state_io = 1;
            snprintf(d->corrupt_entry, sizeof(d->corrupt_entry),
                     "report.pending");
            return 1;
        }
        (void)report_legacy_pending_clear(cfg);
        return 0;
    }
    if (state && state->last_report_date[0] != '\0' &&
        strcmp(lp.date, state->last_report_date) <= 0) {
        /* Delivery watermark covers the legacy marker's date. */
        (void)report_legacy_pending_clear(cfg);
        return 0;
    }
    report_date_record_t cur;
    int found = 0;
    int lr = report_record_load(cfg, lp.date, &cur, &found);
    if (lr == REPORT_REC_CORRUPT || lr == REPORT_REC_IO) {
        d->corrupt = 1;
        d->state_io = (lr == REPORT_REC_IO) ? 1 : 0;
        snprintf(d->corrupt_entry, sizeof(d->corrupt_entry), "%s", lp.date);
        return 1;
    }
    int have = (lr == REPORT_REC_OK && found);
    if (have) {
        if (lp.status == REPORT_REC_STATUS_DELIVERED) {
            if (cur.status == REPORT_REC_STATUS_DELIVERED) {
                (void)report_legacy_pending_clear(cfg);
                return 0;
            }
        } else if (cur.status == REPORT_REC_STATUS_DELIVERED ||
                   cur.status == REPORT_REC_STATUS_UNKNOWN ||
                   cur.status == REPORT_REC_STATUS_INTENT) {
            /* Existing record is already at least as strong. */
            (void)report_legacy_pending_clear(cfg);
            return 0;
        } else if (lp.status == REPORT_REC_STATUS_FAILED &&
                   cur.status == REPORT_REC_STATUS_FAILED &&
                   cur.attempt >= lp.attempt &&
                   cur.updated_ts >= lp.attempt_ts) {
            (void)report_legacy_pending_clear(cfg);
            return 0;
        }
    }
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", lp.date);
    rec.status = lp.status;
    rec.attempt = lp.attempt;
    if (have && rec.attempt < cur.attempt) rec.attempt = cur.attempt;
    rec.started_ts = lp.attempt_ts;
    if (have && cur.started_ts > rec.started_ts && cur.started_ts <= lp.attempt_ts) {
        rec.started_ts = cur.started_ts;
    }
    int64_t upd = lp.attempt_ts;
    if (lp.status == REPORT_REC_STATUS_UNKNOWN &&
        now_epoch > upd) {
        upd = now_epoch;
    }
    if (have && cur.updated_ts > upd && rec.attempt == cur.attempt) {
        upd = cur.updated_ts;
    }
    if (upd < rec.started_ts) upd = rec.started_ts;
    rec.updated_ts = upd;
    rec.token = report_legacy_pending_token(lp.attempt, lp.attempt_ts);
    char pe[CONFIG_STR_MAX];
    pe[0] = '\0';
    if (report_record_write(cfg, &rec, pe, sizeof(pe)) != STORAGE_OK) {
        d->corrupt = 1;
        d->state_io = 1;
        snprintf(d->corrupt_entry, sizeof(d->corrupt_entry), "%s", lp.date);
        return 1;
    }
    (void)report_legacy_pending_clear(cfg);
    return 0;
}

/* Date-keyed scheduling decision shared by daemon prep and manual send.
 * Caller has already merged/reconciled receipt+event proofs into state. */
static void report_record_decide(const config_t *cfg, int64_t now_epoch,
                                 storage_state_t *state, int manual,
                                 int daily_hour, int daily_min,
                                 int retry_interval_seconds, int max_attempts,
                                 report_record_decision_t *d) {
    memset(d, 0, sizeof(*d));
    char today[16];
    format_today_date(now_epoch, today);
    report_diag("decide start dir=%s now=%lld today=%s last=%s pending=%s",
                cfg ? cfg->storage_dir : "?", (long long)now_epoch, today,
                state ? state->last_report_date : "?",
                state ? state->pending_report_date : "?");
    if (!today[0]) {
        d->not_due = 1;
        return;
    }
    if (report_legacy_pending_migrate(cfg, now_epoch, state, d)) {
        report_diag("decide legacy_migrate_corrupt entry=%s io=%d",
                    d->corrupt_entry, d->state_io);
        return;
    }
    if (state && state->last_report_date[0] != '\0') {
        report_legacy_backfill_date(cfg, state->last_report_date, now_epoch);
    }
    report_date_record_t today_rec;
    memset(&today_rec, 0, sizeof(today_rec));
    int today_found = 0;
    char max_delivered[16];
    char corrupt_entry[128];
    corrupt_entry[0] = '\0';
    int corrupt = 0, io_error = 0;
    report_record_scan(cfg, today, &today_rec, &today_found, max_delivered,
                       &corrupt, corrupt_entry, sizeof(corrupt_entry),
                       &io_error);
    if (io_error || corrupt) {
        d->corrupt = 1;
        d->state_io = io_error ? 1 : 0;
        if (corrupt_entry[0]) {
            snprintf(d->corrupt_entry, sizeof(d->corrupt_entry), "%s",
                     corrupt_entry);
        }
        snprintf(d->record_date, sizeof(d->record_date), "%s", today);
        return;
    }
    int dirty = 0;
    if (max_delivered[0] &&
        strcmp(max_delivered, state->last_report_date) > 0) {
        snprintf(state->last_report_date, sizeof(state->last_report_date),
                 "%s", max_delivered);
        if (state->pending_report_date[0] != '\0' &&
            strcmp(state->pending_report_date,
                   state->last_report_date) <= 0) {
            state->pending_report_date[0] = '\0';
            state->report_fail_count = 0;
            state->report_last_attempt_epoch = 0;
        }
        dirty = 1;
    }
    if (state->last_report_date[0] != '\0' &&
        strcmp(today, state->last_report_date) <= 0) {
        if (dirty) report_decision_save_state(cfg, state, d);
        d->already_sent = 1;
        return;
    }
    if (today_found) {
        if (today_rec.status == REPORT_REC_STATUS_DELIVERED) {
            if (dirty) report_decision_save_state(cfg, state, d);
            d->already_sent = 1;
            return;
        }
        if (today_rec.status == REPORT_REC_STATUS_INTENT ||
            today_rec.status == REPORT_REC_STATUS_UNKNOWN) {
            if (dirty) report_decision_save_state(cfg, state, d);
            d->unconfirmed = 1;
            snprintf(d->record_date, sizeof(d->record_date), "%s",
                     today_rec.date);
            snprintf(d->detail, sizeof(d->detail), "%s",
                     today_rec.status == REPORT_REC_STATUS_UNKNOWN
                         ? "unknown"
                         : "intent");
            return;
        }
        if (today_rec.status == REPORT_REC_STATUS_FAILED) {
            int need_state =
                !(strcmp(state->pending_report_date, today_rec.date) == 0 &&
                  state->report_fail_count == today_rec.attempt &&
                  state->report_last_attempt_epoch == today_rec.updated_ts);
            if (need_state) {
                snprintf(state->pending_report_date,
                         sizeof(state->pending_report_date), "%s",
                         today_rec.date);
                state->report_fail_count = today_rec.attempt;
                state->report_last_attempt_epoch = today_rec.updated_ts;
                dirty = 1;
            }
            int cap = today_rec.attempt >= max_attempts;
            int backoff =
                !(today_rec.updated_ts > 0 && now_epoch >= today_rec.updated_ts &&
                  now_epoch - today_rec.updated_ts >= retry_interval_seconds);
            if (dirty) report_decision_save_state(cfg, state, d);
            if (cap || backoff) {
                snprintf(d->record_date, sizeof(d->record_date), "%s",
                         today_rec.date);
                if (manual) {
                    d->backoff = 1;
                } else {
                    d->not_due = 1;
                }
                return;
            }
            d->eligible = 1;
            d->is_retry = 1;
            d->attempt_num = today_rec.attempt + 1;
            d->prev_attempt = today_rec.attempt;
            d->prev_started_ts = today_rec.started_ts;
            d->prev_updated_ts = today_rec.updated_ts;
            return;
        }
    }
    if (strcmp(state->pending_report_date, today) == 0) {
        int attempts = state->report_fail_count;
        int64_t fts = state->report_last_attempt_epoch;
        int cap = attempts >= max_attempts;
        int backoff =
            fts > 0 &&
            !(now_epoch >= fts &&
              now_epoch - fts >= retry_interval_seconds);
        if (cap || backoff) {
            if (manual) {
                d->backoff = 1;
            } else {
                d->not_due = 1;
            }
            snprintf(d->record_date, sizeof(d->record_date), "%s", today);
            return;
        }
        d->eligible = 1;
        d->is_retry = attempts > 0 ? 1 : 0;
        d->attempt_num = attempts + 1;
        if (attempts > 0) {
            d->prev_attempt = attempts;
            d->prev_started_ts = fts > 0 ? fts : now_epoch;
            d->prev_updated_ts = fts > 0 ? fts : now_epoch;
        }
        return;
    }
    if (!manual) {
        int hh = 0, mm = 0;
        if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0 ||
            hh * 60 + mm < daily_hour * 60 + daily_min) {
            if (dirty) report_decision_save_state(cfg, state, d);
            d->not_due = 1;
            return;
        }
    }
    if (dirty) report_decision_save_state(cfg, state, d);
    d->eligible = 1;
    d->attempt_num = 1;
}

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
                             int manual, report_attempt_result_t *res,
                             const report_record_decision_t *dec) {
    (void)manual;
    report_fill_result_common(res, now_epoch);
    int attempt_num = dec && dec->attempt_num > 0 ? dec->attempt_num : 1;
    int prev_attempt = dec ? dec->prev_attempt : 0;
    int64_t prev_started = dec ? dec->prev_started_ts : 0;
    int64_t prev_updated = dec ? dec->prev_updated_ts : 0;
    uint64_t token = report_record_token_new(now_epoch);
    int64_t attempt_ts = now_epoch;
    double attempt_start_ms = report_mono_ms();
    char *text = NULL;
    int rc = report_generate(cfg, lang, now_epoch,
                             REPORT_DEFAULT_WINDOW_SECONDS, &text, &res->meta);
    if (rc != STORAGE_OK || !text) {
        snprintf(res->error, sizeof(res->error), "%s", storage_strerror(rc));
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int applied = 0;
        int rrc = report_record_transition_failed(
            cfg, res->today_date, attempt_num, attempt_ts, now_epoch, token,
            1, &applied, rerr, sizeof(rerr));
        if (rrc == STORAGE_OK) {
            if (applied) {
                report_state_set_failed_exact(state, res->today_date,
                                              attempt_num, now_epoch);
            }
        } else {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rerr[0] ? rerr : "report state record failed");
        }
        if (applied) {
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            char detail[64];
            detail[0] = '\0';
            int saved_ok = report_save_state_checked(cfg, lang, now_epoch,
                                                     state, detail,
                                                     sizeof(detail)) ==
                           STORAGE_OK;
            if (!saved_ok) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         detail);
            }
        }
        free(text);
        return rc != STORAGE_OK ? rc : STORAGE_ERR_IO;
    }
    res->window_start = res->meta.window_start;
    res->window_end = res->meta.window_end;
    if (!res->meta.has_data) {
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
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int applied = 0;
        int rrc = report_record_transition_failed(
            cfg, res->today_date, attempt_num, attempt_ts, now_epoch, token,
            1, &applied, rerr, sizeof(rerr));
        if (rrc == STORAGE_OK) {
            if (applied) {
                report_state_set_failed_exact(state, res->today_date,
                                              attempt_num, now_epoch);
            }
        } else {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rerr[0] ? rerr : "report state record failed");
        }
        if (applied) {
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            char detail[64];
            detail[0] = '\0';
            int saved_ok = report_save_state_checked(cfg, lang, now_epoch,
                                                     state, detail,
                                                     sizeof(detail)) ==
                           STORAGE_OK;
            if (!saved_ok) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         detail);
            }
        }
        free(text);
        return STORAGE_OK;
    }
    res->archived = 1;

    /* Persist strict send-intent record before contacting Feishu; failure to
       persist refuses the send and records an error without consuming an
       attempt. */
    {
        report_date_record_t irec;
        memset(&irec, 0, sizeof(irec));
        snprintf(irec.date, sizeof(irec.date), "%s", res->today_date);
        irec.status = REPORT_REC_STATUS_INTENT;
        irec.attempt = attempt_num;
        irec.started_ts = attempt_ts;
        irec.updated_ts = attempt_ts;
        irec.token = token;
        irec.prev_attempt = prev_attempt;
        irec.prev_started_ts = prev_started;
        irec.prev_updated_ts = prev_updated;
        char perr[CONFIG_STR_MAX];
        perr[0] = '\0';
        if (report_record_write(cfg, &irec, perr, sizeof(perr)) !=
            STORAGE_OK) {
            res->sent = 0;
            snprintf(res->error, sizeof(res->error),
                     "cannot persist report state record: %.400s",
                     perr[0] ? perr : "storage error");
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            free(text);
            return STORAGE_OK;
        }
    }

    char send_err[CONFIG_STR_MAX];
    send_err[0] = '\0';
    int src = feishu_send_text(cfg, text, send_err, sizeof(send_err));
    double send_elapsed_ms = report_mono_ms() - attempt_start_ms;
    int send_definite = feishu_last_failure_definite();
    free(text);
    if (src == MTRTOOL_OK) {
        res->sent = 1;
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int rrc = report_record_transition_delivered(
            cfg, res->today_date, attempt_num, attempt_ts, now_epoch, token,
            rerr, sizeof(rerr));
        if (rrc != STORAGE_OK) {
            /* Delivery was confirmed but the durable delivered record could
               not be written; the intent record (if durable) remains and
               conservatively blocks resend. */
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error),
                     "delivered confirmation state record not persisted: %.400s",
                     rerr[0] ? rerr : "storage error");
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     res->error);
            return STORAGE_OK;
        }
        char detail[CONFIG_STR_MAX];
        detail[0] = '\0';
        int ssf = 0;
        int proof_persisted = 0;
        int drc = report_deliver_and_persist(
            cfg, lang, now_epoch, res->today_date, res->archive_path, state,
            0, detail, sizeof(detail), &ssf, &proof_persisted);
        (void)proof_persisted;
        if (drc != STORAGE_OK || ssf) {
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error), "%s", detail);
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     detail);
        }
        return STORAGE_OK;
    }
    res->sent = 0;
    int64_t send_elapsed_s =
        send_elapsed_ms > 0 ? (int64_t)(send_elapsed_ms / 1000.0) : 0;
    int64_t fail_complete_ts = now_epoch + send_elapsed_s;
    if (fail_complete_ts < now_epoch) fail_complete_ts = now_epoch;
    const char *send_msg =
        send_err[0] ? send_err : mtrtool_status_str((mtrtool_status_t)src);
    if (!send_definite) {
        /* Curl timed out or returned an unusable/interrupted response after
           possibly reaching Feishu: record uncertain evidence and never
           auto-retry this date. */
        snprintf(res->error, sizeof(res->error),
                 "report send outcome unknown: %.300s", send_msg);
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int rrc = report_record_transition_unknown(
            cfg, res->today_date, attempt_num, attempt_ts, fail_complete_ts,
            token, rerr, sizeof(rerr));
        if (rrc != STORAGE_OK) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rerr[0] ? rerr : "report state record not persisted");
        } else {
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     res->today_date);
        }
        return STORAGE_OK;
    }
    snprintf(res->error, sizeof(res->error), "%s",
             send_msg);
    char rerr[CONFIG_STR_MAX];
    rerr[0] = '\0';
    int applied = 0;
    int rrc = report_record_transition_failed(
        cfg, res->today_date, attempt_num, attempt_ts, fail_complete_ts,
        token, 0, &applied, rerr, sizeof(rerr));
    if (rrc == STORAGE_OK) {
        if (applied) {
            report_state_set_failed_exact(state, res->today_date, attempt_num,
                                          fail_complete_ts);
        }
    } else {
        res->state_save_failed = 1;
        snprintf(res->state_error, sizeof(res->state_error), "%s",
                 rerr[0] ? rerr : "report state record failed");
    }
    if (applied) {
        report_event(cfg, lang, fail_complete_ts, "report_failed", "error",
                     "event.report_failed", res->error);
        char detail[64];
        detail[0] = '\0';
        int saved_ok = report_save_state_checked(cfg, lang, fail_complete_ts,
                                                 state, detail,
                                                 sizeof(detail)) ==
                       STORAGE_OK;
        if (!saved_ok) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s", detail);
        }
    }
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
    ctx->lock_fd_failed = 0;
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
    if (!ctx || ctx->lock_sock < 0 || ctx->lock_fd >= 0 ||
        ctx->lock_fd_failed) {
        return;
    }
    for (int attempt = 0; attempt < 16; attempt++) {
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
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                ctx->lock_fd_failed = 1;
                close(ctx->lock_sock);
                ctx->lock_sock = -1;
            }
            break;
        }
        if (r == 0) {
            close(ctx->lock_sock);
            ctx->lock_sock = -1;
            break;
        }
        if (mh.msg_flags & MSG_CTRUNC) {
            /* Lock fd was truncated/dropped by the kernel: the child already
               dropped its copy, so report.lock is not actually held. */
            ctx->lock_fd_failed = 1;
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
                const char *tr =
                    util_test_env("MTRTOOL_TEST_LOCK_FD_TRUNCATE");
                if (tr && *tr) {
                    close(fd);
                    ctx->lock_fd_failed = 1;
                    close(ctx->lock_sock);
                    ctx->lock_sock = -1;
                    break;
                }
                if (ctx->lock_fd < 0) {
                    ctx->lock_fd = fd;
                    ctx->lock_held = 1;
                    close(ctx->lock_sock);
                    ctx->lock_sock = -1;
                    break;
                }
                close(fd);
            }
        } else {
            ctx->lock_fd_failed = 1;
            close(ctx->lock_sock);
            ctx->lock_sock = -1;
            break;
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

/* Restore only this attempt's matching-token intent (or remove it when there
 * was no previous failed attempt) while ensuring report.lock is held: use the
 * parent-held fd when available, otherwise acquire report.lock briefly. */
static int report_restore_cancelled_intent_locked(const config_t *cfg,
                                                  report_async_t *ctx,
                                                  int wait_ms, char *errbuf,
                                                  size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    if (!cfg || !ctx || ctx->today_date[0] == '\0' ||
        ctx->attempt_token == 0) {
        return STORAGE_OK;
    }
    if (ctx->lock_fd >= 0) {
        ctx->lock_held = 1;
        return report_record_restore_cancelled_intent(
            cfg, ctx->today_date, ctx->attempt_token, errbuf, errbuf_sz);
    }
    storage_lock_t lk;
    storage_lock_init(&lk);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, wait_ms, &lk);
    if (lrc != STORAGE_OK) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%s", storage_strerror(lrc));
        }
        return STORAGE_ERR_IO;
    }
    int rrc = report_record_restore_cancelled_intent(
        cfg, ctx->today_date, ctx->attempt_token, errbuf, errbuf_sz);
    storage_lock_release(&lk);
    return rrc;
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
    ctx->state_generation++;
    ctx->next_save_epoch = 0;
    if (detail && *detail) {
        (void)detail;
    }
}

static void report_mark_clean(report_async_t *ctx) {
    ctx->state_dirty = 0;
    ctx->state_generation++;
}

static void report_prep_write_msg(int fd, const report_prep_msg_t *msg) {
    (void)write_all_fd(fd, (const char *)msg, sizeof(*msg));
}

static void report_prep_child_exit_msg(int out_fd, int ctl_fd,
                                       storage_lock_t *lock,
                                       const report_prep_msg_t *msg,
                                       int release_lock) {
    if (msg) {
        report_diag("prep_msg mode=%d rc=%d lock_failed=%d lock_held=%d "
                    "not_due=%d already_sent=%d pending_unconfirmed=%d "
                    "state_corrupt=%d intent_failed=%d "
                    "reconcile_incomplete=%d state_save_failed=%d "
                    "today=%s pending=%s corrupt=%s error=%s state_error=%s",
                    msg->mode, msg->rc, msg->lock_failed, msg->lock_held,
                    msg->not_due, msg->already_sent,
                    msg->pending_unconfirmed, msg->state_corrupt,
                    msg->intent_failed, msg->reconcile_incomplete,
                    msg->state_save_failed, msg->today_date,
                    msg->pending_date, msg->corrupt_entry, msg->error,
                    msg->state_error);
    }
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
                                  int seed_dirty, int daily_hour, int daily_min,
                                  int retry_interval_seconds, int max_attempts,
                                  uint64_t attempt_token, int manual) {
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
        char receipt_date[16], event_best[16];
        report_reconcile_locked(cfg, lang, &st, now_epoch, &save_failed,
                                detail, sizeof(detail), &incomplete,
                                receipt_date, event_best);
        report_legacy_backfill_proofs(cfg, &st, receipt_date, event_best,
                                      now_epoch);
        report_record_decision_t rdec;
        report_record_decide(cfg, now_epoch, &st, 1, 0, 0,
                             retry_interval_seconds, max_attempts, &rdec);
        if (rdec.state_save_failed && !save_failed) {
            save_failed = 1;
            snprintf(detail, sizeof(detail), "%s", rdec.state_error);
        }
        storage_lock_release(&lock);
        msg.rc = STORAGE_OK;
        msg.has_state = 1;
        msg.state = st;
        msg.reconcile_incomplete = incomplete;
        msg.state_save_failed = save_failed;
        msg.state_corrupt = rdec.corrupt;
        snprintf(msg.corrupt_entry, sizeof(msg.corrupt_entry), "%s",
                 rdec.corrupt_entry);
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
    int skip_lock_fd = 0;
    {
        const char *sk = util_test_env("MTRTOOL_TEST_PREP_SKIP_LOCK_FD");
        if (sk && *sk) skip_lock_fd = 1;
    }
    {
        const char *fdms =
            util_test_env("MTRTOOL_TEST_PREP_LOCK_FD_DELAY_MS");
        if (fdms && *fdms) {
            long ms = strtol(fdms, NULL, 10);
            if (ms > 30000) ms = 30000;
            if (ms > 0) usleep((useconds_t)ms * 1000u);
        }
    }
    if (lock_sock_out < 0 ||
        (!skip_lock_fd && report_send_lock_fd(lock_sock_out, lock.fd) != 0)) {
        if (lock_sock_out >= 0) close(lock_sock_out);
        storage_lock_release(&lock);
        msg.lock_failed = 1;
        msg.lock_held = 0;
        msg.rc = STORAGE_ERR_IO;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    close(lock_sock_out);
    storage_lock_release(&lock);
    {
        const char *ex = util_test_env("MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER");
        if (ex && *ex) _exit(9);
    }
    {
        const char *pms =
            util_test_env("MTRTOOL_TEST_PREP_STATE_LOAD_DELAY_MS");
        const char *pmb =
            util_test_env("MTRTOOL_TEST_PREP_STATE_LOAD_BARRIER");
        long ms = pms && *pms ? strtol(pms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (pmb && *pmb) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", pmb);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready,
                               O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (bfd >= 0) close(bfd);
            }
        }
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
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
    const char *delay = util_test_env("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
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
    char receipt_date[16], event_best[16];
    report_reconcile_locked(cfg, lang, &combined, now_epoch, &save_failed,
                            detail, sizeof(detail), &incomplete,
                            receipt_date, event_best);
    report_legacy_backfill_proofs(cfg, &combined, receipt_date, event_best,
                                  now_epoch);
    if (effective_seed_dirty && !save_failed) {
        char sdet[64];
        if (report_save_state_checked(cfg, lang, now_epoch, &combined, sdet,
                                      sizeof(sdet)) != STORAGE_OK) {
            save_failed = 1;
            snprintf(detail, sizeof(detail), "%s", sdet);
        }
    }
    report_record_decision_t dec;
    report_record_decide(cfg, now_epoch, &combined, manual, daily_hour,
                         daily_min, retry_interval_seconds, max_attempts, &dec);
    if (dec.state_save_failed && !save_failed) {
        save_failed = 1;
        snprintf(detail, sizeof(detail), "%s", dec.state_error);
    }
    msg.has_state = 1;
    msg.state = combined;
    msg.state_save_failed = save_failed;
    msg.reconcile_incomplete = incomplete;
    snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
    if (dec.corrupt) {
        msg.state_corrupt = 1;
        snprintf(msg.corrupt_entry, sizeof(msg.corrupt_entry), "%s",
                 dec.corrupt_entry);
        snprintf(msg.pending_date, sizeof(msg.pending_date), "%s",
                 msg.today_date);
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (dec.already_sent) {
        msg.already_sent = 1;
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (dec.unconfirmed) {
        msg.pending_unconfirmed = 1;
        snprintf(msg.pending_date, sizeof(msg.pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : msg.today_date);
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (dec.backoff || dec.not_due) {
        msg.not_due = 1;
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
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
    msg.attempt_num = dec.attempt_num > 0 ? dec.attempt_num : 1;
    msg.attempt_token = attempt_token;
    msg.prev_attempt = dec.prev_attempt;
    msg.prev_started_ts = dec.prev_started_ts;
    msg.prev_updated_ts = dec.prev_updated_ts;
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
        report_date_record_t irec;
        memset(&irec, 0, sizeof(irec));
        snprintf(irec.date, sizeof(irec.date), "%s", msg.today_date);
        irec.status = REPORT_REC_STATUS_INTENT;
        irec.attempt = msg.attempt_num;
        irec.started_ts = msg.attempt_ts;
        irec.updated_ts = msg.attempt_ts;
        irec.token = attempt_token;
        irec.prev_attempt = msg.prev_attempt;
        irec.prev_started_ts = msg.prev_started_ts;
        irec.prev_updated_ts = msg.prev_updated_ts;
        char perr[CONFIG_STR_MAX];
        perr[0] = '\0';
        if (report_record_write(cfg, &irec, perr, sizeof(perr)) !=
            STORAGE_OK) {
            msg.rc = STORAGE_ERR_IO;
            msg.intent_failed = 1;
            msg.has_data = 0;
            msg.archived = 0;
            msg.text_len = 0;
            snprintf(msg.error, sizeof(msg.error),
                     "cannot persist report state record: %.400s",
                     perr[0] ? perr : "storage error");
        }
    }
    if (msg.rc == STORAGE_OK && !msg.intent_failed) {
        const char *ib = util_test_env("MTRTOOL_TEST_PREP_INTENT_BARRIER");
        if (ib && *ib) {
            char ready[STORAGE_PATH_MAX], go[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/ready", ib);
            int gn = snprintf(go, sizeof(go), "%s/go", ib);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int rfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (rfd >= 0) close(rfd);
            }
            for (int i = 0; i < 3000; i++) {
                if (gn <= 0 || (size_t)gn >= sizeof(go) ||
                    access(go, F_OK) == 0) {
                    break;
                }
                usleep(10000);
            }
        }
    }
    /* Keep report.lock held by this child while the parent sends/finalizes;
       the parent releases it via the control pipe (EOF). */
    msg.lock_held = 1;
    report_diag("prep_done mode=%d rc=%d has_data=%d archived=%d "
                "today=%s attempt=%d intent_failed=%d corrupt=%d "
                "state_save_failed=%d archive=%s error=%s",
                msg.mode, msg.rc, msg.has_data, msg.archived,
                msg.today_date, msg.attempt_num, msg.intent_failed,
                msg.state_corrupt, msg.state_save_failed, msg.archive_path,
                msg.error);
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

static int report_finalize_transition_record(const config_t *cfg,
                                             int outcome,
                                             const char *today_date,
                                             int64_t now_epoch,
                                             int attempt_num,
                                             int64_t attempt_ts,
                                             uint64_t token,
                                             int *out_applied, char *errbuf,
                                             size_t errbuf_sz) {
    if (out_applied) *out_applied = 1;
    int attempt = attempt_num > 0 ? attempt_num : 1;
    int64_t started = attempt_ts > 0 ? attempt_ts : now_epoch;
    if (outcome == REPORT_FINALIZE_SENT) {
        return report_record_transition_delivered(
            cfg, today_date, attempt, started, now_epoch, token, errbuf,
            errbuf_sz);
    }
    if (outcome == REPORT_FINALIZE_SEND_FAILED ||
        outcome == REPORT_FINALIZE_PREP_FAILED) {
        return report_record_transition_failed(cfg, today_date, attempt,
                                               started, now_epoch, token,
                                               outcome ==
                                                   REPORT_FINALIZE_PREP_FAILED,
                                               out_applied, errbuf,
                                               errbuf_sz);
    }
    if (outcome == REPORT_FINALIZE_UNKNOWN) {
        return report_record_transition_unknown(cfg, today_date, attempt,
                                                started, now_epoch, token,
                                                errbuf, errbuf_sz);
    }
    return STORAGE_OK;
}

static void report_finalize_child_run(const config_t *cfg, i18n_lang_t lang,
                                      int64_t now_epoch, int outcome,
                                      const char *reason,
                                      const char *today_date,
                                      const char *archive_path,
                                      const storage_state_t *state_in,
                                      int attempt_num, int64_t attempt_ts,
                                      uint64_t token, int fd,
                                      pid_t parent_pid) {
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
    if (outcome == REPORT_FINALIZE_SKIPPED) {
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
        msg.stage = 2;
        msg.skipped = 1;
        msg.success_sent = 0;
        report_finalize_send_msg(out_fd, &msg);
        report_event(cfg, lang, now_epoch, "report_skipped", "info",
                     "event.report_skipped", NULL);
        close(out_fd);
        _exit(0);
    }
    int f_attempt = attempt_num > 0 ? attempt_num : 1;
    int64_t f_ts = attempt_ts > 0 ? attempt_ts : now_epoch;
    int persist_reported = 0;
    char last_rec_err[CONFIG_STR_MAX];
    last_rec_err[0] = '\0';
    int had_retry = 0;
    int rec_applied = 0;
    for (;;) {
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        if (report_finalize_transition_record(
                cfg, outcome, today_date, now_epoch, f_attempt, f_ts, token,
                &rec_applied, rerr, sizeof(rerr)) == STORAGE_OK) {
            break;
        }
        report_diag("finalize_record_fail outcome=%d date=%s attempt=%d "
                    "ts=%lld token=%llu applied=%d errno=%d(%s) err=%s",
                    outcome, today_date ? today_date : "?", f_attempt,
                    (long long)f_ts, (unsigned long long)token,
                    rec_applied, errno, strerror(errno),
                    rerr[0] ? rerr : "(empty)");
        had_retry = 1;
        snprintf(last_rec_err, sizeof(last_rec_err), "%s",
                 rerr[0] ? rerr : "report state record not persisted");
        if (!persist_reported) {
            report_finalize_msg_t pmsg;
            memset(&pmsg, 0, sizeof(pmsg));
            pmsg.magic = REPORT_FINALIZE_MAGIC;
            pmsg.stage = 3;
            pmsg.outcome = outcome;
            pmsg.success_sent = outcome == REPORT_FINALIZE_SENT ? 1 : 0;
            pmsg.has_state = outcome == REPORT_FINALIZE_SENT ||
                                     outcome == REPORT_FINALIZE_SEND_FAILED ||
                                     outcome == REPORT_FINALIZE_PREP_FAILED;
            pmsg.state = st;
            pmsg.state_save_failed = 1;
            pmsg.state_dirty = 1;
            pmsg.proof_failed = 1;
            snprintf(pmsg.detail, sizeof(pmsg.detail), "%s", last_rec_err);
            snprintf(pmsg.error, sizeof(pmsg.error),
                     "report state record not persisted: %.200s",
                     last_rec_err);
            report_finalize_send_msg(out_fd, &pmsg);
            persist_reported = 1;
        }
        usleep(50000);
    }
    if (outcome == REPORT_FINALIZE_UNKNOWN) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 1;
        msg.outcome = outcome;
        msg.success_sent = 0;
        msg.has_state = 0;
        msg.proof_failed = 0;
        snprintf(msg.error, sizeof(msg.error), "%s",
                 reason && reason[0]
                     ? reason
                     : "report send canceled; delivery outcome unknown");
        report_finalize_send_msg(out_fd, &msg);
        msg.stage = 2;
        report_finalize_send_msg(out_fd, &msg);
        close(out_fd);
        _exit(0);
    }
    if (outcome == REPORT_FINALIZE_SENT) {
        char rec_err[CONFIG_STR_MAX], state_err[64];
        int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
        rec_err[0] = '\0';
        state_err[0] = '\0';
        report_persist_delivery_proof_raw(
            cfg, now_epoch, today_date, archive_path, &st, &rec_rc, rec_err,
            sizeof(rec_err), &sav_rc, state_err, sizeof(state_err));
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
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        /* The date-keyed delivered record written above is the authoritative
           durable proof; receipt/state compatibility output and diagnostic
           events never gate the result or report.lock release. */
        int ssf = (sav_rc != STORAGE_OK) ? 1 : 0;
        char final_detail[CONFIG_STR_MAX];
        report_finalize_detail(rec_rc, rec_err, sav_rc, state_err, STORAGE_OK,
                               NULL, final_detail, sizeof(final_detail));
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 2;
        msg.outcome = outcome;
        msg.success_sent = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = ssf;
        msg.state_dirty = ssf;
        msg.proof_failed = 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", final_detail);
        if (ssf) {
            snprintf(msg.error, sizeof(msg.error), "%s",
                     final_detail[0] ? final_detail : last_rec_err);
        }
        report_finalize_send_msg(out_fd, &msg);
        char ev_detail[CONFIG_STR_MAX];
        ev_detail[0] = '\0';
        int ev_rc = report_delivery_event(cfg, lang, now_epoch, today_date,
                                          ev_detail, sizeof(ev_detail));
        if (rec_rc != STORAGE_OK || ev_rc != STORAGE_OK ||
            sav_rc != STORAGE_OK || had_retry) {
            char errtmp[CONFIG_STR_MAX];
            if (sav_rc != STORAGE_OK && state_err[0]) {
                snprintf(errtmp, sizeof(errtmp), "%s", state_err);
            } else if (rec_rc != STORAGE_OK && rec_err[0]) {
                snprintf(errtmp, sizeof(errtmp), "receipt: %.200s", rec_err);
            } else if (ev_rc != STORAGE_OK && ev_detail[0]) {
                snprintf(errtmp, sizeof(errtmp), "%s", ev_detail);
            } else if (last_rec_err[0]) {
                snprintf(errtmp, sizeof(errtmp), "%s", last_rec_err);
            } else {
                snprintf(errtmp, sizeof(errtmp),
                         "delivery proof event write failed");
            }
            report_state_save_error_event(cfg, lang, now_epoch, errtmp);
        }
    } else {
        snprintf(msg.error, sizeof(msg.error), "%s",
                 reason && reason[0]
                     ? reason
                     : (outcome == REPORT_FINALIZE_PREP_FAILED
                            ? "report preparation failed"
                            : "report send failed"));
        if (!rec_applied) {
            /* Existing delivered/unknown/intent record or a newer attempt is
               stronger: never downgrade it or write retry state for it. */
            memset(&msg, 0, sizeof(msg));
            msg.magic = REPORT_FINALIZE_MAGIC;
            msg.stage = 1;
            msg.outcome = outcome;
            msg.has_state = 0;
            msg.state_save_failed = 0;
            msg.state_dirty = 0;
            msg.proof_failed = 0;
            snprintf(msg.error, sizeof(msg.error), "%s",
                     reason && reason[0] ? reason : "report failed");
            report_finalize_send_msg(out_fd, &msg);
            report_finalize_test_barrier();
            msg.stage = 2;
            report_finalize_send_msg(out_fd, &msg);
            close(out_fd);
            _exit(0);
        }
        snprintf(st.pending_report_date, sizeof(st.pending_report_date), "%s",
                 today_date);
        st.report_fail_count = f_attempt;
        st.report_last_attempt_epoch = now_epoch;
        int sav_rc = storage_state_save(cfg->storage_dir, &st);
        char sd[64];
        sd[0] = '\0';
        if (sav_rc != STORAGE_OK) {
            snprintf(sd, sizeof(sd), "%s", storage_strerror(sav_rc));
        }
        msg.stage = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", sd);
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        msg.stage = 2;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", sd);
        report_finalize_send_msg(out_fd, &msg);
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", msg.error);
        if (sav_rc != STORAGE_OK || had_retry) {
            report_state_save_error_event(
                cfg, lang, now_epoch,
                sav_rc != STORAGE_OK ? sd : last_rec_err);
        }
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
            for (int i = 0; i < 200; i++) {
                pid_t r = waitpid(fz->pid, &st, WNOHANG);
                if (r == fz->pid || (r < 0 && errno == ECHILD)) break;
                usleep(1000);
            }
            fz->pid = 0;
            fz->exited = 1;
            fz->status = st;
        }
        return 1;
    }
    /* A completed finalizer may still be appending its diagnostic event;
       report.lock must not wait for that. The caller detaches/reaps it. */
    if (fz->done) return 1;
    return 0;
}

static void report_finalize_reap_kill(report_finalize_t *fz) {
    if (!fz) return;
    if (fz->pid > 0) {
        (void)kill(fz->pid, SIGKILL);
        for (int i = 0; i < 200; i++) {
            int st = 0;
            pid_t r = waitpid(fz->pid, &st, WNOHANG);
            if (r == fz->pid || (r < 0 && errno == ECHILD)) break;
            usleep(1000);
        }
        fz->pid = 0;
    }
}

static void report_reap_detached(report_async_t *ctx, int kill_all) {
    if (!ctx) return;
    int kept = 0;
    for (int i = 0; i < ctx->detached_count; i++) {
        pid_t pid = ctx->detached_pids[i];
        if (pid <= 0) continue;
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) continue;
        if (kill_all) {
            (void)kill(pid, SIGKILL);
            for (int k = 0; k < 100; k++) {
                r = waitpid(pid, &st, WNOHANG);
                if (r == pid || (r < 0 && errno == ECHILD)) break;
                usleep(1000);
            }
            if (r == pid || (r < 0 && errno == ECHILD)) continue;
        }
        ctx->detached_pids[kept++] = pid;
    }
    for (int i = kept; i < ctx->detached_count; i++) {
        ctx->detached_pids[i] = 0;
    }
    ctx->detached_count = kept;
}

static void report_detach_finalize_pid(report_async_t *ctx, pid_t pid) {
    if (!ctx || pid <= 0) return;
    int st = 0;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) return;
    for (int i = 0; i < (int)(sizeof(ctx->detached_pids) /
                              sizeof(ctx->detached_pids[0]));
         i++) {
        if (ctx->detached_pids[i] <= 0) {
            ctx->detached_pids[i] = pid;
            if (i >= ctx->detached_count) ctx->detached_count = i + 1;
            return;
        }
    }
    /* Extremely unlikely overflow: reap quickly rather than leak. */
    (void)kill(pid, SIGKILL);
    for (int k = 0; k < 100; k++) {
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) break;
        usleep(1000);
    }
}

static int report_test_fail_launch_once(void) {
    const char *e = util_test_env("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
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
                                  fz->attempt_token, pfd[1], parent_pid);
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
    fz->attempt_token = ctx->attempt_token;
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
    report_reap_detached(ctx, 0);
    if (ctx->in_flight) return 0;
    double mono = report_mono_ms();
    char today[16];
    format_today_date(now_epoch, today);
    if (ctx->scan_incomplete_until_mono > 0) {
        if (mono < ctx->scan_incomplete_until_mono) return 0;
        ctx->scan_incomplete_until_mono = 0;
    }
    if (ctx->corrupt_retry_until_mono > 0) {
        if (mono < ctx->corrupt_retry_until_mono) return 0;
        ctx->corrupt_retry_until_mono = 0;
    }
    if (ctx->pending_block_date[0] != '\0') {
        if (ctx->pending_block_until_mono > 0 &&
            mono >= ctx->pending_block_until_mono) {
            ctx->pending_block_date[0] = '\0';
            ctx->pending_block_until_mono = 0;
        } else if (strcmp(today, ctx->pending_block_date) == 0) {
            /* Suppress only the affected report date; clock rollback to a
               different date or later days is not blocked. */
            if (mono < ctx->pending_block_until_mono) return 0;
        }
    }
    if (ctx->next_begin_mono > 0) {
        if (mono < ctx->next_begin_mono) return 0;
        ctx->next_begin_mono = 0;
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
    uint64_t attempt_token = report_record_token_new(now_epoch);
    ctx->attempt_token = attempt_token;
    ctx->attempt_num = 0;
    ctx->attempt_ts = 0;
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
                              &ctx->state, seed_dirty, daily_hour, daily_min,
                              retry_interval_seconds, max_attempts,
                              attempt_token, manual);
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
    ctx->next_begin_epoch = 0;
    ctx->next_begin_mono = 0;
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
    report_diag("queue_finalize outcome=%d today=%s now=%lld reason=%s",
                outcome, ctx ? ctx->today_date : "?",
                (long long)now_epoch, reason ? reason : "");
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
    report_reap_detached(ctx, 0);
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
            report_diag("poll prep_failed failed=%d have_header=%d "
                        "status=%d pid=%d today=%s",
                        pr->failed, pr->have_header, pr->status, (int)pr->pid,
                        ctx->today_date);
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_PREP_FAILED,
                "report preparation failed");
        }
        report_prep_msg_t *pm = &pr->msg;
        if (pm->attempt_num > 0) ctx->attempt_num = pm->attempt_num;
        if (pm->attempt_ts > 0) ctx->attempt_ts = pm->attempt_ts;
        if (pm->attempt_token != 0) ctx->attempt_token = pm->attempt_token;
        if (pm->lock_held &&
            !(ctx->lock_held && ctx->lock_fd >= 0)) {
            /* The prep child claims the lock is held, but no lock fd was
               received (missing/truncated SCM_RIGHTS). Never start curl
               without confirming the lock; abort safely and restore this
               attempt's intent so the date remains retryable. */
            report_try_recv_lock_fd(ctx);
            if (!(ctx->lock_held && ctx->lock_fd >= 0)) {
                if (pr->control_fd >= 0) {
                    close(pr->control_fd);
                    pr->control_fd = -1;
                }
                if (pr->fd >= 0) {
                    close(pr->fd);
                    pr->fd = -1;
                }
                if (pr->pid > 0) {
                    (void)kill(pr->pid, SIGKILL);
                    int st = 0;
                    for (int i = 0; i < 2000; i++) {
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
                if (ctx->lock_sock >= 0) {
                    close(ctx->lock_sock);
                    ctx->lock_sock = -1;
                }
                char rerr[CONFIG_STR_MAX];
                rerr[0] = '\0';
                int rrc = report_restore_cancelled_intent_locked(
                    cfg, ctx, 1000, rerr, sizeof(rerr));
                res->attempted = 1;
                res->sent = 0;
                res->archived = 0;
                snprintf(res->error, sizeof(res->error), "%s",
                         "report lock fd not received; refusing send");
                if (rrc != STORAGE_OK) {
                    res->state_save_failed = 1;
                    snprintf(res->state_error,
                             sizeof(res->state_error), "%s",
                             rerr[0] ? rerr : "report state record failed");
                }
                ctx->next_begin_mono = report_mono_ms() + 1000.0;
                ctx->in_flight = 0;
                ctx->phase = REPORT_PHASE_NONE;
                report_release_lock(ctx);
                return 1;
            }
        }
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
            report_diag("poll lock_failed rc=%d today=%s err=%s", pm->rc,
                        ctx->today_date, pm->state_error);
            res->attempted = 0;
            if (pm->rc == STORAGE_ERR_LOCKED) {
                ctx->next_begin_mono = report_mono_ms() + 1000.0;
            } else {
                res->error_code = pm->rc != STORAGE_OK ? pm->rc : STORAGE_ERR_IO;
                snprintf(res->error, sizeof(res->error), "%s",
                         storage_strerror(pm->rc));
                ctx->next_begin_mono = report_mono_ms() + 1000.0;
            }
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->not_due) {
            report_diag("poll not_due today=%s pending=%s state_error=%s",
                        ctx->today_date, pm->pending_date, pm->state_error);
            res->attempted = 0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->already_sent) {
            report_diag("poll already_sent today=%s ssf=%d err=%s",
                        ctx->today_date, pm->state_save_failed,
                        pm->state_error);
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
            report_release_lock(ctx);
            return 1;
        }
        if (pm->state_corrupt) {
            report_diag("poll state_corrupt today=%s entry=%s error=%s",
                        ctx->today_date, pm->corrupt_entry, pm->error);
            res->attempted = 0;
            res->state_corrupt = 1;
            snprintf(res->corrupt_entry, sizeof(res->corrupt_entry), "%s",
                     pm->corrupt_entry);
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     pm->pending_date[0] ? pm->pending_date
                                         : ctx->today_date);
            snprintf(res->error, sizeof(res->error), "%s",
                     "report state record corrupt/unreadable");
            ctx->corrupt_retry_until_mono = report_mono_ms() + 60000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->pending_unconfirmed) {
            report_diag("poll pending_unconfirmed today=%s pending=%s",
                        ctx->today_date, pm->pending_date);
            res->attempted = 0;
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     pm->pending_date[0] ? pm->pending_date
                                         : ctx->today_date);
            snprintf(res->error, sizeof(res->error), "%s",
                     "unconfirmed report delivery requires manual decision");
            const char *pd = res->pending_date[0] ? res->pending_date
                                                  : ctx->today_date;
            snprintf(ctx->pending_block_date,
                     sizeof(ctx->pending_block_date), "%s", pd);
            ctx->pending_block_until_mono = report_mono_ms() + 60000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->intent_failed) {
            report_diag("poll intent_failed today=%s error=%s",
                        ctx->today_date, pm->error);
            res->attempted = 1;
            res->sent = 0;
            res->archived = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     pm->error[0] ? pm->error
                                  : "report state record not persisted");
            ctx->next_begin_mono =
                report_mono_ms() +
                (double)REPORT_RETRY_INTERVAL_SECONDS * 1000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->reconcile_incomplete) {
            report_diag("poll reconcile_incomplete today=%s",
                        ctx->today_date);
            res->attempted = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     "delivery evidence scan incomplete");
            ctx->scan_incomplete_until_mono = report_mono_ms() + 300000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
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
            }
        } else if (outcome == REPORT_FINALIZE_SKIPPED) {
            if (rm->has_state) ctx->state = rm->state;
            res->no_data = 1;
            res->sent = 0;
        } else if (outcome == REPORT_FINALIZE_UNKNOWN) {
            res->sent = 0;
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     ctx->today_date);
            snprintf(ctx->pending_block_date,
                     sizeof(ctx->pending_block_date), "%s",
                     ctx->today_date);
            ctx->pending_block_until_mono = report_mono_ms() + 60000.0;
            snprintf(res->error, sizeof(res->error), "%s",
                     rm->error[0] ? rm->error
                                  : "delivery outcome unknown");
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
        report_diag("poll finalize_done outcome=%d sent=%d ssf=%d "
                    "pending_unconfirmed=%d failed=%d proof_ready=%d "
                    "today=%s detail=%s error=%s",
                    outcome, res->sent, res->state_save_failed,
                    res->pending_unconfirmed, fz->failed, fz->proof_ready,
                    ctx->today_date, rm ? rm->detail : "",
                    rm ? rm->error : "");
        pid_t fpid = fz->pid;
        int fdone = fz->done;
        report_finalize_free(fz);
        ctx->finalize = NULL;
        if (fdone && fpid > 0) {
            report_detach_finalize_pid(ctx, fpid);
        }
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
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
    int send_definite_failure =
        send_success ? 0 : feishu_last_failure_definite();
    char reason[CONFIG_STR_MAX];
    reason[0] = '\0';
    if (!send_success) {
        const char *r = feishu_async_message();
        snprintf(reason, sizeof(reason), "%s",
                 r && r[0] ? r : mtrtool_status_str(MTRTOOL_ERR_IO));
    }
    int outcome;
    if (send_success) {
        outcome = REPORT_FINALIZE_SENT;
    } else if (send_definite_failure) {
        outcome = REPORT_FINALIZE_SEND_FAILED;
    } else {
        /* Timeout / interrupted / unusable response may still have reached
           Feishu: record unknown and never auto-retry this date. */
        outcome = REPORT_FINALIZE_UNKNOWN;
    }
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
 * it died before publishing its durable stage. Performs the same date-record
 * transitions (delivered/failed/unknown) as the async finalizer; legacy
 * receipt/state updates are best-effort after the strict record commit. */
static int report_cancel_sync_finalize(const config_t *cfg,
                                       i18n_lang_t lang, int64_t now_epoch,
                                       report_async_t *ctx,
                                       report_finalize_t *fz) {
    /* Preserve the failure completion timestamp captured when the send
       outcome was known; shutdown wall time must not move retry backoff. */
    int64_t ts = fz->now_epoch > 0 ? fz->now_epoch : now_epoch;
    int64_t started = fz->attempt_ts > 0 ? fz->attempt_ts : ts;
    if (ts < started) ts = started;
    report_finalize_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_FINALIZE_MAGIC;
    msg.outcome = fz->outcome;
    msg.has_state = 1;
    storage_state_t st = fz->state;
    if (fz->outcome == REPORT_FINALIZE_SKIPPED) {
        msg.skipped = 1;
        msg.state = st;
        msg.state_save_failed = 0;
        msg.state_dirty = 0;
        return report_finalize_apply_cancel_ctx(ctx, &msg);
    }
    char rerr[CONFIG_STR_MAX];
    rerr[0] = '\0';
    int applied = 0;
    if (report_finalize_transition_record(
            cfg, fz->outcome, fz->today_date, ts, fz->attempt_num,
            fz->attempt_ts, fz->attempt_token, &applied, rerr,
            sizeof(rerr)) !=
        STORAGE_OK) {
        fz->persist_failed = 1;
        snprintf(fz->persist_detail, sizeof(fz->persist_detail), "%s",
                 rerr[0] ? rerr : "report state record not persisted");
        return STORAGE_ERR_IO;
    }
    if (fz->outcome == REPORT_FINALIZE_UNKNOWN) {
        msg.success_sent = 0;
        msg.has_state = 0;
        msg.proof_failed = 0;
        return report_finalize_apply_cancel_ctx(ctx, &msg);
    }
    if (!applied &&
        (fz->outcome == REPORT_FINALIZE_SEND_FAILED ||
         fz->outcome == REPORT_FINALIZE_PREP_FAILED)) {
        /* Stronger/newer record preserved: no legacy failure state write. */
        msg.success_sent = 0;
        msg.has_state = 0;
        msg.proof_failed = 0;
        snprintf(msg.error, sizeof(msg.error), "%s",
                 fz->reason[0] ? fz->reason : "report failed");
        return report_finalize_apply_cancel_ctx(ctx, &msg);
    }
    if (fz->outcome == REPORT_FINALIZE_SENT) {
        int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
        char rec_err[CONFIG_STR_MAX], state_err[64];
        rec_err[0] = '\0';
        state_err[0] = '\0';
        report_persist_delivery_proof_raw(cfg, ts, fz->today_date,
                                          fz->archive_path, &st, &rec_rc,
                                          rec_err, sizeof(rec_err), &sav_rc,
                                          state_err, sizeof(state_err));
        msg.success_sent = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        report_finalize_detail(rec_rc, rec_err, sav_rc, state_err,
                               STORAGE_OK, NULL, msg.detail,
                               sizeof(msg.detail));
    } else {
        snprintf(msg.error, sizeof(msg.error), "%s",
                 fz->reason[0] ? fz->reason : "report failed");
        int attempt = fz->attempt_num > 0 ? fz->attempt_num : 1;
        report_state_set_failed_exact(&st, fz->today_date, attempt, ts);
        int sav_rc = storage_state_save(cfg->storage_dir, &st);
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        if (sav_rc != STORAGE_OK) {
            snprintf(msg.detail, sizeof(msg.detail), "%s",
                     storage_strerror(sav_rc));
        }
    }
    (void)lang;
    return report_finalize_apply_cancel_ctx(ctx, &msg);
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
        double start_ms = report_mono_ms();
        while (!fz->proof_ready && !fz->done && !fz->failed &&
               waited_ms < REPORT_FINALIZE_PERSIST_WAIT_MS) {
            report_try_recv_lock_fd(ctx);
            (void)report_finalize_step(fz);
            report_finalize_note_persist_failure(fz, lang);
            if (fz->proof_ready || fz->done || fz->failed) break;
            usleep(5000);
            waited_ms = (int)(report_mono_ms() - start_ms);
            if (waited_ms <= 0) waited_ms = 1;
        }
    }
    if (fz->proof_ready || fz->done) {
        int rc = STORAGE_OK;
        if (fz->proof_ready && !fz->done && !fz->failed &&
            event_budget_ms > 0) {
            (void)report_finalize_poll_budget(fz, event_budget_ms);
        }
        if (fz->done && fz->pid > 0 && !fz->exited) {
            int budget = event_budget_ms > 0 ? event_budget_ms : 0;
            int ew = 0;
            while (fz->pid > 0 && !fz->exited && ew < budget) {
                (void)report_finalize_step(fz);
                if (fz->pid <= 0 || fz->exited) break;
                usleep(5000);
                ew += 5;
            }
        }
        const report_finalize_msg_t *rm =
            fz->done ? &fz->msg : &fz->proof_msg;
        rc = report_finalize_apply_cancel_ctx(ctx, rm);
        if (fz->pid > 0) report_finalize_reap_kill(fz);
        return rc;
    }
    /* A live finalizer is still writing (e.g. slow fsync): keep polling it
       up to the bounded shutdown budget, but never start a second
       persistence writer in the parent while it is alive. */
    if (!fz->launch_pending && !fz->failed && fz->pid > 0) {
        report_finalize_note_persist_failure(fz, lang);
        report_finalize_reap_kill(fz);
        /* The worker was killed at the budget; check whether the durable
           date record already captured the outcome (e.g. delivered record
           written before a slow legacy receipt/state fsync). */
        report_date_record_t cur;
        int found = 0;
        int lr = report_record_load(cfg, fz->today_date, &cur, &found);
        int durable = 0;
        if (fz->outcome == REPORT_FINALIZE_SKIPPED) {
            durable = 1;
        } else if (lr == REPORT_REC_OK && found) {
            if (fz->outcome == REPORT_FINALIZE_SENT) {
                durable = cur.status == REPORT_REC_STATUS_DELIVERED;
            } else if (fz->outcome == REPORT_FINALIZE_UNKNOWN) {
                durable = cur.status == REPORT_REC_STATUS_UNKNOWN ||
                          cur.status == REPORT_REC_STATUS_DELIVERED ||
                          cur.status == REPORT_REC_STATUS_FAILED;
            } else if (fz->outcome == REPORT_FINALIZE_SEND_FAILED) {
                durable = cur.status == REPORT_REC_STATUS_DELIVERED ||
                          cur.status == REPORT_REC_STATUS_UNKNOWN ||
                          cur.status == REPORT_REC_STATUS_FAILED;
            } else {
                /* PREP_FAILED: an existing intent/unknown/delivered or newer
                   failed record is already the conservative durable state. */
                durable = cur.status == REPORT_REC_STATUS_DELIVERED ||
                          cur.status == REPORT_REC_STATUS_UNKNOWN ||
                          cur.status == REPORT_REC_STATUS_INTENT ||
                          cur.status == REPORT_REC_STATUS_FAILED;
            }
        }
        if (durable) return STORAGE_OK;
        return STORAGE_ERR_IO;
    }
    /* No live worker (launch failed or worker died before durable stage):
       parent sync fallback is the only writer. */
    for (;;) {
        int s_rc = report_cancel_sync_finalize(cfg, lang, now_epoch, ctx, fz);
        report_finalize_note_persist_failure(fz, lang);
        if (s_rc == STORAGE_OK) {
            report_finalize_reap_kill(fz);
            return STORAGE_OK;
        }
        if (waited_ms >= REPORT_FINALIZE_PERSIST_WAIT_MS) {
            return s_rc; /* keep finalizer/lock state for explicit failure */
        }
        usleep(50000);
        waited_ms += 50;
    }
}

int report_async_cancel_at(const config_t *cfg, i18n_lang_t lang,
                           int64_t now_epoch, report_async_t *ctx) {
    if (!ctx) return STORAGE_OK;
    int cancel_rc = STORAGE_OK;
    int retain_finalize = 0;
    report_try_recv_lock_fd(ctx);
    if (ctx->phase == REPORT_PHASE_PREP) {
        report_prep_t *pr = (report_prep_t *)ctx->prep;
        int child_terminated = 1;
        if (pr) {
            if (pr->fd >= 0) close(pr->fd);
            pr->fd = -1;
            if (pr->pid > 0) {
                pid_t pid = pr->pid;
                (void)kill(pid, SIGKILL);
                child_terminated = 0;
                for (int i = 0; i < 2000; i++) {
                    int st = 0;
                    report_try_recv_lock_fd(ctx);
                    pid_t r = waitpid(pid, &st, WNOHANG);
                    if (r == pr->pid || (r < 0 && errno == ECHILD)) {
                        pr->pid = 0;
                        child_terminated = 1;
                        break;
                    }
                    usleep(1000);
                }
                if (!child_terminated && pr->pid > 0) {
                    (void)kill(pr->pid, SIGKILL);
                    /* Bounded extra grace; never report success while the
                       prep worker is still alive. */
                    for (int i = 0; i < 1000; i++) {
                        int st = 0;
                        report_try_recv_lock_fd(ctx);
                        pid_t r = waitpid(pr->pid, &st, WNOHANG);
                        if (r == pr->pid || (r < 0 && errno == ECHILD)) {
                            pr->pid = 0;
                            child_terminated = 1;
                            break;
                        }
                        usleep(1000);
                    }
                }
            }
            /* Drain any lock fd sent right before/during SIGKILL. */
            for (int i = 0; i < 4 && ctx->lock_sock >= 0 &&
                            ctx->lock_fd < 0;
                 i++) {
                report_try_recv_lock_fd(ctx);
            }
            if (ctx->lock_sock >= 0 && ctx->lock_fd < 0) {
                close(ctx->lock_sock);
                ctx->lock_sock = -1;
            }
            report_prep_free(pr);
            ctx->prep = NULL;
        }
        if (!child_terminated) {
            cancel_rc = STORAGE_ERR_IO;
        } else if (ctx->today_date[0] != '\0' &&
                   ctx->attempt_token != 0) {
            /* Whether or not the lock fd arrived, this attempt never
               started curl: restore its matching intent (or remove it) under
               report.lock so the date remains retryable. */
            char rerr[CONFIG_STR_MAX];
            rerr[0] = '\0';
            if (report_restore_cancelled_intent_locked(
                    cfg, ctx, 1000, rerr, sizeof(rerr)) != STORAGE_OK) {
                cancel_rc = STORAGE_ERR_IO;
            }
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
        int failure_definite =
            (completed && !success) ? feishu_last_failure_definite() : 0;
        char reason[CONFIG_STR_MAX];
        reason[0] = '\0';
        int foutcome;
        if (completed) {
            if (!success) {
                const char *r = feishu_async_message();
                snprintf(reason, sizeof(reason), "%s",
                         r && r[0] ? r : mtrtool_status_str(MTRTOOL_ERR_IO));
            }
            if (success) {
                foutcome = REPORT_FINALIZE_SENT;
            } else if (failure_definite) {
                foutcome = REPORT_FINALIZE_SEND_FAILED;
            } else {
                foutcome = REPORT_FINALIZE_UNKNOWN;
            }
        } else {
            /* Curl may have reached Feishu while no response was captured:
               this is unknown, never a retryable failed/removed intent. */
            feishu_cancel_async();
            foutcome = REPORT_FINALIZE_UNKNOWN;
            snprintf(reason, sizeof(reason), "%s",
                     "send canceled; delivery outcome unknown");
        }
        if (cfg && report_finalize_start_ex(
                       cfg, lang, now_epoch, foutcome,
                       foutcome == REPORT_FINALIZE_SENT ? NULL : reason,
                       ctx) == 0) {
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
    report_reap_detached(ctx, 1);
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
                              0, 0, 1, 0, 0);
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
    report_reap_detached(ctx, 0);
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
                        ctx->scan_incomplete_until_mono =
                            report_mono_ms() + 300000.0;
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
    char receipt_date[16], event_best[16];
    report_reconcile_locked(cfg, lang, &fresh, now_epoch, &save_failed,
                            detail, sizeof(detail), &incomplete, receipt_date,
                            event_best);
    report_legacy_backfill_proofs(cfg, &fresh, receipt_date, event_best,
                                  now_epoch);
    report_record_decision_t rdec;
    report_record_decide(cfg, now_epoch, &fresh, 1, 0, 0,
                         REPORT_RETRY_INTERVAL_SECONDS,
                         REPORT_RETRY_MAX_ATTEMPTS, &rdec);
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
    char receipt_date[16], event_best[16];
    report_reconcile_locked(cfg, lang, &fresh, now_epoch, &rec_save_failed,
                            rec_detail, sizeof(rec_detail), &rec_incomplete,
                            receipt_date, event_best);
    report_legacy_backfill_proofs(cfg, &fresh, receipt_date, event_best,
                                  now_epoch);
    char today[16];
    format_today_date(now_epoch, today);
    (void)manual;
    report_record_decision_t dec;
    report_record_decide(cfg, now_epoch, &fresh, 1, 0, 0,
                         REPORT_RETRY_INTERVAL_SECONDS,
                         REPORT_RETRY_MAX_ATTEMPTS, &dec);
    if (dec.state_save_failed) {
        rec_save_failed = 1;
        snprintf(rec_detail, sizeof(rec_detail), "%.63s", dec.state_error);
    }
    if (dec.corrupt) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        snprintf(res->corrupt_entry, sizeof(res->corrupt_entry), "%s",
                 dec.corrupt_entry);
        res->attempted = 0;
        res->state_corrupt = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "report state record corrupt/unreadable");
        *state = fresh;
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.unconfirmed) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        res->attempted = 0;
        res->pending_unconfirmed = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "unconfirmed report delivery requires manual decision");
        *state = fresh;
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.backoff) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        res->attempted = 0;
        res->pending_backoff = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "failure retry backoff or max attempts");
        *state = fresh;
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.already_sent) {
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
    int rc = report_core_begin(cfg, lang, now_epoch, &fresh, manual, res,
                               &dec);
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
    if (res.state_corrupt) {
        char msg[STORAGE_PATH_MAX + 1024];
        const char *ce = res.corrupt_entry[0]
                             ? res.corrupt_entry
                             : (res.pending_date[0] ? res.pending_date
                                                    : res.today_date);
        i18n_format_for(lang, msg, sizeof(msg), "report.err.state_corrupt",
                        ce, cfg->storage_dir, ce);
        fputs(msg, stderr);
        return 1;
    }
    if (res.pending_unconfirmed) {
        char msg[STORAGE_PATH_MAX + 1536];
        const char *pd = res.pending_date[0] ? res.pending_date
                                             : res.today_date;
        i18n_format_for(lang, msg, sizeof(msg),
                        "report.err.pending_unconfirmed", pd, pd,
                        cfg->storage_dir, pd);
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
