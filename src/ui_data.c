#include "ui_data.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ui_model.h"
#include "util.h"

#define UI_HIST_CACHE_FILES 16

typedef struct {
    char date[STORAGE_DATE_LEN];
    int exists;
    int corrupt;
    int future_seen;
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint64_t parsed_end;
} ui_hist_file_cache_t;

typedef struct {
    int valid;
    char storage_dir[CONFIG_STR_MAX];
    int range_idx;
    int bucket_seconds;
    int64_t first_epoch;
    size_t bucket_count;
    int64_t start_epoch;
    int64_t end_epoch;
    uint64_t root_dev;
    uint64_t root_ino;
    uint64_t hist_dev;
    uint64_t hist_ino;
    size_t file_count;
    ui_hist_file_cache_t files[UI_HIST_CACHE_FILES];
} ui_hist_cache_t;

static int ui_hist_layout(int64_t start, int64_t end, int bucket_seconds,
                          int64_t *out_first, size_t *out_count) {
    if (start < 0 || end < 0 || start > end || bucket_seconds < 1 ||
        bucket_seconds > 604800) {
        return -1;
    }
    int64_t first_idx = start / (int64_t)bucket_seconds;
    int64_t last_idx = end / (int64_t)bucket_seconds;
    uint64_t count = (uint64_t)(last_idx - first_idx) + 1u;
    if (count == 0 || count > 200000u) return -1;
    int64_t first = first_idx * (int64_t)bucket_seconds;
    if (first < 0) return -1;
    *out_first = first;
    *out_count = (size_t)count;
    return 0;
}

static int ui_hist_date_list(int64_t start, int64_t end,
                             char dates[UI_HIST_CACHE_FILES][STORAGE_DATE_LEN],
                             size_t *out_count) {
    char sd[STORAGE_DATE_LEN], ed[STORAGE_DATE_LEN];
    util_format_local_date(start, sd);
    util_format_local_date(end, ed);
    if (!util_date_valid(sd) || !util_date_valid(ed)) return -1;
    int diff = util_date_diff_days(ed, sd);
    if (diff < 0 || diff + 1 > UI_HIST_CACHE_FILES) return -1;
    size_t n = (size_t)diff + 1;
    memcpy(dates[0], sd, STORAGE_DATE_LEN);
    for (size_t i = 1; i < n; i++) {
        if (util_date_add_days(dates[i - 1], 1, dates[i]) != 0) return -1;
    }
    *out_count = n;
    return 0;
}

static int ui_hist_date_midnight(const char date[STORAGE_DATE_LEN],
                                 int64_t *out_epoch) {
    if (!util_date_valid(date)) return -1;
    int y = (date[0] - '0') * 1000 + (date[1] - '0') * 100 +
            (date[2] - '0') * 10 + (date[3] - '0');
    int m = (date[4] - '0') * 10 + (date[5] - '0');
    int d = (date[6] - '0') * 10 + (date[7] - '0');
    int64_t e = util_epoch_from_local(y, m, d, 0, 0, 0);
    if (e < 0) return -1;
    *out_epoch = e;
    return 0;
}

static void ui_hist_bucket_init(history_host_bucket_t *b, int64_t start) {
    memset(b, 0, sizeof(*b));
    b->bucket_start = start;
    b->record_count = 0;
    for (int m = 0; m < HISTORY_HOST_METRIC_COUNT; m++) {
        history_stat_init(&b->stats[m]);
    }
}

static void ui_hist_stat_merge_finalized(history_stat_t *s, double v) {
    if (!s || !isfinite(v)) return;
    if (s->count == 0) {
        s->avg = v;
        s->min = v;
        s->max = v;
        s->count = 1;
        return;
    }
    if (v < s->min) s->min = v;
    if (v > s->max) s->max = v;
    double sum = s->avg * (double)s->count + v;
    s->count++;
    s->avg = sum / (double)s->count;
}

static void ui_hist_bucket_add_finalized(history_host_bucket_t *b,
                                         const storage_host_record_t *rec) {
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
        ui_hist_stat_merge_finalized(&b->stats[i], values[i]);
    }
}

static void ui_hist_bucket_add_running(history_host_bucket_t *b,
                                       const storage_host_record_t *rec) {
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
}

static void ui_hist_cache_free(ui_history_t *h) {
    if (!h) return;
    free(h->host_cache);
    h->host_cache = NULL;
}

static void ui_hist_cache_invalidate(ui_history_t *h) {
    if (!h || !h->host_cache) return;
    ((ui_hist_cache_t *)h->host_cache)->valid = 0;
}

static ui_hist_cache_t *ui_hist_cache_ensure(ui_history_t *h) {
    if (!h) return NULL;
    if (!h->host_cache) {
        h->host_cache = calloc(1, sizeof(ui_hist_cache_t));
    }
    return (ui_hist_cache_t *)h->host_cache;
}

void ui_history_init(ui_history_t *h) {
    if (!h) return;
    memset(h, 0, sizeof(*h));
    h->range_idx = 0;
}

static void ui_history_clear_disk(ui_history_t *h) {
    if (!h) return;
    free(h->disk.buckets);
    memset(&h->disk, 0, sizeof(h->disk));
}

void ui_history_free(ui_history_t *h) {
    if (!h) return;
    free(h->host);
    ui_hist_cache_free(h);
    ui_history_clear_disk(h);
    memset(h, 0, sizeof(*h));
}

typedef struct {
    history_host_bucket_t *buckets;
    size_t count;
    int64_t first;
    int bucket_seconds;
    int64_t start;
    int64_t end;
    int future_seen;
} ui_hist_agg_ctx_t;

static int ui_hist_full_cb(const storage_host_record_t *rec, void *user) {
    ui_hist_agg_ctx_t *ctx = (ui_hist_agg_ctx_t *)user;
    if (rec->epoch > ctx->end) {
        ctx->future_seen = 1;
        return 0;
    }
    if (rec->epoch < ctx->start) return 0;
    int64_t idx = (rec->epoch - ctx->first) / ctx->bucket_seconds;
    if (idx < 0 || (size_t)idx >= ctx->count) return 0;
    ui_hist_bucket_add_running(&ctx->buckets[idx], rec);
    return 0;
}

static int ui_hist_inc_cb(const storage_host_record_t *rec, void *user) {
    ui_hist_agg_ctx_t *ctx = (ui_hist_agg_ctx_t *)user;
    if (rec->epoch > ctx->end) {
        ctx->future_seen = 1;
        return 0;
    }
    if (rec->epoch < ctx->start) return 0;
    int64_t idx = (rec->epoch - ctx->first) / ctx->bucket_seconds;
    if (idx < 0 || (size_t)idx >= ctx->count) return 0;
    ui_hist_bucket_add_finalized(&ctx->buckets[idx], rec);
    return 0;
}

static int ui_hist_fresh_first_cb(const storage_host_record_t *rec,
                                  void *user) {
    ui_hist_agg_ctx_t *ctx = (ui_hist_agg_ctx_t *)user;
    if (rec->epoch < ctx->start || rec->epoch > ctx->end) return 0;
    if (ctx->count == 0) return 0;
    ui_hist_bucket_add_running(&ctx->buckets[0], rec);
    return 0;
}

static void ui_hist_finalize_buckets(history_host_bucket_t *buckets,
                                     size_t count) {
    for (size_t i = 0; i < count; i++) {
        for (int m = 0; m < HISTORY_HOST_METRIC_COUNT; m++) {
            history_stat_finalize(&buckets[i].stats[m]);
        }
    }
}

static size_t ui_hist_total_records(const history_host_bucket_t *buckets,
                                    size_t count) {
    size_t records = 0;
    for (size_t i = 0; i < count; i++) records += buckets[i].record_count;
    return records;
}

/* Full host load using the held rootfd, also capturing per-file fingerprints
 * for the incremental cache. Returns 0 on success, -1 to fall back to the
 * existing history_aggregate_host path (preserves its error behavior). */
static int ui_hist_full_load(ui_history_t *h, const config_t *cfg,
                             int range_idx, int64_t start, int64_t end,
                             int bucket_seconds, int64_t first, size_t count,
                             history_host_bucket_t **out_buckets,
                             size_t *out_count) {
    *out_buckets = NULL;
    *out_count = 0;
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0) return -1;
    struct stat rst;
    if (fstat(rootfd, &rst) != 0 || !S_ISDIR(rst.st_mode)) {
        close(rootfd);
        return -1;
    }
    uint64_t hist_dev = 0, hist_ino = 0;
    int histfd =
        openat(rootfd, "history", O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                      O_NOFOLLOW);
    if (histfd >= 0) {
        struct stat hst;
        if (fstat(histfd, &hst) == 0 && S_ISDIR(hst.st_mode)) {
            hist_dev = (uint64_t)hst.st_dev;
            hist_ino = (uint64_t)hst.st_ino;
        }
        close(histfd);
    } else if (errno != ENOENT) {
        close(rootfd);
        return -1;
    }
    char dates[UI_HIST_CACHE_FILES][STORAGE_DATE_LEN];
    size_t dcount = 0;
    if (ui_hist_date_list(start, end, dates, &dcount) != 0) {
        close(rootfd);
        return -1;
    }
    history_host_bucket_t *buckets =
        calloc(count, sizeof(history_host_bucket_t));
    if (!buckets) {
        close(rootfd);
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        ui_hist_bucket_init(&buckets[i],
                            first + (int64_t)i * bucket_seconds);
    }
    ui_hist_agg_ctx_t actx;
    memset(&actx, 0, sizeof(actx));
    actx.buckets = buckets;
    actx.count = count;
    actx.first = first;
    actx.bucket_seconds = bucket_seconds;
    actx.start = start;
    actx.end = end;
    ui_hist_cache_t cand;
    memset(&cand, 0, sizeof(cand));
    cand.valid = 1;
    cand.range_idx = range_idx;
    cand.bucket_seconds = bucket_seconds;
    cand.first_epoch = first;
    cand.bucket_count = count;
    cand.start_epoch = start;
    cand.end_epoch = end;
    cand.root_dev = (uint64_t)rst.st_dev;
    cand.root_ino = (uint64_t)rst.st_ino;
    cand.hist_dev = hist_dev;
    cand.hist_ino = hist_ino;
    cand.file_count = dcount;
    snprintf(cand.storage_dir, sizeof(cand.storage_dir), "%s",
             cfg->storage_dir);
    int cacheable = 1;
    storage_read_stats_t stats;
    storage_read_stats_reset(&stats);
    for (size_t i = 0; i < dcount; i++) {
        storage_host_file_info_t info;
        uint64_t next = 0;
        int future = 0;
        int rc = storage_read_host_from_at(
            rootfd, dates[i], STORAGE_HEADER_SIZE, start, end,
            ui_hist_full_cb, &actx, &stats, &next, &info, &future);
        if (rc != STORAGE_OK) {
            free(buckets);
            close(rootfd);
            return -1;
        }
        if (info.exists && !info.corrupt) {
            if (next != info.valid_end) {
                /* File changed during the scan: retry via the safe fallback
                 * path, which has no cache state to lose. */
                free(buckets);
                close(rootfd);
                return -1;
            }
        }
        if (info.exists && info.corrupt) cacheable = 0;
        ui_hist_file_cache_t *fc = &cand.files[i];
        memcpy(fc->date, dates[i], STORAGE_DATE_LEN);
        fc->exists = info.exists ? 1 : 0;
        fc->corrupt = info.corrupt ? 1 : 0;
        fc->dev = info.dev;
        fc->ino = info.ino;
        fc->size = info.size;
        fc->mtime_sec = info.mtime_sec;
        fc->mtime_nsec = info.mtime_nsec;
        fc->parsed_end = (info.exists && !info.corrupt) ? next : 0;
        fc->future_seen = future ? 1 : 0;
    }
    if (!storage_root_identity_matches(cfg->storage_dir, rootfd)) {
        free(buckets);
        close(rootfd);
        return -1;
    }
    close(rootfd);
    ui_hist_finalize_buckets(buckets, count);
    if (cacheable) {
        ui_hist_cache_t *c = ui_hist_cache_ensure(h);
        if (c) {
            *c = cand;
            c->valid = 1;
        }
    } else {
        ui_hist_cache_invalidate(h);
    }
    *out_buckets = buckets;
    *out_count = count;
    return 0;
}

typedef struct {
    int incremental;
    storage_host_file_info_t info;
} ui_hist_file_action_t;

/* Attempt to serve the host history for [start,end] from the incremental
 * cache. Returns 1 when served, 0 to fall back to a full reload (cache is
 * left unchanged on early validation failure; caller invalidates before full
 * reload). */
static int ui_hist_try_cache(ui_history_t *h, const config_t *cfg,
                             int range_idx, int64_t now_epoch, int64_t start,
                             int64_t end, int bucket_seconds, int64_t first,
                             size_t count) {
    ui_hist_cache_t *c = (ui_hist_cache_t *)h->host_cache;
    if (!c || !c->valid || !h->host || h->host_count != count ||
        c->range_idx != range_idx || c->bucket_seconds != bucket_seconds ||
        c->first_epoch != first || c->bucket_count != count ||
        c->storage_dir[0] == '\0' ||
        strcmp(c->storage_dir, cfg->storage_dir) != 0) {
        return 0;
    }
    if (start < c->start_epoch || end < c->end_epoch) return 0;
    char dates[UI_HIST_CACHE_FILES][STORAGE_DATE_LEN];
    size_t dcount = 0;
    if (ui_hist_date_list(start, end, dates, &dcount) != 0 ||
        dcount != c->file_count) {
        return 0;
    }
    for (size_t i = 0; i < dcount; i++) {
        if (strcmp(dates[i], c->files[i].date) != 0) return 0;
        int64_t midepoch = 0;
        if (ui_hist_date_midnight(dates[i], &midepoch) != 0 ||
            midepoch % bucket_seconds != 0) {
            return 0; /* boundary buckets may span local days */
        }
    }
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0) return 0;
    struct stat rst;
    if (fstat(rootfd, &rst) != 0 || !S_ISDIR(rst.st_mode) ||
        (uint64_t)rst.st_dev != c->root_dev ||
        (uint64_t)rst.st_ino != c->root_ino) {
        close(rootfd);
        return 0;
    }
    uint64_t hdev = 0, hino = 0;
    int histfd =
        openat(rootfd, "history", O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                      O_NOFOLLOW);
    if (histfd >= 0) {
        struct stat hst;
        if (fstat(histfd, &hst) != 0 || !S_ISDIR(hst.st_mode)) {
            close(histfd);
            close(rootfd);
            return 0;
        }
        hdev = (uint64_t)hst.st_dev;
        hino = (uint64_t)hst.st_ino;
        close(histfd);
    } else if (errno != ENOENT) {
        close(rootfd);
        return 0;
    }
    if (hdev != c->hist_dev || hino != c->hist_ino) {
        close(rootfd);
        return 0;
    }
    ui_hist_file_action_t actions[UI_HIST_CACHE_FILES];
    memset(actions, 0, sizeof(actions));
    for (size_t i = 0; i < dcount; i++) {
        ui_hist_file_cache_t *fc = &c->files[i];
        storage_host_file_info_t info;
        if (storage_host_file_info_at(rootfd, dates[i], &info) !=
            STORAGE_OK) {
            close(rootfd);
            return 0;
        }
        if (!info.exists) {
            if (fc->exists) {
                close(rootfd);
                return 0;
            }
            continue;
        }
        if (!fc->exists) {
            close(rootfd);
            return 0;
        }
        if (fc->future_seen && end > c->end_epoch) {
            close(rootfd);
            return 0;
        }
        if (info.dev != fc->dev || info.ino != fc->ino) {
            close(rootfd);
            return 0;
        }
        if (info.corrupt || fc->corrupt) {
            if (info.corrupt && fc->corrupt && info.size == fc->size &&
                info.mtime_sec == fc->mtime_sec &&
                info.mtime_nsec == fc->mtime_nsec) {
                continue;
            }
            close(rootfd);
            return 0;
        }
        if (info.size == fc->size && info.mtime_sec == fc->mtime_sec &&
            info.mtime_nsec == fc->mtime_nsec) {
            if (info.valid_end != fc->parsed_end) {
                close(rootfd);
                return 0;
            }
            continue;
        }
        if (info.size > fc->size && info.valid_end >= fc->parsed_end) {
            actions[i].incremental = 1;
            actions[i].info = info;
            continue;
        }
        close(rootfd);
        return 0;
    }
    ui_hist_agg_ctx_t ictx;
    memset(&ictx, 0, sizeof(ictx));
    ictx.buckets = h->host;
    ictx.count = count;
    ictx.first = first;
    ictx.bucket_seconds = bucket_seconds;
    ictx.start = start;
    ictx.end = end;
    storage_read_stats_t stats;
    storage_read_stats_reset(&stats);
    for (size_t i = 0; i < dcount; i++) {
        if (!actions[i].incremental) continue;
        ui_hist_file_cache_t *fc = &c->files[i];
        storage_host_file_info_t rinfo;
        uint64_t next = 0;
        int future = 0;
        int rc = storage_read_host_from_at(
            rootfd, dates[i], fc->parsed_end, start, end, ui_hist_inc_cb,
            &ictx, &stats, &next, &rinfo, &future);
        if (rc != STORAGE_OK || !rinfo.exists || rinfo.corrupt ||
            rinfo.dev != actions[i].info.dev ||
            rinfo.ino != actions[i].info.ino ||
            rinfo.valid_end < fc->parsed_end ||
            next != rinfo.valid_end) {
            close(rootfd);
            return 0;
        }
        fc->exists = 1;
        fc->corrupt = 0;
        fc->dev = rinfo.dev;
        fc->ino = rinfo.ino;
        fc->size = rinfo.size;
        fc->mtime_sec = rinfo.mtime_sec;
        fc->mtime_nsec = rinfo.mtime_nsec;
        fc->parsed_end = next;
        if (future) fc->future_seen = 1;
    }
    if (start > c->start_epoch && h->host[0].record_count > 0) {
        int64_t fb_end = count == 1
                             ? end
                             : first + (int64_t)bucket_seconds - 1;
        char date[STORAGE_DATE_LEN];
        util_format_local_date(start, date);
        history_host_bucket_t fresh;
        ui_hist_bucket_init(&fresh, first);
        ui_hist_agg_ctx_t fctx;
        memset(&fctx, 0, sizeof(fctx));
        fctx.buckets = &fresh;
        fctx.count = 1;
        fctx.first = first;
        fctx.bucket_seconds = bucket_seconds;
        fctx.start = start;
        fctx.end = fb_end;
        storage_read_stats_t fstats;
        storage_read_stats_reset(&fstats);
        uint64_t fnext = 0;
        storage_host_file_info_t finfo;
        int frc = storage_read_host_from_at(
            rootfd, date, STORAGE_HEADER_SIZE, start, fb_end,
            ui_hist_fresh_first_cb, &fctx, &fstats, &fnext, &finfo, NULL);
        if (frc != STORAGE_OK || !finfo.exists || finfo.corrupt ||
            fnext != finfo.valid_end) {
            close(rootfd);
            return 0;
        }
        for (int m = 0; m < HISTORY_HOST_METRIC_COUNT; m++) {
            history_stat_finalize(&fresh.stats[m]);
        }
        h->host[0] = fresh;
    }
    /* Final consistency check catches concurrent appends/truncation so the
     * cached buckets and fingerprints stay in lockstep. */
    for (size_t i = 0; i < dcount; i++) {
        ui_hist_file_cache_t *fc = &c->files[i];
        storage_host_file_info_t info;
        if (storage_host_file_info_at(rootfd, dates[i], &info) !=
            STORAGE_OK) {
            close(rootfd);
            return 0;
        }
        if ((info.exists ? 1 : 0) != fc->exists) {
            close(rootfd);
            return 0;
        }
        if (!info.exists) continue;
        if (info.dev != fc->dev || info.ino != fc->ino ||
            info.size != fc->size || info.mtime_sec != fc->mtime_sec ||
            info.mtime_nsec != fc->mtime_nsec ||
            (info.corrupt ? 1 : 0) != fc->corrupt) {
            close(rootfd);
            return 0;
        }
        if (!info.corrupt && info.valid_end != fc->parsed_end) {
            close(rootfd);
            return 0;
        }
    }
    if (!storage_root_identity_matches(cfg->storage_dir, rootfd)) {
        close(rootfd);
        return 0;
    }
    close(rootfd);
    c->start_epoch = start;
    c->end_epoch = end;
    ui_history_clear_disk(h);
    h->loaded = 0;
    h->range_idx = range_idx;
    h->bucket_seconds = bucket_seconds;
    h->start_epoch = start;
    h->end_epoch = end;
    h->loaded_wall = now_epoch;
    h->storage_disabled = 0;
    h->read_error = 0;
    h->disk_read_error = 0;
    h->host_records = ui_hist_total_records(h->host, h->host_count);
    h->loaded = 1;
    return 1;
}

int ui_history_load(ui_history_t *h, const config_t *cfg, int range_idx,
                    int64_t now_epoch) {
    if (!h || !cfg) return -1;
    if (range_idx < 0 || range_idx > 2) range_idx = 0;
    int bucket_seconds = ui_range_bucket(range_idx);
    int secs = ui_range_seconds(range_idx);
    int64_t start = now_epoch - (int64_t)secs;
    if (start < 0) start = 0;
    int64_t end = now_epoch;
    if (end <= start) end = start + 1;
    int64_t first = 0;
    size_t layout_count = 0;
    int have_layout =
        ui_hist_layout(start, end, bucket_seconds, &first, &layout_count) == 0;
    if (cfg->storage_enabled && cfg->storage_dir[0] != '\0' && have_layout) {
        if (ui_hist_try_cache(h, cfg, range_idx, now_epoch, start, end,
                              bucket_seconds, first, layout_count)) {
            return 0;
        }
    }
    ui_hist_cache_invalidate(h);
    free(h->host);
    h->host = NULL;
    h->host_count = 0;
    h->host_records = 0;
    ui_history_clear_disk(h);
    h->loaded = 0;
    h->range_idx = range_idx;
    h->bucket_seconds = bucket_seconds;
    h->start_epoch = start;
    h->end_epoch = end;
    h->loaded_wall = now_epoch;
    h->storage_disabled = cfg->storage_enabled ? 0 : 1;
    h->read_error = 0;
    h->disk_read_error = 0;
    h->loaded = 1;
    if (h->storage_disabled) return 0;
    if (cfg->storage_dir[0] == '\0') {
        h->read_error = 1;
        return 0;
    }
    if (have_layout) {
        history_host_bucket_t *sbuckets = NULL;
        size_t scount = 0;
        if (ui_hist_full_load(h, cfg, range_idx, start, end, bucket_seconds,
                              first, layout_count, &sbuckets,
                              &scount) == 0) {
            h->host = sbuckets;
            h->host_count = scount;
            h->host_records = ui_hist_total_records(sbuckets, scount);
            return 0;
        }
        free(sbuckets);
    }
    history_host_bucket_t *buckets = NULL;
    size_t count = 0;
    storage_read_stats_t stats;
    storage_read_stats_reset(&stats);
    int rc = history_aggregate_host(cfg->storage_dir, start, end,
                                    h->bucket_seconds, &buckets, &count,
                                    &stats);
    if (rc != STORAGE_OK || !buckets) {
        h->read_error = 1;
        free(buckets);
        return 0;
    }
    h->host = buckets;
    h->host_count = count;
    size_t records = 0;
    for (size_t i = 0; i < count; i++) {
        records += buckets[i].record_count;
    }
    h->host_records = records;
    return 0;
}

int ui_history_load_disk(ui_history_t *h, const config_t *cfg,
                         const char *device) {
    if (!h || !cfg) return -1;
    ui_history_clear_disk(h);
    h->disk_read_error = 0;
    if (!device || device[0] == '\0') {
        return 0;
    }
    if (h->storage_disabled || h->read_error) return 0;
    if (cfg->storage_dir[0] == '\0') {
        h->disk_read_error = 1;
        return -1;
    }
    history_disk_bucket_t *buckets = NULL;
    size_t count = 0;
    storage_read_stats_t stats;
    storage_read_stats_reset(&stats);
    int rc = history_aggregate_disk(cfg->storage_dir, device, h->start_epoch,
                                    h->end_epoch, h->bucket_seconds, &buckets,
                                    &count, &stats);
    if (rc != STORAGE_OK || !buckets) {
        free(buckets);
        h->disk_read_error = 1;
        return -1;
    }
    snprintf(h->disk.name, sizeof(h->disk.name), "%s", device);
    h->disk.buckets = buckets;
    h->disk.count = count;
    return 0;
}

size_t ui_history_host_records(const ui_history_t *h) {
    return h ? h->host_records : 0;
}

static int history_find_first_last_bucket(const ui_history_t *h,
                                          int64_t *first_epoch,
                                          int64_t *last_epoch) {
    int found = 0;
    int64_t first = 0, last = 0;
    if (!h || !h->host) return 0;
    for (size_t i = 0; i < h->host_count; i++) {
        if (h->host[i].record_count == 0) continue;
        int64_t t = h->host[i].bucket_start;
        if (!found) {
            first = t;
            last = t;
            found = 1;
        } else if (t > last) {
            last = t;
        }
    }
    if (found) {
        if (first_epoch) *first_epoch = first;
        if (last_epoch) *last_epoch = last;
    }
    return found;
}

ui_hist_state_t ui_history_state(const ui_history_t *h, int64_t now_epoch) {
    if (!h || !h->loaded) return UI_HIST_NONE;
    if (h->storage_disabled) return UI_HIST_DISABLED;
    if (h->read_error) return UI_HIST_UNAVAILABLE;
    if (h->host_records == 0) return UI_HIST_NONE;
    int64_t first = 0, last = 0;
    if (!history_find_first_last_bucket(h, &first, &last)) return UI_HIST_NONE;
    int64_t bucket = h->bucket_seconds > 0 ? h->bucket_seconds : 1;
    if (first > h->start_epoch + 2 * bucket) return UI_HIST_INSUFFICIENT;
    if (now_epoch - last > 2 * bucket + 15) return UI_HIST_STALE;
    return UI_HIST_OK;
}

const char *ui_history_notice_key(const ui_history_t *h, int64_t now_epoch) {
    switch (ui_history_state(h, now_epoch)) {
    case UI_HIST_DISABLED:
        return "history.disabled";
    case UI_HIST_UNAVAILABLE:
        return "history.unavailable";
    case UI_HIST_NONE:
        return "history.none";
    case UI_HIST_INSUFFICIENT:
        return "history.insufficient";
    case UI_HIST_STALE:
        return "history.stale";
    case UI_HIST_OK:
    default:
        return NULL;
    }
}

const char *ui_history_disk_notice_key(const ui_history_t *h) {
    if (!h || !h->loaded || h->storage_disabled) return NULL;
    return h->disk_read_error ? "history.disk_unavailable" : NULL;
}

/* ---------------- series ---------------- */

void ui_series_init(ui_series_t *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
}

void ui_series_free(ui_series_t *s) {
    if (!s) return;
    free(s->ts);
    free(s->vals);
    memset(s, 0, sizeof(*s));
}

void ui_series_clear(ui_series_t *s) {
    if (!s) return;
    s->count = 0;
}

int ui_series_push(ui_series_t *s, double t, double v) {
    if (!s) return -1;
    if (s->count >= s->cap) {
        size_t newcap = s->cap ? s->cap * 2 : 256;
        if (newcap < s->count + 1) newcap = s->count + 1;
        double *nts = (double *)realloc(s->ts, newcap * sizeof(double));
        if (!nts) return -1;
        s->ts = nts;
        double *nvals = (double *)realloc(s->vals, newcap * sizeof(double));
        if (!nvals) return -1;
        s->vals = nvals;
        s->cap = newcap;
    }
    s->ts[s->count] = t;
    s->vals[s->count] = v;
    s->count++;
    return 0;
}

static void push_gap_marker(ui_series_t *s, double after_t, double before_t) {
    double t = after_t + (before_t - after_t) * 0.5;
    if (!(before_t > after_t)) t = after_t;
    (void)ui_series_push(s, t, NAN);
}

static int ring_to_wall(const metric_ring_t *ring, double mono_now,
                        double wall_now, double window_start, double window_end,
                        double min_wall_exclusive, double live_gap_seconds,
                        ui_series_t *out, double *last_finite_t) {
    if (!ring) return 0;
    size_t n = metric_ring_count(ring);
    double prev_live_t = 0.0;
    int have_prev_live = 0;
    for (size_t i = 0; i < n; i++) {
        double v = NAN, mono_ts = 0.0;
        if (metric_ring_get(ring, i, &v, &mono_ts) != 0) continue;
        if (!isfinite(mono_ts) || !isfinite(mono_now)) continue;
        double wall_t = wall_now - (mono_now - mono_ts);
        if (!isfinite(wall_t)) continue;
        if (wall_t < window_start || wall_t > window_end) continue;
        if (!(wall_t > min_wall_exclusive)) continue;
        if (isfinite(v)) {
            if (have_prev_live && live_gap_seconds > 0.0 &&
                wall_t - prev_live_t > live_gap_seconds) {
                if (last_finite_t && isfinite(*last_finite_t)) {
                    push_gap_marker(out, *last_finite_t, wall_t);
                } else {
                    push_gap_marker(out, prev_live_t, wall_t);
                }
            }
            if (last_finite_t) *last_finite_t = wall_t;
            prev_live_t = wall_t;
            have_prev_live = 1;
        }
        (void)ui_series_push(out, wall_t, v);
    }
    return 0;
}

int ui_series_build_host(ui_series_t *out, const ui_history_t *h,
                         int host_metric, const metric_ring_t *live_ring,
                         double mono_now, double wall_now,
                         double window_start, double window_end,
                         double live_gap_seconds) {
    if (!out) return -1;
    ui_series_clear(out);
    if (!isfinite(window_end) || !isfinite(window_start) ||
        window_end <= window_start) {
        return -1;
    }
    double last_hist_finite_t = NAN;
    double hist_boundary_t = -INFINITY;
    int have_last_finite = 0;
    if (h && h->host && host_metric >= 0 &&
        host_metric < HISTORY_HOST_METRIC_COUNT) {
        size_t last_idx = 0;
        int have_records = 0;
        for (size_t i = 0; i < h->host_count; i++) {
            if (h->host[i].record_count > 0) {
                last_idx = i;
                have_records = 1;
            }
        }
        if (have_records) {
            for (size_t i = 0; i <= last_idx; i++) {
                const history_host_bucket_t *b = &h->host[i];
                double t = (double)b->bucket_start;
                double v = NAN;
                if (b->record_count > 0) {
                    hist_boundary_t = t;
                    v = b->stats[host_metric].avg;
                }
                if (ui_series_push(out, t, v) != 0) return -1;
                if (isfinite(v)) {
                    last_hist_finite_t = t;
                    have_last_finite = 1;
                }
            }
        }
    }
    double transition_gap = live_gap_seconds;
    if (h && h->bucket_seconds > 0) {
        transition_gap = 1.5 * (double)h->bucket_seconds + live_gap_seconds;
    }
    /* Determine live samples to append. If history exists, only append live
     * samples newer than the last history bucket start; pair the first live
     * sample with the last finite history point (insert a NaN break for a
     * large transition gap). */
    if (live_ring) {
        size_t n = metric_ring_count(live_ring);
        double last_live_t = 0.0;
        int have_live = 0;
        double last_finite_t = have_last_finite ? last_hist_finite_t : NAN;
        for (size_t i = 0; i < n; i++) {
            double v = NAN, mono_ts = 0.0;
            if (metric_ring_get(live_ring, i, &v, &mono_ts) != 0) continue;
            if (!isfinite(mono_ts) || !isfinite(mono_now)) continue;
            double wall_t = wall_now - (mono_now - mono_ts);
            if (!isfinite(wall_t)) continue;
            if (wall_t < window_start || wall_t > window_end) continue;
            if (!(wall_t > hist_boundary_t)) continue;
            if (isfinite(v)) {
                if (!have_live && isfinite(last_finite_t) &&
                    live_gap_seconds > 0.0 &&
                    wall_t - last_finite_t > transition_gap) {
                    push_gap_marker(out, last_finite_t, wall_t);
                } else if (have_live && live_gap_seconds > 0.0 &&
                           wall_t - last_live_t > live_gap_seconds) {
                    push_gap_marker(out, last_live_t, wall_t);
                }
                last_live_t = wall_t;
                have_live = 1;
                last_finite_t = wall_t;
            }
            if (ui_series_push(out, wall_t, v) != 0) return -1;
        }
    }
    return 0;
}

int ui_series_build_disk(ui_series_t *out, const ui_history_t *h,
                         const char *device, int disk_metric,
                         const metric_ring_t *live_ring, double mono_now,
                         double wall_now, double window_start,
                         double window_end, double live_gap_seconds) {
    if (!out) return -1;
    ui_series_clear(out);
    if (!isfinite(window_end) || !isfinite(window_start) ||
        window_end <= window_start) {
        return -1;
    }
    double last_hist_finite_t = NAN;
    double hist_boundary_t = -INFINITY;
    int have_last_finite = 0;
    if (h && device && h->disk.name[0] != '\0' &&
        strcmp(h->disk.name, device) == 0 && h->disk.buckets &&
        disk_metric >= 0 && disk_metric < HISTORY_DISK_METRIC_COUNT) {
        size_t last_idx = 0;
        int have_records = 0;
        for (size_t i = 0; i < h->disk.count; i++) {
            if (h->disk.buckets[i].record_count > 0) {
                last_idx = i;
                have_records = 1;
            }
        }
        if (have_records) {
            for (size_t i = 0; i <= last_idx; i++) {
                const history_disk_bucket_t *b = &h->disk.buckets[i];
                double t = (double)b->bucket_start;
                double v = NAN;
                if (b->record_count > 0) {
                    hist_boundary_t = t;
                    v = b->stats[disk_metric].avg;
                }
                if (ui_series_push(out, t, v) != 0) return -1;
                if (isfinite(v)) {
                    last_hist_finite_t = t;
                    have_last_finite = 1;
                }
            }
        }
    }
    double transition_gap = live_gap_seconds;
    if (h && h->bucket_seconds > 0) {
        transition_gap = 1.5 * (double)h->bucket_seconds + live_gap_seconds;
    }
    if (live_ring) {
        size_t n = metric_ring_count(live_ring);
        double last_live_t = 0.0;
        int have_live = 0;
        double last_finite_t = have_last_finite ? last_hist_finite_t : NAN;
        for (size_t i = 0; i < n; i++) {
            double v = NAN, mono_ts = 0.0;
            if (metric_ring_get(live_ring, i, &v, &mono_ts) != 0) continue;
            if (!isfinite(mono_ts) || !isfinite(mono_now)) continue;
            double wall_t = wall_now - (mono_now - mono_ts);
            if (!isfinite(wall_t)) continue;
            if (wall_t < window_start || wall_t > window_end) continue;
            if (!(wall_t > hist_boundary_t)) continue;
            if (isfinite(v)) {
                if (!have_live && isfinite(last_finite_t) &&
                    live_gap_seconds > 0.0 &&
                    wall_t - last_finite_t > transition_gap) {
                    push_gap_marker(out, last_finite_t, wall_t);
                } else if (have_live && live_gap_seconds > 0.0 &&
                           wall_t - last_live_t > live_gap_seconds) {
                    push_gap_marker(out, last_live_t, wall_t);
                }
                last_live_t = wall_t;
                have_live = 1;
                last_finite_t = wall_t;
            }
            if (ui_series_push(out, wall_t, v) != 0) return -1;
        }
    }
    return 0;
}

int ui_series_build_live(ui_series_t *out, const metric_ring_t *live_ring,
                         double mono_now, double wall_now,
                         double window_start, double window_end,
                         double live_gap_seconds) {
    if (!out) return -1;
    ui_series_clear(out);
    if (!isfinite(window_end) || !isfinite(window_start) ||
        window_end <= window_start) {
        return -1;
    }
    double last_finite_t = NAN;
    return ring_to_wall(live_ring, mono_now, wall_now, window_start,
                        window_end, -INFINITY, live_gap_seconds, out,
                        &last_finite_t);
}

int ui_series_stats(const ui_series_t *s, double window_start,
                    double window_end, double *min_v, double *max_v,
                    double *avg_v, size_t *finite_count) {
    double mn = NAN, mx = NAN, sum = 0.0;
    size_t count = 0;
    if (s && s->ts && s->vals) {
        for (size_t i = 0; i < s->count; i++) {
            double t = s->ts[i];
            double v = s->vals[i];
            if (!isfinite(t) || !isfinite(v)) continue;
            if (isfinite(window_start) && t < window_start) continue;
            if (isfinite(window_end) && t > window_end) continue;
            if (count == 0) {
                mn = mx = v;
            } else {
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
            sum += v;
            count++;
        }
    }
    if (count == 0) {
        if (min_v) *min_v = NAN;
        if (max_v) *max_v = NAN;
        if (avg_v) *avg_v = NAN;
        if (finite_count) *finite_count = 0;
        return 0;
    }
    if (min_v) *min_v = mn;
    if (max_v) *max_v = mx;
    if (avg_v) *avg_v = sum / (double)count;
    if (finite_count) *finite_count = count;
    return 0;
}
