#include "collectors.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

/*
 * Direct /proc, /sys, statvfs, and cgroup v2 collectors.
 *
 * Architecture reference: docs/architecture.md sections 4, 6 and 10.
 * All rates use the real monotonic interval supplied to the collector; first
 * samples and counter rollbacks rebuild the baseline and produce NAN instead
 * of negative or fabricated spikes.
 */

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

static double ctx_now_seconds(const collectors_ctx_t *ctx) {
    if (ctx && ctx->clock_fn) return ctx->clock_fn(ctx->clock_userdata);
    return collectors_monotonic_now();
}

static int64_t collector_wall_epoch_at(const collectors_ctx_t *ctx,
                                       double mono_now) {
    if (ctx && ctx->injected_clock) {
        double delta = mono_now - ctx->injected_base_mono;
        if (!isfinite(delta) || delta < 0.0) delta = 0.0;
        return ctx->injected_base_epoch + (int64_t)delta;
    }
    time_t now = time(NULL);
    return now < 0 ? 0 : (int64_t)now;
}

/* ---------------- small I/O helpers ---------------- */

static void clear_err(char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz) n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Copy display-only text with control/bidi sanitization; never use for
 * identity fields (mount_key/service path/hash keep their original bytes). */
static void copy_display_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    util_sanitize_display(src ? src : "", dst, dst_sz);
}

/* Device/interface name allowlist: non-empty, bounded, [A-Za-z0-9._-]. */
static int valid_kernel_name(const char *name, size_t max_len) {
    if (!name || name[0] == '\0') return 0;
    size_t n = strlen(name);
    if (n >= max_len) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* Join up to four non-empty path components with '/', silently truncating. */
static void path_join(char *dst, size_t dst_sz, const char *a, const char *b,
                      const char *c, const char *d) {
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    size_t pos = 0;
    const char *parts[4] = {a, b, c, d};
    for (int i = 0; i < 4; i++) {
        if (!parts[i] || parts[i][0] == '\0') continue;
        if (pos > 0 && pos + 1 < dst_sz) dst[pos++] = '/';
        size_t len = strlen(parts[i]);
        if (pos + len >= dst_sz) len = dst_sz - 1 - pos;
        memcpy(dst + pos, parts[i], len);
        pos += len;
    }
    dst[pos] = '\0';
}

static FILE *open_read_stream_cloexec(const char *path) {
    if (!path) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    FILE *fp = fdopen(fd, "r");
    if (!fp) close(fd);
    return fp;
}

static int read_file(const char *path, char *buf, size_t bufsz) {
    if (!path || !buf || bufsz == 0) return -1;
    FILE *fp = open_read_stream_cloexec(path);
    if (!fp) return -1;
    size_t total = fread(buf, 1, bufsz - 1, fp);
    int failed = ferror(fp);
    fclose(fp);
    if (failed) return -1;
    buf[total] = '\0';
    return (int)total;
}

/*
 * Strict unsigned decimal token parser: rejects signs, hex, suffixes and
 * overflow. parse_u64_token() skips leading spaces/tabs and returns a pointer
 * just past the digits. All counter parsers go through this so a negative
 * token like "-1" can never wrap to ULLONG_MAX and cause a spike.
 */
static int parse_u64_token(const char *p, const char **endp,
                           unsigned long long *out) {
    if (!p || !out) return -1;
    while (*p == ' ' || *p == '\t') p++;
    if (!isdigit((unsigned char)*p)) return -1;
    unsigned long long v = 0;
    const char *q = p;
    while (isdigit((unsigned char)*q)) {
        unsigned int d = (unsigned int)(*q - '0');
        if (v > (ULLONG_MAX - d) / 10ULL) return -1;
        v = v * 10ULL + d;
        q++;
    }
    if (endp) *endp = q;
    *out = v;
    return 0;
}

static int trailing_is_space(const char *p) {
    if (!p) return 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return *p == '\0';
}

/* Parse "<prefix><unsigned decimal>" with only trailing whitespace allowed. */
static int parse_u64_field(const char *line, const char *key_prefix,
                           unsigned long long *out) {
    if (!line || !key_prefix || !out) return -1;
    size_t klen = strlen(key_prefix);
    if (strncmp(line, key_prefix, klen) != 0) return -1;
    const char *end = NULL;
    unsigned long long v = 0;
    if (parse_u64_token(line + klen, &end, &v) != 0) return -1;
    if (!trailing_is_space(end)) return -1;
    *out = v;
    return 0;
}

/* /proc/meminfo style: numeric value followed by optional "kB" unit. */
static int parse_u64_meminfo_field(const char *line, const char *key_prefix,
                                   unsigned long long *out) {
    if (!line || !key_prefix || !out) return -1;
    size_t klen = strlen(key_prefix);
    if (strncmp(line, key_prefix, klen) != 0) return -1;
    const char *end = NULL;
    unsigned long long v = 0;
    if (parse_u64_token(line + klen, &end, &v) != 0) return -1;
    while (*end == ' ' || *end == '\t') end++;
    if (tolower((unsigned char)end[0]) == 'k' &&
        tolower((unsigned char)end[1]) == 'b') {
        end += 2;
    }
    if (!trailing_is_space(end)) return -1;
    *out = v;
    return 0;
}

double collectors_monotonic_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void collectors_paths_default(collectors_paths_t *paths) {
    if (!paths) return;
    memset(paths, 0, sizeof(*paths));
    copy_str(paths->proc_stat, sizeof(paths->proc_stat), "/proc/stat");
    copy_str(paths->proc_meminfo, sizeof(paths->proc_meminfo), "/proc/meminfo");
    copy_str(paths->proc_net_dev, sizeof(paths->proc_net_dev), "/proc/net/dev");
    copy_str(paths->proc_diskstats, sizeof(paths->proc_diskstats), "/proc/diskstats");
    copy_str(paths->proc_loadavg, sizeof(paths->proc_loadavg), "/proc/loadavg");
    copy_str(paths->proc_mounts, sizeof(paths->proc_mounts), "/proc/mounts");
    copy_str(paths->sys_block_root, sizeof(paths->sys_block_root), "/sys/class/block");
    copy_str(paths->cgroup_root, sizeof(paths->cgroup_root), "/sys/fs/cgroup");
    copy_str(paths->dev_root, sizeof(paths->dev_root), "/dev");
    copy_str(paths->sys_drm_root, sizeof(paths->sys_drm_root), "/sys/class/drm");
    copy_str(paths->nvidia_smi_path, sizeof(paths->nvidia_smi_path), "/usr/bin/nvidia-smi");
    copy_str(paths->mount_probe_helper, sizeof(paths->mount_probe_helper),
             "/proc/self/exe");
    /* Test-only path overrides are compiled in only for -DMTRTOOL_TEST_HOOKS
     * test builds; production binaries always use the fixed host paths.
     * Unset/empty keeps the standard host paths. */
    const char *ov = util_test_env("MTRTOOL_DEV_ROOT");
    if (ov && ov[0]) copy_str(paths->dev_root, sizeof(paths->dev_root), ov);
    ov = util_test_env("MTRTOOL_SYS_DRM_ROOT");
    if (ov && ov[0]) {
        copy_str(paths->sys_drm_root, sizeof(paths->sys_drm_root), ov);
    }
    ov = util_test_env("MTRTOOL_NVIDIA_SMI_PATH");
    if (ov && ov[0]) {
        copy_str(paths->nvidia_smi_path, sizeof(paths->nvidia_smi_path), ov);
    }
    ov = util_test_env("MTRTOOL_PROC_MOUNTS");
    if (ov && ov[0]) copy_str(paths->proc_mounts, sizeof(paths->proc_mounts), ov);
    ov = util_test_env("MTRTOOL_CGROUP_ROOT");
    if (ov && ov[0]) copy_str(paths->cgroup_root, sizeof(paths->cgroup_root), ov);
    ov = util_test_env("MTRTOOL_MOUNT_PROBE_HELPER");
    if (ov && ov[0]) {
        copy_str(paths->mount_probe_helper,
                 sizeof(paths->mount_probe_helper), ov);
    }
    ov = util_test_env("MTRTOOL_PROC_DISKSTATS");
    if (ov && ov[0]) {
        copy_str(paths->proc_diskstats, sizeof(paths->proc_diskstats), ov);
    }
    ov = util_test_env("MTRTOOL_PROC_LOADAVG");
    if (ov && ov[0]) {
        copy_str(paths->proc_loadavg, sizeof(paths->proc_loadavg), ov);
    }
    ov = util_test_env("MTRTOOL_SYS_BLOCK_ROOT");
    if (ov && ov[0]) {
        copy_str(paths->sys_block_root, sizeof(paths->sys_block_root), ov);
    }
}

/* ---------------- CPU ---------------- */

static int parse_proc_stat_line(const char *line, unsigned long long out[8]) {
    if (!line || strncmp(line, "cpu ", 4) != 0) return -1;
    const char *p = line + 4;
    unsigned long long vals[8] = {0};
    int count = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '\n' || *p == '\r') break;
        unsigned long long v = 0;
        const char *end = NULL;
        if (parse_u64_token(p, &end, &v) != 0) return -1;
        if (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' &&
            *end != '\r') {
            return -1;
        }
        if (count < 8) vals[count] = v;
        count++;
        if (count > 16) return -1;
        p = end;
    }
    if (count < 4) return -1;
    memcpy(out, vals, sizeof(vals));
    return 0;
}

static void sample_cpu(collectors_ctx_t *ctx, double now, metrics_snapshot_t *snap) {
    char *line = NULL;
    size_t cap = 0;
    FILE *fp = open_read_stream_cloexec(ctx->paths.proc_stat);
    if (!fp) {
        ctx->cpu_has_baseline = 0;
        snap->cpu_util_pct = NAN;
        return;
    }
    unsigned long long cur[8];
    ssize_t nread = getline(&line, &cap, fp);
    int ok = nread > 0 && (size_t)nread <= COLLECTORS_PROC_LINE_MAX &&
             memchr(line, '\0', (size_t)nread) == NULL &&
             parse_proc_stat_line(line, cur) == 0;
    free(line);
    fclose(fp);
    if (!ok) {
        ctx->cpu_has_baseline = 0;
        snap->cpu_util_pct = NAN;
        return;
    }
    if (!ctx->cpu_has_baseline) {
        memcpy(ctx->cpu_counters, cur, sizeof(cur));
        ctx->cpu_last_time = now;
        ctx->cpu_has_baseline = 1;
        snap->cpu_util_pct = NAN;
        return;
    }
    double dt = now - ctx->cpu_last_time;
    int rollback = (dt <= 0.0);
    for (int i = 0; i < 8 && !rollback; i++) {
        if (cur[i] < ctx->cpu_counters[i]) rollback = 1;
    }
    if (rollback) {
        memcpy(ctx->cpu_counters, cur, sizeof(cur));
        ctx->cpu_last_time = now;
        snap->cpu_util_pct = NAN;
        return;
    }
    double d_total = 0.0;
    double d_idle = 0.0;
    for (int i = 0; i < 8; i++) {
        double d = (double)(cur[i] - ctx->cpu_counters[i]);
        d_total += d;
        if (i == 3 || i == 4) d_idle += d; /* idle + iowait */
    }
    memcpy(ctx->cpu_counters, cur, sizeof(cur));
    ctx->cpu_last_time = now;
    if (d_total <= 0.0) {
        snap->cpu_util_pct = NAN;
        return;
    }
    double busy = d_total - d_idle;
    if (busy < 0.0) busy = 0.0;
    double pct = busy / d_total * 100.0;
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    snap->cpu_util_pct = pct;
}

/* ---------------- memory ---------------- */

static void sample_memory(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    char buf[65536];
    if (read_file(ctx->paths.proc_meminfo, buf, sizeof(buf)) < 0) {
        snap->mem_used_mb = snap->mem_total_mb = snap->mem_util_pct = NAN;
        snap->swap_used_mb = snap->swap_total_mb = snap->swap_util_pct = NAN;
        return;
    }
    unsigned long long mem_total = 0, mem_avail = 0, swap_total = 0, swap_free = 0;
    int have_total = 0, have_avail = 0, have_swap_total = 0, have_swap_free = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (parse_u64_meminfo_field(line, "MemTotal:", &mem_total) == 0) {
            have_total = 1;
        } else if (parse_u64_meminfo_field(line, "MemAvailable:", &mem_avail) == 0) {
            have_avail = 1;
        } else if (parse_u64_meminfo_field(line, "SwapTotal:", &swap_total) == 0) {
            have_swap_total = 1;
        } else if (parse_u64_meminfo_field(line, "SwapFree:", &swap_free) == 0) {
            have_swap_free = 1;
        }
    }
    if (have_total && have_avail && mem_total > 0) {
        double total_mb = (double)mem_total / 1024.0;
        double used_mb = (double)(mem_total > mem_avail ? mem_total - mem_avail : 0) / 1024.0;
        snap->mem_total_mb = total_mb;
        snap->mem_used_mb = used_mb;
        snap->mem_util_pct = used_mb / total_mb * 100.0;
    } else {
        snap->mem_total_mb = NAN;
        snap->mem_used_mb = NAN;
        snap->mem_util_pct = NAN;
    }
    if (have_swap_total && have_swap_free) {
        double total_mb = (double)swap_total / 1024.0;
        double used_mb = (double)(swap_total > swap_free ? swap_total - swap_free : 0) / 1024.0;
        snap->swap_total_mb = total_mb;
        snap->swap_used_mb = used_mb;
        snap->swap_util_pct = total_mb > 0.0 ? used_mb / total_mb * 100.0 : NAN;
    } else {
        snap->swap_total_mb = NAN;
        snap->swap_used_mb = NAN;
        snap->swap_util_pct = NAN;
    }
}

/* ---------------- network ---------------- */

static void init_net_group(net_group_state_t *group, const char *list) {
    memset(group, 0, sizeof(*group));
    char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
    size_t count = 0;
    if (config_split_interfaces(list, tokens, CONFIG_MAX_INTERFACES, &count) != 0) {
        return;
    }
    if (count > CONFIG_MAX_INTERFACES) count = CONFIG_MAX_INTERFACES;
    group->count = count;
    for (size_t i = 0; i < count; i++) {
        copy_str(group->ifaces[i].iface, sizeof(group->ifaces[i].iface), tokens[i]);
        group->ifaces[i].has_last = 0;
        group->ifaces[i].last_tx = 0;
    }
}

static void sample_net_group(net_group_state_t *group, const int *present,
                             const unsigned long long *tx, double now,
                             double *out_mbps) {
    if (!group->has_time) {
        group->last_time = now;
        group->has_time = 1;
        for (size_t i = 0; i < group->count; i++) {
            if (!present[i] || strcmp(group->ifaces[i].iface, "lo") == 0) {
                group->ifaces[i].has_last = 0;
                continue;
            }
            group->ifaces[i].has_last = 1;
            group->ifaces[i].last_tx = tx[i];
        }
        *out_mbps = NAN;
        return;
    }
    double dt = now - group->last_time;
    if (dt <= 0.0) {
        group->last_time = now;
        for (size_t i = 0; i < group->count; i++) {
            if (present[i] && strcmp(group->ifaces[i].iface, "lo") != 0) {
                group->ifaces[i].has_last = 1;
                group->ifaces[i].last_tx = tx[i];
            } else {
                group->ifaces[i].has_last = 0;
            }
        }
        *out_mbps = NAN;
        return;
    }
    double sum_delta = 0.0;
    int any_present = 0;
    int valid = 0;
    for (size_t i = 0; i < group->count; i++) {
        net_iface_state_t *st = &group->ifaces[i];
        if (!present[i] || strcmp(st->iface, "lo") == 0) {
            st->has_last = 0;
            continue;
        }
        any_present = 1;
        if (st->has_last) {
            if (tx[i] >= st->last_tx) {
                sum_delta += (double)(tx[i] - st->last_tx);
                valid++;
            }
            st->last_tx = tx[i];
        } else {
            st->has_last = 1;
            st->last_tx = tx[i];
        }
    }
    group->last_time = now;
    if (!any_present || valid == 0) {
        *out_mbps = NAN;
        return;
    }
    *out_mbps = sum_delta * 8.0 / 1000000.0 / dt;
}

/*
 * Scan the complete /proc/net/dev file for only the configured interface
 * names (no fixed interface count cap), so interfaces that appear or sort
 * late in the file are still found.
 */
static void sample_network(collectors_ctx_t *ctx, double now, metrics_snapshot_t *snap) {
    size_t pub_count = ctx->net_public.count;
    size_t int_count = ctx->net_internal.count;
    int pub_present[CONFIG_MAX_INTERFACES] = {0};
    int int_present[CONFIG_MAX_INTERFACES] = {0};
    unsigned long long pub_tx[CONFIG_MAX_INTERFACES] = {0};
    unsigned long long int_tx[CONFIG_MAX_INTERFACES] = {0};

    FILE *fp = open_read_stream_cloexec(ctx->paths.proc_net_dev);
    if (!fp) {
        for (size_t i = 0; i < pub_count; i++) ctx->net_public.ifaces[i].has_last = 0;
        for (size_t i = 0; i < int_count; i++) ctx->net_internal.ifaces[i].has_last = 0;
        ctx->net_public.has_time = 0;
        ctx->net_internal.has_time = 0;
        snap->net_public_tx_mbps = NAN;
        snap->net_internal_tx_mbps = NAN;
        return;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, fp)) >= 0) {
        if ((size_t)nread > COLLECTORS_PROC_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        char *colon = strchr(line, ':');
        if (!colon) continue;
        char name[CONFIG_INTERFACE_NAME_MAX];
        const char *p = line;
        while (p < colon && isspace((unsigned char)*p)) p++;
        const char *name_start = p;
        while (p < colon && !isspace((unsigned char)*p)) p++;
        size_t nlen = (size_t)(p - name_start);
        if (nlen == 0 || nlen >= sizeof(name)) continue;
        memcpy(name, name_start, nlen);
        name[nlen] = '\0';
        if (!valid_kernel_name(name, sizeof(name))) continue;
        unsigned long long vals[16] = {0};
        int nvals = 0;
        int bad = 0;
        p = colon + 1;
        for (;;) {
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0' || *p == '\n' || *p == '\r') break;
            unsigned long long v = 0;
            const char *end = NULL;
            if (parse_u64_token(p, &end, &v) != 0) {
                bad = 1;
                break;
            }
            if (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' &&
                *end != '\r') {
                bad = 1;
                break;
            }
            if (nvals < 16) vals[nvals] = v;
            nvals++;
            if (nvals > 32) {
                bad = 1;
                break;
            }
            p = end;
        }
        if (bad || nvals < 9) continue;
        if (strcmp(name, "lo") == 0) continue;
        for (size_t i = 0; i < pub_count; i++) {
            if (strcmp(ctx->net_public.ifaces[i].iface, name) == 0) {
                pub_present[i] = 1;
                pub_tx[i] = vals[8];
            }
        }
        for (size_t i = 0; i < int_count; i++) {
            if (strcmp(ctx->net_internal.ifaces[i].iface, name) == 0) {
                int_present[i] = 1;
                int_tx[i] = vals[8];
            }
        }
    }
    free(line);
    fclose(fp);
    sample_net_group(&ctx->net_public, pub_present, pub_tx, now,
                     &snap->net_public_tx_mbps);
    sample_net_group(&ctx->net_internal, int_present, int_tx, now,
                     &snap->net_internal_tx_mbps);
}

/* ---------------- disk IO (/proc/diskstats) ---------------- */

static int has_prefix(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

#define FNV_OFFSET_BASIS 14695981039346656037ULL
#define FNV_PRIME 1099511628211ULL

static uint64_t fnv_byte(uint64_t h, unsigned char b) {
    h ^= (uint64_t)b;
    h *= FNV_PRIME;
    return h;
}

static uint64_t fnv_str(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h = fnv_byte(h, *p);
    }
    return h;
}

static int is_virtual_block(const char *name) {
    static const char *const prefixes[] = {
        "loop", "ram", "sr", "zram", "fd", "dm-", "md", "nbd", "rbd",
        "drbd", "bcache", "mtdblock", "zd"
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (has_prefix(name, prefixes[i])) return 1;
    }
    return 0;
}

static int looks_like_partition(const char *name) {
    size_t len = strlen(name);
    if (len == 0) return 0;
    if (has_prefix(name, "nvme")) {
        /* nvme0n1 is whole, nvme0n1p1 is a partition. */
        const char *p = strchr(name, 'p');
        if (p && p[1] != '\0') return 1;
        return 0;
    }
    if (has_prefix(name, "mmcblk")) {
        const char *p = strchr(name, 'p');
        if (p && p[1] != '\0') return 1;
        return 0;
    }
    if (has_prefix(name, "sd") || has_prefix(name, "vd") ||
        has_prefix(name, "xd") || has_prefix(name, "hd")) {
        if (len >= 3 && isdigit((unsigned char)name[len - 1])) return 1;
        return 0;
    }
    return 0;
}

static int disk_is_partition(const collectors_paths_t *paths, const char *name) {
    char path[COLLECTORS_PATH_MAX * 2];
    path_join(path, sizeof(path), paths->sys_block_root, name, "partition", NULL);
    struct stat st;
    if (stat(path, &st) == 0) return 1;
    return looks_like_partition(name);
}

/* Stacked logical block devices expose their lower devices under slaves/. */
static int disk_has_slaves(const collectors_paths_t *paths, const char *name) {
    char path[COLLECTORS_PATH_MAX * 2];
    path_join(path, sizeof(path), paths->sys_block_root, name, "slaves", NULL);
    DIR *dir = opendir(path);
    if (!dir) return 0;
    int has = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        has = 1;
        break;
    }
    closedir(dir);
    return has;
}

/*
 * Decide whether a /proc/diskstats entry is a whole physical disk:
 *   - reject known virtual/stacked prefixes, partitions and devices with slaves;
 *   - when the sysfs entry exists, require the topology "device" link and
 *     reject entries whose resolved path lives under /devices/virtual/
 *     (catches zvol zd*, loop, dm, md, etc. even without slaves links).
 *     If sysfs itself is unavailable, fall back to the name rules above.
 */
static int disk_is_physical_fresh(const collectors_paths_t *paths,
                                  const char *name, int *out_sysfs_present,
                                  struct stat *out_est) {
    if (out_sysfs_present) *out_sysfs_present = 0;
    char entry[COLLECTORS_PATH_MAX * 2];
    path_join(entry, sizeof(entry), paths->sys_block_root, name, NULL, NULL);
    struct stat est;
    int present = lstat(entry, &est) == 0;
    if (out_sysfs_present) *out_sysfs_present = present ? 1 : 0;
    if (present && out_est) *out_est = est;
    if (is_virtual_block(name)) return 0;
    if (disk_is_partition(paths, name)) return 0;
    if (disk_has_slaves(paths, name)) return 0;
    if (!present) return 1;
    char devlink[COLLECTORS_PATH_MAX * 3];
    path_join(devlink, sizeof(devlink), entry, "device", NULL, NULL);
    struct stat dst;
    if (stat(devlink, &dst) != 0) return 0;
    char resolved[PATH_MAX];
    if (realpath(entry, resolved) != NULL) {
        if (strstr(resolved, "/virtual/") != NULL) return 0;
    }
    return 1;
}

static uint64_t disk_cache_hash(const char *name, unsigned int major,
                                unsigned int minor) {
    uint64_t h = FNV_OFFSET_BASIS;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h = fnv_byte(h, *p);
    }
    h = fnv_byte(h, (unsigned char)(major >> 8));
    h = fnv_byte(h, (unsigned char)major);
    h = fnv_byte(h, (unsigned char)(minor >> 8));
    h = fnv_byte(h, (unsigned char)minor);
    return h;
}

static disk_topo_cache_entry_t *disk_cache_find(collectors_ctx_t *ctx,
                                                const char *name,
                                                unsigned int major,
                                                unsigned int minor,
                                                int *free_slot) {
    size_t mask = COLLECTORS_DISK_CACHE_SLOTS - 1;
    size_t pos = (size_t)disk_cache_hash(name, major, minor) & mask;
    *free_slot = -1;
    for (size_t n = 0; n < COLLECTORS_DISK_CACHE_SLOTS; n++) {
        disk_topo_cache_entry_t *e = &ctx->disk_cache[pos];
        if (!e->used) {
            *free_slot = (int)pos;
            return NULL;
        }
        if (e->major == major && e->minor == minor &&
            strcmp(e->name, name) == 0) {
            return e;
        }
        pos = (pos + 1) & mask;
    }
    return NULL;
}

/* Return the cached or freshly computed physical-disk verdict. */
static int disk_is_physical_cached(collectors_ctx_t *ctx, const char *name,
                                   unsigned int major, unsigned int minor,
                                   double now, int *slot_hint) {
    int free_slot = -1;
    disk_topo_cache_entry_t *e =
        disk_cache_find(ctx, name, major, minor, &free_slot);
    if (e) {
        *slot_hint = e->slot_hint;
        if (e->name_only) return e->physical;
        char entry[COLLECTORS_PATH_MAX * 2];
        path_join(entry, sizeof(entry), ctx->paths.sys_block_root, name, NULL,
                  NULL);
        struct stat est;
        int present = lstat(entry, &est) == 0;
        int same_identity =
            present == e->sysfs_present &&
            (!present || (est.st_dev == e->sys_dev &&
                          est.st_ino == e->sys_ino &&
                          est.st_mtim.tv_sec == e->sys_mtime_sec &&
                          est.st_mtim.tv_nsec == e->sys_mtime_nsec &&
                          est.st_ctim.tv_sec == e->sys_ctime_sec &&
                          est.st_ctim.tv_nsec == e->sys_ctime_nsec));
        int fresh_time = isfinite(now) && isfinite(e->verified_time) &&
                         now >= e->verified_time &&
                         now - e->verified_time < COLLECTORS_DISK_TOPO_TTL_S;
        if (same_identity && fresh_time) return e->physical;
    }
    int physical = 0;
    int name_only = 0;
    int sysfs_present = 0;
    struct stat est;
    memset(&est, 0, sizeof(est));
    if (is_virtual_block(name)) {
        physical = 0;
        name_only = 1;
    } else if (looks_like_partition(name)) {
        physical = 0;
        name_only = 1;
    } else {
        physical = disk_is_physical_fresh(&ctx->paths, name, &sysfs_present,
                                          &est);
    }
    if (!e && free_slot >= 0) {
        e = &ctx->disk_cache[free_slot];
        memset(e, 0, sizeof(*e));
        e->used = 1;
        copy_str(e->name, sizeof(e->name), name);
        e->major = major;
        e->minor = minor;
        e->slot_hint = -1;
    }
    if (e) {
        e->physical = physical;
        e->name_only = name_only;
        e->sysfs_present = sysfs_present;
        e->sys_dev = est.st_dev;
        e->sys_ino = est.st_ino;
        e->sys_mtime_sec = (int64_t)est.st_mtim.tv_sec;
        e->sys_mtime_nsec = (int64_t)est.st_mtim.tv_nsec;
        e->sys_ctime_sec = (int64_t)est.st_ctim.tv_sec;
        e->sys_ctime_nsec = (int64_t)est.st_ctim.tv_nsec;
        e->verified_time = now;
        *slot_hint = e->slot_hint;
    }
    return physical;
}

/*
 * Parse one /proc/diskstats line with strict unsigned decimal tokens.
 * vals[0..6] = reads, sectors_read, ms_reading, writes, sectors_written,
 * ms_writing, ms_io (fields 4, 6, 7, 8, 10, 11, 13).
 */
static int parse_diskstats_line(const char *line, char *name, size_t name_sz,
                                unsigned long long vals[7],
                                unsigned int *out_major,
                                unsigned int *out_minor) {
    const char *p = line;
    const char *end = NULL;
    unsigned long long major = 0, minor = 0;
    if (parse_u64_token(p, &end, &major) != 0) return -1;
    if (*end != ' ' && *end != '\t') return -1;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    if (parse_u64_token(p, &end, &minor) != 0) return -1;
    if (*end != ' ' && *end != '\t') return -1;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    size_t nlen = 0;
    int name_overflow = 0;
    while (*p != '\0' && !isspace((unsigned char)*p)) {
        if (nlen + 1 < name_sz) {
            name[nlen++] = *p;
        } else {
            name_overflow = 1;
        }
        p++;
    }
    name[nlen] = '\0';
    if (nlen == 0 || name_overflow) return -1;
    if (!valid_kernel_name(name, name_sz)) return -1;
    unsigned long long t[11] = {0};
    int count = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '\n' || *p == '\r') break;
        unsigned long long v = 0;
        if (parse_u64_token(p, &end, &v) != 0) return -1;
        if (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' &&
            *end != '\r') {
            return -1;
        }
        if (count < 11) t[count] = v;
        count++;
        if (count > 64) return -1;
        p = end;
    }
    if (count < 10) return -1;
    if (out_major) *out_major = (unsigned int)major;
    if (out_minor) *out_minor = (unsigned int)minor;
    vals[0] = t[0];
    vals[1] = t[2];
    vals[2] = t[3];
    vals[3] = t[4];
    vals[4] = t[6];
    vals[5] = t[7];
    vals[6] = t[9];
    return 0;
}

static void sample_disk_io(collectors_ctx_t *ctx, metrics_snapshot_t *snap,
                           int64_t wall_epoch) {
    /* Timestamp close to the actual /proc/diskstats read; injected clock in tests. */
    double sample_time = ctx_now_seconds(ctx);
    FILE *fp = open_read_stream_cloexec(ctx->paths.proc_diskstats);
    if (!fp) {
        for (int i = 0; i < COLLECTORS_MAX_DISK_STATES; i++) {
            ctx->disks[i].active = 0;
        }
        snap->disk_io_count = 0;
        snap->disk_read_kbps = snap->disk_write_kbps = NAN;
        snap->io_await_ms = snap->io_svctm_ms = snap->io_busy_pct = NAN;
        return;
    }
    int seen[COLLECTORS_MAX_DISK_STATES] = {0};
    snap->disk_io_count = 0;
    double sum_read = 0.0, sum_write = 0.0;
    double sum_ms = 0.0, sum_ms_io = 0.0, sum_ios = 0.0;
    double max_busy = NAN;
    int have_busy = 0;
    int have_agg_valid = 0;

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, fp)) >= 0) {
        if ((size_t)nread > COLLECTORS_PROC_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        char name[32];
        unsigned long long vals[7];
        unsigned int major = 0, minor = 0;
        if (parse_diskstats_line(line, name, sizeof(name), vals, &major,
                                 &minor) != 0) {
            continue;
        }
        int slot_hint = -1;
        if (!disk_is_physical_cached(ctx, name, major, minor, sample_time,
                                     &slot_hint)) {
            continue;
        }

        unsigned long long r = vals[0], sr = vals[1], msr = vals[2];
        unsigned long long w = vals[3], sw = vals[4], msw = vals[5];
        unsigned long long msio = vals[6];

        int slot = -1;
        if (slot_hint >= 0 && slot_hint < COLLECTORS_MAX_DISK_STATES &&
            ctx->disks[slot_hint].active &&
            strcmp(ctx->disks[slot_hint].name, name) == 0) {
            slot = slot_hint;
        }
        if (slot < 0) {
            for (int i = 0; i < COLLECTORS_MAX_DISK_STATES; i++) {
                if (ctx->disks[i].active &&
                    strcmp(ctx->disks[i].name, name) == 0) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot < 0) {
            for (int i = 0; i < COLLECTORS_MAX_DISK_STATES; i++) {
                if (!ctx->disks[i].active) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot < 0) continue;
        disk_state_t *st = &ctx->disks[slot];
        if (!st->active || strcmp(st->name, name) != 0 ||
            st->major != major || st->minor != minor) {
            memset(st, 0, sizeof(*st));
            st->active = 1;
            copy_str(st->name, sizeof(st->name), name);
            st->major = major;
            st->minor = minor;
        }
        {
            int free_slot = -1;
            disk_topo_cache_entry_t *ce =
                disk_cache_find(ctx, name, major, minor, &free_slot);
            if (ce) ce->slot_hint = slot;
        }
        seen[slot] = 1;

        metrics_disk_io_t dio;
        memset(&dio, 0, sizeof(dio));
        copy_str(dio.name, sizeof(dio.name), name);
        dio.read_kbps = dio.write_kbps = NAN;
        dio.await_ms = dio.svctm_ms = dio.busy_pct = NAN;

        if (!st->has_baseline) {
            st->has_baseline = 1;
            st->last_time = sample_time;
            st->reads = r;
            st->sectors_read = sr;
            st->ms_reading = msr;
            st->writes = w;
            st->sectors_written = sw;
            st->ms_writing = msw;
            st->ms_io = msio;
        } else {
            double dt = sample_time - st->last_time;
            int rollback = (dt <= 0.0 ||
                            r < st->reads || sr < st->sectors_read ||
                            msr < st->ms_reading ||
                            w < st->writes || sw < st->sectors_written ||
                            msw < st->ms_writing || msio < st->ms_io);
            if (rollback) {
                st->has_baseline = 1;
                st->last_time = sample_time;
                st->reads = r;
                st->sectors_read = sr;
                st->ms_reading = msr;
                st->writes = w;
                st->sectors_written = sw;
                st->ms_writing = msw;
                st->ms_io = msio;
            } else {
                double d_sr = (double)(sr - st->sectors_read);
                double d_sw = (double)(sw - st->sectors_written);
                double d_msr = (double)(msr - st->ms_reading);
                double d_msw = (double)(msw - st->ms_writing);
                double d_msio = (double)(msio - st->ms_io);
                /* Convert each delta to double before adding: adding the two
                 * unsigned deltas first can wrap past ULLONG_MAX and make the
                 * await/svctm denominator wrong or zero. */
                double d_ios = (double)(r - st->reads) +
                               (double)(w - st->writes);
                dio.read_kbps = d_sr * 512.0 / 1024.0 / dt;
                dio.write_kbps = d_sw * 512.0 / 1024.0 / dt;
                if (d_ios > 0.0) {
                    dio.await_ms = (d_msr + d_msw) / d_ios;
                    dio.svctm_ms = d_msio / d_ios;
                }
                double busy = d_msio / (dt * 1000.0) * 100.0;
                if (!isfinite(busy) || busy < 0.0) busy = 0.0;
                if (busy > 100.0) busy = 100.0;
                dio.busy_pct = busy;

                st->last_time = sample_time;
                st->reads = r;
                st->sectors_read = sr;
                st->ms_reading = msr;
                st->writes = w;
                st->sectors_written = sw;
                st->ms_writing = msw;
                st->ms_io = msio;

                sum_read += dio.read_kbps;
                sum_write += dio.write_kbps;
                sum_ms += d_msr + d_msw;
                sum_ms_io += d_msio;
                sum_ios += d_ios;
                if (!have_busy || dio.busy_pct > max_busy) {
                    max_busy = dio.busy_pct;
                    have_busy = 1;
                }
                have_agg_valid = 1;
            }
        }
        st->last_io = dio;
        st->has_last_io = 1;
        st->last_io_time = sample_time;
        st->last_io_wall_epoch = wall_epoch;
        if (snap->disk_io_count < METRICS_MAX_DISKS) {
            snap->disks[snap->disk_io_count++] = dio;
        }
    }
    free(line);
    fclose(fp);

    for (int i = 0; i < COLLECTORS_MAX_DISK_STATES; i++) {
        if (ctx->disks[i].active && !seen[i]) {
            memset(&ctx->disks[i], 0, sizeof(ctx->disks[i]));
        }
    }

    if (have_agg_valid) {
        snap->disk_read_kbps = sum_read;
        snap->disk_write_kbps = sum_write;
        snap->io_await_ms = sum_ios > 0.0 ? sum_ms / sum_ios : NAN;
        snap->io_svctm_ms = sum_ios > 0.0 ? sum_ms_io / sum_ios : NAN;
        /* Host-wide busy is the busiest physical disk's busy% (0..100). */
        snap->io_busy_pct = have_busy ? max_busy : NAN;
    } else {
        snap->disk_read_kbps = snap->disk_write_kbps = NAN;
        snap->io_await_ms = snap->io_svctm_ms = snap->io_busy_pct = NAN;
    }
}

/* ---------------- disk usage (statvfs) ---------------- */

/*
 * Allowlist of local block-backed filesystems. Network/remote/cluster/FUSE
 * types (nfs*, cifs/smb*, sshfs, fuse.*, ceph, glusterfs, 9p, afs, davfs, ...)
 * and pseudo filesystems are excluded BEFORE any stat()/statvfs() call so a
 * hung remote mount can never block the collector/TUI thread.
 */
static int is_local_fstype(const char *fs) {
    static const char *const allowed[] = {
        "ext2", "ext3", "ext4", "xfs", "btrfs", "vfat", "fat", "msdos",
        "exfat", "ntfs", "ntfs3", "f2fs", "jfs", "reiserfs", "reiser4",
        "nilfs2", "minix", "ufs", "hfs", "hfsplus", "iso9660", "udf",
        "squashfs", "erofs", "zfs"
    };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        if (strcmp(fs, allowed[i]) == 0) return 1;
    }
    return 0;
}

static int unescape_mount(const char *src, char *dst, size_t dstsz) {
    if (!src || !dst || dstsz == 0) return -1;
    size_t o = 0;
    for (size_t i = 0; src[i] != '\0';) {
        unsigned char c;
        if (src[i] == '\\' && src[i + 1] >= '0' && src[i + 1] <= '7' &&
            src[i + 2] >= '0' && src[i + 2] <= '7' &&
            src[i + 3] >= '0' && src[i + 3] <= '7') {
            int val = (src[i + 1] - '0') * 64 + (src[i + 2] - '0') * 8 +
                      (src[i + 3] - '0');
            if (val == 0) {
                dst[0] = '\0';
                return -1;
            }
            c = (unsigned char)val;
            i += 4;
        } else {
            c = (unsigned char)src[i++];
        }
        if (o + 1 >= dstsz) {
            dst[0] = '\0';
            return -1; /* overflow: never probe a truncated prefix */
        }
        dst[o++] = (char)c;
    }
    dst[o] = '\0';
    return 0;
}

static int split_mount_line(const char *line, char *dev, size_t devsz,
                            char *mnt, size_t mntsz, char *fs, size_t fssz) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    size_t n = 0;
    int overflow = 0;
    while (*p != '\0' && *p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') {
        if (n + 1 < devsz) dev[n++] = *p;
        else overflow = 1;
        p++;
    }
    dev[n] = '\0';
    if (n == 0 || overflow) return -1;
    while (*p == ' ' || *p == '\t') p++;
    n = 0;
    overflow = 0;
    while (*p != '\0' && *p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') {
        if (n + 1 < mntsz) mnt[n++] = *p;
        else overflow = 1;
        p++;
    }
    mnt[n] = '\0';
    if (n == 0 || overflow) return -1;
    while (*p == ' ' || *p == '\t') p++;
    n = 0;
    overflow = 0;
    while (*p != '\0' && *p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') {
        if (n + 1 < fssz) fs[n++] = *p;
        else overflow = 1;
        p++;
    }
    fs[n] = '\0';
    if (n == 0 || overflow) return -1;
    return 0;
}

void collectors_disk_usage_math(unsigned long long blocks,
                                unsigned long long bfree,
                                unsigned long long bavail,
                                unsigned long long frsize,
                                double *total_bytes, double *used_bytes,
                                double *avail_bytes, double *use_pct) {
    double total = (double)blocks * (double)frsize;
    double free_b = (double)bfree * (double)frsize;
    double avail = (double)bavail * (double)frsize;
    double used = total > free_b ? total - free_b : 0.0;
    double denom = used + avail;
    if (total_bytes) *total_bytes = total;
    if (used_bytes) *used_bytes = used;
    if (avail_bytes) *avail_bytes = avail;
    if (use_pct) *use_pct = denom > 0.0 ? used / denom * 100.0 : NAN;
}

/*
 * Validate that the statfs magic actually resolved at the probed path matches
 * the filesystem type recorded in /proc/mounts. This rejects an overmounted
 * NFS/FUSE (or any other) filesystem hiding behind a stale local ext4 record.
 */
static int fstype_magic_ok(const char *fs, unsigned long magic) {
    if (strcmp(fs, "ext2") == 0 || strcmp(fs, "ext3") == 0 ||
        strcmp(fs, "ext4") == 0) {
        return magic == 0xEF53UL;
    }
    if (strcmp(fs, "xfs") == 0) return magic == 0x58465342UL;
    if (strcmp(fs, "btrfs") == 0) return magic == 0x9123683EUL;
    if (strcmp(fs, "vfat") == 0 || strcmp(fs, "fat") == 0 ||
        strcmp(fs, "msdos") == 0) {
        return magic == 0x4d44UL;
    }
    if (strcmp(fs, "exfat") == 0) return magic == 0x2011BAB0UL;
    if (strcmp(fs, "ntfs") == 0 || strcmp(fs, "ntfs3") == 0) {
        return magic == 0x5346544eUL;
    }
    if (strcmp(fs, "f2fs") == 0) return magic == 0xF2F52010UL;
    if (strcmp(fs, "jfs") == 0) return magic == 0x3153464aUL;
    if (strcmp(fs, "reiserfs") == 0 || strcmp(fs, "reiser4") == 0) {
        return magic == 0x52654973UL || magic == 0x52654974UL ||
               magic == 0x52654975UL;
    }
    if (strcmp(fs, "nilfs2") == 0) return magic == 0x3434UL;
    if (strcmp(fs, "minix") == 0) {
        return magic == 0x137FUL || magic == 0x138FUL ||
               magic == 0x2468UL || magic == 0x2478UL ||
               magic == 0x4d5aUL;
    }
    if (strcmp(fs, "ufs") == 0) return magic == 0x00011954UL;
    if (strcmp(fs, "hfs") == 0) return magic == 0x4244UL;
    if (strcmp(fs, "hfsplus") == 0) return magic == 0x482bUL;
    if (strcmp(fs, "iso9660") == 0) return magic == 0x9660UL;
    if (strcmp(fs, "udf") == 0) return magic == 0x15013346UL;
    if (strcmp(fs, "squashfs") == 0) return magic == 0x73717368UL;
    if (strcmp(fs, "erofs") == 0) return magic == 0xE0F5E1E2UL;
    if (strcmp(fs, "zfs") == 0) return magic == 0x2FC12FC1UL;
    return 0;
}

static int make_nonblocking_pipe(int fds[2]) {
    if (!fds) return -1;
    if (pipe(fds) != 0) return -1;
    int flags = fcntl(fds[0], F_GETFL, 0);
    if (flags < 0 || fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fds[0]);
        close(fds[1]);
        fds[0] = fds[1] = -1;
        return -1;
    }
    int fdflags = fcntl(fds[0], F_GETFD, 0);
    int fdflags1 = fcntl(fds[1], F_GETFD, 0);
    if (fdflags < 0 || fdflags1 < 0 ||
        fcntl(fds[0], F_SETFD, fdflags | FD_CLOEXEC) < 0 ||
        fcntl(fds[1], F_SETFD, fdflags1 | FD_CLOEXEC) < 0) {
        close(fds[0]);
        close(fds[1]);
        fds[0] = fds[1] = -1;
        return -1;
    }
    return 0;
}

int collectors_mount_probe_helper_main(int argc, char **argv) {
    if (argc < 5 || strcmp(argv[1], "--mount-probe-helper") != 0) return 2;
    const char *path = argv[2];
    const char *fstype = argv[3];
    /* Open the mount path once; identity, capacity and fs magic all come
     * from the same open file description (fstat/fstatvfs/fstatfs), so a
     * concurrent unmount/overmount race cannot mix objects. */
    int dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) dfd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return 1;
    struct stat st;
    struct statvfs vfs;
    struct statfs sfs;
    int ok = fstat(dfd, &st) == 0 && fstatvfs(dfd, &vfs) == 0 &&
             fstatfs(dfd, &sfs) == 0;
    close(dfd);
    if (!ok) return 1;
    if (!fstype_magic_ok(fstype, (unsigned long)sfs.f_type)) {
        fputs("REJECT\n", stdout);
        fflush(stdout);
        return 1;
    }
    unsigned long long frsize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
    if (frsize == 0 || vfs.f_blocks == 0) {
        fputs("REJECT\n", stdout);
        fflush(stdout);
        return 1;
    }
    printf("OK %llu %llu %llu %llu %llu\n", (unsigned long long)st.st_dev,
           (unsigned long long)vfs.f_blocks,
           (unsigned long long)vfs.f_bfree,
           (unsigned long long)vfs.f_bavail, frsize);
    fflush(stdout);
    return 0;
}

static void mount_probe_state_clear_candidate(mount_probe_candidate_t *c) {
    if (c->mount_key) free(c->mount_key);
    memset(c, 0, sizeof(*c));
}

static void mount_probe_state_clear_candidates(mount_probe_state_t *mp) {
    if (!mp) return;
    for (size_t i = 0; i < mp->candidate_count; i++) {
        mount_probe_state_clear_candidate(&mp->candidates[i]);
    }
    mp->candidate_count = 0;
}

static void mount_probe_state_clear_slot(mount_probe_slot_t *slot) {
    memset(slot, 0, sizeof(*slot));
    slot->fd = -1;
}

static void mount_probe_state_close_fd(mount_probe_slot_t *slot) {
    if (slot->fd >= 0) {
        close(slot->fd);
        slot->fd = -1;
    }
    slot->eof = 1;
}

static void mount_probe_state_kill_slot(mount_probe_slot_t *slot, int sig,
                                        double real_now) {
    (void)real_now;
    if (slot->pid <= 0) return;
    if (sig == SIGTERM) {
        if (!slot->term_sent) {
            kill(slot->pid, SIGTERM);
            slot->term_sent = 1;
        }
    } else {
        if (!slot->kill_sent) {
            kill(slot->pid, SIGKILL);
            slot->kill_sent = 1;
            slot->kill_reap_polls = 0;
        }
    }
    mount_probe_state_close_fd(slot);
}

static mount_probe_state_t *mount_probe_state_create(void) {
    mount_probe_state_t *mp =
        (mount_probe_state_t *)calloc(1, sizeof(*mp));
    if (!mp) return NULL;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mp->slots[i].fd = -1;
    }
    return mp;
}

static void mount_probe_state_free(mount_probe_state_t *mp) {
    if (!mp) return;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mount_probe_slot_t *slot = &mp->slots[i];
        if (slot->pid > 0) {
            kill(slot->pid, SIGKILL);
            int status = 0;
            (void)waitpid(slot->pid, &status, WNOHANG);
        }
        if (slot->fd >= 0) close(slot->fd);
    }
    mount_probe_state_clear_candidates(mp);
    free(mp);
}

/*
 * Reset/r: invalidate published values and send SIGTERM to in-flight helpers
 * without waiting; active slots stay occupied until the child is reaped so a
 * stuck mount never accumulates helpers. Busy loops waiting on next due will
 * later SIGKILL if timeout expires.
 */
static void mount_probe_state_reset(collectors_ctx_t *ctx,
                                    mount_probe_state_t *mp) {
    if (!mp) return;
    mp->publish_dirty = 1;
    double real_now = collectors_monotonic_now();
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mount_probe_slot_t *slot = &mp->slots[i];
        if (slot->present && slot->pid > 0) {
            mount_probe_state_kill_slot(slot, SIGTERM, real_now);
            slot->canceled = 1;
            slot->stale = 1;
            slot->have_result = 0;
            slot->publish_pending = 1;
            slot->result_time = real_now;
            slot->result_wall_epoch =
                collector_wall_epoch_at(ctx, real_now);
            int status = 0;
            pid_t r = waitpid(slot->pid, &status, WNOHANG);
            if (r == slot->pid || (r < 0 && errno == ECHILD)) {
                slot->pid = 0;
            }
        } else {
            mount_probe_state_clear_slot(slot);
        }
    }
    mount_probe_state_clear_candidates(mp);
    mp->generation++;
}

static void mount_probe_state_cancel_active(mount_probe_state_t *mp) {
    if (!mp) return;
    mp->publish_dirty = 1;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mount_probe_slot_t *slot = &mp->slots[i];
        if (!slot->present || slot->pid <= 0) continue;
        mount_probe_state_kill_slot(slot, SIGKILL, collectors_monotonic_now());
        slot->canceled = 1;
        slot->timed_out = 1;
        int status = 0;
        pid_t r = waitpid(slot->pid, &status, WNOHANG);
        if (r == slot->pid || (r < 0 && errno == ECHILD)) slot->pid = 0;
    }
}

/* Parse a helper reply; the caller guarantees buf[len] == '\0'. */
static int parse_helper_ok(const char *buf, size_t len,
                           unsigned long long *dev,
                           unsigned long long *blocks,
                           unsigned long long *bfree,
                           unsigned long long *bavail,
                           unsigned long long *frsize) {
    if (!buf || len == 0 || buf[len] != '\0') return 0;
    const char *p = buf;
    if (strncmp(p, "OK", 2) != 0 || (p[2] != ' ' && p[2] != '\t')) return 0;
    p += 2;
    unsigned long long vals[5];
    for (int i = 0; i < 5; i++) {
        while (*p == ' ' || *p == '\t') p++;
        const char *end = NULL;
        if (parse_u64_token(p, &end, &vals[i]) != 0) return 0;
        if (end == p) return 0;
        p = end;
    }
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '\0') return 0;
    *dev = vals[0];
    *blocks = vals[1];
    *bfree = vals[2];
    *bavail = vals[3];
    *frsize = vals[4];
    return 1;
}

static int mount_probe_start_helper(collectors_ctx_t *ctx,
                                    mount_probe_slot_t *slot) {
    int pipefd[2];
    if (make_nonblocking_pipe(pipefd) != 0) return -1;
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        if (util_child_arm_parent_death(parent_pid) != 0) _exit(127);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        close(pipefd[0]);
        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pipefd[1]);
        util_close_fds_from(3);
        const char *helper = ctx->paths.mount_probe_helper;
        if (!helper || helper[0] == '\0') helper = "/proc/self/exe";
        execl(helper, helper, "--mount-probe-helper", slot->mount_key,
              slot->fstype, slot->device, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    slot->pid = pid;
    slot->fd = pipefd[0];
    slot->eof = 0;
    slot->overflow = 0;
    slot->term_sent = 0;
    slot->kill_sent = 0;
    slot->kill_reap_polls = 0;
    slot->timed_out = 0;
    slot->canceled = 0;
    slot->len = 0;
    memset(slot->buf, 0, sizeof(slot->buf));
    slot->start_real = collectors_monotonic_now();
    return 0;
}

static void mount_probe_slot_mark_failed(mount_probe_slot_t *slot,
                                         double timestamp,
                                         int64_t wall_epoch) {
    slot->stale = 1;
    slot->have_result = 0;
    slot->publish_pending = 1;
    slot->result_time = timestamp;
    slot->result_wall_epoch = wall_epoch;
}

static void mount_probe_poll_slot(mount_probe_slot_t *slot, double real_now,
                                  double sample_now, int64_t wall_now) {
    if (!slot->present || slot->pid <= 0) return;
    if (slot->fd >= 0) {
        char chunk[512];
        int reads = 0;
        while (slot->fd >= 0 && reads < 4) {
            ssize_t r = read(slot->fd, chunk, sizeof(chunk));
            if (r > 0) {
                for (ssize_t i = 0; i < r; i++) {
                    if (slot->len + 1 < sizeof(slot->buf)) {
                        slot->buf[slot->len++] = chunk[i];
                    } else {
                        slot->overflow = 1;
                    }
                }
                slot->buf[slot->len] = '\0';
                reads++;
                continue;
            }
            if (r == 0) {
                close(slot->fd);
                slot->fd = -1;
                slot->eof = 1;
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close(slot->fd);
            slot->fd = -1;
            slot->eof = 1;
            slot->overflow = 1;
            break;
        }
    }
    if (!slot->kill_sent &&
        real_now - slot->start_real >= MOUNT_PROBE_TIMEOUT_S) {
        mount_probe_state_kill_slot(slot, SIGKILL, real_now);
        slot->timed_out = 1;
        mount_probe_slot_mark_failed(slot, sample_now, wall_now);
    }
    if (slot->fd < 0) {
        int status = 0;
        pid_t r = waitpid(slot->pid, &status, WNOHANG);
        if (r == 0) {
            if (slot->kill_sent && slot->kill_reap_polls < 1000) {
                slot->kill_reap_polls++;
            }
            return;
        }
        if (r < 0 && errno == EINTR) return;
        pid_t old_pid = slot->pid;
        slot->pid = 0;
        if (r != old_pid) {
            mount_probe_slot_mark_failed(slot, sample_now, wall_now);
            return;
        }
        if (!slot->canceled && !slot->timed_out && !slot->overflow &&
            slot->eof && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            unsigned long long dev = 0, blocks = 0, bfree = 0, bavail = 0,
                               frsize = 0;
            slot->buf[slot->len] = '\0';
            if (parse_helper_ok(slot->buf, slot->len, &dev, &blocks, &bfree,
                                &bavail, &frsize) &&
                frsize > 0 && blocks > 0) {
                double total = 0.0, used = 0.0, avail = 0.0, pct = NAN;
                collectors_disk_usage_math(blocks, bfree, bavail, frsize,
                                           &total, &used, &avail, &pct);
                slot->dev = dev;
                slot->res_total = total;
                slot->res_used = used;
                slot->res_avail = avail;
                slot->res_pct = pct;
                slot->have_result = 1;
                slot->stale = 0;
                slot->publish_pending = 1;
                slot->result_time = sample_now;
                slot->result_wall_epoch = wall_now;
                return;
            }
        }
        mount_probe_slot_mark_failed(slot, sample_now, wall_now);
    }
}

static void mount_probe_poll_slots(collectors_ctx_t *ctx, double sample_now) {
    if (!ctx || !ctx->mount_probe) return;
    double real_now = collectors_monotonic_now();
    int64_t wall_now = collector_wall_epoch_at(ctx, sample_now);
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mount_probe_poll_slot(&ctx->mount_probe->slots[i], real_now,
                              sample_now, wall_now);
    }
}

static size_t mount_probe_slot_index(const mount_probe_state_t *mp,
                                     const char *key) {
    for (size_t i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        if (mp->slots[i].present &&
            strcmp(mp->slots[i].mount_key, key) == 0) {
            return i;
        }
    }
    return (size_t)-1;
}

static size_t mount_probe_parse_candidates(const char *proc_mounts,
                                           mount_probe_state_t *mp) {
    if (!mp) return 0;
    mount_probe_state_clear_candidates(mp);
    FILE *fp = open_read_stream_cloexec(proc_mounts);
    if (!fp) return 0;
    char *line = NULL;
    size_t line_cap = 0;
    size_t count = 0;
    ssize_t nread;
    while (count < MOUNT_PROBE_MAX_CANDIDATES &&
           (nread = getline(&line, &line_cap, fp)) >= 0) {
        if ((size_t)nread > COLLECTORS_MOUNTS_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        char dev_raw[PATH_MAX], mnt_raw[PATH_MAX * 4], fstype[64];
        if (split_mount_line(line, dev_raw, sizeof(dev_raw), mnt_raw,
                             sizeof(mnt_raw), fstype, sizeof(fstype)) != 0) {
            continue;
        }
        if (!is_local_fstype(fstype)) continue;
        char full_device[512];
        char full_mount[PATH_MAX];
        if (unescape_mount(dev_raw, full_device, sizeof(full_device)) != 0) {
            continue;
        }
        if (unescape_mount(mnt_raw, full_mount, sizeof(full_mount)) != 0) {
            continue; /* overlong decoded path: never probe a prefix */
        }
        char *key = strdup(full_mount);
        if (!key) continue;
        mount_probe_candidate_t *c = &mp->candidates[count++];
        memset(c, 0, sizeof(*c));
        c->mount_key = key;
        copy_str(c->mount, sizeof(c->mount), full_mount);
        copy_str(c->device, sizeof(c->device), full_device);
        copy_str(c->fstype, sizeof(c->fstype), fstype);
    }
    free(line);
    fclose(fp);
    mp->candidate_count = count;
    return count;
}

static void mount_probe_fill_stale(const mount_probe_slot_t *slot,
                                   metrics_disk_usage_t *out) {
    memset(out, 0, sizeof(*out));
    copy_display_str(out->mount, sizeof(out->mount), slot->mount);
    copy_str(out->mount_key, sizeof(out->mount_key), slot->mount_key);
    copy_display_str(out->device, sizeof(out->device), slot->device);
    copy_display_str(out->fstype, sizeof(out->fstype), slot->fstype);
    out->stale = 1;
    out->total_bytes = NAN;
    out->used_bytes = NAN;
    out->avail_bytes = NAN;
    out->use_pct = NAN;
}

static int mount_entry_same(const metrics_disk_usage_t *a,
                            const metrics_disk_usage_t *b) {
    if (a->stale != b->stale) return 0;
    if (strcmp(a->mount_key, b->mount_key) != 0) return 0;
    if (strcmp(a->device, b->device) != 0) return 0;
    if (strcmp(a->fstype, b->fstype) != 0) return 0;
    if (a->stale) return 1;
    return a->total_bytes == b->total_bytes &&
           a->used_bytes == b->used_bytes &&
           a->avail_bytes == b->avail_bytes && a->use_pct == b->use_pct;
}

/*
 * Rebuild the published mount list from current candidates/slots (healthy
 * mounts independently of stale/failed ones), deduplicating fresh entries by
 * observed st_dev before applying the 16-mount display cap, and report
 * whether any mount changed or completed this cycle.
 */
static int mount_probe_publish(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    mount_probe_state_t *mp = ctx ? ctx->mount_probe : NULL;
    if (!mp) return 0;
    int dirty_any = 0;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        if (mp->slots[i].publish_pending) dirty_any = 1;
    }
    if (!dirty_any && !mp->publish_dirty) return 0;
    metrics_disk_usage_t out[METRICS_MAX_MOUNTS];
    size_t out_n = 0;
    unsigned long long seen_devs[METRICS_MAX_MOUNTS];
    size_t seen_dev_count = 0;
    for (size_t i = 0; i < mp->candidate_count && out_n < METRICS_MAX_MOUNTS;
         i++) {
        const char *key = mp->candidates[i].mount_key;
        if (!key) continue;
        size_t si = mount_probe_slot_index(mp, key);
        if (si == (size_t)-1) continue;
        mount_probe_slot_t *slot = &mp->slots[si];
        if (slot->stale) {
            metrics_disk_usage_t *u = &out[out_n++];
            mount_probe_fill_stale(slot, u);
            u->updated = slot->publish_pending ? 1 : 0;
            u->timestamp = slot->result_time;
            u->wall_epoch = slot->result_wall_epoch;
            continue;
        }
        if (!slot->have_result) continue; /* initial probe in flight */
        int duplicate = 0;
        for (size_t d = 0; d < seen_dev_count; d++) {
            if (seen_devs[d] == slot->dev) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) continue;
        if (seen_dev_count < METRICS_MAX_MOUNTS) {
            seen_devs[seen_dev_count++] = slot->dev;
        }
        metrics_disk_usage_t *u = &out[out_n++];
        memset(u, 0, sizeof(*u));
        copy_display_str(u->mount, sizeof(u->mount), slot->mount);
        copy_str(u->mount_key, sizeof(u->mount_key), slot->mount_key);
        copy_display_str(u->device, sizeof(u->device), slot->device);
        copy_display_str(u->fstype, sizeof(u->fstype), slot->fstype);
        u->stale = 0;
        u->updated = slot->publish_pending ? 1 : 0;
        u->timestamp = slot->result_time;
        u->wall_epoch = slot->result_wall_epoch;
        u->total_bytes = slot->res_total;
        u->used_bytes = slot->res_used;
        u->avail_bytes = slot->res_avail;
        u->use_pct = slot->res_pct;
    }
    int differs = (out_n != snap->disk_usage_count);
    for (size_t i = 0; !differs && i < out_n; i++) {
        if (!mount_entry_same(&out[i], &snap->disk_usages[i])) differs = 1;
    }
    if (out_n > 0) {
        memcpy(snap->disk_usages, out, out_n * sizeof(out[0]));
    }
    snap->disk_usage_count = out_n;
    int changed = (differs || dirty_any);
    if (changed) {
        for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
            mp->slots[i].publish_pending = 0;
        }
    }
    mp->publish_dirty = 0;
    return changed;
}

int mount_probe_poll(collectors_ctx_t *ctx, metrics_snapshot_t *snap, double now) {
    if (!ctx || !ctx->mount_probe) return 0;
    mount_probe_poll_slots(ctx, now);
    return mount_probe_publish(ctx, snap);
}

int mount_probe_due(collectors_ctx_t *ctx, metrics_snapshot_t *snap, double now) {
    mount_probe_state_t *mp = ctx ? ctx->mount_probe : NULL;
    if (!mp) return 0;
    mp->publish_dirty = 1;
    mount_probe_poll_slots(ctx, now);
    size_t n = mount_probe_parse_candidates(ctx->paths.proc_mounts, mp);
    mp->candidate_count = n;
    mp->generation++;
    if (mp->generation == 0) {
        for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
            mp->slots[i].seen_gen = 0;
        }
        mp->generation = 1;
    }
    unsigned int gen = mp->generation;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        if (mp->slots[i].present) mp->slots[i].seen_gen = 0;
    }
    for (size_t i = 0; i < n; i++) {
        mount_probe_candidate_t *c = &mp->candidates[i];
        if (!c->mount_key) continue;
        size_t si = mount_probe_slot_index(mp, c->mount_key);
        if (si == (size_t)-1) continue;
        mount_probe_slot_t *slot = &mp->slots[si];
        slot->seen_gen = (int)gen;
        int identity_changed = (strcmp(slot->device, c->device) != 0 ||
                                strcmp(slot->fstype, c->fstype) != 0);
        if (identity_changed) {
            slot->stale = 1;
            slot->have_result = 0;
            slot->publish_pending = 1;
            slot->result_time = now;
            slot->result_wall_epoch = collector_wall_epoch_at(ctx, now);
            if (slot->pid > 0) {
                mount_probe_state_kill_slot(slot, SIGKILL,
                                            collectors_monotonic_now());
                slot->timed_out = 1;
                slot->canceled = 1;
            }
        }
        copy_str(slot->mount, sizeof(slot->mount), c->mount);
        copy_str(slot->device, sizeof(slot->device), c->device);
        copy_str(slot->fstype, sizeof(slot->fstype), c->fstype);
    }
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mount_probe_slot_t *slot = &mp->slots[i];
        if (!slot->present || slot->seen_gen == (int)gen) continue;
        if (slot->pid > 0) {
            mount_probe_state_kill_slot(slot, SIGKILL,
                                        collectors_monotonic_now());
            slot->timed_out = 1;
            slot->canceled = 1;
            slot->stale = 1;
            slot->have_result = 0;
            slot->publish_pending = 1;
            slot->result_time = now;
            slot->result_wall_epoch = collector_wall_epoch_at(ctx, now);
        } else {
            mount_probe_state_clear_slot(slot);
        }
    }
    for (size_t i = 0; i < n; i++) {
        mount_probe_candidate_t *c = &mp->candidates[i];
        if (!c->mount_key) continue;
        size_t si = mount_probe_slot_index(mp, c->mount_key);
        if (si == (size_t)-1) {
            for (int k = 0; k < MOUNT_PROBE_MAX_SLOTS; k++) {
                if (!mp->slots[k].present) {
                    si = (size_t)k;
                    break;
                }
            }
            if (si == (size_t)-1) continue;
            mount_probe_slot_t *slot = &mp->slots[si];
            mount_probe_state_clear_slot(slot);
            slot->present = 1;
            copy_str(slot->mount, sizeof(slot->mount), c->mount);
            copy_str(slot->mount_key, sizeof(slot->mount_key), c->mount_key);
            copy_str(slot->device, sizeof(slot->device), c->device);
            copy_str(slot->fstype, sizeof(slot->fstype), c->fstype);
            slot->seen_gen = (int)gen;
        }
        mount_probe_slot_t *slot = &mp->slots[si];
        if (slot->pid > 0) continue; /* one in-flight probe per mount slot */
        slot->canceled = 0;
        slot->timed_out = 0;
        if (mount_probe_start_helper(ctx, slot) != 0) {
            mount_probe_slot_mark_failed(slot, now,
                                         collector_wall_epoch_at(ctx, now));
        }
    }
    mount_probe_poll_slots(ctx, now);
    return mount_probe_publish(ctx, snap);
}

int mount_probe_has_active_untimed(const collectors_ctx_t *ctx) {
    if (!ctx || !ctx->mount_probe) return 0;
    const mount_probe_state_t *mp = ctx->mount_probe;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        const mount_probe_slot_t *slot = &mp->slots[i];
        if (slot->present && slot->pid > 0) {
            if (!slot->kill_sent && !slot->timed_out) return 1;
            if (slot->kill_sent && slot->kill_reap_polls < 20) return 1;
        }
    }
    return 0;
}

/* ---------------- services (cgroup v2) ---------------- */

static int ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suf_len = strlen(suffix);
    if (slen < suf_len) return 0;
    return strcmp(s + slen - suf_len, suffix) == 0;
}

/* Returns 1 when basename is a displayable service/scope cgroup. */
static int classify_service(const char *base, char *display, size_t display_sz) {
    if (!base || base[0] == '\0') return 0;
    if (ends_with(base, ".slice")) return 0;
    if (ends_with(base, ".service")) {
        copy_str(display, display_sz, base);
        return 1;
    }
    if (has_prefix(base, "docker-") && ends_with(base, ".scope")) {
        const char *id = base + strlen("docker-");
        char short_id[13];
        size_t n = strlen(id) - strlen(".scope");
        if (n > 12) n = 12;
        if (n == 0) return 0;
        memcpy(short_id, id, n);
        short_id[n] = '\0';
        snprintf(display, display_sz, "docker:%s", short_id);
        return 1;
    }
    if (ends_with(base, ".scope")) {
        if (strcmp(base, "init.scope") == 0) return 0;
        copy_str(display, display_sz, base);
        return 1;
    }
    return 0;
}

static int read_fd_all(int fd, char *buf, size_t bufsz) {
    if (fd < 0 || !buf || bufsz == 0) return -1;
    size_t total = 0;
    while (total + 1 < bufsz) {
        ssize_t r = read(fd, buf + total, bufsz - 1 - total);
        if (r > 0) {
            total += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    buf[total] = '\0';
    return (int)total;
}

static int read_at_file(int dirfd, const char *name, char *buf, size_t bufsz) {
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = read_fd_all(fd, buf, bufsz);
    close(fd);
    /* A buffer-filling read is treated as a possible truncation and rejected
     * rather than parsing a partial value prefix. */
    if (rc == (int)(bufsz - 1)) return -1;
    return rc;
}

/*
 * cgroup v2 leader PID: read cgroup.procs (bounded first 64 KiB) and take the
 * smallest valid positive PID found. This is approximate semantics: for a
 * cgroup whose cgroup.procs file exceeds the 64 KiB bound, only complete PID
 * lines in that bounded prefix participate (an incomplete trailing line is
 * ignored), so the result is the smallest PID within the prefix, not
 * guaranteed global minimum. Missing/unreadable/malformed files yield 0
 * (rendered as "--"). The service itself is still kept when pids.current>0;
 * PID availability never changes identity or top-K selection.
 */
static unsigned int read_cgroup_leader_pid(int dirfd) {
    char buf[COLLECTORS_CGROUP_PID_BUF];
    int fd = openat(dirfd, "cgroup.procs", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int n = read_fd_all(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) return 0;
    size_t len = (size_t)n;
    int truncated = (len + 1 >= sizeof(buf)) && buf[len - 1] != '\n';
    unsigned int best = 0;
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && buf[i] != '\n') i++;
        size_t end = i;
        int complete = 1;
        if (i < len) {
            i++;
        } else if (truncated) {
            complete = 0;
        }
        if (!complete) break;
        while (start < end &&
               (buf[start] == ' ' || buf[start] == '\t' || buf[start] == '\r')) {
            start++;
        }
        while (end > start &&
               (buf[end - 1] == ' ' || buf[end - 1] == '\t' ||
                buf[end - 1] == '\r')) {
            end--;
        }
        if (end == start || end - start >= 20) continue;
        char tok[24];
        memcpy(tok, buf + start, end - start);
        tok[end - start] = '\0';
        int all_digits = 1;
        for (size_t k = 0; k < end - start; k++) {
            if (!isdigit((unsigned char)tok[k])) {
                all_digits = 0;
                break;
            }
        }
        if (!all_digits) continue;
        char *ep = NULL;
        errno = 0;
        unsigned long v = strtoul(tok, &ep, 10);
        if (errno != 0 || ep == tok || *ep != '\0' || v == 0 ||
            v > (unsigned long)INT_MAX) {
            continue;
        }
        if (best == 0 || v < best) best = (unsigned int)v;
    }
    return best;
}

/* Parse one non-empty io.stat line; returns 0 entry, 1 blank, -2 malformed. */
static int parse_io_stat_line(const char *line, int *have_r, double *sum_r,
                              int *have_w, double *sum_w) {
    const char *p = line;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (*p == '\0') return 1;
    char devtok[128];
    size_t dl = 0;
    int overflow = 0;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r') {
        if (dl + 1 < sizeof(devtok)) devtok[dl++] = *p;
        else overflow = 1;
        p++;
    }
    devtok[dl] = '\0';
    if (overflow || dl == 0) return -2;
    const char *colon = strchr(devtok, ':');
    if (!colon || colon == devtok || colon[1] == '\0' ||
        strchr(colon + 1, ':') != NULL) {
        return -2;
    }
    for (const char *q = devtok; *q; q++) {
        if (*q != ':' && !isdigit((unsigned char)*q)) return -2;
    }
    int fields_found = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p == '\0') break;
        char key[64];
        size_t kl = 0;
        int koverflow = 0;
        while (*p != '\0' && *p != '=' && *p != ' ' && *p != '\t' &&
               *p != '\r') {
            if (kl + 1 < sizeof(key)) key[kl++] = *p;
            else koverflow = 1;
            p++;
        }
        key[kl] = '\0';
        if (koverflow || kl == 0 || *p != '=') return -2;
        p++;
        unsigned long long v = 0;
        const char *end = NULL;
        if (parse_u64_token(p, &end, &v) != 0) return -2;
        if (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\r') {
            return -2;
        }
        p = end;
        fields_found++;
        if (strcmp(key, "rbytes") == 0) {
            *sum_r += (double)v;
            *have_r = 1;
        } else if (strcmp(key, "wbytes") == 0) {
            *sum_w += (double)v;
            *have_w = 1;
        }
    }
    return fields_found == 0 ? -2 : 0;
}

/*
 * Stream the complete io.stat file line by line (getline) and sum every
 * record: never returns a truncated prefix as a complete cumulative value.
 * Missing/unreadable/malformed files return negative (caller treats values as
 * unavailable and resets the baseline); a readable empty file is valid zero
 * traffic.
 */
static int io_stat_line_reserve(collectors_ctx_t *ctx, size_t need) {
    if (!ctx) return -1;
    if (ctx->io_stat_line && ctx->io_stat_line_cap >= need) return 0;
    size_t cap = ctx->io_stat_line_cap ? ctx->io_stat_line_cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) return -1;
        cap *= 2;
    }
    char *nbuf = (char *)realloc(ctx->io_stat_line, cap);
    if (!nbuf) return -1;
    ctx->io_stat_line = nbuf;
    ctx->io_stat_line_cap = cap;
    return 0;
}

/* Parse one accumulated physical line (newline already stripped). Returns 0
 * ok, 1 blank, -2 malformed. */
static int io_stat_process_line(collectors_ctx_t *ctx, size_t *line_len,
                                int *have_r, double *sum_r, int *have_w,
                                double *sum_w, int *non_empty) {
    while (*line_len > 0 && ctx->io_stat_line[*line_len - 1] == '\r') {
        (*line_len)--;
    }
    ctx->io_stat_line[*line_len] = '\0';
    int rc = parse_io_stat_line(ctx->io_stat_line, have_r, sum_r, have_w,
                                sum_w);
    if (rc < 0) return -2;
    if (rc == 0) *non_empty = 1;
    return 0;
}

static int read_io_stat_at(collectors_ctx_t *ctx, int dirfd, int *have_r,
                           double *sum_r, int *have_w, double *sum_w) {
    *have_r = 0;
    *have_w = 0;
    *sum_r = 0.0;
    *sum_w = 0.0;
    int fd = openat(dirfd, "io.stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int non_empty = 0;
    int status = 0;
    size_t line_len = 0;
    char chunk[4096];
    /* Stream the whole file line by line using a reusable line buffer; reject
       overlong lines and embedded NUL as a whole (never parse a prefix). */
    for (;;) {
        ssize_t r = read(fd, chunk, sizeof(chunk));
        if (r > 0) {
            for (ssize_t i = 0; i < r; i++) {
                char c = chunk[i];
                if (c == '\n') {
                    if (line_len >= COLLECTORS_IO_STAT_LINE_MAX) {
                        status = -2;
                        break;
                    }
                    if (io_stat_process_line(ctx, &line_len, have_r, sum_r,
                                             have_w, sum_w,
                                             &non_empty) != 0) {
                        status = -2;
                        break;
                    }
                    line_len = 0;
                    continue;
                }
                if (c == '\0' ||
                    line_len + 1 > COLLECTORS_IO_STAT_LINE_MAX) {
                    status = -2;
                    break;
                }
                if (io_stat_line_reserve(ctx, line_len + 2) != 0) {
                    status = -1;
                    break;
                }
                ctx->io_stat_line[line_len++] = c;
            }
            if (status != 0) break;
            continue;
        }
        if (r == 0) {
            if (line_len > 0) {
                if (io_stat_process_line(ctx, &line_len, have_r, sum_r,
                                         have_w, sum_w,
                                         &non_empty) != 0) {
                    status = -2;
                }
            }
            break;
        }
        if (errno == EINTR) continue;
        status = -1;
        break;
    }
    close(fd);
    if (status != 0) {
        *have_r = 0;
        *have_w = 0;
        *sum_r = 0.0;
        *sum_w = 0.0;
        return status;
    }
    if (!non_empty) {
        *have_r = 1;
        *have_w = 1;
        *sum_r = 0.0;
        *sum_w = 0.0;
    }
    return 0;
}

static int parse_cpu_stat_content(char *buf, double *usage_usec) {
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        unsigned long long v = 0;
        if (parse_u64_field(line, "usage_usec", &v) == 0) {
            *usage_usec = (double)v;
            return 0;
        }
    }
    return -1;
}

static double delta_rate_metric(int *has_last, double *last_time, double *last_val,
                                int have_val, double value, double now,
                                double scale) {
    if (!have_val) {
        *has_last = 0;
        return NAN;
    }
    double rate = NAN;
    if (*has_last) {
        double dt = now - *last_time;
        double dv = value - *last_val;
        if (dt > 0.0 && dv >= 0.0) {
            rate = dv / dt * scale;
        }
    }
    *last_time = now;
    *last_val = value;
    *has_last = 1;
    return rate;
}

static void reset_service_baselines(service_state_t *ss) {
    ss->has_cpu = 0;
    ss->cpu_last_time = 0.0;
    ss->cpu_last_value = 0.0;
    ss->has_r = 0;
    ss->r_last_time = 0.0;
    ss->r_last_value = 0.0;
    ss->has_w = 0;
    ss->w_last_time = 0.0;
    ss->w_last_value = 0.0;
}

static int ensure_service_state_capacity(collectors_ctx_t *ctx,
                                         size_t min_count) {
    if (min_count <= ctx->service_cap) return 0;
    size_t new_cap = ctx->service_cap ? ctx->service_cap
                                      : COLLECTORS_INITIAL_SERVICE_STATES;
    while (new_cap < min_count) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = min_count;
            break;
        }
        new_cap *= 2;
    }
    service_state_t *ns =
        (service_state_t *)realloc(ctx->services, new_cap * sizeof(*ns));
    if (!ns) return -1;
    memset(ns + ctx->service_cap, 0,
           (new_cap - ctx->service_cap) * sizeof(*ns));
    ctx->services = ns;
    ctx->service_cap = new_cap;
    return 0;
}

static int alloc_service_state_slot(collectors_ctx_t *ctx) {
    if (ctx->service_free_head >= 0) {
        int slot = ctx->service_free_head;
        ctx->service_free_head = ctx->services[slot].free_next;
        free(ctx->services[slot].path);
        memset(&ctx->services[slot], 0, sizeof(ctx->services[slot]));
        ctx->services[slot].free_next = -1;
        return slot;
    }
    if (ensure_service_state_capacity(ctx, ctx->service_count + 1) != 0) {
        return -1;
    }
    int slot = (int)ctx->service_count++;
    memset(&ctx->services[slot], 0, sizeof(ctx->services[slot]));
    ctx->services[slot].free_next = -1;
    return slot;
}

static char *scan_path_reserve(collectors_ctx_t *ctx, int depth,
                               size_t need) {
    if (!ctx || depth < 0 ||
        depth >= (int)(sizeof(ctx->scan_path_buf) /
                       sizeof(ctx->scan_path_buf[0]))) {
        return NULL;
    }
    if (ctx->scan_path_buf[depth] && ctx->scan_path_cap[depth] >= need) {
        return ctx->scan_path_buf[depth];
    }
    size_t cap = ctx->scan_path_cap[depth] ? ctx->scan_path_cap[depth] : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) return NULL;
        cap *= 2;
    }
    char *nbuf = (char *)realloc(ctx->scan_path_buf[depth], cap);
    if (!nbuf) return NULL;
    ctx->scan_path_buf[depth] = nbuf;
    ctx->scan_path_cap[depth] = cap;
    return nbuf;
}

static size_t service_index_mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return (size_t)h;
}

static int service_index_rebuild(collectors_ctx_t *ctx) {
    size_t need = ctx->service_count ? ctx->service_count * 2 + 1 : 64;
    size_t cap = 64;
    while (cap < need && cap <= SIZE_MAX / 2) cap *= 2;
    service_index_entry_t *tab = NULL;
    int reused = 0;
    if (ctx->service_index && ctx->service_index_cap == cap) {
        tab = ctx->service_index;
        reused = 1;
    } else {
        tab = (service_index_entry_t *)malloc(cap * sizeof(*tab));
        if (!tab) return -1;
    }
    for (size_t i = 0; i < cap; i++) {
        tab[i].path_hash = 0;
        tab[i].slot = -1;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < ctx->service_count; i++) {
        if (!ctx->services[i].has_identity) continue;
        uint64_t h = ctx->services[i].path_hash;
        size_t pos = service_index_mix(h) & mask;
        while (tab[pos].slot >= 0) pos = (pos + 1) & mask;
        tab[pos].path_hash = h;
        tab[pos].slot = (int)i;
    }
    if (!reused) {
        free(ctx->service_index);
        ctx->service_index = tab;
        ctx->service_index_cap = cap;
    }
    return 0;
}

static int service_index_insert(collectors_ctx_t *ctx, uint64_t h, int slot) {
    if (!ctx->service_index ||
        (ctx->service_count + 1) * 2 > ctx->service_index_cap) {
        /* Rebuild includes the new state entry once has_identity is set. */
        return service_index_rebuild(ctx);
    }
    size_t mask = ctx->service_index_cap - 1;
    size_t pos = service_index_mix(h) & mask;
    while (ctx->service_index[pos].slot >= 0) {
        if (ctx->service_index[pos].path_hash == h &&
            ctx->service_index[pos].slot == slot) {
            return 0;
        }
        pos = (pos + 1) & mask;
    }
    ctx->service_index[pos].path_hash = h;
    ctx->service_index[pos].slot = slot;
    return 0;
}

static int service_index_find(const collectors_ctx_t *ctx, uint64_t h) {
    if (!ctx->service_index || ctx->service_index_cap == 0) return -1;
    size_t mask = ctx->service_index_cap - 1;
    size_t pos = service_index_mix(h) & mask;
    for (size_t n = 0; n < ctx->service_index_cap; n++) {
        int slot = ctx->service_index[pos].slot;
        if (slot < 0) return -1;
        if (ctx->service_index[pos].path_hash == h) return slot;
        pos = (pos + 1) & mask;
    }
    return -1;
}

int collectors_ctx_service_path(const collectors_ctx_t *ctx, uint64_t path_hash,
                                char *out, size_t outsz) {
    if (!ctx || !out || outsz == 0) return -1;
    out[0] = '\0';
    int slot = service_index_find(ctx, path_hash);
    if (slot < 0 || (size_t)slot >= ctx->service_count) return -1;
    const service_state_t *ss = &ctx->services[slot];
    if (!ss->has_identity || !ss->path || ss->path[0] == '\0') return -1;
    size_t len = strlen(ss->path);
    if (len + 1 > outsz) {
        out[0] = '\0';
        return -1; /* caller buffer too small; never return a truncated path */
    }
    memcpy(out, ss->path, len + 1);
    return 0;
}

int collectors_ctx_for_each_service(const collectors_ctx_t *ctx,
                                    collectors_service_iter_fn cb, void *user) {
    if (!ctx || !cb) return MTRTOOL_ERR_INVALID_ARG;
    for (size_t i = 0; i < ctx->service_count; i++) {
        const service_state_t *ss = &ctx->services[i];
        if (!ss->has_identity || ss->seen_gen != ctx->service_generation) {
            continue;
        }
        collectors_service_sample_t sample;
        memset(&sample, 0, sizeof(sample));
        copy_str(sample.svc.name, sizeof(sample.svc.name), ss->display);
        sample.svc.tasks = ss->tasks;
        sample.svc.pid = ss->pid;
        sample.svc.cpu_pct = ss->cpu_pct;
        sample.svc.memory_bytes = ss->memory_bytes;
        sample.svc.input_bps = ss->input_bps;
        sample.svc.output_bps = ss->output_bps;
        sample.svc.path_hash = ss->path_hash;
        sample.svc.dev = (unsigned long long)ss->dev;
        sample.svc.ino = (unsigned long long)ss->ino;
        sample.sample_time = ss->sample_time;
        sample.wall_epoch = ss->sample_wall_epoch;
        int rc = cb(&sample, ss->path ? ss->path : "", user);
        if (rc != 0) return rc;
    }
    return 0;
}

int collectors_ctx_for_each_disk(const collectors_ctx_t *ctx,
                                 collectors_disk_iter_fn cb, void *user) {
    if (!ctx || !cb) return MTRTOOL_ERR_INVALID_ARG;
    for (int i = 0; i < COLLECTORS_MAX_DISK_STATES; i++) {
        const disk_state_t *st = &ctx->disks[i];
        if (!st->active || !st->has_last_io) continue;
        collectors_disk_sample_t sample;
        memset(&sample, 0, sizeof(sample));
        sample.disk = st->last_io;
        sample.sample_time = st->last_io_time;
        sample.wall_epoch = st->last_io_wall_epoch;
        int rc = cb(&sample, user);
        if (rc != 0) return rc;
    }
    return MTRTOOL_OK;
}

static int service_identity_equal(const metrics_service_t *a,
                                   const metrics_service_t *b) {
    return a->path_hash == b->path_hash && a->dev == b->dev && a->ino == b->ino;
}

static size_t service_identity_hash(const metrics_service_t *svc) {
    uint64_t h = svc->path_hash;
    h ^= svc->dev * 0x9e3779b97f4a7c15ULL;
    h ^= svc->ino * 0xbf58476d1ce4e5b9ULL;
    return (size_t)h;
}

static int ensure_service_top_heaps(collectors_ctx_t *ctx) {
    if (ctx->service_top[0]) return 0;
    for (int m = 0; m < 3; m++) {
        ctx->service_top[m] = (metrics_service_t *)calloc(
            METRICS_SERVICE_TOP_K, sizeof(metrics_service_t));
        if (!ctx->service_top[m]) {
            for (int k = 0; k < m; k++) {
                free(ctx->service_top[k]);
                ctx->service_top[k] = NULL;
            }
            return -1;
        }
        ctx->service_top_count[m] = 0;
    }
    return 0;
}

static void service_topk_offer(collectors_ctx_t *ctx, int mode_idx,
                               metrics_sort_mode_t mode,
                               const metrics_service_t *svc) {
    metrics_service_t *heap = ctx->service_top[mode_idx];
    if (!heap) return;
    size_t *count = &ctx->service_top_count[mode_idx];
    const size_t cap = METRICS_SERVICE_TOP_K;
    if (*count < cap) {
        size_t i = (*count)++;
        heap[i] = *svc;
        while (i > 0) {
            size_t parent = (i - 1) / 2;
            if (!metrics_service_less(&heap[parent], &heap[i], mode)) break;
            metrics_service_t tmp = heap[parent];
            heap[parent] = heap[i];
            heap[i] = tmp;
            i = parent;
        }
        return;
    }
    if (!metrics_service_less(svc, &heap[0], mode)) return;
    heap[0] = *svc;
    size_t i = 0;
    for (;;) {
        size_t left = 2 * i + 1;
        if (left >= cap) break;
        size_t right = left + 1;
        size_t worst = left;
        if (right < cap && !metrics_service_less(&heap[right], &heap[left],
                                                 mode)) {
            worst = right;
        }
        if (!metrics_service_less(&heap[i], &heap[worst], mode)) break;
        metrics_service_t tmp = heap[i];
        heap[i] = heap[worst];
        heap[worst] = tmp;
        i = worst;
    }
}

/*
 * Traverse cgroup v2 relative to an already-open parent directory fd using
 * openat() only (no truncating path joins). The full relative path is folded
 * into a rolling FNV hash so arbitrarily deep service paths keep a stable
 * identity; identity/read races are avoided by fstat()/_openat() on the same
 * child dirfd.
 */
static void scan_cgroup_dir(collectors_ctx_t *ctx, int parent_dirfd, int depth,
                            uint64_t base_hash, const char *parent_path,
                            double now, int64_t wall_epoch) {
    if (depth > COLLECTORS_MAX_CGROUP_DEPTH) {
        close(parent_dirfd);
        return;
    }
    DIR *dir = fdopendir(parent_dirfd);
    if (!dir) {
        close(parent_dirfd);
        return;
    }
    int dfd = dirfd(dir);
    struct dirent *ent;
    size_t parent_len = parent_path ? strlen(parent_path) : 0;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN) continue;
        int cfd = openat(dfd, ent->d_name,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cfd < 0) continue;
        struct stat cst;
        if (fstat(cfd, &cst) != 0 || !S_ISDIR(cst.st_mode)) {
            close(cfd);
            continue;
        }
        uint64_t h = base_hash;
        if (depth > 0) h = fnv_byte(h, (unsigned char)'/');
        h = fnv_str(h, ent->d_name);
        size_t name_len = strlen(ent->d_name);
        size_t child_len = parent_len + (depth > 0 ? 1 : 0) + name_len;
        char *child_path = scan_path_reserve(ctx, depth, child_len + 1);
        if (!child_path) {
            close(cfd);
            continue;
        }
        size_t cpo = 0;
        if (depth > 0 && parent_len > 0) {
            memcpy(child_path, parent_path, parent_len);
            cpo = parent_len;
            child_path[cpo++] = '/';
        }
        memcpy(child_path + cpo, ent->d_name, name_len);
        cpo += name_len;
        child_path[cpo] = '\0';

        char display[128];
        if (classify_service(ent->d_name, display, sizeof(display))) {
            char display_safe[sizeof(display) * 3 + 1];
            util_sanitize_display(display, display_safe,
                                  sizeof(display_safe));
            char pbuf[128];
            unsigned long long pids = 0;
            if (read_at_file(cfd, "pids.current", pbuf, sizeof(pbuf)) >= 0 &&
                parse_u64_field(pbuf, "", &pids) == 0 && pids > 0) {
                unsigned int leader_pid = read_cgroup_leader_pid(cfd);
                int slot = service_index_find(ctx, h);
                int added = 0;
                if (slot >= 0) {
                    service_state_t *ss = &ctx->services[slot];
                    if (!ss->has_identity || ss->path_hash != h) {
                        slot = -1;
                    } else if (ss->dev != cst.st_dev ||
                               ss->ino != cst.st_ino) {
                        /* Same path recreated (new inode/device): reset baselines. */
                        reset_service_baselines(ss);
                    }
                }
                if (slot < 0) {
                    slot = alloc_service_state_slot(ctx);
                    added = 1;
                }
                if (slot >= 0) {
                    service_state_t *ss = &ctx->services[slot];
                    ss->has_identity = 1;
                    ss->dev = cst.st_dev;
                    ss->ino = cst.st_ino;
                    ss->path_hash = h;
                    if (added) {
                        if (service_index_insert(ctx, h, slot) != 0) {
                            /* OOM fallback: leave index incomplete but keep
                             * functional behavior via rebuild next sample. */
                        }
                    }
                    copy_str(ss->display, sizeof(ss->display), display_safe);
                    if (!ss->path || strcmp(ss->path, child_path) != 0) {
                        char *copy = strdup(child_path);
                        if (copy) {
                            free(ss->path);
                            ss->path = copy;
                        }
                    }
                    ss->seen_gen = ctx->service_generation;

                    char fbuf[8192];
                    double mem_bytes = NAN;
                    if (read_at_file(cfd, "memory.current", fbuf,
                                     sizeof(fbuf)) >= 0) {
                        unsigned long long mc = 0;
                        if (parse_u64_field(fbuf, "", &mc) == 0) {
                            mem_bytes = (double)mc;
                        }
                    }

                    double usage = 0.0;
                    int have_cpu = 0;
                    if (read_at_file(cfd, "cpu.stat", fbuf, sizeof(fbuf)) >= 0) {
                        have_cpu = parse_cpu_stat_content(fbuf, &usage) == 0;
                    }
                    double cpu_pct = delta_rate_metric(
                        &ss->has_cpu, &ss->cpu_last_time,
                        &ss->cpu_last_value, have_cpu, usage, now,
                        100.0 / 1e6);

                    int have_r = 0, have_w = 0;
                    double sum_r = 0.0, sum_w = 0.0;
                    if (read_io_stat_at(ctx, cfd, &have_r, &sum_r, &have_w,
                                        &sum_w) != 0) {
                        have_r = 0;
                        have_w = 0;
                        sum_r = 0.0;
                        sum_w = 0.0;
                    }
                    double in_bps = delta_rate_metric(
                        &ss->has_r, &ss->r_last_time, &ss->r_last_value,
                        have_r, sum_r, now, 1.0);
                    double out_bps = delta_rate_metric(
                        &ss->has_w, &ss->w_last_time, &ss->w_last_value,
                        have_w, sum_w, now, 1.0);

                    ss->tasks = (unsigned int)pids;
                    ss->pid = leader_pid;
                    ss->cpu_pct = cpu_pct;
                    ss->memory_bytes = mem_bytes;
                    ss->input_bps = in_bps;
                    ss->output_bps = out_bps;
                    ss->sample_time = now;
                    ss->sample_wall_epoch = wall_epoch;

                    metrics_service_t svc;
                    memset(&svc, 0, sizeof(svc));
                    copy_str(svc.name, sizeof(svc.name), display_safe);
                    svc.tasks = (unsigned int)pids;
                    svc.pid = leader_pid;
                    svc.cpu_pct = cpu_pct;
                    svc.memory_bytes = mem_bytes;
                    svc.input_bps = in_bps;
                    svc.output_bps = out_bps;
                    svc.path_hash = h;
                    svc.dev = (unsigned long long)cst.st_dev;
                    svc.ino = (unsigned long long)cst.st_ino;
                    service_topk_offer(ctx, 0, METRICS_SORT_CPU, &svc);
                    service_topk_offer(ctx, 1, METRICS_SORT_MEMORY, &svc);
                    service_topk_offer(ctx, 2, METRICS_SORT_IO, &svc);
                }
            }
        }
        scan_cgroup_dir(ctx, cfd, depth + 1, h, child_path, now, wall_epoch);
    }
    closedir(dir);
}

static void free_service_tables(collectors_ctx_t *ctx) {
    if (!ctx) return;
    for (size_t i = 0; i < ctx->service_count; i++) {
        free(ctx->services[i].path);
        ctx->services[i].path = NULL;
    }
    free(ctx->services);
    ctx->services = NULL;
    ctx->service_count = 0;
    ctx->service_cap = 0;
    ctx->service_free_head = -1;
    free(ctx->service_index);
    ctx->service_index = NULL;
    ctx->service_index_cap = 0;
    for (int m = 0; m < 3; m++) {
        free(ctx->service_top[m]);
        ctx->service_top[m] = NULL;
        ctx->service_top_count[m] = 0;
    }
    for (size_t i = 0;
         i < sizeof(ctx->scan_path_buf) / sizeof(ctx->scan_path_buf[0]);
         i++) {
        free(ctx->scan_path_buf[i]);
        ctx->scan_path_buf[i] = NULL;
        ctx->scan_path_cap[i] = 0;
    }
    free(ctx->io_stat_line);
    ctx->io_stat_line = NULL;
    ctx->io_stat_line_cap = 0;
}

static void sample_services(collectors_ctx_t *ctx, double now,
                            metrics_snapshot_t *snap, int64_t wall_epoch) {
    snap->service_count = 0;
    ctx->service_generation++;
    if (ctx->service_generation == 0) {
        for (size_t i = 0; i < ctx->service_count; i++) {
            ctx->services[i].seen_gen = 0;
        }
        ctx->service_generation = 1;
    }
    (void)ensure_service_top_heaps(ctx);
    for (int m = 0; m < 3; m++) ctx->service_top_count[m] = 0;
    int root_fd = open(ctx->paths.cgroup_root,
                       O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        scan_cgroup_dir(ctx, root_fd, 0, FNV_OFFSET_BASIS, "", now,
                        wall_epoch);
    }
    /* Prune disappeared cgroups and return their state slots to a free list
     * so baseline lookup/allocation stays O(1) amortized. */
    for (size_t i = 0; i < ctx->service_count; i++) {
        if (ctx->services[i].has_identity &&
            ctx->services[i].seen_gen != ctx->service_generation) {
            free(ctx->services[i].path);
            memset(&ctx->services[i], 0, sizeof(ctx->services[i]));
            ctx->services[i].free_next = ctx->service_free_head;
            ctx->service_free_head = (int)i;
        }
    }
    (void)service_index_rebuild(ctx);
    /* Union of top-K by CPU/Memory/IO, deduplicated by cgroup identity
     * (path/device/inode, not display name) and bounded by 3*K. */
    int union_table[4096];
    for (int i = 0; i < 4096; i++) union_table[i] = -1;
    size_t out_n = 0;
    for (int m = 0; m < 3; m++) {
        if (!ctx->service_top[m]) continue;
        for (size_t j = 0; j < ctx->service_top_count[m]; j++) {
            const metrics_service_t *svc = &ctx->service_top[m][j];
            size_t h = service_identity_hash(svc) & 4095u;
            int duplicate = 0;
            while (union_table[h] >= 0) {
                if (service_identity_equal(&snap->services[union_table[h]],
                                           svc)) {
                    duplicate = 1;
                    break;
                }
                h = (h + 1) & 4095u;
            }
            if (duplicate || out_n >= METRICS_MAX_SERVICES) continue;
            union_table[h] = (int)out_n;
            snap->services[out_n++] = *svc;
        }
    }
    metrics_sort_services(snap->services, out_n, METRICS_SORT_CPU);
    snap->service_count = out_n;
}

/* ---------------- GPU ---------------- */

static int dir_has_nvidia_node(const char *dev_root) {
    DIR *dir = opendir(dev_root);
    if (!dir) return 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!has_prefix(ent->d_name, "nvidia")) continue;
        const char *p = ent->d_name + 6;
        if (*p == '\0') continue;
        int digits = 1;
        for (const char *q = p; *q; q++) {
            if (!isdigit((unsigned char)*q)) {
                digits = 0;
                break;
            }
        }
        if (digits) {
            found = 1;
            break;
        }
    }
    closedir(dir);
    return found;
}

static int find_amd_card(const char *drm_root, char *card_path, size_t card_path_sz) {
    DIR *dir = opendir(drm_root);
    if (!dir) return 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!has_prefix(ent->d_name, "card")) continue;
        char path[COLLECTORS_PATH_MAX];
        path_join(path, sizeof(path), drm_root, ent->d_name,
                  "device/gpu_busy_percent", NULL);
        if (access(path, R_OK) == 0) {
            path_join(card_path, card_path_sz, drm_root, ent->d_name, NULL, NULL);
            found = 1;
            break;
        }
    }
    closedir(dir);
    return found;
}

static void detect_gpu(collectors_ctx_t *ctx) {
    ctx->gpu_detected = 1;
    ctx->gpu_kind = GPU_KIND_NONE;
    ctx->gpu_card_path[0] = '\0';
    if (dir_has_nvidia_node(ctx->paths.dev_root) &&
        ctx->paths.nvidia_smi_path[0] != '\0' &&
        access(ctx->paths.nvidia_smi_path, X_OK) == 0) {
        ctx->gpu_kind = GPU_KIND_NVIDIA;
        return;
    }
    char card[COLLECTORS_PATH_MAX];
    if (find_amd_card(ctx->paths.sys_drm_root, card, sizeof(card))) {
        ctx->gpu_kind = GPU_KIND_AMD;
        copy_str(ctx->gpu_card_path, sizeof(ctx->gpu_card_path), card);
    }
}

static double monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void nvidia_clear_values(metrics_snapshot_t *snap) {
    snap->gpu_util_pct = NAN;
    snap->gpu_mem_used_mb = NAN;
    snap->gpu_mem_total_mb = NAN;
    snap->gpu_temp_c = NAN;
}

static double parse_nvidia_number(const char *start, const char *end) {
    while (start < end && isspace((unsigned char)*start)) start++;
    while (end > start && isspace((unsigned char)end[-1])) end--;
    if (start >= end) return NAN;
    size_t len = (size_t)(end - start);
    if (len >= 64) return NAN;
    char tmp[64];
    memcpy(tmp, start, len);
    tmp[len] = '\0';
    if (tmp[0] == '[') return NAN; /* [N/A], [Not Supported], ... */
    errno = 0;
    char *ep = NULL;
    double v = util_parse_double_c(tmp, &ep);
    if (errno != 0 || ep == tmp || !isfinite(v) || v < 0.0) return NAN;
    while (*ep == ' ' || *ep == '\t') ep++;
    if (*ep != '\0') return NAN;
    return v;
}

static void parse_nvidia_csv_first_line(const char *buf, metrics_snapshot_t *snap) {
    nvidia_clear_values(snap);
    if (!buf) return;
    const char *line_end = strchr(buf, '\n');
    if (!line_end) line_end = buf + strlen(buf);
    double vals[4] = {NAN, NAN, NAN, NAN};
    const char *p = buf;
    for (int i = 0; i < 4; i++) {
        const char *comma = memchr(p, ',', (size_t)(line_end - p));
        const char *end = comma ? comma : line_end;
        vals[i] = parse_nvidia_number(p, end);
        if (!comma) break;
        p = comma + 1;
    }
    snap->gpu_util_pct = vals[0];
    snap->gpu_mem_used_mb = vals[1];
    snap->gpu_mem_total_mb = vals[2];
    snap->gpu_temp_c = vals[3];
}

static void nvidia_reap_nonblocking(collectors_ctx_t *ctx) {
    if (ctx->nv.reap_pid <= 0) return;
    int status = 0;
    pid_t r = waitpid(ctx->nv.reap_pid, &status, WNOHANG);
    if (r == ctx->nv.reap_pid || (r < 0 && errno == ECHILD)) {
        ctx->nv.reap_pid = 0;
    }
}

static void nvidia_abort_query(collectors_ctx_t *ctx) {
    if (ctx->nv.fd >= 0) {
        close(ctx->nv.fd);
        ctx->nv.fd = -1;
    }
    if (ctx->nv.active) {
        kill(ctx->nv.pid, SIGKILL);
        if (ctx->nv.reap_pid <= 0) ctx->nv.reap_pid = ctx->nv.pid;
        ctx->nv.pid = 0;
        ctx->nv.active = 0;
        ctx->nv.eof = 0;
        ctx->nv.start_ms = 0.0;
        ctx->nv.len = 0;
        ctx->nv.have_newline = 0;
        ctx->nv.overflow = 0;
    }
    nvidia_reap_nonblocking(ctx);
}

static void nvidia_shutdown_query(collectors_ctx_t *ctx) {
    if (ctx->nv.fd >= 0) {
        close(ctx->nv.fd);
        ctx->nv.fd = -1;
    }
    if (ctx->nv.active) {
        kill(ctx->nv.pid, SIGKILL);
        if (ctx->nv.reap_pid <= 0) ctx->nv.reap_pid = ctx->nv.pid;
        ctx->nv.pid = 0;
        ctx->nv.active = 0;
    }
    ctx->nv.eof = 0;
    ctx->nv.len = 0;
    ctx->nv.start_ms = 0.0;
    ctx->nv.have_newline = 0;
    ctx->nv.overflow = 0;
    nvidia_reap_nonblocking(ctx);
}

static int nvidia_start_query(collectors_ctx_t *ctx) {
    nvidia_reap_nonblocking(ctx);
    if (ctx->nv.active || ctx->nv.reap_pid > 0) return 0;
    int pipefd[2];
    if (make_nonblocking_pipe(pipefd) != 0) return -1;
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        if (util_child_arm_parent_death(parent_pid) != 0) _exit(127);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        close(pipefd[0]);
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pipefd[1]);
        util_close_fds_from(3);
        execl(ctx->paths.nvidia_smi_path, ctx->paths.nvidia_smi_path,
              "--query-gpu=utilization.gpu,memory.used,memory.total,temperature.gpu",
              "--format=csv,noheader,nounits", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    ctx->nv.active = 1;
    ctx->nv.pid = pid;
    ctx->nv.fd = pipefd[0];
    ctx->nv.len = 0;
    ctx->nv.buf[0] = '\0';
    ctx->nv.eof = 0;
    ctx->nv.have_newline = 0;
    ctx->nv.overflow = 0;
    ctx->nv.start_ms = monotonic_ms();
    return 0;
}

/*
 * Advance the in-flight NVIDIA query without ever blocking: nonblocking pipe
 * read + waitpid(WNOHANG), timeout abort via SIGKILL + deferred WNOHANG reap.
 * Returns 1 when snapshot GPU fields changed (result, timeout or error).
 */
static int poll_nvidia_query(collectors_ctx_t *ctx, double now,
                             metrics_snapshot_t *snap) {
    (void)now;
    nvidia_reap_nonblocking(ctx);
    if (!ctx->gpu_detected || ctx->gpu_kind != GPU_KIND_NVIDIA) return 0;
    if (!ctx->nv.active) return 0;
    if (monotonic_ms() - ctx->nv.start_ms >= NVIDIA_QUERY_TIMEOUT_MS) {
        nvidia_abort_query(ctx);
        nvidia_clear_values(snap);
        return 1;
    }
    if (ctx->nv.fd >= 0) {
        char chunk[1024];
        int reads = 0;
        while (reads < NVIDIA_MAX_READS_PER_POLL) {
            ssize_t r = read(ctx->nv.fd, chunk, sizeof(chunk));
            if (r > 0) {
                for (ssize_t i = 0; i < r; i++) {
                    unsigned char c = (unsigned char)chunk[i];
                    if (ctx->nv.have_newline) {
                        continue; /* drain subsequent GPU lines with bounded scratch */
                    }
                    if (c == '\n') {
                        ctx->nv.have_newline = 1;
                        continue;
                    }
                    if (!ctx->nv.overflow) {
                        if (ctx->nv.len + 1 < sizeof(ctx->nv.buf)) {
                            ctx->nv.buf[ctx->nv.len++] = (char)c;
                        } else {
                            ctx->nv.overflow = 1;
                        }
                    }
                }
                reads++;
                continue;
            }
            if (r == 0) {
                close(ctx->nv.fd);
                ctx->nv.fd = -1;
                ctx->nv.eof = 1;
                break;
            }
            if (errno == EINTR) return 0;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            nvidia_abort_query(ctx);
            nvidia_clear_values(snap);
            return 1;
        }
    }
    if (ctx->nv.eof && ctx->nv.fd < 0) {
        int status = 0;
        pid_t old_pid = ctx->nv.pid;
        pid_t r = waitpid(old_pid, &status, WNOHANG);
        if (r == 0) return 0; /* child still exiting; timeout handled next poll */
        if (r < 0 && errno == EINTR) return 0;
        ctx->nv.active = 0;
        ctx->nv.pid = 0;
        ctx->nv.eof = 0;
        ctx->nv.start_ms = 0.0;
        ctx->nv.buf[ctx->nv.len] = '\0';
        if (r == old_pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
            !ctx->nv.overflow) {
            parse_nvidia_csv_first_line(ctx->nv.buf, snap);
        } else {
            nvidia_clear_values(snap);
        }
        ctx->nv.len = 0;
        ctx->nv.have_newline = 0;
        ctx->nv.overflow = 0;
        return 1;
    }
    return 0;
}

static void query_amd_gpu(const char *card_path, metrics_snapshot_t *snap) {
    nvidia_clear_values(snap);
    char path[COLLECTORS_PATH_MAX + 128];
    char buf[128];
    unsigned long long uv = 0;
    path_join(path, sizeof(path), card_path, "device/gpu_busy_percent", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        parse_u64_field(buf, "", &uv) == 0) {
        snap->gpu_util_pct = (double)uv;
    }
    path_join(path, sizeof(path), card_path, "device/mem_info_vram_used", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        parse_u64_field(buf, "", &uv) == 0) {
        snap->gpu_mem_used_mb = (double)uv / (1024.0 * 1024.0);
    }
    path_join(path, sizeof(path), card_path, "device/mem_info_vram_total", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        parse_u64_field(buf, "", &uv) == 0) {
        snap->gpu_mem_total_mb = (double)uv / (1024.0 * 1024.0);
    }
    path_join(path, sizeof(path), card_path, "device/hwmon", NULL, NULL);
    DIR *hw = opendir(path);
    if (hw) {
        struct dirent *ent;
        while ((ent = readdir(hw)) != NULL) {
            if (!has_prefix(ent->d_name, "hwmon")) continue;
            char tpath[COLLECTORS_PATH_MAX + 256];
            path_join(tpath, sizeof(tpath), path, ent->d_name, "temp1_input", NULL);
            if (read_file(tpath, buf, sizeof(buf)) >= 0 &&
                parse_u64_field(buf, "", &uv) == 0) {
                snap->gpu_temp_c = (double)uv / 1000.0;
                break;
            }
        }
        closedir(hw);
    }
}

static int sample_gpu(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    if (!ctx->gpu_detected) detect_gpu(ctx);
    if (ctx->gpu_kind == GPU_KIND_NVIDIA) {
        snap->gpu_present = 1;
        nvidia_reap_nonblocking(ctx);
        if (!ctx->nv.active && ctx->nv.reap_pid <= 0) {
            if (nvidia_start_query(ctx) != 0) {
                nvidia_clear_values(snap);
                return 1; /* launch failed: publish unavailable fields */
            }
        }
        return 0;
    } else if (ctx->gpu_kind == GPU_KIND_AMD) {
        snap->gpu_present = 1;
        query_amd_gpu(ctx->gpu_card_path, snap);
        return 1;
    }
    snap->gpu_present = 0;
    nvidia_clear_values(snap);
    return 0;
}

static void sample_loadavg(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    snap->load1 = snap->load5 = snap->load15 = NAN;
    if (!ctx || !ctx->paths.proc_loadavg[0]) return;
    FILE *fp = open_read_stream_cloexec(ctx->paths.proc_loadavg);
    if (!fp) return;
    char buf[256];
    if (fgets(buf, sizeof(buf), fp) != NULL) {
        double vals[3] = {NAN, NAN, NAN};
        const char *p = buf;
        int ok = 1;
        for (int i = 0; i < 3; i++) {
            while (*p == ' ' || *p == '\t') p++;
            char *end = NULL;
            double v = util_parse_double_c(p, &end);
            if (end == p || !isfinite(v)) {
                ok = 0;
                break;
            }
            vals[i] = v;
            p = end;
        }
        if (ok) {
            snap->load1 = vals[0];
            snap->load5 = vals[1];
            snap->load15 = vals[2];
        }
    }
    fclose(fp);
}

static int gpu_snapshot_changed(const collectors_ctx_t *ctx,
                                const metrics_snapshot_t *snap);
static void gpu_mark_published(collectors_ctx_t *ctx,
                               const metrics_snapshot_t *snap);

int collectors_ctx_poll_async(collectors_ctx_t *ctx) {
    if (!ctx) return 0;
    double now = collectors_monotonic_now();
    mount_probe_poll_slots(ctx, now);
    int updated = poll_nvidia_query(ctx, now, &ctx->last_snapshot);
    if (updated && gpu_snapshot_changed(ctx, &ctx->last_snapshot)) {
        ctx->pending_gpu_update = 1;
        ctx->pending_gpu_timestamp = now;
    } else if (updated) {
        updated = 0;
    }
    return updated;
}

int collectors_ctx_has_async_work(const collectors_ctx_t *ctx) {
    if (!ctx) return 0;
    return ctx->nv.active || ctx->nv.reap_pid > 0 ||
           mount_probe_has_active_untimed(ctx);
}

/* ---------------- context lifecycle and scheduling ---------------- */

collectors_ctx_t *collectors_ctx_create(const config_t *cfg) {
    if (!cfg) return NULL;
    collectors_ctx_t *ctx = (collectors_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->cfg = *cfg;
    ctx->nv.fd = -1;
    ctx->service_free_head = -1;
    ctx->mount_probe = mount_probe_state_create();
    if (!ctx->mount_probe) {
        free(ctx);
        return NULL;
    }
    collectors_paths_default(&ctx->paths);
    metrics_snapshot_init(&ctx->last_snapshot);
    init_net_group(&ctx->net_public, ctx->cfg.public_interfaces);
    init_net_group(&ctx->net_internal, ctx->cfg.internal_interfaces);
    detect_gpu(ctx);
    return ctx;
}

void collectors_ctx_destroy(collectors_ctx_t *ctx) {
    if (!ctx) return;
    mount_probe_state_free(ctx->mount_probe);
    nvidia_shutdown_query(ctx);
    free_service_tables(ctx);
    free(ctx);
}

void collectors_ctx_set_paths(collectors_ctx_t *ctx, const collectors_paths_t *paths) {
    if (!ctx || !paths) return;
    mount_probe_state_cancel_active(ctx->mount_probe);
    nvidia_shutdown_query(ctx);
    ctx->pending_gpu_update = 0;
    ctx->pending_gpu_timestamp = 0.0;
    ctx->gpu_published = 0;
    memset(ctx->disk_cache, 0, sizeof(ctx->disk_cache));
    ctx->paths = *paths;
    ctx->gpu_detected = 0;
    ctx->gpu_kind = GPU_KIND_NONE;
    ctx->gpu_card_path[0] = '\0';
    nvidia_clear_values(&ctx->last_snapshot);
    ctx->last_snapshot.gpu_present = 0;
}

void collectors_ctx_set_clock(collectors_ctx_t *ctx, collectors_clock_fn fn,
                              void *userdata) {
    if (!ctx) return;
    ctx->clock_fn = fn;
    ctx->clock_userdata = userdata;
}

void collectors_ctx_set_wall_clock(collectors_ctx_t *ctx, int injected,
                                   int64_t base_epoch, double base_mono) {
    if (!ctx) return;
    ctx->injected_clock = injected ? 1 : 0;
    ctx->injected_base_epoch = base_epoch;
    ctx->injected_base_mono = base_mono;
}

void collectors_ctx_reset(collectors_ctx_t *ctx) {
    if (!ctx) return;
    config_t cfg = ctx->cfg;
    collectors_paths_t paths = ctx->paths;
    char card_path[COLLECTORS_PATH_MAX];
    copy_str(card_path, sizeof(card_path), ctx->gpu_card_path);
    collectors_clock_fn clock_fn = ctx->clock_fn;
    void *clock_ud = ctx->clock_userdata;
    int injected_clock = ctx->injected_clock;
    int64_t injected_base_epoch = ctx->injected_base_epoch;
    double injected_base_mono = ctx->injected_base_mono;
    mount_probe_state_t *mp = ctx->mount_probe;
    mount_probe_state_reset(ctx, mp);
    nvidia_shutdown_query(ctx);
    pid_t pending_reap = ctx->nv.reap_pid;
    free_service_tables(ctx);
    memset(ctx, 0, sizeof(*ctx));
    ctx->cfg = cfg;
    ctx->paths = paths;
    ctx->clock_fn = clock_fn;
    ctx->clock_userdata = clock_ud;
    ctx->injected_clock = injected_clock;
    ctx->injected_base_epoch = injected_base_epoch;
    ctx->injected_base_mono = injected_base_mono;
    ctx->mount_probe = mp;
    ctx->nv.fd = -1;
    ctx->service_free_head = -1;
    ctx->nv.reap_pid = pending_reap;
    metrics_snapshot_init(&ctx->last_snapshot);
    init_net_group(&ctx->net_public, ctx->cfg.public_interfaces);
    init_net_group(&ctx->net_internal, ctx->cfg.internal_interfaces);
    copy_str(ctx->gpu_card_path, sizeof(ctx->gpu_card_path), card_path);
    detect_gpu(ctx);
}

static int is_due(int has_last, double last_time, double now, int interval) {
    if (!has_last) return 1;
    if (now < last_time) return 1;
    double iv = interval > 0 ? (double)interval : 1.0;
    return (now - last_time) >= iv - 1e-9;
}

static void consider_due(int *any, double *best, int has_last, double last,
                         int interval) {
    double iv = interval > 0 ? (double)interval : 1.0;
    double due = has_last ? last + iv : 0.0;
    if (!*any || due < *best) {
        *best = due;
        *any = 1;
    }
}

double collectors_ctx_next_due(const collectors_ctx_t *ctx) {
    if (!ctx) return 0.0;
    int any = 0;
    double best = 0.0;
    consider_due(&any, &best, ctx->has_fast_time, ctx->fast_time,
                 ctx->cfg.interval_seconds);
    consider_due(&any, &best, ctx->has_disk_usage_time, ctx->disk_usage_time,
                 ctx->cfg.disk_usage_seconds);
    consider_due(&any, &best, ctx->has_services_time, ctx->services_time,
                 ctx->cfg.services_seconds);
    if (ctx->gpu_detected && ctx->gpu_kind != GPU_KIND_NONE) {
        consider_due(&any, &best, ctx->has_gpu_time, ctx->gpu_time, 2);
    }
    if (ctx->nv.active || ctx->nv.reap_pid > 0) {
        double poll_due = collectors_monotonic_now() + NVIDIA_POLL_INTERVAL_S;
        if (!any || poll_due < best) {
            best = poll_due;
            any = 1;
        }
    }
    if (mount_probe_has_active_untimed(ctx)) {
        double poll_due = collectors_monotonic_now() + MOUNT_PROBE_POLL_INTERVAL_S;
        if (!any || poll_due < best) {
            best = poll_due;
            any = 1;
        }
    }
    return any ? best : 0.0;
}

void collectors_ctx_request_disk_usage_refresh(collectors_ctx_t *ctx) {
    if (!ctx) return;
    /* Next collect_at() sees the disk-usage group as due and starts/parses
     * mount probe helpers asynchronously; in-flight slots are not duplicated. */
    ctx->has_disk_usage_time = 0;
}

static int gpu_double_same(double a, double b) {
    return (isnan(a) && isnan(b)) || a == b;
}

static int gpu_snapshot_changed(const collectors_ctx_t *ctx,
                                const metrics_snapshot_t *snap) {
    if (!ctx->gpu_published) return 1;
    if (ctx->gpu_pub_present != snap->gpu_present) return 1;
    return !(gpu_double_same(ctx->gpu_pub_util, snap->gpu_util_pct) &&
             gpu_double_same(ctx->gpu_pub_mem_used,
                             snap->gpu_mem_used_mb) &&
             gpu_double_same(ctx->gpu_pub_mem_total,
                             snap->gpu_mem_total_mb) &&
             gpu_double_same(ctx->gpu_pub_temp, snap->gpu_temp_c));
}

static void gpu_mark_published(collectors_ctx_t *ctx,
                               const metrics_snapshot_t *snap) {
    ctx->gpu_published = 1;
    ctx->gpu_pub_present = snap->gpu_present;
    ctx->gpu_pub_util = snap->gpu_util_pct;
    ctx->gpu_pub_mem_used = snap->gpu_mem_used_mb;
    ctx->gpu_pub_mem_total = snap->gpu_mem_total_mb;
    ctx->gpu_pub_temp = snap->gpu_temp_c;
}

static int collect_at_impl(collectors_ctx_t *ctx, double now,
                           metrics_snapshot_t *out, int *changed_out,
                           int copy_if_changed, char *errbuf,
                           size_t errbuf_sz) {
    clear_err(errbuf, errbuf_sz);
    if (changed_out) *changed_out = 0;
    if (!ctx || !out || !isfinite(now)) return MTRTOOL_ERR_INVALID_ARG;
    metrics_snapshot_t *snap = &ctx->last_snapshot;
    snap->updated = 0;
    int64_t collect_wall_epoch = collector_wall_epoch_at(ctx, now);
    int mount_changed = mount_probe_poll(ctx, snap, now);
    int gpu_polled = poll_nvidia_query(ctx, now, snap);
    double gpu_ts = now;
    if (!gpu_polled && ctx->pending_gpu_update) {
        gpu_polled = 1;
        gpu_ts = ctx->pending_gpu_timestamp;
    }
    if (gpu_polled) {
        ctx->pending_gpu_update = 0;
        if (gpu_snapshot_changed(ctx, snap)) {
            snap->gpu_timestamp = gpu_ts;
            snap->updated |= METRICS_UPDATE_GPU;
            gpu_mark_published(ctx, snap);
        }
    }

    if (is_due(ctx->has_fast_time, ctx->fast_time, now, ctx->cfg.interval_seconds)) {
        sample_cpu(ctx, now, snap);
        sample_memory(ctx, snap);
        sample_network(ctx, now, snap);
        sample_disk_io(ctx, snap, collect_wall_epoch);
        sample_loadavg(ctx, snap);
        snap->fast_timestamp = now;
        snap->fast_wall_epoch = collect_wall_epoch;
        snap->updated |= METRICS_UPDATE_FAST;
        ctx->fast_time = now;
        ctx->has_fast_time = 1;
    }
    if (is_due(ctx->has_disk_usage_time, ctx->disk_usage_time, now,
               ctx->cfg.disk_usage_seconds)) {
        if (mount_probe_due(ctx, snap, now)) mount_changed = 1;
        ctx->disk_usage_time = now;
        ctx->has_disk_usage_time = 1;
    }
    if (mount_changed) {
        snap->disk_usage_timestamp = now;
        snap->updated |= METRICS_UPDATE_DISK_USAGE;
    }
    if (is_due(ctx->has_services_time, ctx->services_time, now,
               ctx->cfg.services_seconds)) {
        sample_services(ctx, now, snap, collect_wall_epoch);
        snap->services_timestamp = now;
        snap->services_wall_epoch = collect_wall_epoch;
        snap->updated |= METRICS_UPDATE_SERVICES;
        ctx->services_time = now;
        ctx->has_services_time = 1;
    }
    if (is_due(ctx->has_gpu_time, ctx->gpu_time, now, 2)) {
        int gpu_changed = sample_gpu(ctx, snap);
        if (poll_nvidia_query(ctx, now, snap)) gpu_changed = 1;
        if (gpu_changed && gpu_snapshot_changed(ctx, snap)) {
            snap->gpu_timestamp = now;
            snap->updated |= METRICS_UPDATE_GPU;
            gpu_mark_published(ctx, snap);
        }
        ctx->gpu_time = now;
        ctx->has_gpu_time = 1;
    }
    snap->timestamp = now;
    int changed = snap->updated != 0;
    if (!copy_if_changed || changed) *out = *snap;
    if (changed_out) *changed_out = changed;
    return MTRTOOL_OK;
}

int collectors_ctx_collect_at(collectors_ctx_t *ctx, double now,
                              metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz) {
    return collect_at_impl(ctx, now, out, NULL, 0, errbuf, errbuf_sz);
}

int collectors_ctx_collect_at_changed(collectors_ctx_t *ctx, double now,
                                      metrics_snapshot_t *out, int *changed,
                                      char *errbuf, size_t errbuf_sz) {
    return collect_at_impl(ctx, now, out, changed, 1, errbuf, errbuf_sz);
}

int collectors_ctx_collect(collectors_ctx_t *ctx, metrics_snapshot_t *out,
                           char *errbuf, size_t errbuf_sz) {
    return collectors_ctx_collect_at(ctx, collectors_monotonic_now(), out,
                                     errbuf, errbuf_sz);
}
