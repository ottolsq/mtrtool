#include "ui_data.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_model.h"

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
    ui_history_clear_disk(h);
    memset(h, 0, sizeof(*h));
}

int ui_history_load(ui_history_t *h, const config_t *cfg, int range_idx,
                    int64_t now_epoch) {
    if (!h || !cfg) return -1;
    if (range_idx < 0 || range_idx > 2) range_idx = 0;
    free(h->host);
    h->host = NULL;
    h->host_count = 0;
    h->host_records = 0;
    ui_history_clear_disk(h);
    h->loaded = 0;
    h->range_idx = range_idx;
    h->bucket_seconds = ui_range_bucket(range_idx);
    int secs = ui_range_seconds(range_idx);
    int64_t start = now_epoch - (int64_t)secs;
    if (start < 0) start = 0;
    int64_t end = now_epoch;
    if (end <= start) end = start + 1;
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
