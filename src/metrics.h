#ifndef MTRTOOL_METRICS_H
#define MTRTOOL_METRICS_H

#include <stddef.h>
#include <stdint.h>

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
#define METRICS_MAX_DISKS 16
#define METRICS_SERVICE_TOP_K 512
/* Snapshot keeps the deduplicated union of top-K by CPU, Memory and IO. */
#define METRICS_MAX_SERVICES (3 * METRICS_SERVICE_TOP_K)
#define METRICS_MOUNT_KEY_MAX 4096

/* Bitmask of collector groups updated in one sampling snapshot. */
#define METRICS_UPDATE_FAST (1u << 0)
#define METRICS_UPDATE_DISK_USAGE (1u << 1)
#define METRICS_UPDATE_SERVICES (1u << 2)
#define METRICS_UPDATE_GPU (1u << 3)

typedef struct {
    char mount[128];       /* display label, truncated for narrow cells */
    char mount_key[METRICS_MOUNT_KEY_MAX]; /* full unescaped identity key */
    char device[64];
    char fstype[32];
    int stale; /* 1: probe failed/timed out/rejected; numeric fields are NAN */
    int updated; /* 1: this mount has a new/changed observation to append */
    double timestamp; /* monotonic completion/sample time for this mount */
    int64_t wall_epoch; /* real wall epoch captured at the same completion time */
    double total_bytes;
    double used_bytes;
    double avail_bytes;
    double use_pct;
} metrics_disk_usage_t;

typedef struct {
    char name[32]; /* whole-disk name, e.g. "vda" */
    double read_kbps;
    double write_kbps;
    double await_ms;
    double svctm_ms;
    double busy_pct;
} metrics_disk_io_t;

typedef struct {
    char name[128];      /* systemd unit, Docker cgroup scope, or 12-char ID */
    unsigned int tasks;  /* cgroup v2 pids.current */
    unsigned int pid;    /* cgroup v2 leader PID (min of cgroup.procs); 0 = -- */
    double cpu_pct;      /* delta usage_usec / (delta t * 1e6) * 100 */
    double memory_bytes; /* cgroup v2 memory.current */
    double input_bps;    /* delta io.stat rbytes / delta t */
    double output_bps;   /* delta io.stat wbytes / delta t */
    /* Cgroup identity for distinguishing same display names in different
     * slices and keeping top-K union members unique. */
    uint64_t path_hash;
    unsigned long long dev;
    unsigned long long ino;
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
 *
 * The aggregate disk_* / io_* fields cover all physical disks; per-device
 * values are in disks[0..disk_io_count-1].
 */
typedef struct {
    double timestamp; /* CLOCK_MONOTONIC seconds */
    unsigned int updated; /* METRICS_UPDATE_* bitmask for this snapshot */
    double fast_timestamp;
    int64_t fast_wall_epoch; /* real wall epoch at fast sample publication */
    double disk_usage_timestamp;
    double services_timestamp;
    int64_t services_wall_epoch; /* real wall epoch at services sample publication */
    double gpu_timestamp;

    double cpu_util_pct;
    double mem_used_mb;
    double mem_total_mb;
    double mem_util_pct;
    double swap_used_mb;
    double swap_total_mb;
    double swap_util_pct;
    double load1;
    double load5;
    double load15;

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

    metrics_disk_io_t disks[METRICS_MAX_DISKS];
    size_t disk_io_count;

    metrics_disk_usage_t disk_usages[METRICS_MAX_MOUNTS];
    size_t disk_usage_count;

    metrics_service_t services[METRICS_MAX_SERVICES];
    size_t service_count;
} metrics_snapshot_t;

/* Initialize snapshot fields to NAN / zero counts (no fake values). */
void metrics_snapshot_init(metrics_snapshot_t *snapshot);

/* Mark all collector groups updated at snapshot->timestamp (test/legacy helper). */
void metrics_snapshot_mark_all(metrics_snapshot_t *snapshot);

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
 * Copy samples with timestamp >= now - window_seconds into out (oldest to
 * newest). If more than max_n samples fall inside the window, the newest
 * max_n are copied. Returns the number of values copied (0 when empty).
 */
size_t metric_ring_window(const metric_ring_t *ring, double now,
                          double window_seconds, double *out, size_t max_n);

/*
 * Same as metric_ring_window but also copies each sample's monotonic
 * timestamp when out_timestamps is non-NULL (used for time-positioned charts).
 */
size_t metric_ring_window_timed(const metric_ring_t *ring, double now,
                                double window_seconds, double *out_values,
                                double *out_timestamps, size_t max_n);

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

/* ---------------- time-series store ---------------- */

/* Scalar metric series kept for the TUI charts. */
typedef enum {
    METRICS_SERIES_CPU_PCT = 0,
    METRICS_SERIES_MEM_USED_MB,
    METRICS_SERIES_MEM_PCT,
    METRICS_SERIES_SWAP_USED_MB,
    METRICS_SERIES_SWAP_PCT,
    METRICS_SERIES_GPU_UTIL_PCT,
    METRICS_SERIES_GPU_MEM_USED_MB,
    METRICS_SERIES_GPU_TEMP_C,
    METRICS_SERIES_NET_PUBLIC_MBPS,
    METRICS_SERIES_NET_INTERNAL_MBPS,
    METRICS_SERIES_DISK_READ_KBPS,
    METRICS_SERIES_DISK_WRITE_KBPS,
    METRICS_SERIES_AWAIT_MS,
    METRICS_SERIES_SVCTM_MS,
    METRICS_SERIES_BUSY_PCT,
    METRICS_SERIES_COUNT
} metrics_series_t;

/* Per-disk series kept for the Disk Details page. */
typedef enum {
    METRICS_DISK_SERIES_READ = 0,
    METRICS_DISK_SERIES_WRITE,
    METRICS_DISK_SERIES_AWAIT,
    METRICS_DISK_SERIES_SVCTM,
    METRICS_DISK_SERIES_BUSY,
    METRICS_DISK_SERIES_COUNT
} metrics_disk_series_t;

/*
 * Fixed-size collection of rings for all charted metrics. Rings are all
 * allocated once in metrics_store_init; push/clear do no dynamic allocation.
 * Mount and disk slots are matched by name across snapshots; missing items
 * receive NAN samples so charts show gaps instead of fabricated values.
 */
typedef struct {
    metric_ring_t series[METRICS_SERIES_COUNT];
    metric_ring_t mount_use_pct[METRICS_MAX_MOUNTS];
    metric_ring_t mount_used_bytes[METRICS_MAX_MOUNTS];
    char mount_names[METRICS_MAX_MOUNTS][METRICS_MOUNT_KEY_MAX];
    metric_ring_t disk_series[METRICS_MAX_DISKS][METRICS_DISK_SERIES_COUNT];
    char disk_names[METRICS_MAX_DISKS][32];
    size_t capacity;
} metrics_store_t;

int metrics_store_init(metrics_store_t *store, size_t capacity);

/*
 * Ring capacity needed so every charted group (fast, disk usage, services,
 * GPU 2 s) covers history_seconds even when fast interval is much larger.
 * Uses the minimum positive collector interval + 2 boundary samples and caps
 * at 100000.
 */
size_t metrics_store_capacity_for_history(double history_seconds,
                                          double fast_interval,
                                          double disk_usage_interval,
                                          double services_interval,
                                          double gpu_interval);
void metrics_store_free(metrics_store_t *store);
void metrics_store_clear(metrics_store_t *store);
void metrics_store_push(metrics_store_t *store, const metrics_snapshot_t *snapshot);

const metric_ring_t *metrics_store_series(const metrics_store_t *store,
                                          metrics_series_t id);
const metric_ring_t *metrics_store_mount_series(const metrics_store_t *store,
                                                const char *mount_key,
                                                int used_bytes);
const metric_ring_t *metrics_store_disk_series(const metrics_store_t *store,
                                               const char *disk,
                                               metrics_disk_series_t id);

/* Service table sorting modes (descending; non-finite values sort last). */
typedef enum {
    METRICS_SORT_CPU = 0,
    METRICS_SORT_MEMORY,
    METRICS_SORT_IO,
    METRICS_SORT_NAME
} metrics_sort_mode_t;

/* True when a should sort before b in mode (finite before non-finite, desc,
 * then display name/identity ascending). */
int metrics_service_less(const metrics_service_t *a, const metrics_service_t *b,
                         metrics_sort_mode_t mode);
void metrics_sort_services(metrics_service_t *services, size_t count,
                           metrics_sort_mode_t mode);

/*
 * v0.4b Services table sorting: every displayed column can be sorted in
 * either direction. Missing values (pid == 0 or non-finite numeric fields)
 * always sort last; ties break deterministically by display name and cgroup
 * identity (ascending). Name sorting uses strcmp.
 */
typedef enum {
    METRICS_SVC_SORT_PID = 0,
    METRICS_SVC_SORT_NAME,
    METRICS_SVC_SORT_TASKS,
    METRICS_SVC_SORT_CPU,
    METRICS_SVC_SORT_MEMORY,
    METRICS_SVC_SORT_INPUT,
    METRICS_SVC_SORT_OUTPUT,
    METRICS_SVC_SORT_COLUMN_COUNT
} metrics_svc_column_t;

int metrics_service_column_less(const metrics_service_t *a,
                                const metrics_service_t *b,
                                metrics_svc_column_t column, int descending);
void metrics_sort_services_by(metrics_service_t *services, size_t count,
                              metrics_svc_column_t column, int descending);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_METRICS_H */
