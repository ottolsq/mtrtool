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
#include "collectors_internal.h"

/* ---------------- disk IO (/proc/diskstats) ---------------- */


static int is_virtual_block(const char *name) {
    static const char *const prefixes[] = {
        "loop", "ram", "sr", "zram", "fd", "dm-", "md", "nbd", "rbd",
        "drbd", "bcache", "mtdblock", "zd"
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (collectors_has_prefix(name, prefixes[i])) return 1;
    }
    return 0;
}

static int looks_like_partition(const char *name) {
    size_t len = strlen(name);
    if (len == 0) return 0;
    if (collectors_has_prefix(name, "nvme")) {
        /* nvme0n1 is whole, nvme0n1p1 is a partition. */
        const char *p = strchr(name, 'p');
        if (p && p[1] != '\0') return 1;
        return 0;
    }
    if (collectors_has_prefix(name, "mmcblk")) {
        const char *p = strchr(name, 'p');
        if (p && p[1] != '\0') return 1;
        return 0;
    }
    if (collectors_has_prefix(name, "sd") || collectors_has_prefix(name, "vd") ||
        collectors_has_prefix(name, "xd") || collectors_has_prefix(name, "hd")) {
        if (len >= 3 && isdigit((unsigned char)name[len - 1])) return 1;
        return 0;
    }
    return 0;
}

static int disk_is_partition(const collectors_paths_t *paths, const char *name) {
    char path[COLLECTORS_PATH_MAX * 2];
    collectors_path_join(path, sizeof(path), paths->sys_block_root, name, "partition", NULL);
    struct stat st;
    if (stat(path, &st) == 0) return 1;
    return looks_like_partition(name);
}

/* Stacked logical block devices expose their lower devices under slaves/. */
static int disk_has_slaves(const collectors_paths_t *paths, const char *name) {
    char path[COLLECTORS_PATH_MAX * 2];
    collectors_path_join(path, sizeof(path), paths->sys_block_root, name, "slaves", NULL);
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
    collectors_path_join(entry, sizeof(entry), paths->sys_block_root, name, NULL, NULL);
    struct stat est;
    int present = lstat(entry, &est) == 0;
    if (out_sysfs_present) *out_sysfs_present = present ? 1 : 0;
    if (present && out_est) *out_est = est;
    if (is_virtual_block(name)) return 0;
    if (disk_is_partition(paths, name)) return 0;
    if (disk_has_slaves(paths, name)) return 0;
    if (!present) return 1;
    char devlink[COLLECTORS_PATH_MAX * 3];
    collectors_path_join(devlink, sizeof(devlink), entry, "device", NULL, NULL);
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
        h = collectors_fnv_byte(h, *p);
    }
    h = collectors_fnv_byte(h, (unsigned char)(major >> 8));
    h = collectors_fnv_byte(h, (unsigned char)major);
    h = collectors_fnv_byte(h, (unsigned char)(minor >> 8));
    h = collectors_fnv_byte(h, (unsigned char)minor);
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
        collectors_path_join(entry, sizeof(entry), ctx->paths.sys_block_root, name, NULL,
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
        collectors_copy_str(e->name, sizeof(e->name), name);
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
    if (collectors_parse_u64_token(p, &end, &major) != 0) return -1;
    if (*end != ' ' && *end != '\t') return -1;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    if (collectors_parse_u64_token(p, &end, &minor) != 0) return -1;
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
    if (!collectors_valid_kernel_name(name, name_sz)) return -1;
    unsigned long long t[11] = {0};
    int count = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '\n' || *p == '\r') break;
        unsigned long long v = 0;
        if (collectors_parse_u64_token(p, &end, &v) != 0) return -1;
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

void collectors_disk_sample_disk_io(collectors_ctx_t *ctx, metrics_snapshot_t *snap,
                           int64_t wall_epoch) {
    /* Timestamp close to the actual /proc/diskstats read; injected clock in tests. */
    double sample_time = collectors_ctx_now_seconds(ctx);
    FILE *fp = collectors_open_read_stream_cloexec(ctx->paths.proc_diskstats);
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
            collectors_copy_str(st->name, sizeof(st->name), name);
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
        collectors_copy_str(dio.name, sizeof(dio.name), name);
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

mount_probe_state_t *collectors_disk_mount_probe_state_create(void) {
    mount_probe_state_t *mp =
        (mount_probe_state_t *)calloc(1, sizeof(*mp));
    if (!mp) return NULL;
    for (int i = 0; i < MOUNT_PROBE_MAX_SLOTS; i++) {
        mp->slots[i].fd = -1;
    }
    return mp;
}

void collectors_disk_mount_probe_state_free(mount_probe_state_t *mp) {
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
void collectors_disk_mount_probe_state_reset(collectors_ctx_t *ctx,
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
                collectors_wall_epoch_at(ctx, real_now);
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

void collectors_disk_mount_probe_state_cancel_active(mount_probe_state_t *mp) {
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
        if (collectors_parse_u64_token(p, &end, &vals[i]) != 0) return 0;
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

void collectors_disk_mount_probe_poll_slots(collectors_ctx_t *ctx, double sample_now) {
    if (!ctx || !ctx->mount_probe) return;
    double real_now = collectors_monotonic_now();
    int64_t wall_now = collectors_wall_epoch_at(ctx, sample_now);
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
    FILE *fp = collectors_open_read_stream_cloexec(proc_mounts);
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
        collectors_copy_str(c->mount, sizeof(c->mount), full_mount);
        collectors_copy_str(c->device, sizeof(c->device), full_device);
        collectors_copy_str(c->fstype, sizeof(c->fstype), fstype);
    }
    free(line);
    fclose(fp);
    mp->candidate_count = count;
    return count;
}

static void mount_probe_fill_stale(const mount_probe_slot_t *slot,
                                   metrics_disk_usage_t *out) {
    memset(out, 0, sizeof(*out));
    collectors_copy_display_str(out->mount, sizeof(out->mount), slot->mount);
    collectors_copy_str(out->mount_key, sizeof(out->mount_key), slot->mount_key);
    collectors_copy_display_str(out->device, sizeof(out->device), slot->device);
    collectors_copy_display_str(out->fstype, sizeof(out->fstype), slot->fstype);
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
        collectors_copy_display_str(u->mount, sizeof(u->mount), slot->mount);
        collectors_copy_str(u->mount_key, sizeof(u->mount_key), slot->mount_key);
        collectors_copy_display_str(u->device, sizeof(u->device), slot->device);
        collectors_copy_display_str(u->fstype, sizeof(u->fstype), slot->fstype);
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
    collectors_disk_mount_probe_poll_slots(ctx, now);
    return mount_probe_publish(ctx, snap);
}

int mount_probe_due(collectors_ctx_t *ctx, metrics_snapshot_t *snap, double now) {
    mount_probe_state_t *mp = ctx ? ctx->mount_probe : NULL;
    if (!mp) return 0;
    mp->publish_dirty = 1;
    collectors_disk_mount_probe_poll_slots(ctx, now);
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
            slot->result_wall_epoch = collectors_wall_epoch_at(ctx, now);
            if (slot->pid > 0) {
                mount_probe_state_kill_slot(slot, SIGKILL,
                                            collectors_monotonic_now());
                slot->timed_out = 1;
                slot->canceled = 1;
            }
        }
        collectors_copy_str(slot->mount, sizeof(slot->mount), c->mount);
        collectors_copy_str(slot->device, sizeof(slot->device), c->device);
        collectors_copy_str(slot->fstype, sizeof(slot->fstype), c->fstype);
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
            slot->result_wall_epoch = collectors_wall_epoch_at(ctx, now);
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
            collectors_copy_str(slot->mount, sizeof(slot->mount), c->mount);
            collectors_copy_str(slot->mount_key, sizeof(slot->mount_key), c->mount_key);
            collectors_copy_str(slot->device, sizeof(slot->device), c->device);
            collectors_copy_str(slot->fstype, sizeof(slot->fstype), c->fstype);
            slot->seen_gen = (int)gen;
        }
        mount_probe_slot_t *slot = &mp->slots[si];
        if (slot->pid > 0) continue; /* one in-flight probe per mount slot */
        slot->canceled = 0;
        slot->timed_out = 0;
        if (mount_probe_start_helper(ctx, slot) != 0) {
            mount_probe_slot_mark_failed(slot, now,
                                         collectors_wall_epoch_at(ctx, now));
        }
    }
    collectors_disk_mount_probe_poll_slots(ctx, now);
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
