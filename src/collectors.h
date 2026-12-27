#ifndef MTRTOOL_COLLECTORS_H
#define MTRTOOL_COLLECTORS_H

#include <stddef.h>

#include "common.h"
#include "config.h"
#include "metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Collector API (v0.2: direct /proc, /sys, statvfs and cgroup v2 reads).
 *
 * Architecture reference: docs/architecture.md sections 4 and 6.
 * No subprocesses are spawned on the sampling hot path. The only subprocess
 * is nvidia-smi, queried at 2 s intervals and only when an NVIDIA GPU is
 * detected (/dev/nvidia* plus an executable nvidia-smi).
 *
 * Missing, unreadable or malformed data degrades to NAN ("--" in the UI) and
 * never fabricates zero values.
 */

#define COLLECTORS_PATH_MAX 512

/* Overridable input paths; mainly for unit tests with fixtures. */
typedef struct {
    char proc_stat[COLLECTORS_PATH_MAX];
    char proc_meminfo[COLLECTORS_PATH_MAX];
    char proc_net_dev[COLLECTORS_PATH_MAX];
    char proc_diskstats[COLLECTORS_PATH_MAX];
    char proc_loadavg[COLLECTORS_PATH_MAX];
    char proc_mounts[COLLECTORS_PATH_MAX];
    char sys_block_root[COLLECTORS_PATH_MAX];
    char cgroup_root[COLLECTORS_PATH_MAX];
    char dev_root[COLLECTORS_PATH_MAX];
    char sys_drm_root[COLLECTORS_PATH_MAX];
    char nvidia_smi_path[COLLECTORS_PATH_MAX];
    char mount_probe_helper[COLLECTORS_PATH_MAX]; /* default /proc/self/exe */
} collectors_paths_t;

/* Fill paths with the real system locations (/proc, /sys, ...). */
void collectors_paths_default(collectors_paths_t *paths);

/* Stateful collector context (baselines, schedules, path overrides). */
typedef struct collectors_ctx collectors_ctx_t;

collectors_ctx_t *collectors_ctx_create(const config_t *cfg);
void collectors_ctx_destroy(collectors_ctx_t *ctx);
void collectors_ctx_set_paths(collectors_ctx_t *ctx, const collectors_paths_t *paths);
void collectors_ctx_reset(collectors_ctx_t *ctx);

/* Optional monotonic clock override for tests (NULL resets to CLOCK_MONOTONIC). */
typedef double (*collectors_clock_fn)(void *userdata);
void collectors_ctx_set_clock(collectors_ctx_t *ctx, collectors_clock_fn fn,
                              void *userdata);

/*
 * Internal mount-probe helper entry point: invoked via fork/exec of
 * `<exe> --mount-probe-helper <mount_path> <fstype> <device>` so
 * stat()/statvfs()/statfs() path probing happens in a separate child process.
 * The parent never joins/waits blocking; timeout/cancel sends SIGKILL and
 * reaps with waitpid(WNOHANG). A child stuck in uninterruptible kernel wait
 * therefore cannot keep the TUI process or shell prompt alive.
 */
int collectors_mount_probe_helper_main(int argc, char **argv);
/*
 * Nonblocking background work helpers for the UI:
 *  - collectors_ctx_poll_async(): poll/reap in-flight NVIDIA child queries and
 *    apply timeout cancellation without sampling or publishing rings; returns
 *    1 when a GPU result/timeout was captured (published on resume).
 *  - collectors_ctx_has_async_work(): 1 while an NVIDIA query or deferred
 *    child reap is still pending (so the paused UI can keep polling).
 */
int collectors_ctx_poll_async(collectors_ctx_t *ctx);
int collectors_ctx_has_async_work(const collectors_ctx_t *ctx);

/*
 * Pure disk-usage math: total keeps physical size, used = (blocks - bfree) *
 * frsize, use_pct = used / (used + bavail * frsize) * 100 (df-compatible),
 * matching "used + f_bavail" denominator; returns NAN for a zero denominator.
 */
void collectors_disk_usage_math(unsigned long long blocks,
                                unsigned long long bfree,
                                unsigned long long bavail,
                                unsigned long long frsize,
                                double *total_bytes, double *used_bytes,
                                double *avail_bytes, double *use_pct);

/*
 * Run all due collectors at the supplied monotonic timestamp (seconds) and
 * write a snapshot. Collector intervals come from cfg (CPU/memory/network/
 * disk IO = interval_seconds, disk usage = disk_usage_seconds, services =
 * services_seconds, GPU = 2 s when present).
 */
int collectors_ctx_collect_at(collectors_ctx_t *ctx, double now,
                              metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz);

/* Same as collectors_ctx_collect_at using CLOCK_MONOTONIC. */
int collectors_ctx_collect(collectors_ctx_t *ctx, metrics_snapshot_t *out,
                           char *errbuf, size_t errbuf_sz);

/*
 * Earliest monotonic deadline among all collectors in ctx (including slower
 * disk-usage / services / GPU schedules), or 0 when nothing is scheduled yet.
 * Used by the TUI to wake at the earliest due collector rather than only on
 * interval_seconds ticks.
 */
double collectors_ctx_next_due(const collectors_ctx_t *ctx);

/*
 * Request that the next collectors_ctx_collect_at() run the mount/disk-usage
 * probe cycle immediately instead of waiting for disk_usage_seconds. Probe
 * helpers are still asynchronous (bounded slot table, one in-flight helper
 * per mount), so this never blocks the caller; the manual-refresh key 'f' in
 * the TUI uses it while the regular 5 s schedule continues afterwards.
 */
void collectors_ctx_request_disk_usage_refresh(collectors_ctx_t *ctx);

/*
 * Look up the full cgroup v2 relative path (e.g. "system.slice/x.service")
 * for a service path_hash observed by ctx. Returns 0 and writes a
 * NUL-terminated path on success, -1 when unknown or when out/outsz cannot
 * hold the complete path (never returns a truncated path).
 */
int collectors_ctx_service_path(const collectors_ctx_t *ctx, uint64_t path_hash,
                                char *out, size_t outsz);

/*
 * Complete active-service sample for independent persistence (not capped by
 * the TUI top-K snapshot union): includes the latest published values and the
 * monotonic collection timestamp for each active cgroup service tracked by
 * ctx, plus its full relative cgroup path (never truncated).
 */
typedef struct {
    metrics_service_t svc;
    double sample_time;
    int64_t wall_epoch;
} collectors_service_sample_t;

typedef int (*collectors_service_iter_fn)(const collectors_service_sample_t *sample,
                                          const char *path, void *user);

/*
 * Iterate all active services currently tracked (seen in the latest services
 * generation), in stored slot order. Stops and returns a non-zero callback
 * result; returns MTRTOOL_OK otherwise (or MTRTOOL_ERR_INVALID_ARG).
 */
int collectors_ctx_for_each_service(const collectors_ctx_t *ctx,
                                    collectors_service_iter_fn cb, void *user);

typedef struct {
    metrics_disk_io_t disk;
    double sample_time;
    int64_t wall_epoch;
} collectors_disk_sample_t;

typedef int (*collectors_disk_iter_fn)(const collectors_disk_sample_t *sample,
                                       void *user);

/*
 * Iterate every active physical disk tracked by the collector (not capped by
 * the TUI snapshot's METRICS_MAX_DISKS display limit). Callback stops on a
 * non-zero return; returns MTRTOOL_OK or that callback result.
 */
int collectors_ctx_for_each_disk(const collectors_ctx_t *ctx,
                                 collectors_disk_iter_fn cb, void *user);

/*
 * Configure the wall-clock epoch used for sample publication timestamps.
 * injected=0 uses time(NULL) at the exact collection/publication moment;
 * injected=1 maps monotonic timestamps as base_epoch + (mono - base_mono)
 * (truncated to whole seconds) for deterministic tests and daemon clock
 * injection. Must be called before the first collection.
 */
void collectors_ctx_set_wall_clock(collectors_ctx_t *ctx, int injected,
                                   int64_t base_epoch, double base_mono);

/* Current CLOCK_MONOTONIC time in seconds. */
double collectors_monotonic_now(void);

/*
 * Legacy single-sample entry points (v0.1 API kept for compatibility).
 * They use a process-wide default context and the real monotonic clock.
 */
int collectors_cpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);
int collectors_memory_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);
int collectors_network_sample(const config_t *cfg, metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz);
int collectors_disk_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);
int collectors_disk_usage_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);
int collectors_services_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);
int collectors_gpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);
int collectors_collect(const config_t *cfg, metrics_snapshot_t *out,
                       char *errbuf, size_t errbuf_sz);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_COLLECTORS_H */
