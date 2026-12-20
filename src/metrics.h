#ifndef MTRTOOL_METRICS_H
#define MTRTOOL_METRICS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Metric snapshot, history ring buffer, and counter delta helpers.
 *
 * Architecture reference: docs/architecture.md sections 4, 6 and 11.
 * Unavailable fields use NAN so the UI can render "--" instead of fake data.
 * All rates are computed using the real monotonic interval (delta t); counter
 * rollback/reset (delta < 0) discards the sample and rebuilds the baseline.
 */

#define METRICS_MAX_MOUNTS 16
#define METRICS_MAX_SERVICES 64

typedef struct {
    char mount[128];
    char device[64];
    char fstype[32];
    double total_bytes;
    double used_bytes;
    double use_pct;
} metrics_disk_usage_t;

typedef struct {
    char name[128];      /* systemd unit, Docker cgroup scope, or 12-char ID */
    unsigned int tasks;  /* cgroup v2 pids.current */
    double cpu_pct;      /* delta usage_usec / (delta t * 1e6) * 100 */
    double memory_bytes; /* cgroup v2 memory.current */
    double input_bps;    /* delta io.stat rbytes / delta t */
    double output_bps;   /* delta io.stat wbytes / delta t */
} metrics_service_t;

/*
 * One sampling snapshot. Field units follow architecture section 6:
 *   cpu_util_pct                  percent, 0..100
 *   mem_*_mb / mem_util_pct       MB and percent of MemTotal
 *   swap_*_mb / swap_util_pct     MB and percent of SwapTotal
 *   gpu_*                         percent, MB, degrees Celsius (if present)
 *   net_*_tx_mbps                 Mbps on configured interfaces
 *   disk_read_kbps/disk_write_kbps KB/s from /proc/diskstats
 *   io_await_ms, io_svctm_ms      milliseconds
 *   io_busy_pct                   percent, iostat %util equivalent
 */
typedef struct {
    double timestamp; /* CLOCK_MONOTONIC seconds */

    double cpu_util_pct;
    double mem_used_mb;
    double mem_total_mb;
    double mem_util_pct;
    double swap_used_mb;
    double swap_total_mb;
    double swap_util_pct;

    int gpu_present;
    double gpu_util_pct;
    double gpu_mem_used_mb;
    double gpu_mem_total_mb;
    double gpu_temp_c;

    double net_public_tx_mbps;
    double net_internal_tx_mbps;

    double disk_read_kbps;
    double disk_write_kbps;
    double io_await_ms;
    double io_svctm_ms;
    double io_busy_pct;

    metrics_disk_usage_t disk_usages[METRICS_MAX_MOUNTS];
    size_t disk_usage_count;

    metrics_service_t services[METRICS_MAX_SERVICES];
    size_t service_count;
} metrics_snapshot_t;

/* Initialize snapshot fields to NAN / zero counts (no fake values). */
void metrics_snapshot_init(metrics_snapshot_t *snapshot);

/*
 * Fixed-capacity in-memory ring buffer for time-series charts.
 * Initialized once; push does not allocate.
 */
typedef struct {
    double *values;
    double *timestamps;
    size_t capacity;
    size_t head;  /* next write index */
    size_t count; /* number of valid entries (<= capacity) */
} metric_ring_t;

int metric_ring_init(metric_ring_t *ring, size_t capacity);
void metric_ring_free(metric_ring_t *ring);
void metric_ring_clear(metric_ring_t *ring);
int metric_ring_push(metric_ring_t *ring, double value, double timestamp);
size_t metric_ring_count(const metric_ring_t *ring);

/* index 0 is the oldest retained sample. Returns 0 on success, -1 on error. */
int metric_ring_get(const metric_ring_t *ring, size_t index,
                    double *value, double *timestamp);

/* Copy up to max_n oldest-to-newest values; returns the number copied. */
size_t metric_ring_to_array(const metric_ring_t *ring, double *out, size_t max_n);

/*
 * Counter baseline for delta calculations. A first sample, a non-finite
 * sample, a negative delta (counter reset/rollback), or a non-positive delta t
 * is discarded (returns 0) and the baseline is rebuilt from the current sample.
 * Returns 1 and writes delta/dt when the sample yields a valid delta.
 */
typedef struct {
    double last_value;
    double last_time;
    int has_last;
} counter_baseline_t;

int counter_delta(counter_baseline_t *baseline, double value, double timestamp,
                  double *delta, double *dt);

/* Same as counter_delta but returns delta / dt as a per-second rate. */
int counter_rate(counter_baseline_t *baseline, double value, double timestamp,
                 double *rate);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_METRICS_H */
