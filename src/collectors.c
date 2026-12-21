#include "collectors.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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

#define COLLECTORS_MAX_DISKS METRICS_MAX_DISKS
#define COLLECTORS_MAX_DISK_STATES 256
#define COLLECTORS_INITIAL_SERVICE_STATES 64
#define COLLECTORS_INITIAL_SERVICE_CANDIDATES 64
#define COLLECTORS_MAX_CGROUP_DEPTH 32
#define NVIDIA_QUERY_TIMEOUT_MS 500.0
#define NVIDIA_POLL_INTERVAL_S 0.05
#define MOUNT_PROBE_WORKER_STACK 512u * 1024u

typedef struct {
    char name[32];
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
} disk_state_t;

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
    int seen;
    unsigned long long seen_gen;
    int has_identity;
    uint64_t path_hash;
    dev_t dev;
    ino_t ino;
    int has_cpu;
    double cpu_last_time;
    double cpu_last_value;
    int has_r;
    double r_last_time;
    double r_last_value;
    int has_w;
    double w_last_time;
    double w_last_value;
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

typedef struct mount_probe_job {
    pthread_mutex_t lock;
    int refs;   /* owner context + detached worker */
    int done;
    int closed;
    size_t mount_count;
    metrics_disk_usage_t mounts[METRICS_MAX_MOUNTS];
    char proc_mounts[COLLECTORS_PATH_MAX];
    collectors_mount_probe_fn probe;
    void *probe_userdata;
    pthread_t thread;
} mount_probe_job_t;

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

    /* cgroup v2 service baselines and candidate buffer (dynamic, no cap) */
    service_state_t *services;
    size_t service_count;
    size_t service_cap;
    metrics_service_t *service_candidates;
    size_t service_candidate_cap;
    unsigned long long service_generation;

    /* GPU detection/query */
    int gpu_detected;
    gpu_kind_t gpu_kind;
    char gpu_card_path[COLLECTORS_PATH_MAX];
    nvidia_query_state_t nv;
    int pending_gpu_update;

    /* Background mount-path probe (stat/statvfs never on the UI thread). */
    mount_probe_job_t *mount_job;
    collectors_mount_probe_fn mount_probe_fn;
    void *mount_probe_userdata;

    /* Optional clock override for deterministic tests. */
    collectors_clock_fn clock_fn;
    void *clock_userdata;
};

static double ctx_now_seconds(const collectors_ctx_t *ctx) {
    if (ctx && ctx->clock_fn) return ctx->clock_fn(ctx->clock_userdata);
    return collectors_monotonic_now();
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

static int read_file(const char *path, char *buf, size_t bufsz) {
    if (!path || !buf || bufsz == 0) return -1;
    FILE *fp = fopen(path, "r");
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
    copy_str(paths->proc_mounts, sizeof(paths->proc_mounts), "/proc/mounts");
    copy_str(paths->sys_block_root, sizeof(paths->sys_block_root), "/sys/class/block");
    copy_str(paths->cgroup_root, sizeof(paths->cgroup_root), "/sys/fs/cgroup");
    copy_str(paths->dev_root, sizeof(paths->dev_root), "/dev");
    copy_str(paths->sys_drm_root, sizeof(paths->sys_drm_root), "/sys/class/drm");
    copy_str(paths->nvidia_smi_path, sizeof(paths->nvidia_smi_path), "/usr/bin/nvidia-smi");
    /* Optional path overrides (used by PTY/integration tests and unusual
     * container layouts); unset/empty keeps the standard host paths. */
    const char *ov = getenv("MTRTOOL_DEV_ROOT");
    if (ov && ov[0]) copy_str(paths->dev_root, sizeof(paths->dev_root), ov);
    ov = getenv("MTRTOOL_SYS_DRM_ROOT");
    if (ov && ov[0]) {
        copy_str(paths->sys_drm_root, sizeof(paths->sys_drm_root), ov);
    }
    ov = getenv("MTRTOOL_NVIDIA_SMI_PATH");
    if (ov && ov[0]) {
        copy_str(paths->nvidia_smi_path, sizeof(paths->nvidia_smi_path), ov);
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
    char line[1024];
    FILE *fp = fopen(ctx->paths.proc_stat, "r");
    if (!fp) {
        ctx->cpu_has_baseline = 0;
        snap->cpu_util_pct = NAN;
        return;
    }
    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        ctx->cpu_has_baseline = 0;
        snap->cpu_util_pct = NAN;
        return;
    }
    fclose(fp);

    unsigned long long cur[8];
    if (parse_proc_stat_line(line, cur) != 0) {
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

    FILE *fp = fopen(ctx->paths.proc_net_dev, "r");
    if (!fp) {
        for (size_t i = 0; i < pub_count; i++) ctx->net_public.ifaces[i].has_last = 0;
        for (size_t i = 0; i < int_count; i++) ctx->net_internal.ifaces[i].has_last = 0;
        ctx->net_public.has_time = 0;
        ctx->net_internal.has_time = 0;
        snap->net_public_tx_mbps = NAN;
        snap->net_internal_tx_mbps = NAN;
        return;
    }
    char line[4096];
    while (fgets(line, sizeof(line), fp)) {
        char *colon = strchr(line, ':');
        if (!colon) continue;
        char name[CONFIG_INTERFACE_NAME_MAX];
        size_t nlen = 0;
        const char *p = line;
        while (p < colon && isspace((unsigned char)*p)) p++;
        while (p < colon && !isspace((unsigned char)*p) &&
               nlen + 1 < sizeof(name)) {
            name[nlen++] = *p++;
        }
        name[nlen] = '\0';
        if (nlen == 0) continue;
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
static int disk_is_physical(const collectors_paths_t *paths, const char *name) {
    if (is_virtual_block(name)) return 0;
    if (disk_is_partition(paths, name)) return 0;
    if (disk_has_slaves(paths, name)) return 0;
    char entry[COLLECTORS_PATH_MAX * 2];
    path_join(entry, sizeof(entry), paths->sys_block_root, name, NULL, NULL);
    struct stat est;
    if (lstat(entry, &est) != 0) return 1;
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

/*
 * Parse one /proc/diskstats line with strict unsigned decimal tokens.
 * vals[0..6] = reads, sectors_read, ms_reading, writes, sectors_written,
 * ms_writing, ms_io (fields 4, 6, 7, 8, 10, 11, 13).
 */
static int parse_diskstats_line(const char *line, char *name, size_t name_sz,
                                unsigned long long vals[7]) {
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
    while (*p != '\0' && !isspace((unsigned char)*p)) {
        if (nlen + 1 < name_sz) name[nlen++] = *p;
        p++;
    }
    name[nlen] = '\0';
    if (nlen == 0) return -1;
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
    vals[0] = t[0];
    vals[1] = t[2];
    vals[2] = t[3];
    vals[3] = t[4];
    vals[4] = t[6];
    vals[5] = t[7];
    vals[6] = t[9];
    return 0;
}

static void sample_disk_io(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    /* Timestamp close to the actual /proc/diskstats read; injected clock in tests. */
    double sample_time = ctx_now_seconds(ctx);
    FILE *fp = fopen(ctx->paths.proc_diskstats, "r");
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

    char line[2048];
    while (fgets(line, sizeof(line), fp)) {
        char name[32];
        unsigned long long vals[7];
        if (parse_diskstats_line(line, name, sizeof(name), vals) != 0) continue;
        if (!disk_is_physical(&ctx->paths, name)) continue;

        unsigned long long r = vals[0], sr = vals[1], msr = vals[2];
        unsigned long long w = vals[3], sw = vals[4], msw = vals[5];
        unsigned long long msio = vals[6];

        int slot = -1;
        for (int i = 0; i < COLLECTORS_MAX_DISK_STATES; i++) {
            if (ctx->disks[i].active && strcmp(ctx->disks[i].name, name) == 0) {
                slot = i;
                break;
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
        if (!st->active || strcmp(st->name, name) != 0) {
            memset(st, 0, sizeof(*st));
            st->active = 1;
            copy_str(st->name, sizeof(st->name), name);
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
                double d_ios = (double)((r - st->reads) + (w - st->writes));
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
        if (snap->disk_io_count < METRICS_MAX_DISKS) {
            snap->disks[snap->disk_io_count++] = dio;
        }
    }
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

static int default_mount_probe(const char *mount_path,
                               collectors_mount_probe_result_t *out,
                               void *userdata) {
    (void)userdata;
    if (!mount_path || !out) return 0;
    struct stat st;
    if (stat(mount_path, &st) != 0) return 0;
    struct statvfs vfs;
    if (statvfs(mount_path, &vfs) != 0) return 0;
    unsigned long long frsize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
    if (frsize == 0 || vfs.f_blocks == 0) return 0;
    out->dev = (unsigned long long)st.st_dev;
    out->blocks = vfs.f_blocks;
    out->bfree = vfs.f_bfree;
    out->bavail = vfs.f_bavail;
    out->frsize = frsize;
    return 1;
}

static void mount_probe_job_unref(mount_probe_job_t *job) {
    if (!job) return;
    if (atomic_fetch_sub(&job->refs, 1) == 1) {
        pthread_mutex_destroy(&job->lock);
        free(job);
    }
}

typedef struct {
    mount_probe_job_t *job;
    FILE *fp;
    char *line;
} mount_worker_state_t;

static void mount_probe_cleanup(void *arg) {
    mount_worker_state_t *ws = (mount_worker_state_t *)arg;
    if (ws->fp) {
        fclose(ws->fp);
        ws->fp = NULL;
    }
    free(ws->line);
    ws->line = NULL;
    mount_probe_job_unref(ws->job);
}

/*
 * Background probe worker: discovers local mounts from /proc/mounts, decodes
 * full paths (rejecting overflow/embedded NUL), and calls the injectable probe
 * (default stat/statvfs). It writes results into job->mounts without the lock
 * and publishes done under the lock; the UI/destroy path never joins or waits
 * for it. SIGINT/SIGTERM are blocked here so terminal restore stays on the
 * main thread; pthread cancellation (SIGCANCEL) terminates a hooked blocking
 * probe on destroy, and cleanup frees the getline buffer/FILE even mid-probe.
 */
static void *mount_probe_worker(void *arg) {
    mount_probe_job_t *job = (mount_probe_job_t *)arg;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    (void)pthread_sigmask(SIG_BLOCK, &mask, NULL);

    mount_worker_state_t ws;
    ws.job = job;
    ws.fp = NULL;
    ws.line = NULL;
    pthread_cleanup_push(mount_probe_cleanup, &ws);

    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    size_t count = 0;
    size_t line_cap = 0;
    ws.fp = fopen(job->proc_mounts, "r");
    if (ws.fp) {
        dev_t seen_devs[METRICS_MAX_MOUNTS];
        size_t seen_dev_count = 0;
        while (getline(&ws.line, &line_cap, ws.fp) >= 0) {
            if (count >= METRICS_MAX_MOUNTS) break;
            char dev_raw[PATH_MAX], mnt_raw[PATH_MAX * 4], fstype[64];
            if (split_mount_line(ws.line, dev_raw, sizeof(dev_raw), mnt_raw,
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
            collectors_mount_probe_result_t pr;
            memset(&pr, 0, sizeof(pr));
            pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
            int ok = job->probe &&
                     job->probe(full_mount, &pr, job->probe_userdata);
            pthread_testcancel();
            pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
            if (!ok) continue;
            if (pr.frsize == 0 || pr.blocks == 0) continue;
            int duplicate = 0;
            for (size_t i = 0; i < seen_dev_count; i++) {
                if (seen_devs[i] == (dev_t)pr.dev) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) continue;
            double total = 0.0, used = 0.0, avail = 0.0, pct = NAN;
            collectors_disk_usage_math(pr.blocks, pr.bfree, pr.bavail,
                                       pr.frsize, &total, &used, &avail,
                                       &pct);
            metrics_disk_usage_t *u = &job->mounts[count++];
            memset(u, 0, sizeof(*u));
            copy_str(u->mount, sizeof(u->mount), full_mount);
            copy_str(u->mount_key, sizeof(u->mount_key), full_mount);
            copy_str(u->device, sizeof(u->device), full_device);
            copy_str(u->fstype, sizeof(u->fstype), fstype);
            u->total_bytes = total;
            u->used_bytes = used;
            u->avail_bytes = avail;
            u->use_pct = pct;
            if (seen_dev_count < METRICS_MAX_MOUNTS) {
                seen_devs[seen_dev_count++] = (dev_t)pr.dev;
            }
        }
        fclose(ws.fp);
        ws.fp = NULL;
    }
    free(ws.line);
    ws.line = NULL;
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    pthread_testcancel();
    pthread_mutex_lock(&job->lock);
    if (!job->closed) {
        job->mount_count = count;
        job->done = 1;
    }
    pthread_mutex_unlock(&job->lock);
    pthread_cleanup_pop(1);
    return NULL;
}

static void mount_probe_start(collectors_ctx_t *ctx) {
    if (!ctx || ctx->mount_job) return;
    mount_probe_job_t *job = (mount_probe_job_t *)calloc(1, sizeof(*job));
    if (!job) return;
    if (pthread_mutex_init(&job->lock, NULL) != 0) {
        free(job);
        return;
    }
    atomic_init(&job->refs, 2); /* owner context + worker */
    copy_str(job->proc_mounts, sizeof(job->proc_mounts),
             ctx->paths.proc_mounts);
    job->probe = ctx->mount_probe_fn ? ctx->mount_probe_fn
                                     : default_mount_probe;
    job->probe_userdata = ctx->mount_probe_fn ? ctx->mount_probe_userdata
                                              : NULL;
    pthread_attr_t attr;
    int attr_ok = pthread_attr_init(&attr) == 0;
    if (attr_ok) {
        (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        (void)pthread_attr_setstacksize(&attr, MOUNT_PROBE_WORKER_STACK);
    }
    int rc = pthread_create(&job->thread, attr_ok ? &attr : NULL,
                            mount_probe_worker, job);
    if (attr_ok) pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&job->lock);
        free(job);
        return;
    }
    ctx->mount_job = job;
}

static void mount_probe_cancel(collectors_ctx_t *ctx) {
    if (!ctx || !ctx->mount_job) return;
    mount_probe_job_t *job = ctx->mount_job;
    pthread_mutex_lock(&job->lock);
    int need_cancel = !job->done && !job->closed;
    job->closed = 1;
    if (need_cancel) {
        /* Called while holding the lock: a worker that has not published
         * done cannot exit/free the job before we release the lock (it must
         * lock before finishing normal work), so the thread id is valid. */
        (void)pthread_cancel(job->thread);
    }
    pthread_mutex_unlock(&job->lock);
    ctx->mount_job = NULL;
    mount_probe_job_unref(job);
}

/*
 * Publish a completed background probe (returns 1 when the snapshot's mount
 * list/availability was updated). Never waits for an in-flight probe; while
 * it runs the previous published list (or unavailable/empty) stays in place.
 */
static int poll_mount_probe(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    mount_probe_job_t *job = ctx ? ctx->mount_job : NULL;
    if (!job) return 0;
    int done = 0, closed = 0;
    size_t count = 0;
    pthread_mutex_lock(&job->lock);
    done = job->done;
    closed = job->closed;
    if (done && !closed) {
        count = job->mount_count;
        if (count > METRICS_MAX_MOUNTS) count = METRICS_MAX_MOUNTS;
        if (count > 0) {
            memcpy(snap->disk_usages, job->mounts,
                   count * sizeof(snap->disk_usages[0]));
        }
    }
    pthread_mutex_unlock(&job->lock);
    if (!done || closed) return 0;
    ctx->mount_job = NULL;
    mount_probe_job_unref(job);
    snap->disk_usage_count = count;
    return 1;
}

void collectors_ctx_set_mount_probe(collectors_ctx_t *ctx,
                                    collectors_mount_probe_fn fn,
                                    void *userdata) {
    if (!ctx) return;
    mount_probe_cancel(ctx);
    ctx->mount_probe_fn = fn;
    ctx->mount_probe_userdata = userdata;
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
    return rc;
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
static int read_io_stat_at(int dirfd, int *have_r, double *sum_r,
                           int *have_w, double *sum_w) {
    *have_r = 0;
    *have_w = 0;
    *sum_r = 0.0;
    *sum_w = 0.0;
    int fd = openat(dirfd, "io.stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return -1;
    }
    int non_empty = 0;
    int status = 0;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, fp)) >= 0) {
        if ((size_t)n != strlen(line)) {
            status = -2; /* embedded NUL / corrupt */
            break;
        }
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        int rc = parse_io_stat_line(line, have_r, sum_r, have_w, sum_w);
        if (rc < 0) {
            status = -2;
            break;
        }
        if (rc == 0) non_empty = 1;
    }
    if (ferror(fp)) status = -1;
    free(line);
    fclose(fp);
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

static metrics_service_t *acquire_service_candidate(collectors_ctx_t *ctx,
                                                    size_t *count) {
    if (*count >= ctx->service_candidate_cap) {
        size_t new_cap = ctx->service_candidate_cap
                             ? ctx->service_candidate_cap
                             : COLLECTORS_INITIAL_SERVICE_CANDIDATES;
        while (new_cap <= *count) {
            if (new_cap > SIZE_MAX / 2) {
                new_cap = *count + 1;
                break;
            }
            new_cap *= 2;
        }
        metrics_service_t *ns = (metrics_service_t *)realloc(
            ctx->service_candidates, new_cap * sizeof(*ns));
        if (!ns) return NULL;
        ctx->service_candidates = ns;
        ctx->service_candidate_cap = new_cap;
    }
    metrics_service_t *slot = &ctx->service_candidates[(*count)++];
    memset(slot, 0, sizeof(*slot));
    return slot;
}

/*
 * Traverse cgroup v2 relative to an already-open parent directory fd using
 * openat() only (no truncating path joins). The full relative path is folded
 * into a rolling FNV hash so arbitrarily deep service paths keep a stable
 * identity; identity/read races are avoided by fstat()/_openat() on the same
 * child dirfd.
 */
static void scan_cgroup_dir(collectors_ctx_t *ctx, int parent_dirfd, int depth,
                            uint64_t base_hash, double now,
                            size_t *cand_count) {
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

        char display[128];
        if (classify_service(ent->d_name, display, sizeof(display))) {
            char pbuf[128];
            unsigned long long pids = 0;
            if (read_at_file(cfd, "pids.current", pbuf, sizeof(pbuf)) >= 0 &&
                parse_u64_field(pbuf, "", &pids) == 0 && pids > 0) {
                int slot = -1;
                for (size_t i = 0; i < ctx->service_count; i++) {
                    if (ctx->services[i].has_identity &&
                        ctx->services[i].dev == cst.st_dev &&
                        ctx->services[i].ino == cst.st_ino &&
                        ctx->services[i].path_hash == h) {
                        slot = (int)i;
                        break;
                    }
                }
                if (slot < 0) {
                    /* Same path recreated (new inode/device): reset baselines. */
                    for (size_t i = 0; i < ctx->service_count; i++) {
                        if (ctx->services[i].has_identity &&
                            ctx->services[i].path_hash == h) {
                            slot = (int)i;
                            reset_service_baselines(&ctx->services[i]);
                            break;
                        }
                    }
                }
                if (slot < 0) {
                    for (size_t i = 0; i < ctx->service_count; i++) {
                        if (!ctx->services[i].has_identity) {
                            slot = (int)i;
                            memset(&ctx->services[i], 0,
                                   sizeof(ctx->services[i]));
                            break;
                        }
                    }
                }
                if (slot < 0) {
                    if (ensure_service_state_capacity(ctx,
                                                      ctx->service_count + 1) == 0) {
                        slot = (int)ctx->service_count;
                        memset(&ctx->services[slot], 0,
                               sizeof(ctx->services[slot]));
                        ctx->service_count++;
                    }
                }
                if (slot >= 0) {
                    service_state_t *ss = &ctx->services[slot];
                    ss->has_identity = 1;
                    ss->dev = cst.st_dev;
                    ss->ino = cst.st_ino;
                    ss->path_hash = h;
                    copy_str(ss->display, sizeof(ss->display), display);
                    ss->seen = 1;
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
                    if (read_io_stat_at(cfd, &have_r, &sum_r, &have_w,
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

                    metrics_service_t *svc =
                        acquire_service_candidate(ctx, cand_count);
                    if (svc) {
                        copy_str(svc->name, sizeof(svc->name), display);
                        svc->tasks = (unsigned int)pids;
                        svc->cpu_pct = cpu_pct;
                        svc->memory_bytes = mem_bytes;
                        svc->input_bps = in_bps;
                        svc->output_bps = out_bps;
                    }
                }
            }
        }
        scan_cgroup_dir(ctx, cfd, depth + 1, h, now, cand_count);
    }
    closedir(dir);
}

static void free_service_tables(collectors_ctx_t *ctx) {
    if (!ctx) return;
    free(ctx->services);
    ctx->services = NULL;
    ctx->service_count = 0;
    ctx->service_cap = 0;
    free(ctx->service_candidates);
    ctx->service_candidates = NULL;
    ctx->service_candidate_cap = 0;
}

static void sample_services(collectors_ctx_t *ctx, double now,
                            metrics_snapshot_t *snap) {
    snap->service_count = 0;
    ctx->service_generation++;
    if (ctx->service_generation == 0) {
        for (size_t i = 0; i < ctx->service_count; i++) {
            ctx->services[i].seen_gen = 0;
        }
        ctx->service_generation = 1;
    }
    size_t cand_count = 0;
    int root_fd = open(ctx->paths.cgroup_root,
                       O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        scan_cgroup_dir(ctx, root_fd, 0, FNV_OFFSET_BASIS, now, &cand_count);
    }
    for (size_t i = 0; i < ctx->service_count; i++) {
        if (ctx->services[i].has_identity &&
            ctx->services[i].seen_gen != ctx->service_generation) {
            memset(&ctx->services[i], 0, sizeof(ctx->services[i]));
        }
    }
    /* Compute/sort all active candidates before applying the display cap. */
    metrics_sort_services(ctx->service_candidates, cand_count,
                          METRICS_SORT_CPU);
    size_t out_n = cand_count;
    if (out_n > METRICS_MAX_SERVICES) out_n = METRICS_MAX_SERVICES;
    if (out_n > 0) {
        memcpy(snap->services, ctx->service_candidates,
               out_n * sizeof(snap->services[0]));
    }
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
    double v = strtod(tmp, &ep);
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

static void nvidia_start_query(collectors_ctx_t *ctx) {
    nvidia_reap_nonblocking(ctx);
    if (ctx->nv.active || ctx->nv.reap_pid > 0) return;
    int pipefd[2];
    if (pipe(pipefd) != 0) return;
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) (void)fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pipefd[1]);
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
        for (;;) {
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

static void sample_gpu(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    if (!ctx->gpu_detected) detect_gpu(ctx);
    if (ctx->gpu_kind == GPU_KIND_NVIDIA) {
        snap->gpu_present = 1;
        nvidia_reap_nonblocking(ctx);
        if (!ctx->nv.active && ctx->nv.reap_pid <= 0) {
            nvidia_start_query(ctx);
        }
    } else if (ctx->gpu_kind == GPU_KIND_AMD) {
        snap->gpu_present = 1;
        query_amd_gpu(ctx->gpu_card_path, snap);
    } else {
        snap->gpu_present = 0;
        nvidia_clear_values(snap);
    }
}

int collectors_ctx_poll_async(collectors_ctx_t *ctx) {
    if (!ctx) return 0;
    int updated = poll_nvidia_query(ctx, collectors_monotonic_now(),
                                    &ctx->last_snapshot);
    if (updated) ctx->pending_gpu_update = 1;
    return updated;
}

int collectors_ctx_has_async_work(const collectors_ctx_t *ctx) {
    if (!ctx) return 0;
    return ctx->nv.active || ctx->nv.reap_pid > 0;
}

/* ---------------- context lifecycle and scheduling ---------------- */

collectors_ctx_t *collectors_ctx_create(const config_t *cfg) {
    if (!cfg) return NULL;
    collectors_ctx_t *ctx = (collectors_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->cfg = *cfg;
    ctx->nv.fd = -1;
    collectors_paths_default(&ctx->paths);
    metrics_snapshot_init(&ctx->last_snapshot);
    init_net_group(&ctx->net_public, ctx->cfg.public_interfaces);
    init_net_group(&ctx->net_internal, ctx->cfg.internal_interfaces);
    detect_gpu(ctx);
    return ctx;
}

void collectors_ctx_destroy(collectors_ctx_t *ctx) {
    if (!ctx) return;
    mount_probe_cancel(ctx);
    nvidia_shutdown_query(ctx);
    free_service_tables(ctx);
    free(ctx);
}

void collectors_ctx_set_paths(collectors_ctx_t *ctx, const collectors_paths_t *paths) {
    if (!ctx || !paths) return;
    mount_probe_cancel(ctx);
    nvidia_shutdown_query(ctx);
    ctx->pending_gpu_update = 0;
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

void collectors_ctx_reset(collectors_ctx_t *ctx) {
    if (!ctx) return;
    config_t cfg = ctx->cfg;
    collectors_paths_t paths = ctx->paths;
    char card_path[COLLECTORS_PATH_MAX];
    copy_str(card_path, sizeof(card_path), ctx->gpu_card_path);
    collectors_clock_fn clock_fn = ctx->clock_fn;
    void *clock_ud = ctx->clock_userdata;
    collectors_mount_probe_fn probe_fn = ctx->mount_probe_fn;
    void *probe_ud = ctx->mount_probe_userdata;
    mount_probe_cancel(ctx);
    nvidia_shutdown_query(ctx);
    pid_t pending_reap = ctx->nv.reap_pid;
    free_service_tables(ctx);
    memset(ctx, 0, sizeof(*ctx));
    ctx->cfg = cfg;
    ctx->paths = paths;
    ctx->clock_fn = clock_fn;
    ctx->clock_userdata = clock_ud;
    ctx->mount_probe_fn = probe_fn;
    ctx->mount_probe_userdata = probe_ud;
    ctx->nv.fd = -1;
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
    return any ? best : 0.0;
}

int collectors_ctx_collect_at(collectors_ctx_t *ctx, double now,
                              metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz) {
    clear_err(errbuf, errbuf_sz);
    if (!ctx || !out || !isfinite(now)) return MTRTOOL_ERR_INVALID_ARG;
    metrics_snapshot_t *snap = &ctx->last_snapshot;
    snap->updated = 0;

    if (poll_nvidia_query(ctx, now, snap) || ctx->pending_gpu_update) {
        ctx->pending_gpu_update = 0;
        snap->gpu_timestamp = now;
        snap->updated |= METRICS_UPDATE_GPU;
    }
    if (poll_mount_probe(ctx, snap)) {
        snap->disk_usage_timestamp = now;
        snap->updated |= METRICS_UPDATE_DISK_USAGE;
    }

    if (is_due(ctx->has_fast_time, ctx->fast_time, now, ctx->cfg.interval_seconds)) {
        sample_cpu(ctx, now, snap);
        sample_memory(ctx, snap);
        sample_network(ctx, now, snap);
        sample_disk_io(ctx, snap);
        snap->fast_timestamp = now;
        snap->updated |= METRICS_UPDATE_FAST;
        ctx->fast_time = now;
        ctx->has_fast_time = 1;
    }
    if (is_due(ctx->has_disk_usage_time, ctx->disk_usage_time, now,
               ctx->cfg.disk_usage_seconds)) {
        mount_probe_start(ctx);
        ctx->disk_usage_time = now;
        ctx->has_disk_usage_time = 1;
    }
    if (is_due(ctx->has_services_time, ctx->services_time, now,
               ctx->cfg.services_seconds)) {
        sample_services(ctx, now, snap);
        snap->services_timestamp = now;
        snap->updated |= METRICS_UPDATE_SERVICES;
        ctx->services_time = now;
        ctx->has_services_time = 1;
    }
    if (is_due(ctx->has_gpu_time, ctx->gpu_time, now, 2)) {
        sample_gpu(ctx, snap);
        if (poll_nvidia_query(ctx, now, snap) || ctx->pending_gpu_update) {
            ctx->pending_gpu_update = 0;
            snap->gpu_timestamp = now;
            snap->updated |= METRICS_UPDATE_GPU;
        }
        if (ctx->gpu_kind == GPU_KIND_AMD) {
            snap->gpu_timestamp = now;
            snap->updated |= METRICS_UPDATE_GPU;
        }
        ctx->gpu_time = now;
        ctx->has_gpu_time = 1;
    }
    snap->timestamp = now;
    *out = *snap;
    return MTRTOOL_OK;
}

int collectors_ctx_collect(collectors_ctx_t *ctx, metrics_snapshot_t *out,
                           char *errbuf, size_t errbuf_sz) {
    return collectors_ctx_collect_at(ctx, collectors_monotonic_now(), out,
                                     errbuf, errbuf_sz);
}

/* ---------------- legacy wrappers ---------------- */

static collectors_ctx_t *legacy_default_ctx(void) {
    static collectors_ctx_t *g_ctx = NULL;
    if (!g_ctx) {
        config_t cfg;
        config_set_defaults(&cfg);
        g_ctx = collectors_ctx_create(&cfg);
    }
    return g_ctx;
}

static int legacy_sample_metric(metrics_snapshot_t *out, char *errbuf,
                                size_t errbuf_sz) {
    clear_err(errbuf, errbuf_sz);
    if (!out) return MTRTOOL_ERR_INVALID_ARG;
    collectors_ctx_t *ctx = legacy_default_ctx();
    if (!ctx) return MTRTOOL_ERR_NOMEM;
    return collectors_ctx_collect(ctx, out, errbuf, errbuf_sz);
}

int collectors_cpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    return legacy_sample_metric(out, errbuf, errbuf_sz);
}

int collectors_memory_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    return legacy_sample_metric(out, errbuf, errbuf_sz);
}

int collectors_network_sample(const config_t *cfg, metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz) {
    if (!cfg) return MTRTOOL_ERR_INVALID_ARG;
    static collectors_ctx_t *g_ctx = NULL;
    static config_t g_cfg;
    if (!g_ctx) {
        g_ctx = collectors_ctx_create(cfg);
        if (!g_ctx) return MTRTOOL_ERR_NOMEM;
        g_cfg = *cfg;
    } else if (strcmp(g_cfg.public_interfaces, cfg->public_interfaces) != 0 ||
               strcmp(g_cfg.internal_interfaces, cfg->internal_interfaces) != 0 ||
               g_cfg.interval_seconds != cfg->interval_seconds) {
        collectors_ctx_destroy(g_ctx);
        g_ctx = collectors_ctx_create(cfg);
        if (!g_ctx) return MTRTOOL_ERR_NOMEM;
        g_cfg = *cfg;
    }
    clear_err(errbuf, errbuf_sz);
    if (!out) return MTRTOOL_ERR_INVALID_ARG;
    return collectors_ctx_collect(g_ctx, out, errbuf, errbuf_sz);
}

int collectors_disk_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    return legacy_sample_metric(out, errbuf, errbuf_sz);
}

int collectors_disk_usage_sample(metrics_snapshot_t *out, char *errbuf,
                                 size_t errbuf_sz) {
    return legacy_sample_metric(out, errbuf, errbuf_sz);
}

int collectors_services_sample(metrics_snapshot_t *out, char *errbuf,
                               size_t errbuf_sz) {
    return legacy_sample_metric(out, errbuf, errbuf_sz);
}

int collectors_gpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    return legacy_sample_metric(out, errbuf, errbuf_sz);
}

int collectors_collect(const config_t *cfg, metrics_snapshot_t *out,
                       char *errbuf, size_t errbuf_sz) {
    if (!cfg || !out) return MTRTOOL_ERR_INVALID_ARG;
    static collectors_ctx_t *g_ctx = NULL;
    static config_t g_cfg;
    int reinit = 0;
    if (!g_ctx) {
        reinit = 1;
    } else if (g_cfg.interval_seconds != cfg->interval_seconds ||
               g_cfg.disk_usage_seconds != cfg->disk_usage_seconds ||
               g_cfg.services_seconds != cfg->services_seconds ||
               strcmp(g_cfg.public_interfaces, cfg->public_interfaces) != 0 ||
               strcmp(g_cfg.internal_interfaces, cfg->internal_interfaces) != 0) {
        collectors_ctx_destroy(g_ctx);
        g_ctx = NULL;
        reinit = 1;
    }
    if (reinit) {
        g_ctx = collectors_ctx_create(cfg);
        if (!g_ctx) return MTRTOOL_ERR_NOMEM;
        g_cfg = *cfg;
    }
    return collectors_ctx_collect(g_ctx, out, errbuf, errbuf_sz);
}
