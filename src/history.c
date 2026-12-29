#define _GNU_SOURCE
#include "history.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "i18n.h"
#include "util.h"

/*
 * mtrtool v0.4a history aggregation and CSV export.
 * Architecture reference: docs/architecture-v0.4.md section 4.
 */

/* ---------------- statistics ---------------- */

void history_stat_init(history_stat_t *stat) {
    if (!stat) return;
    stat->avg = NAN;
    stat->min = NAN;
    stat->max = NAN;
    stat->count = 0;
}

void history_stat_add(history_stat_t *stat, double value) {
    if (!stat || !isfinite(value)) return;
    if (stat->count == 0) {
        stat->avg = 0.0;
        stat->min = value;
        stat->max = value;
    } else {
        if (value < stat->min) stat->min = value;
        if (value > stat->max) stat->max = value;
    }
    stat->avg += value;
    stat->count++;
}

void history_stat_finalize(history_stat_t *stat) {
    if (!stat) return;
    if (stat->count > 0) {
        stat->avg /= (double)stat->count;
    } else {
        stat->avg = NAN;
        stat->min = NAN;
        stat->max = NAN;
    }
}

const char *history_host_metric_name(int metric_index) {
    static const char *const k_names[HISTORY_HOST_METRIC_COUNT] = {
        "cpu_pct",           "mem_used_mb",       "mem_total_mb",
        "mem_util_pct",      "swap_used_mb",      "swap_total_mb",
        "swap_util_pct",     "net_public_tx_mbps", "net_internal_tx_mbps",
        "disk_read_kbps",    "disk_write_kbps",   "io_await_ms",
        "io_svctm_ms",       "io_busy_pct",       "load1",
        "load5",             "load15"
    };
    if (metric_index < 0 || metric_index >= HISTORY_HOST_METRIC_COUNT) {
        return NULL;
    }
    return k_names[metric_index];
}

const char *history_disk_metric_name(int metric_index) {
    static const char *const k_names[HISTORY_DISK_METRIC_COUNT] = {
        "read_kbps", "write_kbps", "await_ms", "svctm_ms", "busy_pct"
    };
    if (metric_index < 0 || metric_index >= HISTORY_DISK_METRIC_COUNT) {
        return NULL;
    }
    return k_names[metric_index];
}

const char *history_mount_metric_name(int metric_index) {
    static const char *const k_names[HISTORY_MOUNT_METRIC_COUNT] = {
        "used_bytes", "total_bytes", "avail_bytes", "use_pct"
    };
    if (metric_index < 0 || metric_index >= HISTORY_MOUNT_METRIC_COUNT) {
        return NULL;
    }
    return k_names[metric_index];
}

const char *history_service_metric_name(int metric_index) {
    static const char *const k_names[HISTORY_SERVICE_METRIC_COUNT] = {
        "tasks", "cpu_pct", "memory_bytes", "input_bps", "output_bps"
    };
    if (metric_index < 0 || metric_index >= HISTORY_SERVICE_METRIC_COUNT) {
        return NULL;
    }
    return k_names[metric_index];
}

int history_bucket_seconds_for_range(int range_seconds) {
    if (range_seconds == 3600) return 10;
    if (range_seconds == 86400) return 60;
    if (range_seconds == 604800) return 300;
    return 0;
}

static int compute_bucket_layout(int64_t start, int64_t end, int bucket_seconds,
                                 int64_t *out_first, size_t *out_count) {
    if (start < 0 || end < 0 || start > end || bucket_seconds < 1 ||
        bucket_seconds > 604800) {
        return STORAGE_ERR_INVALID;
    }
    int64_t first_idx = start / (int64_t)bucket_seconds;
    int64_t last_idx = end / (int64_t)bucket_seconds;
    /* Compute the bucket count in unsigned arithmetic before adding one so
       start=0,end=INT64_MAX,bucket=1 never overflows signed int64. */
    uint64_t count = (uint64_t)(last_idx - first_idx) + 1u;
    if (count == 0 || count > 200000u) return STORAGE_ERR_INVALID;
    int64_t first = first_idx * (int64_t)bucket_seconds;
    if (first < 0) return STORAGE_ERR_INVALID;
    *out_first = first;
    *out_count = (size_t)count;
    return STORAGE_OK;
}

/* ---------------- host aggregation ---------------- */

typedef struct {
    history_host_bucket_t *buckets;
    size_t count;
    int64_t first;
    int bucket_seconds;
} host_agg_ctx_t;

static int host_agg_cb(const storage_host_record_t *rec, void *user) {
    host_agg_ctx_t *ctx = (host_agg_ctx_t *)user;
    if (rec->epoch < ctx->first) return 0;
    int64_t idx = (rec->epoch - ctx->first) / ctx->bucket_seconds;
    if (idx < 0 || (size_t)idx >= ctx->count) return 0;
    history_host_bucket_t *b = &ctx->buckets[idx];
    b->record_count++;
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
        history_stat_add(&b->stats[i], values[i]);
    }
    return 0;
}

int history_aggregate_host(const char *storage_dir, int64_t start, int64_t end,
                           int bucket_seconds,
                           history_host_bucket_t **out, size_t *out_count,
                           storage_read_stats_t *stats) {
    if (!storage_dir || !out || !out_count) return STORAGE_ERR_INVALID;
    *out = NULL;
    *out_count = 0;
    int64_t first = 0;
    size_t count = 0;
    int rc = compute_bucket_layout(start, end, bucket_seconds, &first, &count);
    if (rc != STORAGE_OK) return rc;
    history_host_bucket_t *buckets =
        calloc(count, sizeof(history_host_bucket_t));
    if (!buckets) return STORAGE_ERR_NOMEM;
    for (size_t i = 0; i < count; i++) {
        buckets[i].bucket_start = first + (int64_t)i * bucket_seconds;
        buckets[i].record_count = 0;
        for (int m = 0; m < HISTORY_HOST_METRIC_COUNT; m++) {
            history_stat_init(&buckets[i].stats[m]);
        }
    }
    host_agg_ctx_t ctx;
    ctx.buckets = buckets;
    ctx.count = count;
    ctx.first = first;
    ctx.bucket_seconds = bucket_seconds;
    rc = storage_read_host_range(storage_dir, start, end, host_agg_cb, &ctx,
                                 stats);
    if (rc != STORAGE_OK) {
        free(buckets);
        return rc;
    }
    for (size_t i = 0; i < count; i++) {
        for (int m = 0; m < HISTORY_HOST_METRIC_COUNT; m++) {
            history_stat_finalize(&buckets[i].stats[m]);
        }
    }
    *out = buckets;
    *out_count = count;
    return STORAGE_OK;
}

/* ---------------- disk aggregation ---------------- */

typedef struct {
    history_disk_bucket_t *buckets;
    size_t count;
    int64_t first;
    int bucket_seconds;
} disk_agg_ctx_t;

static int disk_agg_cb(const storage_disk_record_t *rec, void *user) {
    disk_agg_ctx_t *ctx = (disk_agg_ctx_t *)user;
    if (rec->epoch < ctx->first) return 0;
    int64_t idx = (rec->epoch - ctx->first) / ctx->bucket_seconds;
    if (idx < 0 || (size_t)idx >= ctx->count) return 0;
    history_disk_bucket_t *b = &ctx->buckets[idx];
    b->record_count++;
    const double values[HISTORY_DISK_METRIC_COUNT] = {
        rec->read_kbps, rec->write_kbps, rec->await_ms, rec->svctm_ms,
        rec->busy_pct
    };
    for (int i = 0; i < HISTORY_DISK_METRIC_COUNT; i++) {
        history_stat_add(&b->stats[i], values[i]);
    }
    return 0;
}

int history_aggregate_disk(const char *storage_dir, const char *device,
                           int64_t start, int64_t end, int bucket_seconds,
                           history_disk_bucket_t **out, size_t *out_count,
                           storage_read_stats_t *stats) {
    if (!storage_dir || !device || !out || !out_count) {
        return STORAGE_ERR_INVALID;
    }
    *out = NULL;
    *out_count = 0;
    int64_t first = 0;
    size_t count = 0;
    int rc = compute_bucket_layout(start, end, bucket_seconds, &first, &count);
    if (rc != STORAGE_OK) return rc;
    history_disk_bucket_t *buckets =
        calloc(count, sizeof(history_disk_bucket_t));
    if (!buckets) return STORAGE_ERR_NOMEM;
    for (size_t i = 0; i < count; i++) {
        buckets[i].bucket_start = first + (int64_t)i * bucket_seconds;
        for (int m = 0; m < HISTORY_DISK_METRIC_COUNT; m++) {
            history_stat_init(&buckets[i].stats[m]);
        }
    }
    disk_agg_ctx_t ctx;
    ctx.buckets = buckets;
    ctx.count = count;
    ctx.first = first;
    ctx.bucket_seconds = bucket_seconds;
    rc = storage_read_disk_range(storage_dir, device, start, end, disk_agg_cb,
                                 &ctx, stats);
    if (rc != STORAGE_OK) {
        free(buckets);
        return rc;
    }
    for (size_t i = 0; i < count; i++) {
        for (int m = 0; m < HISTORY_DISK_METRIC_COUNT; m++) {
            history_stat_finalize(&buckets[i].stats[m]);
        }
    }
    *out = buckets;
    *out_count = count;
    return STORAGE_OK;
}

/* ---------------- mount aggregation ---------------- */

typedef struct {
    history_mount_bucket_t *buckets;
    size_t count;
    int64_t first;
    int bucket_seconds;
} mount_agg_ctx_t;

static int mount_agg_cb(const storage_mount_record_t *rec, void *user) {
    mount_agg_ctx_t *ctx = (mount_agg_ctx_t *)user;
    if (rec->epoch < ctx->first) return 0;
    int64_t idx = (rec->epoch - ctx->first) / ctx->bucket_seconds;
    if (idx < 0 || (size_t)idx >= ctx->count) return 0;
    history_mount_bucket_t *b = &ctx->buckets[idx];
    b->record_count++;
    if (rec->flags & STORAGE_MOUNT_FLAG_STALE) b->stale_count++;
    const double values[HISTORY_MOUNT_METRIC_COUNT] = {
        rec->used_bytes, rec->total_bytes, rec->avail_bytes, rec->use_pct
    };
    for (int i = 0; i < HISTORY_MOUNT_METRIC_COUNT; i++) {
        history_stat_add(&b->stats[i], values[i]);
    }
    return 0;
}

int history_aggregate_mount(const char *storage_dir, const char *hash_hex,
                            int64_t start, int64_t end, int bucket_seconds,
                            history_mount_bucket_t **out, size_t *out_count,
                            storage_read_stats_t *stats) {
    if (!storage_dir || !hash_hex || !out || !out_count) {
        return STORAGE_ERR_INVALID;
    }
    *out = NULL;
    *out_count = 0;
    int64_t first = 0;
    size_t count = 0;
    int rc = compute_bucket_layout(start, end, bucket_seconds, &first, &count);
    if (rc != STORAGE_OK) return rc;
    history_mount_bucket_t *buckets =
        calloc(count, sizeof(history_mount_bucket_t));
    if (!buckets) return STORAGE_ERR_NOMEM;
    for (size_t i = 0; i < count; i++) {
        buckets[i].bucket_start = first + (int64_t)i * bucket_seconds;
        for (int m = 0; m < HISTORY_MOUNT_METRIC_COUNT; m++) {
            history_stat_init(&buckets[i].stats[m]);
        }
    }
    mount_agg_ctx_t ctx;
    ctx.buckets = buckets;
    ctx.count = count;
    ctx.first = first;
    ctx.bucket_seconds = bucket_seconds;
    rc = storage_read_mount_range(storage_dir, hash_hex, start, end,
                                  mount_agg_cb, &ctx, stats);
    if (rc != STORAGE_OK) {
        free(buckets);
        return rc;
    }
    for (size_t i = 0; i < count; i++) {
        for (int m = 0; m < HISTORY_MOUNT_METRIC_COUNT; m++) {
            history_stat_finalize(&buckets[i].stats[m]);
        }
    }
    *out = buckets;
    *out_count = count;
    return STORAGE_OK;
}

/* ---------------- service aggregation ---------------- */

typedef struct {
    history_service_bucket_t *buckets;
    size_t count;
    int64_t first;
    int bucket_seconds;
} svc_agg_ctx_t;

static int svc_agg_cb(const storage_service_record_t *rec, void *user) {
    svc_agg_ctx_t *ctx = (svc_agg_ctx_t *)user;
    if (rec->epoch < ctx->first) return 0;
    int64_t idx = (rec->epoch - ctx->first) / ctx->bucket_seconds;
    if (idx < 0 || (size_t)idx >= ctx->count) return 0;
    history_service_bucket_t *b = &ctx->buckets[idx];
    b->record_count++;
    const double values[HISTORY_SERVICE_METRIC_COUNT] = {
        (double)rec->tasks, rec->cpu_pct, rec->memory_bytes, rec->input_bps,
        rec->output_bps
    };
    for (int i = 0; i < HISTORY_SERVICE_METRIC_COUNT; i++) {
        history_stat_add(&b->stats[i], values[i]);
    }
    return 0;
}

int history_aggregate_service(const char *storage_dir, const char *hash_hex,
                              int64_t start, int64_t end, int bucket_seconds,
                              history_service_bucket_t **out,
                              size_t *out_count, storage_read_stats_t *stats) {
    if (!storage_dir || !hash_hex || !out || !out_count) {
        return STORAGE_ERR_INVALID;
    }
    *out = NULL;
    *out_count = 0;
    int64_t first = 0;
    size_t count = 0;
    int rc = compute_bucket_layout(start, end, bucket_seconds, &first, &count);
    if (rc != STORAGE_OK) return rc;
    history_service_bucket_t *buckets =
        calloc(count, sizeof(history_service_bucket_t));
    if (!buckets) return STORAGE_ERR_NOMEM;
    for (size_t i = 0; i < count; i++) {
        buckets[i].bucket_start = first + (int64_t)i * bucket_seconds;
        for (int m = 0; m < HISTORY_SERVICE_METRIC_COUNT; m++) {
            history_stat_init(&buckets[i].stats[m]);
        }
    }
    svc_agg_ctx_t ctx;
    ctx.buckets = buckets;
    ctx.count = count;
    ctx.first = first;
    ctx.bucket_seconds = bucket_seconds;
    rc = storage_read_service_range(storage_dir, hash_hex, start, end,
                                    svc_agg_cb, &ctx, stats);
    if (rc != STORAGE_OK) {
        free(buckets);
        return rc;
    }
    for (size_t i = 0; i < count; i++) {
        for (int m = 0; m < HISTORY_SERVICE_METRIC_COUNT; m++) {
            history_stat_finalize(&buckets[i].stats[m]);
        }
    }
    *out = buckets;
    *out_count = count;
    return STORAGE_OK;
}

/* ---------------- CSV export ---------------- */

/*
 * CSV text fields combine two protections:
 *  1. External names are display-sanitized (no C0/C1 controls, ESC, CR/LF,
 *     tab or bidi controls; invalid UTF-8 becomes U+FFFD) while commas and
 *     quotes are preserved for RFC4180 quoting below.
 *  2. Spreadsheet formula injection mitigation: a field whose first
 *     non-whitespace character is '=', '+', '-', '@' (including after leading
 *     spaces/tabs/CR) is prefixed with a single quote "'" so spreadsheet
 *     applications treat it as text. Numeric columns use csv_number() and are
 *     unchanged.
 */
static int csv_field_needs_formula_guard(const char *s) {
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    return *s == '=' || *s == '+' || *s == '-' || *s == '@';
}

static void csv_field(FILE *fp, const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    if (n > (SIZE_MAX - 1) / 3) return;
    size_t need = n * 3 + 1;
    char stack[1024];
    char *clean = need <= sizeof(stack) ? stack : (char *)malloc(need);
    if (!clean) return;
    util_sanitize_display(s, clean, need);
    int guard = csv_field_needs_formula_guard(clean);
    int quote = strpbrk(clean, ",\"\r\n") != NULL;
    if (!quote && !guard) {
        fputs(clean, fp);
        if (clean != stack) free(clean);
        return;
    }
    if (quote) fputc('"', fp);
    if (guard) fputc('\'', fp);
    for (const char *p = clean; *p; p++) {
        if (*p == '"') fputc('"', fp);
        fputc(*p, fp);
    }
    if (quote) fputc('"', fp);
    if (clean != stack) free(clean);
}

static void csv_number(FILE *fp, double v) {
    if (!isfinite(v)) {
        fputs("--", fp);
        return;
    }
    char buf[64];
    util_format_double_c(buf, sizeof(buf), "%.10g", v);
    fputs(buf, fp);
}

static void csv_epoch_time(FILE *fp, int64_t epoch) {
    char tbuf[32];
    util_format_local_datetime(epoch, tbuf, sizeof(tbuf));
    fprintf(fp, "%lld,", (long long)epoch);
    csv_field(fp, tbuf);
}

typedef struct {
    FILE *fp;
    int write_error;
    size_t rows;
} csv_ctx_t;

static int csv_host_cb(const storage_host_record_t *rec, void *user) {
    csv_ctx_t *ctx = (csv_ctx_t *)user;
    csv_epoch_time(ctx->fp, rec->epoch);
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
        fputc(',', ctx->fp);
        csv_number(ctx->fp, values[i]);
    }
    fputc('\n', ctx->fp);
    ctx->rows++;
    if (ferror(ctx->fp)) {
        ctx->write_error = 1;
        return 1;
    }
    return 0;
}

typedef struct {
    csv_ctx_t *csv;
    const char *disk;
} disk_export_ctx_t;

static int csv_disk_cb(const storage_disk_record_t *rec, void *user) {
    disk_export_ctx_t *ctx = (disk_export_ctx_t *)user;
    csv_epoch_time(ctx->csv->fp, rec->epoch);
    fputc(',', ctx->csv->fp);
    csv_field(ctx->csv->fp, ctx->disk);
    const double values[HISTORY_DISK_METRIC_COUNT] = {
        rec->read_kbps, rec->write_kbps, rec->await_ms, rec->svctm_ms,
        rec->busy_pct
    };
    for (int i = 0; i < HISTORY_DISK_METRIC_COUNT; i++) {
        fputc(',', ctx->csv->fp);
        csv_number(ctx->csv->fp, values[i]);
    }
    fputc('\n', ctx->csv->fp);
    ctx->csv->rows++;
    if (ferror(ctx->csv->fp)) {
        ctx->csv->write_error = 1;
        return 1;
    }
    return 0;
}

typedef struct {
    csv_ctx_t *csv;
    char hash[STORAGE_HASH_HEX_SIZE];
    char key[STORAGE_MOUNT_KEY_MAX];
    char mount[STORAGE_MOUNT_LABEL_MAX];
} mount_export_ctx_t;

static int csv_mount_cb(const storage_mount_record_t *rec, void *user) {
    mount_export_ctx_t *ctx = (mount_export_ctx_t *)user;
    FILE *fp = ctx->csv->fp;
    csv_epoch_time(fp, rec->epoch);
    fputc(',', fp);
    csv_field(fp, ctx->hash);
    fputc(',', fp);
    csv_field(fp, ctx->key);
    fputc(',', fp);
    csv_field(fp, ctx->mount);
    const double values[HISTORY_MOUNT_METRIC_COUNT] = {
        rec->used_bytes, rec->total_bytes, rec->avail_bytes, rec->use_pct
    };
    for (int i = 0; i < HISTORY_MOUNT_METRIC_COUNT; i++) {
        fputc(',', fp);
        csv_number(fp, values[i]);
    }
    fprintf(fp, ",%u\n", (unsigned)((rec->flags & STORAGE_MOUNT_FLAG_STALE) ? 1 : 0));
    ctx->csv->rows++;
    if (ferror(fp)) {
        ctx->csv->write_error = 1;
        return 1;
    }
    return 0;
}

typedef struct {
    csv_ctx_t *csv;
    char hash[STORAGE_HASH_HEX_SIZE];
    char path[STORAGE_SERVICE_PATH_MAX];
    char name[STORAGE_SERVICE_NAME_MAX];
} service_export_ctx_t;

static int csv_service_cb(const storage_service_record_t *rec, void *user) {
    service_export_ctx_t *ctx = (service_export_ctx_t *)user;
    FILE *fp = ctx->csv->fp;
    csv_epoch_time(fp, rec->epoch);
    fputc(',', fp);
    csv_field(fp, ctx->hash);
    fputc(',', fp);
    csv_field(fp, ctx->path);
    fputc(',', fp);
    csv_field(fp, ctx->name);
    fprintf(fp, ",%u", rec->tasks);
    const double values[4] = {
        rec->cpu_pct, rec->memory_bytes, rec->input_bps, rec->output_bps
    };
    for (int i = 0; i < 4; i++) {
        fputc(',', fp);
        csv_number(fp, values[i]);
    }
    fputc('\n', fp);
    ctx->csv->rows++;
    if (ferror(fp)) {
        ctx->csv->write_error = 1;
        return 1;
    }
    return 0;
}

static int header_host(FILE *fp) {
    if (fputs("epoch,time,cpu_pct,mem_used_mb,mem_total_mb,mem_util_pct,"
              "swap_used_mb,swap_total_mb,swap_util_pct,net_public_tx_mbps,"
              "net_internal_tx_mbps,disk_read_kbps,disk_write_kbps,"
              "io_await_ms,io_svctm_ms,io_busy_pct,load1,load5,load15\n",
              fp) == EOF) {
        return -1;
    }
    return 0;
}

static int header_disk(FILE *fp) {
    if (fputs("epoch,time,disk,read_kbps,write_kbps,await_ms,svctm_ms,"
              "busy_pct\n",
              fp) == EOF) {
        return -1;
    }
    return 0;
}

static int header_mount(FILE *fp) {
    if (fputs("epoch,time,hash,key,mount,used_bytes,total_bytes,avail_bytes,"
              "use_pct,stale\n",
              fp) == EOF) {
        return -1;
    }
    return 0;
}

static int header_service(FILE *fp) {
    if (fputs("epoch,time,hash,path,name,tasks,cpu_pct,memory_bytes,"
              "input_bps,output_bps\n",
              fp) == EOF) {
        return -1;
    }
    return 0;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} export_names_t;

static void export_names_free(export_names_t *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int collect_series_cb(const char *name, void *user) {
    export_names_t *list = (export_names_t *)user;
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 16;
        char **n = realloc(list->items, ncap * sizeof(char *));
        if (!n) return STORAGE_ERR_NOMEM;
        list->items = n;
        list->cap = ncap;
    }
    char *copy = strdup(name);
    if (!copy) return STORAGE_ERR_NOMEM;
    list->items[list->count++] = copy;
    return 0;
}

static int export_ident_same(const struct stat *st, dev_t dev, ino_t ino) {
    return st && st->st_dev == dev && st->st_ino == ino;
}

/* Match the held output-parent dirfd and the destination entry/target against
 * every directory, regular file, and symlink target under the storage root.
 * All traversal uses dirfds (`openat(..., O_NOFOLLOW)` and
 * `fstatat(..., AT_SYMLINK_NOFOLLOW)`) so directory identity changes between
 * path resolution and checking cannot bypass the alias check. */
static int export_fd_tree_matches(int dirfd, int depth,
                                  const struct stat *parent_st,
                                  int have_target, dev_t tdev, ino_t tino,
                                  int have_entry, dev_t edev, ino_t eino) {
    if (depth > 6) return 0;
    struct stat dst;
    if (fstat(dirfd, &dst) != 0 || !S_ISDIR(dst.st_mode)) return 1;
    if ((parent_st && export_ident_same(&dst, parent_st->st_dev,
                                        parent_st->st_ino)) ||
        (have_target && export_ident_same(&dst, tdev, tino)) ||
        (have_entry && export_ident_same(&dst, edev, eino))) {
        return 1;
    }
    int dupfd = dup(dirfd);
    if (dupfd < 0) return 1;
    DIR *dir = fdopendir(dupfd);
    if (!dir) {
        close(dupfd);
        return 1;
    }
    int found = 0;
    struct dirent *ent;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) found = 1;
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 ||
            strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        struct stat st;
        if (fstatat(dirfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        if ((have_target && export_ident_same(&st, tdev, tino)) ||
            (have_entry && export_ident_same(&st, edev, eino))) {
            found = 1;
            break;
        }
        if (S_ISLNK(st.st_mode)) {
            int tf = openat(dirfd, ent->d_name, O_PATH | O_CLOEXEC);
            if (tf >= 0) {
                struct stat tst;
                if (fstat(tf, &tst) == 0 &&
                    ((have_target &&
                      export_ident_same(&tst, tdev, tino)) ||
                     (have_entry &&
                      export_ident_same(&tst, edev, eino)))) {
                    found = 1;
                }
                close(tf);
                if (found) break;
            }
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd, ent->d_name,
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (sub < 0) {
                found = 1; /* cannot prove safe: refuse */
                break;
            }
            struct stat sub_st;
            if (fstat(sub, &sub_st) != 0 ||
                sub_st.st_dev != st.st_dev || sub_st.st_ino != st.st_ino) {
                close(sub);
                found = 1;
                break;
            }
            if (export_fd_tree_matches(sub, depth + 1, parent_st,
                                       have_target, tdev, tino,
                                       have_entry, edev, eino)) {
                found = 1;
            }
            close(sub);
            if (found) break;
        }
    }
    closedir(dir);
    return found;
}

/* Return 1 when the held output parent dirfd itself is the storage root or a
 * directory inside it, or when the destination entry (or its dereferenced
 * symlink target) matches an inode/symlink-target under the held storage
 * root dirfd. The same validated root dirfd is used for history/meta reads
 * by the export path so a replaced storage path cannot redirect the check or
 * the read to a different tree. */
static int export_out_aliases_storage_root(int sroot, int pfd,
                                           const char *out_base) {
    if (sroot < 0) return 0;
    struct stat pst;
    if (fstat(pfd, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
        return 1;
    }
    struct stat est;
    int have_entry =
        fstatat(pfd, out_base, &est, AT_SYMLINK_NOFOLLOW) == 0;
    struct stat tst;
    int have_target = 0;
    if (have_entry) {
        int tfd = openat(pfd, out_base, O_PATH | O_CLOEXEC);
        if (tfd >= 0) {
            if (fstat(tfd, &tst) == 0) have_target = 1;
            close(tfd);
        }
    }
    int found = export_fd_tree_matches(
        sroot, 0, &pst, have_target, tst.st_dev, tst.st_ino, have_entry,
        est.st_dev, est.st_ino);
    return found;
}

static int export_host(csv_ctx_t *csv, int sroot, int64_t start,
                       int64_t end, const char *name, char *errbuf,
                       size_t errbuf_sz, i18n_lang_t lang,
                       storage_read_stats_t *stats) {
    if (name) return -2;
    if (header_host(csv->fp) != 0) {
        csv->write_error = 1;
        return -1;
    }
    int rc = storage_read_host_range_at(sroot, start, end, csv_host_cb, csv,
                                        stats);
    if (rc == 1 && csv->write_error) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                        strerror(errno));
        return -1;
    }
    if (rc != STORAGE_OK) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                        storage_strerror(rc));
        return -1;
    }
    return 0;
}

static int export_disk(csv_ctx_t *csv, int sroot, int64_t start,
                       int64_t end, const char *name, char *errbuf,
                       size_t errbuf_sz, i18n_lang_t lang,
                       storage_read_stats_t *stats) {
    if (header_disk(csv->fp) != 0) {
        csv->write_error = 1;
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                        strerror(errno));
        return -1;
    }
    export_names_t list;
    memset(&list, 0, sizeof(list));
    int rc = STORAGE_OK;
    if (name) {
        char *copy = strdup(name);
        if (!copy) return -2;
        list.items = malloc(sizeof(char *));
        if (!list.items) {
            free(copy);
            return -2;
        }
        list.items[0] = copy;
        list.count = 1;
        list.cap = 1;
    } else {
        rc = storage_list_series_at(sroot, STORAGE_KIND_DISK,
                                    collect_series_cb, &list);
        if (rc != STORAGE_OK) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                            storage_strerror(rc));
            export_names_free(&list);
            return -1;
        }
    }
    for (size_t i = 0; rc == STORAGE_OK && i < list.count; i++) {
        disk_export_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.csv = csv;
        ctx.disk = list.items[i];
        rc = storage_read_disk_range_at(sroot, list.items[i], start, end,
                                        csv_disk_cb, &ctx, stats);
        if (rc == 1 && csv->write_error) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                            strerror(errno));
            rc = -1;
            break;
        }
        if (rc != STORAGE_OK) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                            storage_strerror(rc));
            rc = -1;
            break;
        }
    }
    export_names_free(&list);
    return rc;
}

static int export_mount(csv_ctx_t *csv, int sroot, int64_t start,
                        int64_t end, const char *name, char *errbuf,
                        size_t errbuf_sz, i18n_lang_t lang,
                        storage_read_stats_t *stats) {
    if (header_mount(csv->fp) != 0) {
        csv->write_error = 1;
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                        strerror(errno));
        return -1;
    }
    export_names_t hashes;
    memset(&hashes, 0, sizeof(hashes));
    char explicit_key[STORAGE_MOUNT_KEY_MAX] = {0};
    int rc = STORAGE_OK;
    if (name) {
        char norm[STORAGE_HASH_HEX_SIZE];
        if (storage_is_hash_hex(name)) {
            for (int i = 0; i < 16; i++) {
                norm[i] = (char)tolower((unsigned char)name[i]);
            }
            norm[16] = '\0';
        } else {
            storage_hash_hex(name, norm);
            snprintf(explicit_key, sizeof(explicit_key), "%s", name);
        }
        rc = collect_series_cb(norm, &hashes);
    } else {
        rc = storage_list_series_at(sroot, STORAGE_KIND_MOUNT,
                                    collect_series_cb, &hashes);
    }
    if (rc != STORAGE_OK) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                        storage_strerror(rc));
        export_names_free(&hashes);
        return -1;
    }
    storage_meta_index_t *meta_idx = NULL;
    int use_idx = 0;
    if (!name) {
        /* Single-series export keeps the key-based on-demand lookup and
           never materializes the whole metadata table. */
        use_idx = storage_meta_index_load_at(sroot, STORAGE_KIND_MOUNT,
                                             &meta_idx) == STORAGE_OK;
    }
    for (size_t i = 0; rc == STORAGE_OK && i < hashes.count; i++) {
        mount_export_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.csv = csv;
        snprintf(ctx.hash, sizeof(ctx.hash), "%s", hashes.items[i]);
        storage_mount_meta_t meta;
        memset(&meta, 0, sizeof(meta));
        int found = use_idx
                        ? storage_meta_index_lookup_mount(meta_idx,
                                                          hashes.items[i],
                                                          &meta)
                        : storage_meta_lookup_mount_at(sroot,
                                                       hashes.items[i],
                                                       &meta);
        if (found > 0) {
            snprintf(ctx.key, sizeof(ctx.key), "%s", meta.key);
            snprintf(ctx.mount, sizeof(ctx.mount), "%s", meta.mount);
        } else {
            snprintf(ctx.key, sizeof(ctx.key), "%s",
                     explicit_key[0] ? explicit_key : hashes.items[i]);
        }
        rc = storage_read_mount_range_at(sroot, hashes.items[i], start, end,
                                         csv_mount_cb, &ctx, stats);
        if (rc == 1 && csv->write_error) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                            strerror(errno));
            rc = -1;
            break;
        }
        if (rc != STORAGE_OK) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                            storage_strerror(rc));
            rc = -1;
            break;
        }
    }
    storage_meta_index_free(meta_idx);
    export_names_free(&hashes);
    return rc;
}

static int export_service(csv_ctx_t *csv, int sroot,
                          int64_t start, int64_t end, const char *name,
                          char *errbuf, size_t errbuf_sz, i18n_lang_t lang,
                          storage_read_stats_t *stats) {
    if (header_service(csv->fp) != 0) {
        csv->write_error = 1;
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                        strerror(errno));
        return -1;
    }
    export_names_t hashes;
    memset(&hashes, 0, sizeof(hashes));
    char explicit_path[STORAGE_SERVICE_PATH_MAX] = {0};
    int rc = STORAGE_OK;
    if (name) {
        char norm[STORAGE_HASH_HEX_SIZE];
        if (storage_is_hash_hex(name)) {
            for (int i = 0; i < 16; i++) {
                norm[i] = (char)tolower((unsigned char)name[i]);
            }
            norm[16] = '\0';
        } else {
            storage_hash_hex(name, norm);
            snprintf(explicit_path, sizeof(explicit_path), "%s", name);
        }
        rc = collect_series_cb(norm, &hashes);
    } else {
        rc = storage_list_series_at(sroot, STORAGE_KIND_SERVICE,
                                    collect_series_cb, &hashes);
    }
    if (rc != STORAGE_OK) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                        storage_strerror(rc));
        export_names_free(&hashes);
        return -1;
    }
    storage_meta_index_t *meta_idx = NULL;
    int use_idx = 0;
    if (!name) {
        /* Single-series export keeps the key-based on-demand lookup and
           never materializes the whole metadata table. */
        use_idx = storage_meta_index_load_at(sroot, STORAGE_KIND_SERVICE,
                                             &meta_idx) == STORAGE_OK;
    }
    for (size_t i = 0; rc == STORAGE_OK && i < hashes.count; i++) {
        service_export_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.csv = csv;
        snprintf(ctx.hash, sizeof(ctx.hash), "%s", hashes.items[i]);
        storage_service_meta_t meta;
        memset(&meta, 0, sizeof(meta));
        int found = use_idx
                        ? storage_meta_index_lookup_service(meta_idx,
                                                            hashes.items[i],
                                                            &meta)
                        : storage_meta_lookup_service_at(sroot,
                                                         hashes.items[i],
                                                         &meta);
        if (found > 0) {
            snprintf(ctx.path, sizeof(ctx.path), "%s", meta.path);
            snprintf(ctx.name, sizeof(ctx.name), "%s", meta.name);
        } else {
            snprintf(ctx.path, sizeof(ctx.path), "%s", explicit_path);
            snprintf(ctx.name, sizeof(ctx.name), "%s", hashes.items[i]);
        }
        rc = storage_read_service_range_at(sroot, hashes.items[i], start,
                                           end, csv_service_cb, &ctx, stats);
        if (rc == 1 && csv->write_error) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                            strerror(errno));
            rc = -1;
            break;
        }
        if (rc != STORAGE_OK) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                            storage_strerror(rc));
            rc = -1;
            break;
        }
    }
    storage_meta_index_free(meta_idx);
    export_names_free(&hashes);
    return rc;
}

/* Test-only synchronization point after export opens the output parent dirfd
 * and before the fd-based alias check. */
static void export_before_alias_test_barrier(void) {
    const char *dir = util_test_env("MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER");
    if (!dir || dir[0] == '\0') return;
    char ready[STORAGE_PATH_MAX], go[STORAGE_PATH_MAX];
    int rn = snprintf(ready, sizeof(ready), "%s/ready", dir);
    int gn = snprintf(go, sizeof(go), "%s/go", dir);
    if (rn <= 0 || (size_t)rn >= sizeof(ready) || gn <= 0 ||
        (size_t)gn >= sizeof(go)) {
        return;
    }
    int fd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) close(fd);
    for (int i = 0; i < 1000; i++) {
        if (access(go, F_OK) == 0) break;
        usleep(10000);
    }
}

/* Test-only synchronization point after export holds+validates the output
 * parent dirfd and before creating/committing temp files. */
static void export_parent_test_barrier(void) {
    const char *dir = util_test_env("MTRTOOL_TEST_EXPORT_PARENT_BARRIER");
    if (!dir || dir[0] == '\0') return;
    char ready[STORAGE_PATH_MAX], go[STORAGE_PATH_MAX];
    int rn = snprintf(ready, sizeof(ready), "%s/ready", dir);
    int gn = snprintf(go, sizeof(go), "%s/go", dir);
    if (rn <= 0 || (size_t)rn >= sizeof(ready) || gn <= 0 ||
        (size_t)gn >= sizeof(go)) {
        return;
    }
    int fd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) close(fd);
    for (int i = 0; i < 1000; i++) {
        if (access(go, F_OK) == 0) break;
        usleep(10000);
    }
}

/* Split an output file path into parent directory and final basename. */
static int split_out_path(const char *out_path, char *parent, size_t psz,
                          char *base, size_t bsz) {
    if (!out_path || out_path[0] == '\0' || !parent || !base || psz == 0 ||
        bsz == 0) {
        return -1;
    }
    char buf[STORAGE_PATH_MAX];
    size_t len = strlen(out_path);
    if (len == 0 || len >= sizeof(buf)) return -1;
    memcpy(buf, out_path, len + 1);
    while (len > 1 && buf[len - 1] == '/') buf[--len] = '\0';
    char *slash = strrchr(buf, '/');
    const char *bn;
    if (!slash) {
        snprintf(parent, psz, ".");
        bn = buf;
    } else if (slash == buf) {
        snprintf(parent, psz, "/");
        bn = slash + 1;
    } else {
        *slash = '\0';
        if (snprintf(parent, psz, "%s", buf) >= (int)psz) return -1;
        bn = slash + 1;
    }
    if (bn[0] == '\0' || strcmp(bn, ".") == 0 || strcmp(bn, "..") == 0) {
        return -1;
    }
    if (snprintf(base, bsz, "%s", bn) >= (int)bsz) return -1;
    return 0;
}

int history_export_run(const config_t *cfg, int64_t start, int64_t end,
                       const char *type, const char *name,
                       const char *out_path, size_t *out_rows,
                       storage_read_stats_t *stats_out, char *errbuf,
                       size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    if (out_rows) *out_rows = 0;
    storage_read_stats_t stats;
    storage_read_stats_reset(&stats);
    if (!cfg || !type || !out_path || out_path[0] == '\0' || start < 0 ||
        end < 0 || start > end) {
        if (errbuf && errbuf_sz > 0) {
            i18n_format_for(I18N_LANG_EN, errbuf, errbuf_sz,
                            "export.err.read", "invalid arguments");
        }
        return -2;
    }
    i18n_lang_t lang = I18N_LANG_ZH;
    if (strcmp(cfg->language, "en") == 0) lang = I18N_LANG_EN;
    int kind = -1;
    if (strcmp(type, "host") == 0) {
        kind = STORAGE_KIND_HOST;
    } else if (strcmp(type, "disk") == 0) {
        kind = STORAGE_KIND_DISK;
    } else if (strcmp(type, "mount") == 0) {
        kind = STORAGE_KIND_MOUNT;
    } else if (strcmp(type, "service") == 0) {
        kind = STORAGE_KIND_SERVICE;
    }
    if (kind < 0) return -2;
    if (kind == STORAGE_KIND_HOST && name) return -2;
    if (kind == STORAGE_KIND_DISK && name) {
        /* Let storage validate the device name; invalid names yield no data
         * only if we reject here. Validate early to avoid confusing output. */
        if (name[0] == '\0' || strlen(name) >= STORAGE_DEVICE_MAX) return -2;
        for (const char *p = name; *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return -2;
        }
    }
    if (kind == STORAGE_KIND_MOUNT && name && !storage_is_hash_hex(name) &&
        name[0] == '\0') {
        return -2;
    }
    char parent_raw[STORAGE_PATH_MAX], out_base[NAME_MAX + 1];
    if (split_out_path(out_path, parent_raw, sizeof(parent_raw), out_base,
                       sizeof(out_base)) != 0) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.open", out_path,
                        strerror(EINVAL));
        return -1;
    }
    /* Pin the validated storage root identity (dirfd/dev/ino) before alias
       checking; the alias check, series/meta lookups and history reads all
       use this same held rootfd. If the storage path is replaced later,
       identity rechecks fail safely before reading/committing. */
    int sroot = storage_open_root(cfg->storage_dir);
    int sroot_errno = errno;
    if (sroot < 0 && sroot_errno != ENOENT) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                        strerror(sroot_errno));
        return -1;
    }
    /* Hold the actual output parent directory dirfd from before alias
       checking through temp creation/commit/cleanup: replacing the parent
       path afterwards cannot redirect temp/rename into storage. */
    int pfd = open(parent_raw, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) {
        int saved = errno;
        if (sroot >= 0) close(sroot);
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.open", out_path,
                        strerror(saved));
        return -1;
    }
    if (sroot < 0) {
        /* Missing storage root: no data (never create/touch the target). */
        close(pfd);
        if (stats_out) *stats_out = stats;
        return HISTORY_EXPORT_NO_DATA;
    }
    export_before_alias_test_barrier();
    if (export_out_aliases_storage_root(sroot, pfd, out_base) ||
        !storage_root_identity_matches(cfg->storage_dir, sroot)) {
        close(pfd);
        close(sroot);
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.alias", out_path);
        return -1;
    }
    export_parent_test_barrier();
    if (!storage_root_identity_matches(cfg->storage_dir, sroot)) {
        close(pfd);
        close(sroot);
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.alias", out_path);
        return -1;
    }
    /* Create the temporary file relative to the held parent dirfd with
       O_EXCL|O_NOFOLLOW; keep it private (0600) and commit with renameat. */
    static unsigned long export_seq = 0;
    char tmpname[128];
    int tfd = -1;
    for (int attempt = 0; attempt < 128; attempt++) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int tn = snprintf(tmpname, sizeof(tmpname),
                          ".mtrtool_export_%ld_%lu_%ld_%d.tmp",
                          (long)getpid(), ++export_seq, (long)ts.tv_nsec,
                          attempt);
        if (tn < 0 || (size_t)tn >= sizeof(tmpname)) break;
        tfd = openat(pfd, tmpname,
                     O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                     0600);
        if (tfd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (tfd < 0) {
        int saved = errno;
        close(pfd);
        close(sroot);
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.open", out_path,
                        strerror(saved));
        return -1;
    }
    FILE *fp = fdopen(tfd, "wb");
    if (!fp) {
        int saved = errno;
        close(tfd);
        (void)unlinkat(pfd, tmpname, 0);
        close(pfd);
        close(sroot);
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.open", out_path,
                        strerror(saved));
        return -1;
    }
    csv_ctx_t csv;
    memset(&csv, 0, sizeof(csv));
    csv.fp = fp;
    int rc = STORAGE_OK;
    switch (kind) {
    case STORAGE_KIND_HOST:
        rc = export_host(&csv, sroot, start, end, name, errbuf,
                         errbuf_sz, lang, &stats);
        break;
    case STORAGE_KIND_DISK:
        rc = export_disk(&csv, sroot, start, end, name, errbuf,
                         errbuf_sz, lang, &stats);
        break;
    case STORAGE_KIND_MOUNT:
        rc = export_mount(&csv, sroot, start, end, name, errbuf,
                          errbuf_sz, lang, &stats);
        break;
    case STORAGE_KIND_SERVICE:
        rc = export_service(&csv, sroot, start, end, name, errbuf,
                            errbuf_sz, lang, &stats);
        break;
    }
    if (rc == 0 && fflush(fp) != 0) csv.write_error = 1;
    if (rc == 0 && ferror(fp)) csv.write_error = 1;
    if (fclose(fp) != 0 && rc == 0) csv.write_error = 1;
    if (csv.write_error) {
        if (rc == 0) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                            strerror(errno));
        }
        rc = -1;
    }
    if (rc == 0 && !storage_root_identity_matches(cfg->storage_dir, sroot)) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.alias", out_path);
        rc = -1;
    }
    if (rc == 0 && csv.rows == 0) {
        /* No data must not create or touch the destination file. */
        (void)unlinkat(pfd, tmpname, 0);
        rc = HISTORY_EXPORT_NO_DATA;
    } else if (rc == 0) {
        if (renameat(pfd, tmpname, pfd, out_base) != 0) {
            i18n_format_for(lang, errbuf, errbuf_sz, "export.err.write",
                            strerror(errno));
            rc = -1;
        }
    }
    if (rc != 0 && rc != HISTORY_EXPORT_NO_DATA) {
        (void)unlinkat(pfd, tmpname, 0);
    }
    close(pfd);
    close(sroot);
    if (rc == -2 && errbuf && errbuf_sz > 0) {
        i18n_format_for(lang, errbuf, errbuf_sz, "export.err.read",
                        "invalid arguments");
    }
    if (stats_out) *stats_out = stats;
    if (out_rows) *out_rows = csv.rows;
    return rc;
}
