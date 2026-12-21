#include "collectors.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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
#define COLLECTORS_MAX_DISK_LINES 64
#define COLLECTORS_MAX_SERVICE_STATES 256
#define COLLECTORS_MAX_NETDEV 64
#define COLLECTORS_MAX_CGROUP_DEPTH 16
#define COLLECTORS_MAX_MOUNT_FRAMES 4096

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
    char path[512];
    char display[128];
    int seen;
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

    /* Disk IO baselines */
    disk_state_t disks[COLLECTORS_MAX_DISKS];

    /* cgroup v2 service baselines */
    service_state_t services[COLLECTORS_MAX_SERVICE_STATES];

    /* GPU detection/query */
    int gpu_detected;
    gpu_kind_t gpu_kind;
    char gpu_card_path[COLLECTORS_PATH_MAX];
};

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

static int parse_u64_field(const char *line, const char *key_prefix,
                           unsigned long long *out) {
    if (!line || !key_prefix || !out) return -1;
    size_t klen = strlen(key_prefix);
    if (strncmp(line, key_prefix, klen) != 0) return -1;
    const char *p = line + klen;
    while (*p == ' ' || *p == '\t') p++;
    if (!isdigit((unsigned char)*p)) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (errno != 0 || end == p) return -1;
    *out = v;
    return 0;
}

static int parse_double_field(const char *line, const char *key_prefix,
                              double *out) {
    if (!line || !key_prefix || !out) return -1;
    size_t klen = strlen(key_prefix);
    if (strncmp(line, key_prefix, klen) != 0) return -1;
    const char *p = line + klen;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return -1;
    errno = 0;
    char *end = NULL;
    double v = strtod(p, &end);
    if (errno != 0 || end == p || !isfinite(v)) return -1;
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
}

/* ---------------- CPU ---------------- */

static int parse_proc_stat_line(const char *line, unsigned long long out[8]) {
    if (!line || strncmp(line, "cpu ", 4) != 0) return -1;
    unsigned long long vals[8] = {0};
    int n = sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu",
                   &vals[0], &vals[1], &vals[2], &vals[3],
                   &vals[4], &vals[5], &vals[6], &vals[7]);
    if (n < 4) return -1;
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
        if (parse_u64_field(line, "MemTotal:", &mem_total) == 0) {
            have_total = 1;
        } else if (parse_u64_field(line, "MemAvailable:", &mem_avail) == 0) {
            have_avail = 1;
        } else if (parse_u64_field(line, "SwapTotal:", &swap_total) == 0) {
            have_swap_total = 1;
        } else if (parse_u64_field(line, "SwapFree:", &swap_free) == 0) {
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

typedef struct {
    char name[64];
    unsigned long long rx_bytes;
    unsigned long long tx_bytes;
} netdev_entry_t;

static size_t parse_proc_net_dev(const char *path, netdev_entry_t *out, size_t max_n) {
    char buf[65536];
    if (read_file(path, buf, sizeof(buf)) < 0) return 0;
    size_t count = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(line, ':');
        if (!colon) continue;
        /* Name is left of the colon, trimmed. */
        char name[64];
        size_t nlen = 0;
        const char *p = line;
        while (p < colon && isspace((unsigned char)*p)) p++;
        while (p < colon && !isspace((unsigned char)*p) && nlen + 1 < sizeof(name)) {
            name[nlen++] = *p++;
        }
        name[nlen] = '\0';
        if (nlen == 0) continue;
        unsigned long long vals[16] = {0};
        int n = sscanf(colon + 1,
                       "%llu %llu %llu %llu %llu %llu %llu %llu "
                       "%llu %llu %llu %llu %llu %llu %llu %llu",
                       &vals[0], &vals[1], &vals[2], &vals[3],
                       &vals[4], &vals[5], &vals[6], &vals[7],
                       &vals[8], &vals[9], &vals[10], &vals[11],
                       &vals[12], &vals[13], &vals[14], &vals[15]);
        if (n < 9) continue;
        if (count < max_n) {
            copy_str(out[count].name, sizeof(out[count].name), name);
            out[count].rx_bytes = vals[0];
            out[count].tx_bytes = vals[8];
            count++;
        }
    }
    return count;
}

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

static const netdev_entry_t *find_netdev(const netdev_entry_t *entries,
                                        size_t count, const char *name) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(entries[i].name, name) == 0) return &entries[i];
    }
    return NULL;
}

static void sample_net_group(net_group_state_t *group,
                             const netdev_entry_t *entries, size_t entry_count,
                             double now, double *out_mbps) {
    int any_present = 0;
    if (!group->has_time) {
        group->last_time = now;
        group->has_time = 1;
        for (size_t i = 0; i < group->count; i++) {
            const netdev_entry_t *e = find_netdev(entries, entry_count,
                                                  group->ifaces[i].iface);
            if (!e || strcmp(group->ifaces[i].iface, "lo") == 0) {
                group->ifaces[i].has_last = 0;
                continue;
            }
            any_present = 1;
            group->ifaces[i].has_last = 1;
            group->ifaces[i].last_tx = e->tx_bytes;
        }
        (void)any_present;
        *out_mbps = NAN;
        return;
    }
    double dt = now - group->last_time;
    if (dt <= 0.0) {
        group->last_time = now;
        for (size_t i = 0; i < group->count; i++) {
            const netdev_entry_t *e = find_netdev(entries, entry_count,
                                                  group->ifaces[i].iface);
            if (e && strcmp(group->ifaces[i].iface, "lo") != 0) {
                group->ifaces[i].has_last = 1;
                group->ifaces[i].last_tx = e->tx_bytes;
            } else {
                group->ifaces[i].has_last = 0;
            }
        }
        *out_mbps = NAN;
        return;
    }
    double sum_delta = 0.0;
    int valid = 0;
    for (size_t i = 0; i < group->count; i++) {
        net_iface_state_t *st = &group->ifaces[i];
        const netdev_entry_t *e = find_netdev(entries, entry_count, st->iface);
        if (!e || strcmp(st->iface, "lo") == 0) {
            st->has_last = 0;
            continue;
        }
        any_present = 1;
        if (st->has_last) {
            if (e->tx_bytes >= st->last_tx) {
                sum_delta += (double)(e->tx_bytes - st->last_tx);
                valid++;
            }
            st->last_tx = e->tx_bytes;
        } else {
            st->has_last = 1;
            st->last_tx = e->tx_bytes;
        }
    }
    group->last_time = now;
    if (!any_present || valid == 0) {
        *out_mbps = NAN;
        return;
    }
    *out_mbps = sum_delta * 8.0 / 1000000.0 / dt;
}

static void sample_network(collectors_ctx_t *ctx, double now, metrics_snapshot_t *snap) {
    netdev_entry_t entries[COLLECTORS_MAX_NETDEV];
    size_t n = parse_proc_net_dev(ctx->paths.proc_net_dev, entries,
                                  COLLECTORS_MAX_NETDEV);
    if (n == 0) {
        for (size_t i = 0; i < ctx->net_public.count; i++) {
            ctx->net_public.ifaces[i].has_last = 0;
        }
        for (size_t i = 0; i < ctx->net_internal.count; i++) {
            ctx->net_internal.ifaces[i].has_last = 0;
        }
        ctx->net_public.has_time = 0;
        ctx->net_internal.has_time = 0;
        snap->net_public_tx_mbps = NAN;
        snap->net_internal_tx_mbps = NAN;
        return;
    }
    sample_net_group(&ctx->net_public, entries, n, now, &snap->net_public_tx_mbps);
    sample_net_group(&ctx->net_internal, entries, n, now, &snap->net_internal_tx_mbps);
}

/* ---------------- disk IO (/proc/diskstats) ---------------- */

static int has_prefix(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static int is_virtual_block(const char *name) {
    static const char *const prefixes[] = {"loop", "ram", "sr", "zram", "fd"};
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

static void sample_disk_io(collectors_ctx_t *ctx, double now, metrics_snapshot_t *snap) {
    FILE *fp = fopen(ctx->paths.proc_diskstats, "r");
    if (!fp) {
        for (int i = 0; i < COLLECTORS_MAX_DISKS; i++) ctx->disks[i].active = 0;
        snap->disk_io_count = 0;
        snap->disk_read_kbps = snap->disk_write_kbps = NAN;
        snap->io_await_ms = snap->io_svctm_ms = snap->io_busy_pct = NAN;
        return;
    }
    int seen[COLLECTORS_MAX_DISKS] = {0};
    snap->disk_io_count = 0;
    double sum_read = 0.0, sum_write = 0.0;
    double sum_ms = 0.0, sum_ms_io = 0.0, sum_ios = 0.0;
    double agg_dt = 0.0;
    int have_agg_valid = 0;

    char line[2048];
    while (fgets(line, sizeof(line), fp)) {
        int major = 0, minor = 0;
        unsigned long long r = 0, rmerge = 0, sr = 0, msr = 0;
        unsigned long long w = 0, wmerge = 0, sw = 0, msw = 0;
        unsigned long long inprog = 0, msio = 0, weighted = 0;
        char name[32];
        int n = sscanf(line,
                       "%d %d %31s %llu %llu %llu %llu %llu %llu %llu %llu "
                       "%llu %llu %llu",
                       &major, &minor, name, &r, &rmerge, &sr, &msr,
                       &w, &wmerge, &sw, &msw, &inprog, &msio, &weighted);
        if (n < 13) continue;
        if (is_virtual_block(name)) continue;
        if (disk_is_partition(&ctx->paths, name)) continue;
        if (snap->disk_io_count >= METRICS_MAX_DISKS) continue;

        int slot = -1;
        for (int i = 0; i < COLLECTORS_MAX_DISKS; i++) {
            if (ctx->disks[i].active && strcmp(ctx->disks[i].name, name) == 0) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            for (int i = 0; i < COLLECTORS_MAX_DISKS; i++) {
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

        metrics_disk_io_t *dio = &snap->disks[snap->disk_io_count];
        memset(dio, 0, sizeof(*dio));
        copy_str(dio->name, sizeof(dio->name), name);
        dio->read_kbps = dio->write_kbps = NAN;
        dio->await_ms = dio->svctm_ms = dio->busy_pct = NAN;

        if (!st->has_baseline) {
            st->has_baseline = 1;
            st->last_time = now;
            st->reads = r;
            st->sectors_read = sr;
            st->ms_reading = msr;
            st->writes = w;
            st->sectors_written = sw;
            st->ms_writing = msw;
            st->ms_io = msio;
        } else {
            double dt = now - st->last_time;
            int rollback = (dt <= 0.0 ||
                            r < st->reads || sr < st->sectors_read ||
                            msr < st->ms_reading ||
                            w < st->writes || sw < st->sectors_written ||
                            msw < st->ms_writing || msio < st->ms_io);
            if (rollback) {
                st->has_baseline = 1;
                st->last_time = now;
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
                dio->read_kbps = d_sr * 512.0 / 1024.0 / dt;
                dio->write_kbps = d_sw * 512.0 / 1024.0 / dt;
                if (d_ios > 0.0) {
                    dio->await_ms = (d_msr + d_msw) / d_ios;
                    dio->svctm_ms = d_msio / d_ios;
                }
                dio->busy_pct = d_msio / (dt * 1000.0) * 100.0;

                st->last_time = now;
                st->reads = r;
                st->sectors_read = sr;
                st->ms_reading = msr;
                st->writes = w;
                st->sectors_written = sw;
                st->ms_writing = msw;
                st->ms_io = msio;

                sum_read += dio->read_kbps;
                sum_write += dio->write_kbps;
                sum_ms += d_msr + d_msw;
                sum_ms_io += d_msio;
                sum_ios += d_ios;
                if (!have_agg_valid) agg_dt = dt;
                have_agg_valid = 1;
            }
        }
        snap->disk_io_count++;
    }
    fclose(fp);

    for (int i = 0; i < COLLECTORS_MAX_DISKS; i++) {
        if (ctx->disks[i].active && !seen[i]) {
            memset(&ctx->disks[i], 0, sizeof(ctx->disks[i]));
        }
    }

    if (have_agg_valid) {
        snap->disk_read_kbps = sum_read;
        snap->disk_write_kbps = sum_write;
        snap->io_await_ms = sum_ios > 0.0 ? sum_ms / sum_ios : NAN;
        snap->io_svctm_ms = sum_ios > 0.0 ? sum_ms_io / sum_ios : NAN;
        snap->io_busy_pct = agg_dt > 0.0 ? sum_ms_io / (agg_dt * 1000.0) * 100.0 : NAN;
    } else {
        snap->disk_read_kbps = snap->disk_write_kbps = NAN;
        snap->io_await_ms = snap->io_svctm_ms = snap->io_busy_pct = NAN;
    }
}

/* ---------------- disk usage (statvfs) ---------------- */

static int is_pseudo_fstype(const char *fs) {
    static const char *const skip[] = {
        "proc", "sysfs", "cgroup", "cgroup2", "devtmpfs", "devpts", "tmpfs",
        "mqueue", "hugetlbfs", "pstore", "bpf", "tracefs", "debugfs",
        "securityfs", "nsfs", "autofs", "overlay", "ramfs", "rpc_pipefs",
        "fusectl", "configfs", "efivarfs", "binfmt_misc", "selinuxfs",
        "nfsd", "sunrpc"
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (strcmp(fs, skip[i]) == 0) return 1;
    }
    if (strncmp(fs, "fuse.", 5) == 0) return 1;
    return 0;
}

static void unescape_mount(const char *src, char *dst, size_t dstsz) {
    size_t o = 0;
    for (size_t i = 0; src[i] != '\0' && o + 1 < dstsz; i++) {
        if (src[i] == '\\' && src[i + 1] >= '0' && src[i + 1] <= '7' &&
            src[i + 2] >= '0' && src[i + 2] <= '7' &&
            src[i + 3] >= '0' && src[i + 3] <= '7') {
            int val = (src[i + 1] - '0') * 64 + (src[i + 2] - '0') * 8 +
                      (src[i + 3] - '0');
            dst[o++] = (char)val;
            i += 3;
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static void sample_disk_usage(collectors_ctx_t *ctx, metrics_snapshot_t *snap) {
    snap->disk_usage_count = 0;
    FILE *fp = fopen(ctx->paths.proc_mounts, "r");
    if (!fp) return;
    char line[COLLECTORS_MAX_MOUNT_FRAMES];
    char seen_devices[METRICS_MAX_MOUNTS][64];
    size_t seen_dev_count = 0;
    while (fgets(line, sizeof(line), fp)) {
        char dev_raw[256], mnt_raw[256], fstype[64];
        int n = sscanf(line, "%255s %255s %63s", dev_raw, mnt_raw, fstype);
        if (n < 3) continue;
        if (is_pseudo_fstype(fstype)) continue;
        char device[64], mount[128];
        unescape_mount(dev_raw, device, sizeof(device));
        unescape_mount(mnt_raw, mount, sizeof(mount));
        int duplicate = 0;
        for (size_t i = 0; i < seen_dev_count; i++) {
            if (strcmp(seen_devices[i], device) == 0) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) continue;
        struct statvfs vfs;
        if (statvfs(mount, &vfs) != 0) continue;
        unsigned long long frsize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
        if (frsize == 0 || vfs.f_blocks == 0) continue;
        double total = (double)vfs.f_blocks * (double)frsize;
        double free_bytes = (double)vfs.f_bfree * (double)frsize;
        double used = total > free_bytes ? total - free_bytes : 0.0;
        if (snap->disk_usage_count >= METRICS_MAX_MOUNTS) break;
        metrics_disk_usage_t *u = &snap->disk_usages[snap->disk_usage_count++];
        memset(u, 0, sizeof(*u));
        copy_str(u->mount, sizeof(u->mount), mount);
        copy_str(u->device, sizeof(u->device), device);
        copy_str(u->fstype, sizeof(u->fstype), fstype);
        u->total_bytes = total;
        u->used_bytes = used;
        u->use_pct = total > 0.0 ? used / total * 100.0 : NAN;
        if (seen_dev_count < METRICS_MAX_MOUNTS) {
            copy_str(seen_devices[seen_dev_count], sizeof(seen_devices[0]), device);
            seen_dev_count++;
        }
    }
    fclose(fp);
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

static int parse_io_stat_file(const char *path, int *have_r, double *sum_r,
                              int *have_w, double *sum_w) {
    *have_r = 0;
    *have_w = 0;
    *sum_r = 0.0;
    *sum_w = 0.0;
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[2048];
    while (fgets(line, sizeof(line), fp)) {
        char *save = NULL;
        char *tok = strtok_r(line, " \t\r\n", &save);
        if (!tok) continue;
        int field_seen = 0;
        while ((tok = strtok_r(NULL, " \t\r\n", &save)) != NULL) {
            if (strncmp(tok, "rbytes=", 7) == 0) {
                double v = 0.0;
                if (parse_double_field(tok, "rbytes=", &v) == 0) {
                    *sum_r += v;
                    *have_r = 1;
                    field_seen = 1;
                }
            } else if (strncmp(tok, "wbytes=", 7) == 0) {
                double v = 0.0;
                if (parse_double_field(tok, "wbytes=", &v) == 0) {
                    *sum_w += v;
                    *have_w = 1;
                    field_seen = 1;
                }
            }
        }
        (void)field_seen;
    }
    fclose(fp);
    return 0;
}

static int parse_cpu_stat_file(const char *path, double *usage_usec) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[1024];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        double v = 0.0;
        if (parse_double_field(line, "usage_usec", &v) == 0) {
            *usage_usec = v;
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found ? 0 : -1;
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

static void scan_cgroup_tree(collectors_ctx_t *ctx, const char *rel,
                             int depth, double now, metrics_snapshot_t *snap,
                             int state_seen[COLLECTORS_MAX_SERVICE_STATES]) {
    if (depth > COLLECTORS_MAX_CGROUP_DEPTH) return;
    char dir_path[1024];
    if (rel[0] == '\0') {
        copy_str(dir_path, sizeof(dir_path), ctx->paths.cgroup_root);
    } else {
        path_join(dir_path, sizeof(dir_path), ctx->paths.cgroup_root, rel, NULL, NULL);
    }
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        /* cgroupfs exposes ~40 control files per directory; skip them using
         * d_type instead of lstat'ing every entry on every scan. */
        if (ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN) continue;
        char child_rel[768];
        if (rel[0] == '\0') {
            copy_str(child_rel, sizeof(child_rel), ent->d_name);
        } else {
            path_join(child_rel, sizeof(child_rel), rel, ent->d_name, NULL, NULL);
        }
        char child_path[1024];
        path_join(child_path, sizeof(child_path), ctx->paths.cgroup_root,
                  child_rel, NULL, NULL);
        struct stat st;
        if (ent->d_type == DT_UNKNOWN) {
            if (lstat(child_path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        }

        char display[128];
        if (classify_service(ent->d_name, display, sizeof(display))) {
            char pids_path[1200];
            path_join(pids_path, sizeof(pids_path), child_path, "pids.current",
                      NULL, NULL);
            char pbuf[128];
            unsigned long long pids = 0;
            if (read_file(pids_path, pbuf, sizeof(pbuf)) >= 0 &&
                parse_u64_field(pbuf, "", &pids) == 0 && pids > 0) {
                if (snap->service_count < METRICS_MAX_SERVICES) {
                    int slot = -1;
                    for (int i = 0; i < COLLECTORS_MAX_SERVICE_STATES; i++) {
                        if (ctx->services[i].path[0] != '\0' &&
                            strcmp(ctx->services[i].path, child_rel) == 0) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0) {
                        for (int i = 0; i < COLLECTORS_MAX_SERVICE_STATES; i++) {
                            if (ctx->services[i].path[0] == '\0') {
                                slot = i;
                                break;
                            }
                        }
                    }
                    if (slot >= 0) {
                        service_state_t *ss = &ctx->services[slot];
                        if (ss->path[0] == '\0') {
                            memset(ss, 0, sizeof(*ss));
                            copy_str(ss->path, sizeof(ss->path), child_rel);
                        }
                        copy_str(ss->display, sizeof(ss->display), display);
                        ss->seen = 1;
                        state_seen[slot] = 1;

                        char mem_path[1200];
                        path_join(mem_path, sizeof(mem_path), child_path,
                                  "memory.current", NULL, NULL);
                        char mbuf[128];
                        double mem_bytes = NAN;
                        if (read_file(mem_path, mbuf, sizeof(mbuf)) >= 0) {
                            unsigned long long mc = 0;
                            if (parse_u64_field(mbuf, "", &mc) == 0) {
                                mem_bytes = (double)mc;
                            }
                        }

                        char cpu_path[1200];
                        path_join(cpu_path, sizeof(cpu_path), child_path,
                                  "cpu.stat", NULL, NULL);
                        double usage = 0.0;
                        int have_cpu = parse_cpu_stat_file(cpu_path, &usage) == 0;
                        double cpu_pct = delta_rate_metric(
                            &ss->has_cpu, &ss->cpu_last_time, &ss->cpu_last_value,
                            have_cpu, usage, now, 100.0 / 1e6);

                        char io_path[1200];
                        path_join(io_path, sizeof(io_path), child_path,
                                  "io.stat", NULL, NULL);
                        int have_r = 0, have_w = 0;
                        double sum_r = 0.0, sum_w = 0.0;
                        int io_ok = parse_io_stat_file(io_path, &have_r, &sum_r,
                                                       &have_w, &sum_w) == 0;
                        if (!io_ok) {
                            have_r = 0;
                            have_w = 0;
                        }
                        double in_bps = delta_rate_metric(
                            &ss->has_r, &ss->r_last_time, &ss->r_last_value,
                            have_r, sum_r, now, 1.0);
                        double out_bps = delta_rate_metric(
                            &ss->has_w, &ss->w_last_time, &ss->w_last_value,
                            have_w, sum_w, now, 1.0);

                        metrics_service_t *svc =
                            &snap->services[snap->service_count++];
                        memset(svc, 0, sizeof(*svc));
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
        scan_cgroup_tree(ctx, child_rel, depth + 1, now, snap, state_seen);
    }
    closedir(dir);
}

static void sample_services(collectors_ctx_t *ctx, double now, metrics_snapshot_t *snap) {
    snap->service_count = 0;
    int state_seen[COLLECTORS_MAX_SERVICE_STATES] = {0};
    scan_cgroup_tree(ctx, "", 0, now, snap, state_seen);
    for (int i = 0; i < COLLECTORS_MAX_SERVICE_STATES; i++) {
        if (ctx->services[i].path[0] != '\0' && !state_seen[i]) {
            memset(&ctx->services[i], 0, sizeof(ctx->services[i]));
        }
    }
    metrics_sort_services(snap->services, snap->service_count, METRICS_SORT_NAME);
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

static void query_nvidia_gpu(const char *smi, metrics_snapshot_t *snap) {
    snap->gpu_util_pct = NAN;
    snap->gpu_mem_used_mb = NAN;
    snap->gpu_mem_total_mb = NAN;
    snap->gpu_temp_c = NAN;
    int pipefd[2];
    if (pipe(pipefd) != 0) return;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pipefd[1]);
        execl(smi, smi, "--query-gpu=utilization.gpu,memory.used,memory.total,temperature.gpu",
              "--format=csv,noheader,nounits", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    char buf[256];
    size_t len = 0;
    while (len + 1 < sizeof(buf)) {
        ssize_t r = read(pipefd[0], buf + len, sizeof(buf) - 1 - len);
        if (r <= 0) break;
        len += (size_t)r;
    }
    close(pipefd[0]);
    buf[len] = '\0';
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return;
    double util = NAN, used = NAN, total = NAN, temp = NAN;
    int n = sscanf(buf, "%lf , %lf , %lf , %lf", &util, &used, &total, &temp);
    if (n >= 1 && isfinite(util)) snap->gpu_util_pct = util;
    if (n >= 2 && isfinite(used)) snap->gpu_mem_used_mb = used;
    if (n >= 3 && isfinite(total)) snap->gpu_mem_total_mb = total;
    if (n >= 4 && isfinite(temp)) snap->gpu_temp_c = temp;
}

static void query_amd_gpu(const char *card_path, metrics_snapshot_t *snap) {
    snap->gpu_util_pct = NAN;
    snap->gpu_mem_used_mb = NAN;
    snap->gpu_mem_total_mb = NAN;
    snap->gpu_temp_c = NAN;
    char path[COLLECTORS_PATH_MAX + 128];
    char buf[128];
    path_join(path, sizeof(path), card_path, "device/gpu_busy_percent", NULL, NULL);
    double v = 0.0;
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        parse_double_field(buf, "", &v) == 0) {
        snap->gpu_util_pct = v;
    }
    path_join(path, sizeof(path), card_path, "device/mem_info_vram_used", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        parse_double_field(buf, "", &v) == 0) {
        snap->gpu_mem_used_mb = v / (1024.0 * 1024.0);
    }
    path_join(path, sizeof(path), card_path, "device/mem_info_vram_total", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        parse_double_field(buf, "", &v) == 0) {
        snap->gpu_mem_total_mb = v / (1024.0 * 1024.0);
    }
    DIR *hw = NULL;
    path_join(path, sizeof(path), card_path, "device/hwmon", NULL, NULL);
    hw = opendir(path);
    if (hw) {
        struct dirent *ent;
        while ((ent = readdir(hw)) != NULL) {
            if (!has_prefix(ent->d_name, "hwmon")) continue;
            char tpath[COLLECTORS_PATH_MAX + 256];
            path_join(tpath, sizeof(tpath), path, ent->d_name, "temp1_input", NULL);
            if (read_file(tpath, buf, sizeof(buf)) >= 0 &&
                parse_double_field(buf, "", &v) == 0) {
                snap->gpu_temp_c = v / 1000.0;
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
        query_nvidia_gpu(ctx->paths.nvidia_smi_path, snap);
    } else if (ctx->gpu_kind == GPU_KIND_AMD) {
        snap->gpu_present = 1;
        query_amd_gpu(ctx->gpu_card_path, snap);
    } else {
        snap->gpu_present = 0;
        snap->gpu_util_pct = NAN;
        snap->gpu_mem_used_mb = NAN;
        snap->gpu_mem_total_mb = NAN;
        snap->gpu_temp_c = NAN;
    }
}

/* ---------------- context lifecycle and scheduling ---------------- */

collectors_ctx_t *collectors_ctx_create(const config_t *cfg) {
    if (!cfg) return NULL;
    collectors_ctx_t *ctx = (collectors_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->cfg = *cfg;
    collectors_paths_default(&ctx->paths);
    metrics_snapshot_init(&ctx->last_snapshot);
    init_net_group(&ctx->net_public, ctx->cfg.public_interfaces);
    init_net_group(&ctx->net_internal, ctx->cfg.internal_interfaces);
    detect_gpu(ctx);
    return ctx;
}

void collectors_ctx_destroy(collectors_ctx_t *ctx) {
    free(ctx);
}

void collectors_ctx_set_paths(collectors_ctx_t *ctx, const collectors_paths_t *paths) {
    if (!ctx || !paths) return;
    ctx->paths = *paths;
    ctx->gpu_detected = 0;
    ctx->gpu_kind = GPU_KIND_NONE;
    ctx->gpu_card_path[0] = '\0';
}

void collectors_ctx_reset(collectors_ctx_t *ctx) {
    if (!ctx) return;
    config_t cfg = ctx->cfg;
    collectors_paths_t paths = ctx->paths;
    char card_path[COLLECTORS_PATH_MAX];
    copy_str(card_path, sizeof(card_path), ctx->gpu_card_path);
    memset(ctx, 0, sizeof(*ctx));
    ctx->cfg = cfg;
    ctx->paths = paths;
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

int collectors_ctx_collect_at(collectors_ctx_t *ctx, double now,
                              metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz) {
    clear_err(errbuf, errbuf_sz);
    if (!ctx || !out || !isfinite(now)) return MTRTOOL_ERR_INVALID_ARG;
    metrics_snapshot_t *snap = &ctx->last_snapshot;

    if (is_due(ctx->has_fast_time, ctx->fast_time, now, ctx->cfg.interval_seconds)) {
        sample_cpu(ctx, now, snap);
        sample_memory(ctx, snap);
        sample_network(ctx, now, snap);
        sample_disk_io(ctx, now, snap);
        ctx->fast_time = now;
        ctx->has_fast_time = 1;
    }
    if (is_due(ctx->has_disk_usage_time, ctx->disk_usage_time, now,
               ctx->cfg.disk_usage_seconds)) {
        sample_disk_usage(ctx, snap);
        ctx->disk_usage_time = now;
        ctx->has_disk_usage_time = 1;
    }
    if (is_due(ctx->has_services_time, ctx->services_time, now,
               ctx->cfg.services_seconds)) {
        sample_services(ctx, now, snap);
        ctx->services_time = now;
        ctx->has_services_time = 1;
    }
    if (is_due(ctx->has_gpu_time, ctx->gpu_time, now, 2)) {
        sample_gpu(ctx, snap);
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
