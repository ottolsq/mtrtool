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

#include "collectors_internal.h"

double collectors_ctx_now_seconds(const collectors_ctx_t *ctx) {
    if (ctx && ctx->clock_fn) return ctx->clock_fn(ctx->clock_userdata);
    return collectors_monotonic_now();
}

int64_t collectors_wall_epoch_at(const collectors_ctx_t *ctx,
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

void collectors_copy_str(char *dst, size_t dst_sz, const char *src) {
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
void collectors_copy_display_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    util_sanitize_display(src ? src : "", dst, dst_sz);
}

/* Device/interface name allowlist: non-empty, bounded, [A-Za-z0-9._-]. */
int collectors_valid_kernel_name(const char *name, size_t max_len) {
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
void collectors_path_join(char *dst, size_t dst_sz, const char *a, const char *b,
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

FILE *collectors_open_read_stream_cloexec(const char *path) {
    if (!path) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    FILE *fp = fdopen(fd, "r");
    if (!fp) close(fd);
    return fp;
}

static int read_file(const char *path, char *buf, size_t bufsz) {
    if (!path || !buf || bufsz == 0) return -1;
    FILE *fp = collectors_open_read_stream_cloexec(path);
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
 * overflow. collectors_parse_u64_token() skips leading spaces/tabs and returns a pointer
 * just past the digits. All counter parsers go through this so a negative
 * token like "-1" can never wrap to ULLONG_MAX and cause a spike.
 */
int collectors_parse_u64_token(const char *p, const char **endp,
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
int collectors_parse_u64_field(const char *line, const char *key_prefix,
                           unsigned long long *out) {
    if (!line || !key_prefix || !out) return -1;
    size_t klen = strlen(key_prefix);
    if (strncmp(line, key_prefix, klen) != 0) return -1;
    const char *end = NULL;
    unsigned long long v = 0;
    if (collectors_parse_u64_token(line + klen, &end, &v) != 0) return -1;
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
    if (collectors_parse_u64_token(line + klen, &end, &v) != 0) return -1;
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
    collectors_copy_str(paths->proc_stat, sizeof(paths->proc_stat), "/proc/stat");
    collectors_copy_str(paths->proc_meminfo, sizeof(paths->proc_meminfo), "/proc/meminfo");
    collectors_copy_str(paths->proc_net_dev, sizeof(paths->proc_net_dev), "/proc/net/dev");
    collectors_copy_str(paths->proc_diskstats, sizeof(paths->proc_diskstats), "/proc/diskstats");
    collectors_copy_str(paths->proc_loadavg, sizeof(paths->proc_loadavg), "/proc/loadavg");
    collectors_copy_str(paths->proc_mounts, sizeof(paths->proc_mounts), "/proc/mounts");
    collectors_copy_str(paths->sys_block_root, sizeof(paths->sys_block_root), "/sys/class/block");
    collectors_copy_str(paths->cgroup_root, sizeof(paths->cgroup_root), "/sys/fs/cgroup");
    collectors_copy_str(paths->dev_root, sizeof(paths->dev_root), "/dev");
    collectors_copy_str(paths->sys_drm_root, sizeof(paths->sys_drm_root), "/sys/class/drm");
    collectors_copy_str(paths->nvidia_smi_path, sizeof(paths->nvidia_smi_path), "/usr/bin/nvidia-smi");
    collectors_copy_str(paths->mount_probe_helper, sizeof(paths->mount_probe_helper),
             "/proc/self/exe");
    /* Test-only path overrides are compiled in only for -DMTRTOOL_TEST_HOOKS
     * test builds; production binaries always use the fixed host paths.
     * Unset/empty keeps the standard host paths. */
    const char *ov = util_test_env("MTRTOOL_DEV_ROOT");
    if (ov && ov[0]) collectors_copy_str(paths->dev_root, sizeof(paths->dev_root), ov);
    ov = util_test_env("MTRTOOL_SYS_DRM_ROOT");
    if (ov && ov[0]) {
        collectors_copy_str(paths->sys_drm_root, sizeof(paths->sys_drm_root), ov);
    }
    ov = util_test_env("MTRTOOL_NVIDIA_SMI_PATH");
    if (ov && ov[0]) {
        collectors_copy_str(paths->nvidia_smi_path, sizeof(paths->nvidia_smi_path), ov);
    }
    ov = util_test_env("MTRTOOL_PROC_MOUNTS");
    if (ov && ov[0]) collectors_copy_str(paths->proc_mounts, sizeof(paths->proc_mounts), ov);
    ov = util_test_env("MTRTOOL_CGROUP_ROOT");
    if (ov && ov[0]) collectors_copy_str(paths->cgroup_root, sizeof(paths->cgroup_root), ov);
    ov = util_test_env("MTRTOOL_MOUNT_PROBE_HELPER");
    if (ov && ov[0]) {
        collectors_copy_str(paths->mount_probe_helper,
                 sizeof(paths->mount_probe_helper), ov);
    }
    ov = util_test_env("MTRTOOL_PROC_DISKSTATS");
    if (ov && ov[0]) {
        collectors_copy_str(paths->proc_diskstats, sizeof(paths->proc_diskstats), ov);
    }
    ov = util_test_env("MTRTOOL_PROC_LOADAVG");
    if (ov && ov[0]) {
        collectors_copy_str(paths->proc_loadavg, sizeof(paths->proc_loadavg), ov);
    }
    ov = util_test_env("MTRTOOL_SYS_BLOCK_ROOT");
    if (ov && ov[0]) {
        collectors_copy_str(paths->sys_block_root, sizeof(paths->sys_block_root), ov);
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
        if (collectors_parse_u64_token(p, &end, &v) != 0) return -1;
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
    FILE *fp = collectors_open_read_stream_cloexec(ctx->paths.proc_stat);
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
        collectors_copy_str(group->ifaces[i].iface, sizeof(group->ifaces[i].iface), tokens[i]);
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

    FILE *fp = collectors_open_read_stream_cloexec(ctx->paths.proc_net_dev);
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
        if (!collectors_valid_kernel_name(name, sizeof(name))) continue;
        unsigned long long vals[16] = {0};
        int nvals = 0;
        int bad = 0;
        p = colon + 1;
        for (;;) {
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0' || *p == '\n' || *p == '\r') break;
            unsigned long long v = 0;
            const char *end = NULL;
            if (collectors_parse_u64_token(p, &end, &v) != 0) {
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

int collectors_has_prefix(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

uint64_t collectors_fnv_byte(uint64_t h, unsigned char b) {
    h ^= (uint64_t)b;
    h *= FNV_PRIME;
    return h;
}

uint64_t collectors_fnv_str(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h = collectors_fnv_byte(h, *p);
    }
    return h;
}

int collectors_make_nonblocking_pipe(int fds[2]) {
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

/* ---------------- GPU ---------------- */

static int dir_has_nvidia_node(const char *dev_root) {
    DIR *dir = opendir(dev_root);
    if (!dir) return 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!collectors_has_prefix(ent->d_name, "nvidia")) continue;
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
        if (!collectors_has_prefix(ent->d_name, "card")) continue;
        char path[COLLECTORS_PATH_MAX];
        collectors_path_join(path, sizeof(path), drm_root, ent->d_name,
                  "device/gpu_busy_percent", NULL);
        if (access(path, R_OK) == 0) {
            collectors_path_join(card_path, card_path_sz, drm_root, ent->d_name, NULL, NULL);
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
        collectors_copy_str(ctx->gpu_card_path, sizeof(ctx->gpu_card_path), card);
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
    if (collectors_make_nonblocking_pipe(pipefd) != 0) return -1;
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
    collectors_path_join(path, sizeof(path), card_path, "device/gpu_busy_percent", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        collectors_parse_u64_field(buf, "", &uv) == 0) {
        snap->gpu_util_pct = (double)uv;
    }
    collectors_path_join(path, sizeof(path), card_path, "device/mem_info_vram_used", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        collectors_parse_u64_field(buf, "", &uv) == 0) {
        snap->gpu_mem_used_mb = (double)uv / (1024.0 * 1024.0);
    }
    collectors_path_join(path, sizeof(path), card_path, "device/mem_info_vram_total", NULL, NULL);
    if (read_file(path, buf, sizeof(buf)) >= 0 &&
        collectors_parse_u64_field(buf, "", &uv) == 0) {
        snap->gpu_mem_total_mb = (double)uv / (1024.0 * 1024.0);
    }
    collectors_path_join(path, sizeof(path), card_path, "device/hwmon", NULL, NULL);
    DIR *hw = opendir(path);
    if (hw) {
        struct dirent *ent;
        while ((ent = readdir(hw)) != NULL) {
            if (!collectors_has_prefix(ent->d_name, "hwmon")) continue;
            char tpath[COLLECTORS_PATH_MAX + 256];
            collectors_path_join(tpath, sizeof(tpath), path, ent->d_name, "temp1_input", NULL);
            if (read_file(tpath, buf, sizeof(buf)) >= 0 &&
                collectors_parse_u64_field(buf, "", &uv) == 0) {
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
    FILE *fp = collectors_open_read_stream_cloexec(ctx->paths.proc_loadavg);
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
    collectors_disk_mount_probe_poll_slots(ctx, now);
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
    ctx->mount_probe = collectors_disk_mount_probe_state_create();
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
    collectors_disk_mount_probe_state_free(ctx->mount_probe);
    nvidia_shutdown_query(ctx);
    collectors_cgroup_free_service_tables(ctx);
    free(ctx);
}

void collectors_ctx_set_paths(collectors_ctx_t *ctx, const collectors_paths_t *paths) {
    if (!ctx || !paths) return;
    collectors_disk_mount_probe_state_cancel_active(ctx->mount_probe);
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
    collectors_copy_str(card_path, sizeof(card_path), ctx->gpu_card_path);
    collectors_clock_fn clock_fn = ctx->clock_fn;
    void *clock_ud = ctx->clock_userdata;
    int injected_clock = ctx->injected_clock;
    int64_t injected_base_epoch = ctx->injected_base_epoch;
    double injected_base_mono = ctx->injected_base_mono;
    mount_probe_state_t *mp = ctx->mount_probe;
    collectors_disk_mount_probe_state_reset(ctx, mp);
    nvidia_shutdown_query(ctx);
    pid_t pending_reap = ctx->nv.reap_pid;
    collectors_cgroup_free_service_tables(ctx);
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
    collectors_copy_str(ctx->gpu_card_path, sizeof(ctx->gpu_card_path), card_path);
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
    int64_t collect_wall_epoch = collectors_wall_epoch_at(ctx, now);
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
        collectors_disk_sample_disk_io(ctx, snap, collect_wall_epoch);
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
        collectors_cgroup_sample_services(ctx, now, snap, collect_wall_epoch);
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
