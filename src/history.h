#ifndef MTRTOOL_HISTORY_H
#define MTRTOOL_HISTORY_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mtrtool v0.4a history aggregation + CSV export.
 *
 * Architecture reference: docs/architecture-v0.4.md section 4.
 * Raw storage resolution is the daemon's raw_interval_seconds (default 5 s).
 * Aggregation reads only the local-date files intersecting [start, end], in a
 * streaming fashion, and aligns buckets to integer multiples of
 * bucket_seconds since the Unix epoch: bucket_start = floor(epoch / B) * B.
 * Missing/empty buckets are emitted with record_count == 0 and every statistic
 * avg/min/max = NAN, count = 0 (never fabricated zeros).
 */

#define HISTORY_HOST_METRIC_COUNT 17
#define HISTORY_DISK_METRIC_COUNT 5
#define HISTORY_MOUNT_METRIC_COUNT 4
#define HISTORY_SERVICE_METRIC_COUNT 5

typedef enum {
    HISTORY_HOST_CPU_PCT = 0,
    HISTORY_HOST_MEM_USED_MB,
    HISTORY_HOST_MEM_TOTAL_MB,
    HISTORY_HOST_MEM_UTIL_PCT,
    HISTORY_HOST_SWAP_USED_MB,
    HISTORY_HOST_SWAP_TOTAL_MB,
    HISTORY_HOST_SWAP_UTIL_PCT,
    HISTORY_HOST_NET_PUBLIC_TX_MBPS,
    HISTORY_HOST_NET_INTERNAL_TX_MBPS,
    HISTORY_HOST_DISK_READ_KBPS,
    HISTORY_HOST_DISK_WRITE_KBPS,
    HISTORY_HOST_IO_AWAIT_MS,
    HISTORY_HOST_IO_SVCTM_MS,
    HISTORY_HOST_IO_BUSY_PCT,
    HISTORY_HOST_LOAD1,
    HISTORY_HOST_LOAD5,
    HISTORY_HOST_LOAD15
} history_host_metric_t;

typedef enum {
    HISTORY_DISK_READ_KBPS = 0,
    HISTORY_DISK_WRITE_KBPS,
    HISTORY_DISK_AWAIT_MS,
    HISTORY_DISK_SVCTM_MS,
    HISTORY_DISK_BUSY_PCT
} history_disk_metric_t;

typedef enum {
    HISTORY_MOUNT_USED_BYTES = 0,
    HISTORY_MOUNT_TOTAL_BYTES,
    HISTORY_MOUNT_AVAIL_BYTES,
    HISTORY_MOUNT_USE_PCT
} history_mount_metric_t;

typedef enum {
    HISTORY_SERVICE_TASKS = 0,
    HISTORY_SERVICE_CPU_PCT,
    HISTORY_SERVICE_MEMORY_BYTES,
    HISTORY_SERVICE_INPUT_BPS,
    HISTORY_SERVICE_OUTPUT_BPS
} history_service_metric_t;

typedef struct {
    double avg;
    double min;
    double max;
    uint32_t count; /* number of finite samples contributing */
} history_stat_t;

typedef struct {
    int64_t bucket_start;
    uint32_t record_count; /* records in bucket (including NAN fields) */
    history_stat_t stats[HISTORY_HOST_METRIC_COUNT];
} history_host_bucket_t;

typedef struct {
    int64_t bucket_start;
    uint32_t record_count;
    history_stat_t stats[HISTORY_DISK_METRIC_COUNT];
} history_disk_bucket_t;

typedef struct {
    int64_t bucket_start;
    uint32_t record_count;
    uint32_t stale_count;
    history_stat_t stats[HISTORY_MOUNT_METRIC_COUNT];
} history_mount_bucket_t;

typedef struct {
    int64_t bucket_start;
    uint32_t record_count;
    history_stat_t stats[HISTORY_SERVICE_METRIC_COUNT];
} history_service_bucket_t;

void history_stat_init(history_stat_t *stat);
void history_stat_add(history_stat_t *stat, double value);
void history_stat_finalize(history_stat_t *stat);

const char *history_host_metric_name(int metric_index);
const char *history_disk_metric_name(int metric_index);
const char *history_mount_metric_name(int metric_index);
const char *history_service_metric_name(int metric_index);

/*
 * Default bucket width for a preset range: 1h -> 10 s, 24h -> 60 s,
 * 7d -> 300 s; returns 0 for other range lengths.
 */
int history_bucket_seconds_for_range(int range_seconds);

/*
 * Aggregate records in [start, end] into epoch-aligned buckets. On success
 * allocates *out (caller frees with free()) and sets *out_count. Even when no
 * records exist the full aligned bucket range is returned with gap buckets.
 * Returns STORAGE_OK or a negative storage status (STORAGE_ERR_INVALID for
 * start > end, bad bucket width, or > 200000 buckets).
 */
int history_aggregate_host(const char *storage_dir, int64_t start, int64_t end,
                           int bucket_seconds,
                           history_host_bucket_t **out, size_t *out_count,
                           storage_read_stats_t *stats);
int history_aggregate_disk(const char *storage_dir, const char *device,
                           int64_t start, int64_t end, int bucket_seconds,
                           history_disk_bucket_t **out, size_t *out_count,
                           storage_read_stats_t *stats);
int history_aggregate_mount(const char *storage_dir, const char *hash_hex,
                            int64_t start, int64_t end, int bucket_seconds,
                            history_mount_bucket_t **out, size_t *out_count,
                            storage_read_stats_t *stats);
int history_aggregate_service(const char *storage_dir, const char *hash_hex,
                              int64_t start, int64_t end, int bucket_seconds,
                              history_service_bucket_t **out,
                              size_t *out_count, storage_read_stats_t *stats);

/* ---------------- CSV export ---------------- */

/*
 * Write CSV for records with start <= epoch <= end from storage_dir to
 * out_path. type is "host", "disk", "mount" or "service"; name is optional
 * (device for disk, mount_key or hash for mount, cgroup path or hash for
 * service; rejected for host). With no name, all series of the type are
 * exported to the same CSV in ascending series-name order, each row carrying
 * its series identifier column. Non-finite numeric fields are written as
 * "--". Missing data does not create or touch out_path and returns
 * HISTORY_EXPORT_NO_DATA. Returns 0 on success with rows > 0, -1 on runtime
 * error (with errbuf filled with a localized message), -2 on invalid
 * arguments.
 */
#define HISTORY_EXPORT_NO_DATA 1
int history_export_run(const config_t *cfg, int64_t start, int64_t end,
                       const char *type, const char *name,
                       const char *out_path, size_t *out_rows,
                       storage_read_stats_t *stats_out, char *errbuf,
                       size_t errbuf_sz);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_HISTORY_H */
