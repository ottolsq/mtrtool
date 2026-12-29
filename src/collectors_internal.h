#ifndef MTRTOOL_COLLECTORS_INTERNAL_H
#define MTRTOOL_COLLECTORS_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "collectors.h"

#define COLLECTORS_MAX_DISK_STATES 256
#define COLLECTORS_DISK_CACHE_SLOTS 2048
#define COLLECTORS_DISK_TOPO_TTL_S 5.0
#define COLLECTORS_INITIAL_SERVICE_STATES 64
#define COLLECTORS_MAX_CGROUP_DEPTH 32
#define NVIDIA_QUERY_TIMEOUT_MS 500.0
#define NVIDIA_POLL_INTERVAL_S 0.05
#define NVIDIA_MAX_READS_PER_POLL 8
#define MOUNT_PROBE_MAX_SLOTS 128
#define MOUNT_PROBE_MAX_CANDIDATES 128
#define MOUNT_PROBE_TIMEOUT_S 0.5
#define MOUNT_PROBE_POLL_INTERVAL_S 0.05
#define COLLECTORS_PROC_LINE_MAX 16384
#define COLLECTORS_MOUNTS_LINE_MAX 32768
#define COLLECTORS_IO_STAT_LINE_MAX 16384
#define COLLECTORS_CGROUP_PID_BUF 65536
#ifndef O_PATH
#define O_PATH 010000000
#endif

typedef struct {
    char name[32];
    unsigned int major;
    unsigned int minor;
    int active;
    int has_baseline;
    double last_time;
    unsigned long long reads;
    unsigned long long sectors_read;
    unsigned long long ms_reading;
    unsigned long long writes;
    unsigned long long sectors_written;
    unsigned long long ms_writing;
    unsigned long long ms_io;
    metrics_disk_io_t last_io;
    int has_last_io;
    double last_io_time;
    int64_t last_io_wall_epoch;
} disk_state_t;

/* Per-device disk topology verdict cache. The key is name+major+minor; the
 * sysfs block-entry identity (dev/ino) is rechecked on every sample and the
 * full topology is recomputed at least once per TTL so hotplug, same-name
 * recreation and in-place sysfs changes are reflected. */
typedef struct {
    char name[32];
    unsigned int major;
    unsigned int minor;
    int used;
    int physical;
    int name_only; /* verdict follows from the device name alone */
    int sysfs_present;
    dev_t sys_dev;
    ino_t sys_ino;
    int64_t sys_mtime_sec;
    int64_t sys_mtime_nsec;
    int64_t sys_ctime_sec;
    int64_t sys_ctime_nsec;
    double verified_time;
    int slot_hint;
} disk_topo_cache_entry_t;

typedef struct {
    char iface[CONFIG_INTERFACE_NAME_MAX];
    int has_last;
    unsigned long long last_tx;
} net_iface_state_t;

typedef struct {
    net_iface_state_t ifaces[CONFIG_MAX_INTERFACES];
    size_t count;
    int has_time;
    double last_time;
} net_group_state_t;

typedef struct {
    char display[128];
    char *path; /* full relative cgroup path (heap-owned), e.g. "system.slice/x.service" */
    unsigned long long seen_gen;
    int has_identity;
    uint64_t path_hash;
    dev_t dev;
    ino_t ino;
    int free_next; /* free-list link for unused baseline slots */
    int has_cpu;
    double cpu_last_time;
    double cpu_last_value;
    int has_r;
    double r_last_time;
    double r_last_value;
    int has_w;
    double w_last_time;
    double w_last_value;
    /* Latest published sample values (for independent persistence iteration). */
    unsigned int tasks;
    unsigned int pid;
    double cpu_pct;
    double memory_bytes;
    double input_bps;
    double output_bps;
    double sample_time;
    int64_t sample_wall_epoch;
} service_state_t;

typedef enum {
    GPU_KIND_NONE = 0,
    GPU_KIND_NVIDIA,
    GPU_KIND_AMD
} gpu_kind_t;

typedef struct {
    int active;
    pid_t pid;
    int fd;
    char buf[256]; /* first CSV line (bounded); subsequent lines are drained */
    size_t len;
    int eof;
    int have_newline;
    int overflow;
    double start_ms;
    pid_t reap_pid;
} nvidia_query_state_t;

typedef struct {
    char mount[128];
    char *mount_key; /* strdup'ed full path; freed on candidate reset */
    char device[64];
    char fstype[32];
} mount_probe_candidate_t;

typedef struct {
    int present;
    int seen_gen;
    char mount[128];
    char mount_key[METRICS_MOUNT_KEY_MAX];
    char device[64];
    char fstype[32];
    pid_t pid;             /* direct helper child still running/reaping */
    int fd;                /* nonblocking helper stdout pipe, -1 if closed */
    int eof;
    int overflow;
    int term_sent;
    int kill_sent;
    int kill_reap_polls;
    int timed_out;
    int canceled;
    double start_real;
    char buf[256];
    size_t len;
    int stale;             /* latest outcome failed/timed out/rejected */
    int have_result;       /* fresh accepted result available (when !stale) */
    int publish_pending;   /* new observation not yet delivered to store */
    double result_time;    /* monotonic completion/sample timestamp */
    int64_t result_wall_epoch; /* real wall epoch at completion */
    unsigned long long dev;
    double res_total;
    double res_used;
    double res_avail;
    double res_pct;
} mount_probe_slot_t;

typedef struct service_index_entry {
    uint64_t path_hash;
    int slot; /* -1 = empty */
} service_index_entry_t;

typedef struct {
    mount_probe_slot_t slots[MOUNT_PROBE_MAX_SLOTS];
    mount_probe_candidate_t candidates[MOUNT_PROBE_MAX_CANDIDATES];
    size_t candidate_count;
    unsigned int generation;
    int publish_dirty;
} mount_probe_state_t;

struct collectors_ctx {
    config_t cfg;
    collectors_paths_t paths;

    metrics_snapshot_t last_snapshot;

    int has_fast_time;
    double fast_time;
    int has_disk_usage_time;
    double disk_usage_time;
    int has_services_time;
    double services_time;
    int has_gpu_time;
    double gpu_time;

    /* CPU baseline */
    int cpu_has_baseline;
    double cpu_last_time;
    unsigned long long cpu_counters[8];

    /* Network group baselines */
    net_group_state_t net_public;
    net_group_state_t net_internal;

    /* Disk IO baselines (all physical disks; snapshot detail is capped) */
    disk_state_t disks[COLLECTORS_MAX_DISK_STATES];
    disk_topo_cache_entry_t disk_cache[COLLECTORS_DISK_CACHE_SLOTS];

    /* cgroup v2 service baselines and bounded per-key top-K heaps */
    service_state_t *services;
    size_t service_count;
    size_t service_cap;
    int service_free_head;
    struct service_index_entry *service_index;
    size_t service_index_cap;
    metrics_service_t *service_top[3]; /* CPU/Memory/IO heaps, K each */
    size_t service_top_count[3];
    unsigned long long service_generation;

    /* Reusable per-depth cgroup path buffers and io.stat line buffer. */
    char *scan_path_buf[COLLECTORS_MAX_CGROUP_DEPTH + 2];
    size_t scan_path_cap[COLLECTORS_MAX_CGROUP_DEPTH + 2];
    char *io_stat_line;
    size_t io_stat_line_cap;

    /* GPU detection/query */
    int gpu_detected;
    gpu_kind_t gpu_kind;
    char gpu_card_path[COLLECTORS_PATH_MAX];
    nvidia_query_state_t nv;
    int pending_gpu_update;
    double pending_gpu_timestamp;
    int gpu_published;
    int gpu_pub_present;
    double gpu_pub_util;
    double gpu_pub_mem_used;
    double gpu_pub_mem_total;
    double gpu_pub_temp;

    /* Mount-path probe slots (helpers run as separate child processes). */
    mount_probe_state_t *mount_probe;

    /* Optional clock override for deterministic tests. */
    collectors_clock_fn clock_fn;
    void *clock_userdata;
    /* Optional wall-clock mapping for sample publication timestamps. */
    int injected_clock;
    int64_t injected_base_epoch;
    double injected_base_mono;
};

#define FNV_OFFSET_BASIS 14695981039346656037ULL
#define FNV_PRIME 1099511628211ULL

double collectors_ctx_now_seconds(const collectors_ctx_t *ctx);
int64_t collectors_wall_epoch_at(const collectors_ctx_t *ctx, double mono_now);
void collectors_copy_str(char *dst, size_t dst_sz, const char *src);
void collectors_copy_display_str(char *dst, size_t dst_sz, const char *src);
int collectors_valid_kernel_name(const char *name, size_t max_len);
void collectors_path_join(char *dst, size_t dst_sz, const char *a, const char *b,
                          const char *c, const char *d);
FILE *collectors_open_read_stream_cloexec(const char *path);
int collectors_parse_u64_token(const char *p, const char **endp,
                               unsigned long long *out);
int collectors_parse_u64_field(const char *line, const char *key_prefix,
                               unsigned long long *out);
int collectors_has_prefix(const char *s, const char *prefix);
int collectors_make_nonblocking_pipe(int fds[2]);
uint64_t collectors_fnv_byte(uint64_t h, unsigned char b);
uint64_t collectors_fnv_str(uint64_t h, const char *s);

void collectors_cgroup_free_service_tables(collectors_ctx_t *ctx);
void collectors_cgroup_sample_services(collectors_ctx_t *ctx, double now,
                                       metrics_snapshot_t *snap,
                                       int64_t wall_epoch);

void collectors_disk_sample_disk_io(collectors_ctx_t *ctx,
                                    metrics_snapshot_t *snap,
                                    int64_t wall_epoch);
mount_probe_state_t *collectors_disk_mount_probe_state_create(void);
void collectors_disk_mount_probe_state_free(mount_probe_state_t *mp);
void collectors_disk_mount_probe_state_reset(collectors_ctx_t *ctx,
                                             mount_probe_state_t *mp);
void collectors_disk_mount_probe_state_cancel_active(mount_probe_state_t *mp);
void collectors_disk_mount_probe_poll_slots(collectors_ctx_t *ctx,
                                            double sample_now);
int mount_probe_poll(collectors_ctx_t *ctx, metrics_snapshot_t *snap,
                     double now);
int mount_probe_due(collectors_ctx_t *ctx, metrics_snapshot_t *snap,
                    double now);
int mount_probe_has_active_untimed(const collectors_ctx_t *ctx);
#endif /* MTRTOOL_COLLECTORS_INTERNAL_H */
