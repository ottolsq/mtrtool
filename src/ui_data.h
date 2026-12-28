#ifndef MTRTOOL_UI_DATA_H
#define MTRTOOL_UI_DATA_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "history.h"
#include "metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * v0.4b TUI history loading and history+live series merging.
 *
 * Host history is aggregated from the v0.4a storage API using the preset
 * bucket widths (1h -> 10 s, 24h -> 60 s, 7d -> 300 s). At most one per-disk
 * history series is kept loaded (the currently selected disk) to bound RSS.
 * Missing/empty buckets stay as explicit NaN gap points; no zeros are
 * fabricated. Loading failures degrade to a localized notice and live-only
 * charts, never preventing the TUI from starting.
 */

typedef struct {
    char name[32];
    history_disk_bucket_t *buckets;
    size_t count;
} ui_hist_disk_t;

typedef enum {
    UI_HIST_OK = 0,
    UI_HIST_DISABLED,
    UI_HIST_UNAVAILABLE,
    UI_HIST_NONE,
    UI_HIST_INSUFFICIENT,
    UI_HIST_STALE
} ui_hist_state_t;

typedef struct {
    int loaded;
    int range_idx;
    int bucket_seconds;
    int64_t start_epoch;
    int64_t end_epoch;
    int64_t loaded_wall;
    int storage_disabled;
    int read_error;
    int disk_read_error; /* selected-disk history read failed (last load) */
    history_host_bucket_t *host;
    size_t host_count;
    size_t host_records;
    ui_hist_disk_t disk; /* single selected disk; disk.count == 0 if none */
    void *host_cache;    /* private incremental host aggregation cache */
} ui_history_t;

void ui_history_init(ui_history_t *h);
void ui_history_free(ui_history_t *h);

/*
 * Load host history for range_idx ending at now_epoch. Frees any previous
 * host/disk data. Returns 0 (even when storage is disabled/unavailable or has
 * no data); only invalid arguments return non-zero.
 */
int ui_history_load(ui_history_t *h, const config_t *cfg, int range_idx,
                    int64_t now_epoch);

/*
 * Load/replace the per-disk history for the already-selected window in h.
 * device == NULL or empty clears the loaded disk series. Returns 0 on success
 * (including "no data", which still returns aligned empty buckets), negative
 * on invalid arguments or read error (leaving h->disk empty).
 */
int ui_history_load_disk(ui_history_t *h, const config_t *cfg,
                         const char *device);

ui_hist_state_t ui_history_state(const ui_history_t *h, int64_t now_epoch);
const char *ui_history_notice_key(const ui_history_t *h, int64_t now_epoch);
/* Localized notice key when the currently loaded selected-disk history failed
 * to read; NULL otherwise. Aggregate Disk IO keeps using the Host state. */
const char *ui_history_disk_notice_key(const ui_history_t *h);

/* Return number of host records in the loaded window (0 if none). */
size_t ui_history_host_records(const ui_history_t *h);

/* ---------------- series merging ---------------- */

typedef struct {
    double *ts;   /* wall-clock epochs (seconds) */
    double *vals; /* metric values; non-finite = explicit gap */
    size_t count;
    size_t cap;
} ui_series_t;

void ui_series_init(ui_series_t *s);
void ui_series_free(ui_series_t *s);
void ui_series_clear(ui_series_t *s);
int ui_series_push(ui_series_t *s, double t, double v);

/*
 * Build the chart series for one host metric:
 *   history bucket averages (NaN for missing buckets) + live ring tail.
 * Live ring timestamps are monotonic and mapped to wall time using
 * wall_now - (mono_now - sample_ts). Only live samples with wall_ts greater
 * than the last history bucket that carried records are appended; explicit
 * NaN gap points are inserted for live gaps > live_gap_seconds and for a
 * transition gap larger than 1.5 * bucket_seconds + live_gap_seconds.
 * h may be NULL or have no history: live samples in [window_start, window_end]
 * are then used directly. All pushed points are non-decreasing in time.
 */
int ui_series_build_host(ui_series_t *out, const ui_history_t *h,
                         int host_metric, const metric_ring_t *live_ring,
                         double mono_now, double wall_now,
                         double window_start, double window_end,
                         double live_gap_seconds);

int ui_series_build_disk(ui_series_t *out, const ui_history_t *h,
                         const char *device, int disk_metric,
                         const metric_ring_t *live_ring, double mono_now,
                         double wall_now, double window_start,
                         double window_end, double live_gap_seconds);

/* Live-only series (e.g. GPU metrics, which are not persisted by v0.4a). */
int ui_series_build_live(ui_series_t *out, const metric_ring_t *live_ring,
                         double mono_now, double wall_now,
                         double window_start, double window_end,
                         double live_gap_seconds);

/* Statistics of finite values inside [window_start, window_end]. */
int ui_series_stats(const ui_series_t *s, double window_start,
                    double window_end, double *min_v, double *max_v,
                    double *avg_v, size_t *finite_count);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UI_DATA_H */
