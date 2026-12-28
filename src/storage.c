#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

/*
 * mtrtool v0.4a storage implementation.
 * Architecture reference: docs/architecture-v0.4.md sections 3, 5 and 6.
 */

_Static_assert(STORAGE_HEADER_SIZE == 20, "header layout");
_Static_assert(STORAGE_HOST_RECORD_SIZE == 8 + 17 * 8, "host record layout");
_Static_assert(STORAGE_DISK_RECORD_SIZE == 8 + 5 * 8, "disk record layout");
_Static_assert(STORAGE_MOUNT_RECORD_SIZE == 8 + 4 * 8 + 4,
               "mount record layout");
_Static_assert(STORAGE_SERVICE_RECORD_SIZE == 8 + 4 + 4 * 8,
               "service record layout");

const char *storage_strerror(int code) {
    switch (code) {
    case STORAGE_OK:
        return "ok";
    case STORAGE_ERR_INVALID:
        return "invalid argument";
    case STORAGE_ERR_IO:
        return "I/O error";
    case STORAGE_ERR_MAGIC:
        return "bad file magic";
    case STORAGE_ERR_VERSION:
        return "unsupported file version";
    case STORAGE_ERR_RECORD_SIZE:
        return "record size mismatch";
    case STORAGE_ERR_LOCKED:
        return "storage is locked by another instance";
    case STORAGE_ERR_NOMEM:
        return "out of memory";
    case STORAGE_ERR_NO_DATA:
        return "no data";
    case STORAGE_ERR_CORRUPT:
        return "corrupt storage file";
    }
    return "unknown storage error";
}

const char *storage_kind_magic(storage_kind_t kind) {
    switch (kind) {
    case STORAGE_KIND_HOST:
        return STORAGE_MAGIC_HOST;
    case STORAGE_KIND_DISK:
        return STORAGE_MAGIC_DISK;
    case STORAGE_KIND_MOUNT:
        return STORAGE_MAGIC_MOUNT;
    case STORAGE_KIND_SERVICE:
        return STORAGE_MAGIC_SERVICE;
    }
    return "";
}

uint32_t storage_record_size(storage_kind_t kind) {
    switch (kind) {
    case STORAGE_KIND_HOST:
        return STORAGE_HOST_RECORD_SIZE;
    case STORAGE_KIND_DISK:
        return STORAGE_DISK_RECORD_SIZE;
    case STORAGE_KIND_MOUNT:
        return STORAGE_MOUNT_RECORD_SIZE;
    case STORAGE_KIND_SERVICE:
        return STORAGE_SERVICE_RECORD_SIZE;
    }
    return 0;
}

const char *storage_kind_filename_prefix(storage_kind_t kind) {
    switch (kind) {
    case STORAGE_KIND_HOST:
        return "host-";
    case STORAGE_KIND_DISK:
        return "disk-";
    case STORAGE_KIND_MOUNT:
        return "mount-";
    case STORAGE_KIND_SERVICE:
        return "svc-";
    }
    return "";
}

/* ---------------- little-endian encoding helpers ---------------- */

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
    }
}

static uint64_t get_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (8 * i);
    }
    return v;
}

static void put_i64_le(uint8_t *p, int64_t v) {
    put_u64_le(p, (uint64_t)v);
}

static int64_t get_i64_le(const uint8_t *p) {
    return (int64_t)get_u64_le(p);
}

static void put_double_le(uint8_t *p, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    put_u64_le(p, bits);
}

static double get_double_le(const uint8_t *p) {
    uint64_t bits = get_u64_le(p);
    double v = 0.0;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* ---------------- record codecs ---------------- */

void storage_host_encode(const storage_host_record_t *rec,
                         uint8_t out[STORAGE_HOST_RECORD_SIZE]) {
    const double *fields[17] = {
        &rec->cpu_pct,           &rec->mem_used_mb,
        &rec->mem_total_mb,      &rec->mem_util_pct,
        &rec->swap_used_mb,      &rec->swap_total_mb,
        &rec->swap_util_pct,     &rec->net_public_tx_mbps,
        &rec->net_internal_tx_mbps, &rec->disk_read_kbps,
        &rec->disk_write_kbps,   &rec->io_await_ms,
        &rec->io_svctm_ms,       &rec->io_busy_pct,
        &rec->load1,             &rec->load5,
        &rec->load15
    };
    put_i64_le(out, rec ? rec->epoch : 0);
    for (size_t i = 0; i < 17; i++) {
        put_double_le(out + 8 + i * 8, rec ? *fields[i] : NAN);
    }
}

int storage_host_decode(const uint8_t in[STORAGE_HOST_RECORD_SIZE],
                        storage_host_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    out->epoch = get_i64_le(in);
    double *fields[17] = {
        &out->cpu_pct,           &out->mem_used_mb,
        &out->mem_total_mb,      &out->mem_util_pct,
        &out->swap_used_mb,      &out->swap_total_mb,
        &out->swap_util_pct,     &out->net_public_tx_mbps,
        &out->net_internal_tx_mbps, &out->disk_read_kbps,
        &out->disk_write_kbps,   &out->io_await_ms,
        &out->io_svctm_ms,       &out->io_busy_pct,
        &out->load1,             &out->load5,
        &out->load15
    };
    for (size_t i = 0; i < 17; i++) {
        *fields[i] = get_double_le(in + 8 + i * 8);
    }
    return STORAGE_OK;
}

void storage_disk_encode(const storage_disk_record_t *rec,
                         uint8_t out[STORAGE_DISK_RECORD_SIZE]) {
    put_i64_le(out, rec ? rec->epoch : 0);
    put_double_le(out + 8, rec ? rec->read_kbps : NAN);
    put_double_le(out + 16, rec ? rec->write_kbps : NAN);
    put_double_le(out + 24, rec ? rec->await_ms : NAN);
    put_double_le(out + 32, rec ? rec->svctm_ms : NAN);
    put_double_le(out + 40, rec ? rec->busy_pct : NAN);
}

int storage_disk_decode(const uint8_t in[STORAGE_DISK_RECORD_SIZE],
                        storage_disk_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    out->epoch = get_i64_le(in);
    out->read_kbps = get_double_le(in + 8);
    out->write_kbps = get_double_le(in + 16);
    out->await_ms = get_double_le(in + 24);
    out->svctm_ms = get_double_le(in + 32);
    out->busy_pct = get_double_le(in + 40);
    return STORAGE_OK;
}

void storage_mount_encode(const storage_mount_record_t *rec,
                          uint8_t out[STORAGE_MOUNT_RECORD_SIZE]) {
    put_i64_le(out, rec ? rec->epoch : 0);
    put_double_le(out + 8, rec ? rec->used_bytes : NAN);
    put_double_le(out + 16, rec ? rec->total_bytes : NAN);
    put_double_le(out + 24, rec ? rec->avail_bytes : NAN);
    put_double_le(out + 32, rec ? rec->use_pct : NAN);
    put_u32_le(out + 40, rec ? rec->flags : 0u);
}

int storage_mount_decode(const uint8_t in[STORAGE_MOUNT_RECORD_SIZE],
                         storage_mount_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    out->epoch = get_i64_le(in);
    out->used_bytes = get_double_le(in + 8);
    out->total_bytes = get_double_le(in + 16);
    out->avail_bytes = get_double_le(in + 24);
    out->use_pct = get_double_le(in + 32);
    out->flags = get_u32_le(in + 40);
    return STORAGE_OK;
}

void storage_service_encode(const storage_service_record_t *rec,
                            uint8_t out[STORAGE_SERVICE_RECORD_SIZE]) {
    put_i64_le(out, rec ? rec->epoch : 0);
    put_u32_le(out + 8, rec ? rec->tasks : 0u);
    put_double_le(out + 12, rec ? rec->cpu_pct : NAN);
    put_double_le(out + 20, rec ? rec->memory_bytes : NAN);
    put_double_le(out + 28, rec ? rec->input_bps : NAN);
    put_double_le(out + 36, rec ? rec->output_bps : NAN);
}

int storage_service_decode(const uint8_t in[STORAGE_SERVICE_RECORD_SIZE],
                           storage_service_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    out->epoch = get_i64_le(in);
    out->tasks = get_u32_le(in + 8);
    out->cpu_pct = get_double_le(in + 12);
    out->memory_bytes = get_double_le(in + 20);
    out->input_bps = get_double_le(in + 28);
    out->output_bps = get_double_le(in + 36);
    return STORAGE_OK;
}

void storage_header_encode(const char magic[STORAGE_MAGIC_LEN],
                           uint32_t record_size, uint32_t reserved,
                           uint8_t out[STORAGE_HEADER_SIZE]) {
    memset(out, 0, STORAGE_HEADER_SIZE);
    if (magic) memcpy(out, magic, STORAGE_MAGIC_LEN);
    put_u32_le(out + 8, STORAGE_VERSION);
    put_u32_le(out + 12, record_size);
    put_u32_le(out + 16, reserved);
}

int storage_header_decode(const uint8_t in[STORAGE_HEADER_SIZE],
                          const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          uint32_t *out_reserved) {
    if (!in) return STORAGE_ERR_INVALID;
    if (expected_magic &&
        memcmp(in, expected_magic, STORAGE_MAGIC_LEN) != 0) {
        return STORAGE_ERR_MAGIC;
    }
    uint32_t version = get_u32_le(in + 8);
    uint32_t rec_size = get_u32_le(in + 12);
    uint32_t reserved = get_u32_le(in + 16);
    if (out_version) *out_version = version;
    if (out_record_size) *out_record_size = rec_size;
    if (out_reserved) *out_reserved = reserved;
    if (version != STORAGE_VERSION) return STORAGE_ERR_VERSION;
    if (expected_record_size != 0 &&
        rec_size != expected_record_size) {
        return STORAGE_ERR_RECORD_SIZE;
    }
    return STORAGE_OK;
}

/* ---------------- hashing ---------------- */

uint64_t storage_hash_fnv1a64(const char *data) {
    uint64_t h = 14695981039346656037ULL;
    if (!data) return h;
    for (const unsigned char *p = (const unsigned char *)data; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

void storage_hash_hex(const char *data, char out[STORAGE_HASH_HEX_SIZE]) {
    if (!out) return;
    uint64_t h = storage_hash_fnv1a64(data ? data : "");
    snprintf(out, STORAGE_HASH_HEX_SIZE, "%016llx", (unsigned long long)h);
}

int storage_is_hash_hex(const char *s) {
    if (!s || strlen(s) != 16) return 0;
    for (int i = 0; i < 16; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static int normalize_hash_hex(const char *s, char out[STORAGE_HASH_HEX_SIZE]) {
    if (!storage_is_hash_hex(s)) return -1;
    for (int i = 0; i < 16; i++) {
        out[i] = (char)tolower((unsigned char)s[i]);
    }
    out[16] = '\0';
    return 0;
}

static int valid_device_name(const char *dev) {
    if (!dev || dev[0] == '\0') return 0;
    size_t len = strlen(dev);
    if (len >= STORAGE_DEVICE_MAX) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)dev[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* ---------------- paths / directories ---------------- */

static int path_join(char *out, size_t outsz, const char *dir,
                     const char *suffix) {
    if (!out || outsz == 0 || !dir || !suffix) return -1;
    int n = snprintf(out, outsz, "%s/%s", dir, suffix);
    if (n < 0 || (size_t)n >= outsz) return -1;
    return 0;
}

static int open_storage_root_dir(const char *storage_dir);
static int open_storage_subdir_at(int rootfd, const char *sub);

/* Active storage-root handles bound to lock lifetime. Unlike a bounded cache,
 * active roots are never evicted: while a lock is held, every storage
 * operation validates the path component walk and root dev/ino against this
 * entry and uses the pinned validated root dirfd (or a validated per-process
 * fd when inherited into a fork child). */
typedef struct storage_active_root {
    struct storage_active_root *next;
    char path[STORAGE_PATH_MAX];
    dev_t dev;
    ino_t ino;
    int rootfd;
    pid_t owner_pid;
    int refs;
} storage_active_root_t;
static storage_active_root_t *g_active_roots;

static storage_active_root_t *storage_active_find(const char *abs_path) {
    for (storage_active_root_t *e = g_active_roots; e; e = e->next) {
        if (strcmp(e->path, abs_path) == 0) return e;
    }
    return NULL;
}

/* Normalize an absolute or relative directory path into absolute canonical
 * form without resolving symlinks, rejecting "." and ".." components (never
 * let a path walk escape through an unexpected component). */
static int storage_norm_path(const char *path, char *out, size_t outsz) {
    if (!path || path[0] == '\0' || !out || outsz < 2) return -1;
    char raw[STORAGE_PATH_MAX];
    if (path[0] == '/') {
        if (snprintf(raw, sizeof(raw), "%s", path) >= (int)sizeof(raw)) {
            return -1;
        }
    } else {
        char cwd[STORAGE_PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return -1;
        if (snprintf(raw, sizeof(raw), "%s/%s", cwd, path) >=
            (int)sizeof(raw)) {
            return -1;
        }
    }
    size_t o = 0;
    out[o++] = '/';
    const char *p = raw;
    while (*p == '/') p++;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0) {
            if (!slash) break;
            p = slash + 1;
            continue;
        }
        if (len == 1 && p[0] == '.') {
            if (!slash) break;
            p = slash + 1;
            continue;
        }
        if (len == 2 && p[0] == '.' && p[1] == '.') return -1;
        if (len >= NAME_MAX + 1) return -1;
        if (o > 1 && o + 1 < outsz) out[o++] = '/';
        if (o + len >= outsz) return -1;
        memcpy(out + o, p, len);
        o += len;
        if (!slash) break;
        p = slash + 1;
    }
    out[o] = '\0';
    return 0;
}

/* Open a directory by walking every component relative to "/" with
 * openat(..., O_DIRECTORY|O_NOFOLLOW), so no ancestor symlink is followed.
 * With create != 0 missing components are created with mkdirat on the
 * already-validated parent dirfd. */
static int open_validated_dir_abs(const char *abs_path, int create,
                                  mode_t mode, char *errbuf,
                                  size_t errbuf_sz) {
    int cur = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (cur < 0) return -1;
    const char *p = abs_path;
    while (*p == '/') p++;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0) {
            if (!slash) break;
            p = slash + 1;
            continue;
        }
        if (len >= NAME_MAX + 1) {
            close(cur);
            errno = ENAMETOOLONG;
            return -1;
        }
        char comp[NAME_MAX + 1];
        memcpy(comp, p, len);
        comp[len] = '\0';
        int next = openat(cur, comp,
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create) {
            if (mkdirat(cur, comp, mode) != 0 && errno != EEXIST) {
                int saved = errno;
                close(cur);
                errno = saved;
                return -1;
            }
            /* Persist the new directory entry in its parent before using it. */
            if (fsync(cur) != 0 && errno != EINVAL && errno != EROFS &&
                errno != EBADF) {
                int saved = errno;
                close(cur);
                errno = saved;
                return -1;
            }
            next = openat(cur, comp,
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) {
            int saved = errno;
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "%.200s: cannot open directory component %.120s "
                         "without following symlinks: %s",
                         abs_path, comp, strerror(saved));
            }
            close(cur);
            errno = saved;
            return -1;
        }
        struct stat est;
        if (fstat(next, &est) != 0 || !S_ISDIR(est.st_mode)) {
            int saved = errno ? errno : ENOTDIR;
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "%.200s: component %.120s is not a directory",
                         abs_path, comp);
            }
            close(next);
            close(cur);
            errno = saved;
            return -1;
        }
        close(cur);
        cur = next;
        if (!slash) break;
        p = slash + 1;
    }
    return cur;
}

static int open_storage_root_dir(const char *storage_dir) {
    char abs_path[STORAGE_PATH_MAX];
    if (storage_norm_path(storage_dir, abs_path, sizeof(abs_path)) != 0) {
        errno = EINVAL;
        return -1;
    }
    storage_active_root_t *active = storage_active_find(abs_path);
    int curfd = open_validated_dir_abs(abs_path, 0, 0, NULL, 0);
    if (curfd < 0) return curfd;
    struct stat st;
    if (fstat(curfd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        close(curfd);
        errno = ENOTDIR;
        return -1;
    }
    if (active) {
        if (active->dev != st.st_dev || active->ino != st.st_ino) {
            close(curfd);
            errno = ESTALE;
            return -1;
        }
        if (active->owner_pid == getpid() && active->rootfd >= 0) {
            int dupfd = dup(active->rootfd);
            close(curfd);
            if (dupfd < 0) return -1;
            return dupfd;
        }
        /* Fork child inherited only a stale/closed fd number: use the newly
           validated fd for the same root identity. */
        return curfd;
    }
    return curfd;
}

/* Register/refcount a validated root after a lock file was acquired.
 * Consumes *rootfd_ptr (sets it to -1) on success. norm_out receives the
 * normalized root path used to release the binding. */
static int storage_register_active_root(const char *storage_dir,
                                        int *rootfd_ptr,
                                        char *norm_out,
                                        size_t norm_sz) {
    char abs_path[STORAGE_PATH_MAX];
    if (storage_norm_path(storage_dir, abs_path, sizeof(abs_path)) != 0) {
        return -1;
    }
    struct stat st;
    if (fstat(*rootfd_ptr, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    storage_active_root_t *e = storage_active_find(abs_path);
    if (!e) {
        e = calloc(1, sizeof(*e));
        if (!e) return -1;
        snprintf(e->path, sizeof(e->path), "%s", abs_path);
        e->dev = st.st_dev;
        e->ino = st.st_ino;
        e->rootfd = *rootfd_ptr;
        e->owner_pid = getpid();
        e->refs = 1;
        e->next = g_active_roots;
        g_active_roots = e;
        *rootfd_ptr = -1;
    } else {
        if (e->dev != st.st_dev || e->ino != st.st_ino) {
            errno = ESTALE;
            return -1;
        }
        if (e->owner_pid != getpid()) {
            /* Child copy: old fd number belongs to parent/closed; adopt the
               freshly validated fd for this process. */
            e->rootfd = *rootfd_ptr;
            e->owner_pid = getpid();
            *rootfd_ptr = -1;
        } else {
            close(*rootfd_ptr);
            *rootfd_ptr = -1;
        }
        e->refs++;
    }
    if (norm_out && norm_sz > 0) {
        snprintf(norm_out, norm_sz, "%s", abs_path);
    }
    return 0;
}

static void storage_release_active_root(const char *norm_path) {
    if (!norm_path || norm_path[0] == '\0') return;
    storage_active_root_t *prev = NULL;
    storage_active_root_t *e = g_active_roots;
    while (e) {
        if (strcmp(e->path, norm_path) == 0) break;
        prev = e;
        e = e->next;
    }
    if (!e) return;
    if (e->refs > 1) {
        e->refs--;
        return;
    }
    if (prev) {
        prev->next = e->next;
    } else {
        g_active_roots = e->next;
    }
    if (e->owner_pid == getpid() && e->rootfd >= 0) {
        close(e->rootfd);
    }
    free(e);
}

/* Public validated-root opener for modules (report archives/receipts) that
 * previously opened storage_dir by path. */
int storage_open_root(const char *storage_dir) {
    if (!storage_dir) {
        errno = EINVAL;
        return -1;
    }
    return open_storage_root_dir(storage_dir);
}

int storage_root_identity_matches(const char *storage_dir, int rootfd) {
    if (!storage_dir || rootfd < 0) return 0;
    struct stat held;
    if (fstat(rootfd, &held) != 0 || !S_ISDIR(held.st_mode)) return 0;
    int cur = open_storage_root_dir(storage_dir);
    if (cur < 0) return 0;
    struct stat now;
    int same = fstat(cur, &now) == 0 && S_ISDIR(now.st_mode) &&
               now.st_dev == held.st_dev && now.st_ino == held.st_ino;
    close(cur);
    return same;
}

int storage_ensure_dirs(const char *storage_dir, char *errbuf,
                        size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    if (!storage_dir || storage_dir[0] == '\0') {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "empty storage dir");
        return STORAGE_ERR_INVALID;
    }
    static const char *const k_subdirs[] = {"history", "meta", "events",
                                            "reports"};
    char abs_path[STORAGE_PATH_MAX];
    if (storage_norm_path(storage_dir, abs_path, sizeof(abs_path)) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz,
                     "%s: invalid storage path component", storage_dir);
        }
        return STORAGE_ERR_INVALID;
    }
    int protected = storage_active_find(abs_path) != NULL;
    int rootfd;
    if (protected) {
        /* Never create directories in a path that now resolves to a
           different tree/symlink after the lock established its identity. */
        rootfd = open_storage_root_dir(storage_dir);
        if (rootfd < 0) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "%s: storage root identity changed or path is no "
                         "longer safe: %s",
                         abs_path, strerror(errno));
            }
            return STORAGE_ERR_IO;
        }
    } else {
        rootfd =
            open_validated_dir_abs(abs_path, 1, 0700, errbuf, errbuf_sz);
        if (rootfd < 0) return STORAGE_ERR_IO;
    }
    if (faccessat(rootfd, ".", W_OK | X_OK, 0) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%s: directory is not writable: %s",
                     abs_path, strerror(errno));
        }
        close(rootfd);
        return STORAGE_ERR_IO;
    }
    for (size_t i = 0; i < sizeof(k_subdirs) / sizeof(k_subdirs[0]); i++) {
        const char *sub = k_subdirs[i];
        int sfd = openat(rootfd, sub,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (sfd < 0 && errno == ENOENT) {
            if (mkdirat(rootfd, sub, 0700) != 0 && errno != EEXIST) {
                if (errbuf && errbuf_sz) {
                    snprintf(errbuf, errbuf_sz,
                             "%s/%s: cannot create directory: %s",
                             abs_path, sub, strerror(errno));
                }
                close(rootfd);
                return STORAGE_ERR_IO;
            }
            sfd = openat(rootfd, sub,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (sfd < 0) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "%s/%s: must be a real directory (symlinks are "
                         "rejected): %s",
                         abs_path, sub, strerror(errno));
            }
            close(rootfd);
            return STORAGE_ERR_IO;
        }
        struct stat sst;
        if (fstat(sfd, &sst) != 0 || !S_ISDIR(sst.st_mode)) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz, "%s/%s: not a directory",
                         abs_path, sub);
            }
            close(sfd);
            close(rootfd);
            return STORAGE_ERR_IO;
        }
        if (faccessat(sfd, ".", W_OK | X_OK, 0) != 0) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "%s/%s: directory is not writable: %s", abs_path,
                         sub, strerror(errno));
            }
            close(sfd);
            close(rootfd);
            return STORAGE_ERR_IO;
        }
        close(sfd);
    }
    /* Even when the root and all subdirectories already existed, re-fsync
       the storage root before retry/persistence work so child entries
       created/replaced since the previous run are durable across power
       loss. */
    {
        const char *rfe = util_test_env("MTRTOOL_TEST_ROOT_FSYNC_ERRNO");
        int frc;
        if (rfe && *rfe) {
            errno = atoi(rfe);
            frc = -1;
        } else {
            frc = fsync(rootfd);
        }
        if (frc != 0 && errno != EINVAL && errno != EROFS &&
            errno != EBADF) {
            int saved = errno;
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "%s: root fsync failed: %s", abs_path,
                         strerror(saved));
            }
            close(rootfd);
            errno = saved;
            return STORAGE_ERR_IO;
        }
    }
    close(rootfd);
    return STORAGE_OK;
}

/* ---------------- append ---------------- */

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

/*
 * Validate the metadata/access invariants for an existing storage data file:
 * regular file, single hard link, owner == current euid and not writable by
 * group/others (mode & 0022 == 0). Files created by this library are 0600;
 * pre-existing 0640/0644 readable files remain accepted, while group/other
 * writable entries or hard-link aliases are rejected without being modified.
 */
static int validate_regular_fd(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (st.st_nlink != 1 || st.st_uid != geteuid() ||
        (st.st_mode & (mode_t)0022) != 0) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

/*
 * Acquire an exclusive flock with a bounded wait. Signal interruption ends
 * the wait immediately (no EINTR retry storm) so shutdown stays responsive.
 * Returns 0 on success, -1 with errno ETIMEDOUT/EINTR on timeout/interrupt or
 * the underlying flock error.
 */
static int flock_ex_bounded(int fd, int wait_ms) {
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return -1;
    if (wait_ms < 0) wait_ms = 0;
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return 0;
        int saved = errno;
        if (saved == EINTR) {
            errno = EINTR;
            return -1;
        }
        if (saved != EWOULDBLOCK && saved != EAGAIN) return -1;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                          (now.tv_nsec - start.tv_nsec) / 1000000L;
        if (elapsed_ms < 0) elapsed_ms = 0;
        if (elapsed_ms >= wait_ms) {
            errno = ETIMEDOUT;
            return -1;
        }
        long remain = (long)wait_ms - elapsed_ms;
        long sleep_ms = remain > 5 ? 5 : remain;
        if (sleep_ms < 1) sleep_ms = 1;
        struct timespec pause = {0, sleep_ms * 1000L * 1000L};
        if (nanosleep(&pause, NULL) != 0) {
            if (errno == EINTR) return -1;
        }
    }
}

/* Test-only synchronization point after an append has opened its validated
 * subdirectory dirfd but before opening the final entry. */
static void append_test_dir_barrier(void) {
    const char *barrier = util_test_env("MTRTOOL_TEST_APPEND_DIR_BARRIER");
    if (!barrier || barrier[0] == '\0') return;
    char ready[STORAGE_PATH_MAX], go[STORAGE_PATH_MAX];
    int rn = snprintf(ready, sizeof(ready), "%s/ready", barrier);
    int gn = snprintf(go, sizeof(go), "%s/go", barrier);
    if (rn <= 0 || (size_t)rn >= sizeof(ready) || gn <= 0 ||
        (size_t)gn >= sizeof(go)) {
        return;
    }
    int fd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) close(fd);
    for (int i = 0; i < 1000; i++) {
        if (access(go, F_OK) == 0) break;
        usleep(10000);
    }
}

/* Open a directory entry relative to an already validated dirfd without
 * following a final symlink and without blocking on FIFOs; reject anything
 * that is not a regular file. */
static int open_regular_at(int dirfd, const char *name, int flags) {
    int fd = openat(dirfd, name,
                    flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
    if (validate_regular_fd(fd) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

/* Open root/<sub> through validated no-follow directory dirfds. When create
 * is set, missing directories are created via storage_ensure_dirs and opened
 * again. Returns -1 with errno preserved (ENOENT if missing). */
static int open_subdir_checked(const char *storage_dir, const char *sub,
                               int create) {
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0 && errno == ENOENT && create) {
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            errno = EIO;
            return -1;
        }
        rootfd = open_storage_root_dir(storage_dir);
    }
    if (rootfd < 0) return -1;
    int fd = open_storage_subdir_at(rootfd, sub);
    int saved = errno;
    close(rootfd);
    if (fd < 0 && saved == ENOENT && create) {
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            errno = EIO;
            return -1;
        }
        rootfd = open_storage_root_dir(storage_dir);
        if (rootfd < 0) return -1;
        fd = open_storage_subdir_at(rootfd, sub);
        saved = errno;
        close(rootfd);
    }
    errno = saved;
    return fd;
}

static int append_record(const char *storage_dir, const char *relname,
                         const char *magic, uint32_t record_size,
                         const uint8_t *recbuf) {
    if (!storage_dir || !relname || !magic || !recbuf) {
        return STORAGE_ERR_INVALID;
    }
    const char *slash = strchr(relname, '/');
    if (!slash || slash == relname || slash[1] == '\0' ||
        strchr(slash + 1, '/') != NULL) {
        return STORAGE_ERR_INVALID;
    }
    const char *filename = slash + 1;
    int hfd = open_subdir_checked(storage_dir, "history", 1);
    if (hfd < 0) return STORAGE_ERR_IO;
    append_test_dir_barrier();
    int fd = open_regular_at(hfd, filename, O_RDWR | O_CREAT | O_APPEND);
    if (fd < 0) {
        close(hfd);
        return STORAGE_ERR_IO;
    }
    /* Keep the validated history dirfd open for the whole operation so a
       directory swap after open cannot redirect writes; the final entry was
       opened with O_NOFOLLOW and verified regular via fstat. */
    close(hfd);

    int lock_rc = flock_ex_bounded(fd, STORAGE_APPEND_LOCK_WAIT_MS);
    if (lock_rc != 0) {
        int saved = errno;
        close(fd);
        return (saved == ETIMEDOUT || saved == EINTR) ? STORAGE_ERR_LOCKED
                                                      : STORAGE_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    off_t size = st.st_size;
    if (size > 0) {
        if (size < STORAGE_HEADER_SIZE) {
            close(fd);
            return STORAGE_ERR_CORRUPT;
        }
        uint8_t hdr[STORAGE_HEADER_SIZE];
        ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
        if (r != (ssize_t)sizeof(hdr)) {
            close(fd);
            return STORAGE_ERR_IO;
        }
        int vrc = storage_header_decode(hdr, magic, record_size, NULL, NULL,
                                        NULL);
        if (vrc != STORAGE_OK) {
            close(fd);
            return vrc;
        }
        /* Repair an interrupted tail write: truncate incomplete trailing
           bytes back to the last complete record boundary before appending. */
        off_t data_len = size - STORAGE_HEADER_SIZE;
        off_t rem = data_len % (off_t)record_size;
        if (rem != 0) {
            off_t aligned = size - rem;
            if (aligned < STORAGE_HEADER_SIZE ||
                ftruncate(fd, aligned) != 0) {
                close(fd);
                return STORAGE_ERR_IO;
            }
        }
    } else {
        uint8_t hdr[STORAGE_HEADER_SIZE];
        storage_header_encode(magic, record_size, 0, hdr);
        int hw = 0;
        const char *short_hdr = util_test_env("MTRTOOL_TEST_HEADER_SHORT_WRITE");
        if (short_hdr && short_hdr[0] != '\0' && short_hdr[0] != '0') {
            /* Test-only fault injection: simulate a partial header write
             * followed by ENOSPC/EIO. */
            ssize_t partial = write(fd, hdr, 7);
            (void)partial;
            errno = ENOSPC;
            hw = -1;
        } else {
            hw = write_all_fd(fd, hdr, sizeof(hdr));
        }
        if (hw != 0) {
            /* The file was empty before this call; while still holding the
             * lock, best-effort truncate back to zero so a later same-day
             * retry can create a fresh header instead of seeing CORRUPT.
             * Existing non-empty short files keep the CORRUPT rejection. */
            int trc = ftruncate(fd, 0);
            (void)trc;
            close(fd);
            return STORAGE_ERR_IO;
        }
    }
    if (write_all_fd(fd, recbuf, record_size) != 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if (close(fd) != 0) return STORAGE_ERR_IO;
    return STORAGE_OK;
}

static int build_history_relname(storage_kind_t kind, const char *series,
                                 int64_t epoch, char *out, size_t outsz) {
    if (!out || outsz == 0) return -1;
    char date[STORAGE_DATE_LEN];
    util_format_local_date(epoch, date);
    if (!util_date_valid(date)) return -1;
    int n = 0;
    switch (kind) {
    case STORAGE_KIND_HOST:
        n = snprintf(out, outsz, "history/host-%s.bin", date);
        break;
    case STORAGE_KIND_DISK:
        n = snprintf(out, outsz, "history/disk-%s-%s.bin", series, date);
        break;
    case STORAGE_KIND_MOUNT:
        n = snprintf(out, outsz, "history/mount-%s-%s.bin", series, date);
        break;
    case STORAGE_KIND_SERVICE:
        n = snprintf(out, outsz, "history/svc-%s-%s.bin", series, date);
        break;
    }
    if (n < 0 || (size_t)n >= outsz) return -1;
    return 0;
}

int storage_append_host(const char *storage_dir,
                        const storage_host_record_t *rec) {
    if (!rec || rec->epoch < 0) return STORAGE_ERR_INVALID;
    char rel[128];
    if (build_history_relname(STORAGE_KIND_HOST, NULL, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_HOST_RECORD_SIZE];
    storage_host_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_HOST,
                         STORAGE_HOST_RECORD_SIZE, buf);
}

int storage_append_disk(const char *storage_dir, const char *device,
                        const storage_disk_record_t *rec) {
    if (!rec || rec->epoch < 0 || !valid_device_name(device)) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (build_history_relname(STORAGE_KIND_DISK, device, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_DISK_RECORD_SIZE];
    storage_disk_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_DISK,
                         STORAGE_DISK_RECORD_SIZE, buf);
}

int storage_append_mount(const char *storage_dir, const char *hash_hex,
                         const storage_mount_record_t *rec) {
    char norm[STORAGE_HASH_HEX_SIZE];
    if (!rec || rec->epoch < 0 || normalize_hash_hex(hash_hex, norm) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (build_history_relname(STORAGE_KIND_MOUNT, norm, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_MOUNT_RECORD_SIZE];
    storage_mount_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_MOUNT,
                         STORAGE_MOUNT_RECORD_SIZE, buf);
}

int storage_append_service(const char *storage_dir, const char *hash_hex,
                           const storage_service_record_t *rec) {
    char norm[STORAGE_HASH_HEX_SIZE];
    if (!rec || rec->epoch < 0 || normalize_hash_hex(hash_hex, norm) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (build_history_relname(STORAGE_KIND_SERVICE, norm, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_SERVICE_RECORD_SIZE];
    storage_service_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_SERVICE,
                         STORAGE_SERVICE_RECORD_SIZE, buf);
}

/* ---------------- file validation / streaming reads ---------------- */

int storage_validate_file(const char *path, const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          size_t *out_file_size) {
    if (!path || !expected_magic) return STORAGE_ERR_INVALID;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return STORAGE_ERR_IO;
    struct stat st;
    if (validate_regular_fd(fd) != 0 || fstat(fd, &st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if (out_file_size) *out_file_size = (size_t)st.st_size;
    if (st.st_size < STORAGE_HEADER_SIZE) {
        close(fd);
        return STORAGE_ERR_CORRUPT;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
    close(fd);
    if (r != (ssize_t)sizeof(hdr)) return STORAGE_ERR_IO;
    return storage_header_decode(hdr, expected_magic, expected_record_size,
                                 out_version, out_record_size, NULL);
}

void storage_read_stats_reset(storage_read_stats_t *stats) {
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
}

typedef int (*raw_record_cb_t)(const uint8_t *rec, void *user);

static int read_file_stream_at(int dirfd, const char *filename,
                               const char *magic, uint32_t rec_size,
                               int64_t start, int64_t end,
                               raw_record_cb_t cb, void *user,
                               storage_read_stats_t *stats) {
    int fd = open_regular_at(dirfd, filename, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        /* Symlink/FIFO/non-regular entry: reject without blocking. */
        return STORAGE_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if ((size_t)st.st_size < STORAGE_HEADER_SIZE) {
        if (stats) stats->files_corrupt++;
        close(fd);
        return STORAGE_OK;
    }
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    int vrc = storage_header_decode(hdr, magic, rec_size, NULL, NULL, NULL);
    if (vrc != STORAGE_OK) {
        if (stats) stats->files_corrupt++;
        fclose(fp);
        return STORAGE_OK;
    }
    if (stats) stats->files_opened++;
    size_t remaining = (size_t)st.st_size - STORAGE_HEADER_SIZE;
    size_t count = remaining / rec_size;
    size_t tail = remaining % rec_size;
    if (stats) stats->trailing_partial_bytes += tail;
    uint8_t buf[STORAGE_HOST_RECORD_SIZE];
    for (size_t i = 0; i < count; i++) {
        size_t got = fread(buf, 1, rec_size, fp);
        if (got != rec_size) break; /* concurrent truncation/short file */
        if (stats) stats->records_read++;
        int64_t epoch = get_i64_le(buf);
        if (epoch < start || epoch > end) continue;
        if (stats) stats->records_in_range++;
        int crc = cb ? cb(buf, user) : 0;
        if (crc != 0) {
            fclose(fp);
            return crc;
        }
    }
    if (ferror(fp)) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    fclose(fp);
    return STORAGE_OK;
}

/*
 * Build the local-date range for [start,end]. Fills start_date/end_date and
 * returns the number of days to iterate (>=1), or -1 when invalid/too long.
 */
static int64_t date_range_for(int64_t start, int64_t end,
                              char start_date[STORAGE_DATE_LEN],
                              char end_date[STORAGE_DATE_LEN]) {
    if (start < 0 || end < 0 || start > end) return -1;
    util_format_local_date(start, start_date);
    util_format_local_date(end, end_date);
    if (!util_date_valid(start_date) || !util_date_valid(end_date)) return -1;
    int diff = util_date_diff_days(end_date, start_date);
    if (diff < 0 || diff > 36600) return -1;
    return (int64_t)diff + 1;
}

static int validate_series_args(storage_kind_t kind, const char *series,
                                int64_t start, int64_t end) {
    if (kind != STORAGE_KIND_HOST && !series) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_DISK && !valid_device_name(series)) {
        return STORAGE_ERR_INVALID;
    }
    if (kind == STORAGE_KIND_MOUNT || kind == STORAGE_KIND_SERVICE) {
        if (!storage_is_hash_hex(series)) return STORAGE_ERR_INVALID;
    }
    if (start < 0 || end < 0 || start > end) return STORAGE_ERR_INVALID;
    return STORAGE_OK;
}

static int read_series_range_at(int rootfd, storage_kind_t kind,
                                const char *series, int64_t start,
                                int64_t end, raw_record_cb_t cb, void *user,
                                storage_read_stats_t *stats) {
    int vrc = validate_series_args(kind, series, start, end);
    if (vrc != STORAGE_OK) return vrc;
    if (rootfd < 0) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    const char *use_series = series;
    if (kind == STORAGE_KIND_MOUNT || kind == STORAGE_KIND_SERVICE) {
        if (normalize_hash_hex(series, norm) != 0) return STORAGE_ERR_INVALID;
        use_series = norm;
    }
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) {
        return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    char start_date[STORAGE_DATE_LEN], end_date[STORAGE_DATE_LEN];
    int64_t days = date_range_for(start, end, start_date, end_date);
    if (days <= 0) {
        close(hfd);
        return STORAGE_ERR_INVALID;
    }
    const char *magic = storage_kind_magic(kind);
    uint32_t rec_size = storage_record_size(kind);
    char date[STORAGE_DATE_LEN];
    memcpy(date, start_date, sizeof(date));
    for (int64_t i = 0; i < days; i++) {
        char filename[256];
        switch (kind) {
        case STORAGE_KIND_HOST:
            snprintf(filename, sizeof(filename), "host-%s.bin", date);
            break;
        case STORAGE_KIND_DISK:
            snprintf(filename, sizeof(filename), "disk-%s-%s.bin",
                     use_series, date);
            break;
        case STORAGE_KIND_MOUNT:
            snprintf(filename, sizeof(filename), "mount-%s-%s.bin",
                     use_series, date);
            break;
        case STORAGE_KIND_SERVICE:
            snprintf(filename, sizeof(filename), "svc-%s-%s.bin",
                     use_series, date);
            break;
        }
        int rc = read_file_stream_at(hfd, filename, magic, rec_size, start,
                                     end, cb, user, stats);
        if (rc != STORAGE_OK) {
            close(hfd);
            return rc;
        }
        if (i + 1 < days) {
            char next[STORAGE_DATE_LEN];
            if (util_date_add_days(date, 1, next) != 0) {
                close(hfd);
                return STORAGE_ERR_INVALID;
            }
            memcpy(date, next, sizeof(date));
        }
    }
    close(hfd);
    return STORAGE_OK;
}

static int read_series_range(const char *storage_dir, storage_kind_t kind,
                             const char *series, int64_t start, int64_t end,
                             raw_record_cb_t cb, void *user,
                             storage_read_stats_t *stats) {
    int vrc = validate_series_args(kind, series, start, end);
    if (vrc != STORAGE_OK) return vrc;
    if (!storage_dir || storage_dir[0] == '\0') return STORAGE_ERR_INVALID;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = read_series_range_at(rootfd, kind, series, start, end, cb, user,
                                  stats);
    close(rootfd);
    return rc;
}

typedef struct {
    void *cb;
    void *user;
} decode_cb_ctx_t;

static int decode_host_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_host_record_t rec;
    if (storage_host_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_host_cb_t cb = (storage_host_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

static int decode_disk_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_disk_record_t rec;
    if (storage_disk_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_disk_cb_t cb = (storage_disk_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

static int decode_mount_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_mount_record_t rec;
    if (storage_mount_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_mount_cb_t cb = (storage_mount_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

static int decode_service_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_service_record_t rec;
    if (storage_service_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_service_cb_t cb = (storage_service_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

int storage_read_host_range(const char *storage_dir, int64_t start,
                            int64_t end, storage_host_cb_t cb, void *user,
                            storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_HOST, NULL, start, end,
                             decode_host_trampoline, &ctx, stats);
}

int storage_read_disk_range(const char *storage_dir, const char *device,
                            int64_t start, int64_t end,
                            storage_disk_cb_t cb, void *user,
                            storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_DISK, device, start, end,
                             decode_disk_trampoline, &ctx, stats);
}

int storage_read_mount_range(const char *storage_dir, const char *hash_hex,
                             int64_t start, int64_t end,
                             storage_mount_cb_t cb, void *user,
                             storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_MOUNT, hash_hex, start,
                             end, decode_mount_trampoline, &ctx, stats);
}

int storage_read_service_range(const char *storage_dir,
                               const char *hash_hex, int64_t start,
                               int64_t end, storage_service_cb_t cb,
                               void *user, storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_SERVICE, hash_hex,
                             start, end, decode_service_trampoline, &ctx,
                             stats);
}

int storage_read_host_range_at(int rootfd, int64_t start, int64_t end,
                               storage_host_cb_t cb, void *user,
                               storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_HOST, NULL, start, end,
                                decode_host_trampoline, &ctx, stats);
}

static int host_info_from_stat(const uint8_t *hdr, int have_header,
                               const struct stat *st,
                               storage_host_file_info_t *info) {
    memset(info, 0, sizeof(*info));
    if (!st) return STORAGE_OK;
    info->exists = 1;
    info->dev = (uint64_t)st->st_dev;
    info->ino = (uint64_t)st->st_ino;
    info->size = st->st_size > 0 ? (uint64_t)st->st_size : 0;
    info->mtime_sec = (int64_t)st->st_mtim.tv_sec;
    info->mtime_nsec = (int64_t)st->st_mtim.tv_nsec;
    if (info->size < STORAGE_HEADER_SIZE || !have_header ||
        storage_header_decode(hdr, STORAGE_MAGIC_HOST,
                              STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) !=
            STORAGE_OK) {
        info->corrupt = 1;
        info->valid_end = 0;
        info->record_count = 0;
        return STORAGE_OK;
    }
    uint64_t count =
        (info->size - STORAGE_HEADER_SIZE) / STORAGE_HOST_RECORD_SIZE;
    info->record_count = count;
    info->valid_end = STORAGE_HEADER_SIZE +
                      count * (uint64_t)STORAGE_HOST_RECORD_SIZE;
    return STORAGE_OK;
}

int storage_host_file_info_at(int rootfd, const char *date,
                              storage_host_file_info_t *info) {
    if (rootfd < 0 || !date || !info || !util_date_valid(date)) {
        return STORAGE_ERR_INVALID;
    }
    memset(info, 0, sizeof(*info));
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    char filename[64];
    snprintf(filename, sizeof(filename), "host-%s.bin", date);
    int fd = open_regular_at(hfd, filename, O_RDONLY);
    int saved = errno;
    close(hfd);
    if (fd < 0) return saved == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    int have_header = 0;
    if ((uint64_t)st.st_size >= STORAGE_HEADER_SIZE) {
        ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
        if (r == (ssize_t)sizeof(hdr)) have_header = 1;
    }
    close(fd);
    return host_info_from_stat(hdr, have_header, &st, info);
}

int storage_read_host_from_at(int rootfd, const char *date, uint64_t offset,
                              int64_t start, int64_t end,
                              storage_host_cb_t cb, void *user,
                              storage_read_stats_t *stats,
                              uint64_t *next_offset,
                              storage_host_file_info_t *info_out,
                              int *out_future) {
    if (rootfd < 0 || !date || !util_date_valid(date) || start < 0 ||
        end < 0 || start > end || offset < STORAGE_HEADER_SIZE ||
        (offset - STORAGE_HEADER_SIZE) % STORAGE_HOST_RECORD_SIZE != 0) {
        return STORAGE_ERR_INVALID;
    }
    if (out_future) *out_future = 0;
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) {
        if (errno == ENOENT) {
            if (info_out) memset(info_out, 0, sizeof(*info_out));
            if (next_offset) *next_offset = offset;
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        return STORAGE_ERR_IO;
    }
    char filename[64];
    snprintf(filename, sizeof(filename), "host-%s.bin", date);
    int fd = open_regular_at(hfd, filename, O_RDONLY);
    int saved = errno;
    close(hfd);
    if (fd < 0) {
        if (saved == ENOENT) {
            if (info_out) memset(info_out, 0, sizeof(*info_out));
            if (next_offset) *next_offset = offset;
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        return STORAGE_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    int have_header = 0;
    if ((uint64_t)st.st_size >= STORAGE_HEADER_SIZE) {
        ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
        if (r == (ssize_t)sizeof(hdr)) have_header = 1;
    }
    storage_host_file_info_t info;
    host_info_from_stat(hdr, have_header, &st, &info);
    if (info_out) *info_out = info;
    if (next_offset) *next_offset = offset;
    if (info.corrupt) {
        if (stats) stats->files_corrupt++;
        close(fd);
        return STORAGE_OK;
    }
    if (stats) stats->files_opened++;
    if (offset > info.valid_end) {
        close(fd);
        return STORAGE_ERR_INVALID;
    }
    if (offset == info.valid_end) {
        close(fd);
        return STORAGE_OK;
    }
    uint64_t pos = offset;
    uint8_t buf[64 * STORAGE_HOST_RECORD_SIZE];
    while (pos < info.valid_end) {
        size_t chunk = sizeof(buf);
        uint64_t remain = info.valid_end - pos;
        if ((uint64_t)chunk > remain) chunk = (size_t)remain;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        size_t got = 0;
        while (got < chunk) {
            size_t want = chunk - got;
            if (want > sizeof(buf) - got) want = sizeof(buf) - got;
            ssize_t r = pread(fd, buf + got, want,
                              (off_t)(pos + got));
            if (r > 0) {
                got += (size_t)r;
                continue;
            }
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        if (got < (size_t)STORAGE_HOST_RECORD_SIZE) break;
        size_t nrec = got / STORAGE_HOST_RECORD_SIZE;
        for (size_t i = 0; i < nrec; i++) {
            const uint8_t *raw = buf + i * STORAGE_HOST_RECORD_SIZE;
            if (stats) stats->records_read++;
            int64_t epoch = get_i64_le(raw);
            pos += STORAGE_HOST_RECORD_SIZE;
            if (next_offset) *next_offset = pos;
            if (epoch < start || epoch > end) {
                if (epoch > end && out_future) *out_future = 1;
                continue;
            }
            if (stats) stats->records_in_range++;
            storage_host_record_t rec;
            if (storage_host_decode(raw, &rec) != STORAGE_OK) continue;
            int crc = cb ? cb(&rec, user) : 0;
            if (crc != 0) {
                close(fd);
                return crc;
            }
        }
        if (got < chunk) break;
    }
    close(fd);
    return STORAGE_OK;
}

int storage_read_disk_range_at(int rootfd, const char *device, int64_t start,
                               int64_t end, storage_disk_cb_t cb, void *user,
                               storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_DISK, device, start, end,
                                decode_disk_trampoline, &ctx, stats);
}

int storage_read_mount_range_at(int rootfd, const char *hash_hex,
                                int64_t start, int64_t end,
                                storage_mount_cb_t cb, void *user,
                                storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_MOUNT, hash_hex, start,
                                end, decode_mount_trampoline, &ctx, stats);
}

int storage_read_service_range_at(int rootfd, const char *hash_hex,
                                  int64_t start, int64_t end,
                                  storage_service_cb_t cb, void *user,
                                  storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_SERVICE, hash_hex, start,
                                end, decode_service_trampoline, &ctx, stats);
}

/* ---------------- date / series listing ---------------- */

static int has_suffix(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    return sl >= xl && strcmp(s + sl - xl, suffix) == 0;
}

static int parse_history_date(const char *name, char out_date[STORAGE_DATE_LEN]) {
    size_t len = strlen(name);
    if (len < 12 || !has_suffix(name, ".bin")) return 0;
    char date[STORAGE_DATE_LEN];
    memcpy(date, name + len - 12, 8);
    date[8] = '\0';
    if (!util_date_valid(date)) return 0;
    if (out_date) memcpy(out_date, date, STORAGE_DATE_LEN);
    return 1;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} strlist_t;

static void strlist_free(strlist_t *list) {
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int strlist_add(strlist_t *list, const char *s) {
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 16;
        char **nitems = realloc(list->items, ncap * sizeof(char *));
        if (!nitems) return STORAGE_ERR_NOMEM;
        list->items = nitems;
        list->cap = ncap;
    }
    char *copy = strdup(s);
    if (!copy) return STORAGE_ERR_NOMEM;
    list->items[list->count++] = copy;
    return STORAGE_OK;
}

static int strlist_contains(const strlist_t *list, const char *s) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i], s) == 0) return 1;
    }
    return 0;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *const *pa = (const char *const *)a;
    const char *const *pb = (const char *const *)b;
    return strcmp(*pa, *pb);
}

static int build_series_prefix(storage_kind_t kind, const char *name,
                               char *out, size_t outsz) {
    if (kind == STORAGE_KIND_HOST) {
        snprintf(out, outsz, "host-");
        return 0;
    }
    if (!name) return -1;
    if (kind == STORAGE_KIND_DISK) {
        if (!valid_device_name(name)) return -1;
        snprintf(out, outsz, "disk-%s-", name);
        return 0;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(name, norm) != 0) return -1;
    if (kind == STORAGE_KIND_MOUNT) {
        snprintf(out, outsz, "mount-%s-", norm);
        return 0;
    }
    snprintf(out, outsz, "svc-%s-", norm);
    return 0;
}

int storage_list_dates(const char *storage_dir, storage_kind_t kind,
                       const char *name, storage_date_cb_t cb, void *user) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    char prefix[256];
    if (build_series_prefix(kind, name, prefix, sizeof(prefix)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int hfd = open_storage_subdir_at(rootfd, "history");
    int he = errno;
    close(rootfd);
    if (hfd < 0) {
        return he == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    int dupfd = dup(hfd);
    DIR *dir = dupfd >= 0 ? fdopendir(dupfd) : NULL;
    close(hfd);
    if (!dir) {
        if (dupfd >= 0) close(dupfd);
        return STORAGE_ERR_IO;
    }
    strlist_t dates;
    memset(&dates, 0, sizeof(dates));
    size_t plen = strlen(prefix);
    struct dirent *ent;
    int rc = STORAGE_OK;
    int read_err = 0;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) read_err = 1;
            break;
        }
        const char *fn = ent->d_name;
        if (strncmp(fn, prefix, plen) != 0) continue;
        char date[STORAGE_DATE_LEN];
        if (!parse_history_date(fn, date)) continue;
        if (strlen(fn) != plen + 8 + 4) continue;
        if (!util_date_valid(date)) continue;
        if (strlist_contains(&dates, date)) continue;
        rc = strlist_add(&dates, date);
        if (rc != STORAGE_OK) break;
    }
    closedir(dir);
    if (read_err) rc = STORAGE_ERR_IO;
    if (rc != STORAGE_OK) {
        strlist_free(&dates);
        return rc;
    }
    if (dates.count > 1) {
        qsort(dates.items, dates.count, sizeof(char *), cmp_str_ptr);
    }
    for (size_t i = 0; i < dates.count; i++) {
        int crc = cb(dates.items[i], user);
        if (crc != 0) {
            strlist_free(&dates);
            return crc;
        }
    }
    strlist_free(&dates);
    return STORAGE_OK;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
    size_t *slots; /* stores index+1, 0 = empty */
    size_t slot_cap;
} unique_strlist_t;

static void unique_strlist_free(unique_strlist_t *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    free(list->slots);
    memset(list, 0, sizeof(*list));
}

/* Grow/open-addressing table sized by actual distinct names (not files). */
static int unique_strlist_rehash(unique_strlist_t *list, size_t ncap) {
    size_t *slots = calloc(ncap, sizeof(*slots));
    if (!slots) return -1;
    for (size_t i = 0; i < list->count; i++) {
        size_t slot = (size_t)storage_hash_fnv1a64(list->items[i]) &
                      (ncap - 1);
        while (slots[slot]) slot = (slot + 1) & (ncap - 1);
        slots[slot] = i + 1;
    }
    free(list->slots);
    list->slots = slots;
    list->slot_cap = ncap;
    return 0;
}

static int unique_strlist_add(unique_strlist_t *list, const char *name) {
    if (list->slot_cap == 0 ||
        (list->count + 1) * 10 >= list->slot_cap * 7) {
        size_t ncap = list->slot_cap ? list->slot_cap * 2 : 64;
        while (ncap < (list->count + 1) * 2) ncap *= 2;
        if (unique_strlist_rehash(list, ncap) != 0) return -1;
    }
    size_t slot = (size_t)storage_hash_fnv1a64(name) &
                  (list->slot_cap - 1);
    while (list->slots[slot]) {
        if (strcmp(list->items[list->slots[slot] - 1], name) == 0) {
            return 0;
        }
        slot = (slot + 1) & (list->slot_cap - 1);
    }
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 16;
        char **nitems = realloc(list->items, ncap * sizeof(char *));
        if (!nitems) return -1;
        list->items = nitems;
        list->cap = ncap;
    }
    char *copy = strdup(name);
    if (!copy) return -1;
    list->items[list->count] = copy;
    list->slots[slot] = list->count + 1;
    list->count++;
    return 0;
}

static int list_series_at(int rootfd, storage_kind_t kind,
                          storage_series_cb_t cb, void *user) {
    if (rootfd < 0) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_HOST) return STORAGE_OK;
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int dupfd = dup(hfd);
    DIR *dir = dupfd >= 0 ? fdopendir(dupfd) : NULL;
    close(hfd);
    if (!dir) {
        if (dupfd >= 0) close(dupfd);
        return STORAGE_ERR_IO;
    }
    const char *prefix = storage_kind_filename_prefix(kind);
    size_t plen = strlen(prefix);
    unique_strlist_t names;
    memset(&names, 0, sizeof(names));
    struct dirent *ent;
    int rc = STORAGE_OK;
    int read_err = 0;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) read_err = 1;
            break;
        }
        const char *fn = ent->d_name;
        if (strncmp(fn, prefix, plen) != 0) continue;
        size_t flen = strlen(fn);
        if (flen <= plen + 13 || !has_suffix(fn, ".bin")) continue;
        size_t nlen = flen - plen - 13;
        if (nlen == 0 || nlen >= 256) continue;
        if (fn[plen + nlen] != '-') continue;
        char name[256];
        memcpy(name, fn + plen, nlen);
        name[nlen] = '\0';
        char date[STORAGE_DATE_LEN];
        memcpy(date, fn + flen - 12, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) continue;
        if (kind == STORAGE_KIND_DISK) {
            if (!valid_device_name(name)) continue;
        } else if (!storage_is_hash_hex(name)) {
            continue;
        }
        if (unique_strlist_add(&names, name) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
    }
    closedir(dir);
    if (read_err) rc = STORAGE_ERR_IO;
    if (rc != STORAGE_OK) {
        unique_strlist_free(&names);
        return rc;
    }
    if (names.count > 1) {
        qsort(names.items, names.count, sizeof(char *), cmp_str_ptr);
    }
    for (size_t i = 0; i < names.count; i++) {
        int crc = cb(names.items[i], user);
        if (crc != 0) {
            unique_strlist_free(&names);
            return crc;
        }
    }
    unique_strlist_free(&names);
    return STORAGE_OK;
}

int storage_list_series_at(int rootfd, storage_kind_t kind,
                           storage_series_cb_t cb, void *user) {
    if (!cb || rootfd < 0) return STORAGE_ERR_INVALID;
    return list_series_at(rootfd, kind, cb, user);
}

int storage_list_series(const char *storage_dir, storage_kind_t kind,
                        storage_series_cb_t cb, void *user) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_HOST) return STORAGE_OK;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = list_series_at(rootfd, kind, cb, user);
    close(rootfd);
    return rc;
}

/* ---------------- dynamic string buffer ---------------- */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int oom;
} dbuf_t;

static void dbuf_init(dbuf_t *b) {
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static void dbuf_free(dbuf_t *b) {
    free(b->buf);
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

static int dbuf_reserve(dbuf_t *b, size_t extra) {
    if (b->oom) return -1;
    if (b->len + extra + 1 <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 128;
    while (ncap < b->len + extra + 1) ncap *= 2;
    char *nbuf = realloc(b->buf, ncap);
    if (!nbuf) {
        b->oom = 1;
        return -1;
    }
    b->buf = nbuf;
    b->cap = ncap;
    return 0;
}

static void dbuf_append_n(dbuf_t *b, const char *s, size_t n) {
    if (dbuf_reserve(b, n) != 0) return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void dbuf_puts(dbuf_t *b, const char *s) {
    if (!s) return;
    dbuf_append_n(b, s, strlen(s));
}

static void dbuf_putc(dbuf_t *b, char c) {
    dbuf_append_n(b, &c, 1);
}

static void dbuf_appendf(dbuf_t *b, const char *fmt, ...) {
    if (b->oom) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    if (dbuf_reserve(b, (size_t)need) == 0) {
        vsnprintf(b->buf + b->len, (size_t)need + 1, fmt, ap2);
        b->len += (size_t)need;
    }
    va_end(ap2);
}

/* Length of a well-formed UTF-8 sequence starting at s, or 0 if invalid. */
static size_t valid_utf8_seq_len(const unsigned char *s) {
    unsigned char c = s[0];
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) {
        return (s[1] & 0xC0) == 0x80 ? 2 : 0;
    }
    if (c >= 0xE0 && c <= 0xEF) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if (c == 0xE0 && s[1] < 0xA0) return 0;
        if (c == 0xED && s[1] >= 0xA0) return 0;
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 ||
            (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        if (c == 0xF0 && s[1] < 0x90) return 0;
        if (c == 0xF4 && s[1] >= 0x90) return 0;
        return 4;
    }
    return 0;
}

static void dbuf_json_escape(dbuf_t *b, const char *s) {
    if (!s) return;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned char c = *p;
        if (c >= 0x80) {
            /* Only copy a complete valid UTF-8 sequence; replace invalid
               bytes and truncated trailing sequences with U+FFFD so the JSONL
               line is always valid UTF-8/JSON. */
            size_t seq = valid_utf8_seq_len(p);
            if (seq == 0) {
                dbuf_puts(b, "\xEF\xBF\xBD");
                p++;
                continue;
            }
            dbuf_append_n(b, (const char *)p, seq);
            p += seq;
            continue;
        }
        switch (c) {
        case '"':
            dbuf_puts(b, "\\\"");
            break;
        case '\\':
            dbuf_puts(b, "\\\\");
            break;
        case '\b':
            dbuf_puts(b, "\\b");
            break;
        case '\f':
            dbuf_puts(b, "\\f");
            break;
        case '\n':
            dbuf_puts(b, "\\n");
            break;
        case '\r':
            dbuf_puts(b, "\\r");
            break;
        case '\t':
            dbuf_puts(b, "\\t");
            break;
        default:
            if (c < 0x20 || c == 0x7f) {
                dbuf_appendf(b, "\\u%04x", (unsigned)c);
            } else {
                dbuf_putc(b, (char)c);
            }
            break;
        }
        p++;
    }
}

/* JSON-escape external text after visible sanitization: control characters,
 * bidi controls and invalid UTF-8 never reach the event log verbatim. */
static void dbuf_json_escape_display(dbuf_t *b, const char *s) {
    if (!s) return;
    size_t n = strlen(s);
    if (n > (SIZE_MAX - 1) / 3) {
        b->oom = 1;
        return;
    }
    size_t need = n * 3 + 1;
    char stack[512];
    char *tmp = need <= sizeof(stack) ? stack : (char *)malloc(need);
    if (!tmp) {
        b->oom = 1;
        return;
    }
    util_sanitize_display(s, tmp, need);
    dbuf_json_escape(b, tmp);
    if (tmp != stack) free(tmp);
}

static void dbuf_append_double_c(dbuf_t *b, const char *fmt, double v) {
    char tmp[64];
    util_format_double_c(tmp, sizeof(tmp), fmt, v);
    dbuf_puts(b, tmp);
}

/* ---------------- meta TSV ---------------- */

static void tsv_escape_into(dbuf_t *b, const char *s) {
    if (!s) return;
    for (const char *p = s; *p; p++) {
        switch (*p) {
        case '\\':
            dbuf_puts(b, "\\\\");
            break;
        case '\t':
            dbuf_puts(b, "\\t");
            break;
        case '\n':
            dbuf_puts(b, "\\n");
            break;
        case '\r':
            dbuf_puts(b, "\\r");
            break;
        default:
            dbuf_putc(b, *p);
            break;
        }
    }
}

static void tsv_unescape_into(const char *src, size_t len, char *out,
                              size_t outsz) {
    if (!out || outsz == 0) return;
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < outsz; i++) {
        char c = src[i];
        if (c == '\\' && i + 1 < len) {
            char e = src[++i];
            if (e == 't') {
                out[o++] = '\t';
            } else if (e == 'n') {
                out[o++] = '\n';
            } else if (e == 'r') {
                out[o++] = '\r';
            } else if (e == '\\') {
                out[o++] = '\\';
            } else {
                out[o++] = e;
            }
        } else {
            out[o++] = c;
        }
    }
    out[o] = '\0';
}

typedef struct {
    char **cols;
    size_t count;
    size_t cap;
} tsv_fields_t;

static void tsv_fields_free(tsv_fields_t *f) {
    for (size_t i = 0; i < f->count; i++) free(f->cols[i]);
    free(f->cols);
    memset(f, 0, sizeof(*f));
}

static int tsv_fields_push(tsv_fields_t *f, const char *s, size_t len) {
    if (f->count == f->cap) {
        size_t ncap = f->cap ? f->cap * 2 : 8;
        char **n = realloc(f->cols, ncap * sizeof(char *));
        if (!n) return -1;
        f->cols = n;
        f->cap = ncap;
    }
    char *copy = malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, s, len);
    copy[len] = '\0';
    f->cols[f->count++] = copy;
    return 0;
}

static int parse_tsv_line(const char *line, tsv_fields_t *out) {
    memset(out, 0, sizeof(*out));
    const char *p = line;
    for (;;) {
        const char *tab = strchr(p, '\t');
        size_t len = tab ? (size_t)(tab - p) : strlen(p);
        if (tsv_fields_push(out, p, len) != 0) {
            tsv_fields_free(out);
            return -1;
        }
        if (!tab) break;
        p = tab + 1;
    }
    return 0;
}

static int load_tsv_stream(FILE *fp, tsv_fields_t **out_rows,
                           size_t *out_count) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    tsv_fields_t *rows = NULL;
    size_t count = 0, rcap = 0;
    int rc = STORAGE_OK;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        if ((size_t)nread > STORAGE_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue; /* reject overlong / embedded-NUL rows as a whole */
        }
        while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        if (nread == 0) continue;
        tsv_fields_t fields;
        if (parse_tsv_line(line, &fields) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
        if (count == rcap) {
            size_t ncap = rcap ? rcap * 2 : 16;
            tsv_fields_t *nr = realloc(rows, ncap * sizeof(tsv_fields_t));
            if (!nr) {
                tsv_fields_free(&fields);
                rc = STORAGE_ERR_NOMEM;
                break;
            }
            rows = nr;
            rcap = ncap;
        }
        rows[count++] = fields;
    }
    if (ferror(fp) && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    free(line);
    if (rc != STORAGE_OK) {
        for (size_t i = 0; i < count; i++) tsv_fields_free(&rows[i]);
        free(rows);
        return rc;
    }
    *out_rows = rows;
    *out_count = count;
    return STORAGE_OK;
}

/* Read a TSV file relative to an already validated directory fd without
 * following a final symlink. A missing file yields an empty table. */
static int load_tsv_at(int dirfd, const char *name, tsv_fields_t **out_rows,
                       size_t *out_count) {
    *out_rows = NULL;
    *out_count = 0;
    int fd = openat(dirfd, name,
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return STORAGE_OK;
        return STORAGE_ERR_IO;
    }
    struct stat st;
    if (validate_regular_fd(fd) != 0 || fstat(fd, &st) != 0 ||
        !S_ISREG(st.st_mode)) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    int rc = load_tsv_stream(fp, out_rows, out_count);
    fclose(fp);
    return rc;
}

static void free_tsv_rows(tsv_fields_t *rows, size_t count) {
    for (size_t i = 0; i < count; i++) tsv_fields_free(&rows[i]);
    free(rows);
}

/* Atomic create/write/fsync/rename relative to an already validated
 * directory fd; never follows a final symlink in either temp or target. */
static int atomic_temp_create_at(int dirfd, const char *name, char tmp[256]) {
    static unsigned long seq = 0;
    const char *forced = util_test_env("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME");
    for (int attempt = 0; attempt < 128; attempt++) {
        if (attempt == 0 && forced && forced[0] != '\0') {
            if (snprintf(tmp, 256, "%s", forced) >= 256) return -1;
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int n = snprintf(tmp, 256, ".tmp-%s-%ld-%lu-%ld-%d", name,
                             (long)getpid(), ++seq, (long)ts.tv_nsec,
                             attempt);
            if (n < 0 || n >= 256) return -1;
        }
        int fd = openat(dirfd, tmp,
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
}

static int write_atomic_text_at(int dirfd, const char *name,
                                const char *content, size_t len) {
    char tmp[256];
    int fd = atomic_temp_create_at(dirfd, name, tmp);
    if (fd < 0) return STORAGE_ERR_IO;
    int rc = STORAGE_OK;
    if (write_all_fd(fd, (const uint8_t *)content, len) != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && fsync(fd) != 0) rc = STORAGE_ERR_IO;
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK && renameat(dirfd, tmp, dirfd, name) != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) {
        (void)unlinkat(dirfd, tmp, 0);
        return rc;
    }
    int frc = fsync(dirfd);
    int saved = errno;
    if (frc != 0 && saved != EINVAL && saved != EROFS && saved != EBADF) {
        return STORAGE_ERR_IO;
    }
    return STORAGE_OK;
}

static void copy_field(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

typedef struct {
    char (*keys)[STORAGE_HASH_HEX_SIZE];
    unsigned char *used;
    size_t cap;
    size_t count;
} cleanup_hash_set_t;

static void cleanup_set_free(cleanup_hash_set_t *set) {
    free(set->keys);
    free(set->used);
    memset(set, 0, sizeof(*set));
}

static int cleanup_set_grow(cleanup_hash_set_t *set, size_t ncap) {
    char (*nk)[STORAGE_HASH_HEX_SIZE] = calloc(ncap, sizeof(*nk));
    unsigned char *nu = calloc(ncap, 1);
    if (!nk || !nu) {
        free(nk);
        free(nu);
        return -1;
    }
    for (size_t i = 0; i < set->cap; i++) {
        if (!set->used[i]) continue;
        size_t slot = storage_hash_fnv1a64(set->keys[i]) & (ncap - 1);
        while (nu[slot]) slot = (slot + 1) & (ncap - 1);
        memcpy(nk[slot], set->keys[i], STORAGE_HASH_HEX_SIZE);
        nu[slot] = 1;
    }
    free(set->keys);
    free(set->used);
    set->keys = nk;
    set->used = nu;
    set->cap = ncap;
    return 0;
}

static int cleanup_set_contains(const cleanup_hash_set_t *set,
                                const char *hash) {
    if (set->cap == 0) return 0;
    size_t slot = storage_hash_fnv1a64(hash) & (set->cap - 1);
    while (set->used[slot]) {
        if (strcmp(set->keys[slot], hash) == 0) return 1;
        slot = (slot + 1) & (set->cap - 1);
    }
    return 0;
}

static int cleanup_set_add(cleanup_hash_set_t *set, const char *hash) {
    if (set->cap == 0) {
        if (cleanup_set_grow(set, 64) != 0) return -1;
    } else if ((set->count + 1) * 10 >= set->cap * 7) {
        if (cleanup_set_grow(set, set->cap * 2) != 0) return -1;
    }
    size_t slot = storage_hash_fnv1a64(hash) & (set->cap - 1);
    while (set->used[slot]) {
        if (strcmp(set->keys[slot], hash) == 0) return 0;
        slot = (slot + 1) & (set->cap - 1);
    }
    memcpy(set->keys[slot], hash, STORAGE_HASH_HEX_SIZE);
    set->used[slot] = 1;
    set->count++;
    return 0;
}

static int parse_mount_row(const tsv_fields_t *f, storage_mount_meta_t *m) {
    if (f->count < 5) return -1;
    char hash[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(f->cols[0], hash) != 0) return -1;
    memset(m, 0, sizeof(*m));
    copy_field(m->hash, sizeof(m->hash), hash);
    tsv_unescape_into(f->cols[1], strlen(f->cols[1]), m->key, sizeof(m->key));
    tsv_unescape_into(f->cols[2], strlen(f->cols[2]), m->mount,
                      sizeof(m->mount));
    tsv_unescape_into(f->cols[3], strlen(f->cols[3]), m->device,
                      sizeof(m->device));
    tsv_unescape_into(f->cols[4], strlen(f->cols[4]), m->fstype,
                      sizeof(m->fstype));
    return 0;
}

/* Parse one services.tsv line directly without materializing a row array. */
static int parse_service_line(const char *line, storage_service_meta_t *s) {
    if (!line || !s) return -1;
    const char *tab1 = strchr(line, '\t');
    if (!tab1) return -1;
    const char *tab2 = strchr(tab1 + 1, '\t');
    if (!tab2) return -1;
    size_t hlen = (size_t)(tab1 - line);
    if (hlen == 0 || hlen >= STORAGE_HASH_HEX_SIZE) return -1;
    char raw[STORAGE_HASH_HEX_SIZE];
    memcpy(raw, line, hlen);
    raw[hlen] = '\0';
    char hash[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(raw, hash) != 0) return -1;
    const char *p2 = tab1 + 1;
    size_t p2len = (size_t)(tab2 - p2);
    const char *p3 = tab2 + 1;
    const char *tab3 = strchr(p3, '\t');
    size_t p3len = tab3 ? (size_t)(tab3 - p3) : strlen(p3);
    memset(s, 0, sizeof(*s));
    copy_field(s->hash, sizeof(s->hash), hash);
    tsv_unescape_into(p2, p2len, s->path, sizeof(s->path));
    tsv_unescape_into(p3, p3len, s->name, sizeof(s->name));
    return 0;
}

static int rewrite_mounts_file_at(int dirfd, const char *name,
                                  const storage_mount_meta_t *entries,
                                  size_t count) {
    dbuf_t b;
    dbuf_init(&b);
    for (size_t i = 0; i < count; i++) {
        tsv_escape_into(&b, entries[i].hash);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].key);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].mount);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].device);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].fstype);
        dbuf_putc(&b, '\n');
    }
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = write_atomic_text_at(dirfd, name, b.buf ? b.buf : "", b.len);
    }
    dbuf_free(&b);
    return rc;
}

int storage_meta_upsert_mounts(const char *storage_dir,
                               const storage_mount_meta_t *items, size_t count) {
    if (!storage_dir || (count > 0 && !items)) return STORAGE_ERR_INVALID;
    int meta_fd = open_subdir_checked(storage_dir, "meta", 1);
    if (meta_fd < 0) return STORAGE_ERR_IO;
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv_at(meta_fd, "mounts.tsv", &rows, &row_count);
    if (rc != STORAGE_OK) {
        close(meta_fd);
        return rc;
    }
    storage_mount_meta_t *entries = malloc((row_count + count + 1) *
                                           sizeof(storage_mount_meta_t));
    if (!entries) {
        free_tsv_rows(rows, row_count);
        close(meta_fd);
        return STORAGE_ERR_NOMEM;
    }
    size_t n = 0;
    for (size_t i = 0; i < row_count; i++) {
        storage_mount_meta_t m;
        if (parse_mount_row(&rows[i], &m) != 0) continue;
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, m.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            entries[found] = m;
        } else {
            entries[n++] = m;
        }
    }
    free_tsv_rows(rows, row_count);
    int changed = 0;
    for (size_t i = 0; i < count; i++) {
        if (!storage_is_hash_hex(items[i].hash)) {
            rc = STORAGE_ERR_INVALID;
            break;
        }
        storage_mount_meta_t normalized = items[i];
        for (int k = 0; k < 16; k++) {
            normalized.hash[k] =
                (char)tolower((unsigned char)normalized.hash[k]);
        }
        normalized.hash[16] = '\0';
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, normalized.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            if (memcmp(&entries[found], &normalized, sizeof(normalized)) != 0) {
                entries[found] = normalized;
                changed = 1;
            }
        } else {
            entries[n++] = normalized;
            changed = 1;
        }
    }
    if (rc == STORAGE_OK && changed) {
        rc = rewrite_mounts_file_at(meta_fd, "mounts.tsv", entries, n);
    }
    free(entries);
    close(meta_fd);
    return rc;
}

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    size_t item_idx;
    size_t order;
    int emitted;
    int used;
} svc_upsert_slot_t;

typedef struct {
    svc_upsert_slot_t *slots;
    size_t cap;
    size_t count;
    size_t *order;
    size_t order_count;
} svc_upsert_map_t;

typedef void (*svc_item_getter_t)(const void *items, size_t idx,
                                  storage_service_meta_view_t *out);

static void svc_get_meta_item(const void *items, size_t idx,
                              storage_service_meta_view_t *out) {
    const storage_service_meta_t *arr =
        (const storage_service_meta_t *)items;
    out->hash = arr[idx].hash;
    out->path = arr[idx].path;
    out->name = arr[idx].name;
}

static void svc_get_view_item(const void *items, size_t idx,
                              storage_service_meta_view_t *out) {
    const storage_service_meta_view_t *arr =
        (const storage_service_meta_view_t *)items;
    *out = arr[idx];
}

static void normalize_service_view(const storage_service_meta_view_t *in,
                                   storage_service_meta_t *out) {
    memset(out, 0, sizeof(*out));
    const char *hash = in->hash ? in->hash : "";
    for (int k = 0; k < 16; k++) {
        unsigned char c = (unsigned char)hash[k];
        out->hash[k] = c ? (char)tolower(c) : '\0';
    }
    out->hash[16] = '\0';
    copy_field(out->path, sizeof(out->path), in->path);
    copy_field(out->name, sizeof(out->name), in->name);
}

static svc_upsert_slot_t *svc_upsert_find(svc_upsert_map_t *map,
                                          const char *norm_hash) {
    size_t slot = storage_hash_fnv1a64(norm_hash) & (map->cap - 1);
    for (;;) {
        svc_upsert_slot_t *e = &map->slots[slot];
        if (!e->used) return NULL;
        if (strcmp(e->hash, norm_hash) == 0) return e;
        slot = (slot + 1) & (map->cap - 1);
    }
}

static int svc_upsert_build_map(svc_upsert_map_t *map,
                                const void *items, svc_item_getter_t get,
                                size_t count) {
    size_t cap = 16;
    while (cap < (count + 1) * 2) cap *= 2;
    map->slots = calloc(cap, sizeof(*map->slots));
    map->order = calloc(count ? count : 1, sizeof(*map->order));
    if (!map->slots || !map->order) {
        free(map->slots);
        free(map->order);
        memset(map, 0, sizeof(*map));
        return -1;
    }
    map->cap = cap;
    for (size_t i = 0; i < count; i++) {
        char norm[STORAGE_HASH_HEX_SIZE];
        storage_service_meta_view_t item;
        get(items, i, &item);
        if (!item.hash || !storage_is_hash_hex(item.hash)) {
            free(map->slots);
            free(map->order);
            memset(map, 0, sizeof(*map));
            return STORAGE_ERR_INVALID;
        }
        for (int k = 0; k < 16; k++) {
            norm[k] = (char)tolower((unsigned char)item.hash[k]);
        }
        norm[16] = '\0';
        size_t slot = storage_hash_fnv1a64(norm) & (cap - 1);
        for (;;) {
            svc_upsert_slot_t *e = &map->slots[slot];
            if (!e->used) {
                e->used = 1;
                memcpy(e->hash, norm, STORAGE_HASH_HEX_SIZE);
                e->item_idx = i;
                e->order = map->order_count;
                e->emitted = 0;
                map->order[map->order_count++] = slot;
                map->count++;
                break;
            }
            if (strcmp(e->hash, norm) == 0) {
                e->item_idx = i;
                break;
            }
            slot = (slot + 1) & (cap - 1);
        }
    }
    return STORAGE_OK;
}

static void svc_upsert_free_map(svc_upsert_map_t *map) {
    free(map->slots);
    free(map->order);
    memset(map, 0, sizeof(*map));
}

static int write_service_line_fd(int fd, const storage_service_meta_t *s) {
    dbuf_t line;
    dbuf_init(&line);
    tsv_escape_into(&line, s->hash);
    dbuf_putc(&line, '\t');
    tsv_escape_into(&line, s->path);
    dbuf_putc(&line, '\t');
    tsv_escape_into(&line, s->name);
    dbuf_putc(&line, '\n');
    int rc = STORAGE_OK;
    if (line.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else if (write_all_fd(fd, (const uint8_t *)line.buf, line.len) != 0) {
        rc = STORAGE_ERR_IO;
    }
    dbuf_free(&line);
    return rc;
}

/* Stream services.tsv in two passes (scan for change, then rewrite through an
 * atomic temp file) using a hash index for input items and one parsed row at
 * a time; never materializes a 4 KiB path struct per retained row. Inputs
 * are read through a getter so callers can supply either full meta structs or
 * compact views. */
static int upsert_services_source(const char *storage_dir, const void *items,
                                  svc_item_getter_t get, size_t count) {
    if (!storage_dir || (count > 0 && !items)) return STORAGE_ERR_INVALID;
    int meta_fd = open_subdir_checked(storage_dir, "meta", 1);
    if (meta_fd < 0) return STORAGE_ERR_IO;
    svc_upsert_map_t map;
    memset(&map, 0, sizeof(map));
    int rc = svc_upsert_build_map(&map, items, get, count);
    if (rc != STORAGE_OK) {
        close(meta_fd);
        return rc;
    }
    /* Pass 1: determine whether any input row is new or changed. */
    int changed = 0;
    int fd = open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    if (fd < 0 && errno != ENOENT) {
        svc_upsert_free_map(&map);
        close(meta_fd);
        return STORAGE_ERR_IO;
    }
    if (fd >= 0) {
        FILE *fp = fdopen(fd, "rb");
        if (!fp) {
            close(fd);
            svc_upsert_free_map(&map);
            close(meta_fd);
            return STORAGE_ERR_IO;
        }
        char *line = NULL;
        size_t cap = 0;
        ssize_t nread;
        while ((nread = getline(&line, &cap, fp)) != -1) {
            if ((size_t)nread > STORAGE_LINE_MAX ||
                memchr(line, '\0', (size_t)nread) != NULL) {
                continue;
            }
            while (nread > 0 &&
                   (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
                line[--nread] = '\0';
            }
            if (nread == 0) continue;
            storage_service_meta_t s;
            if (parse_service_line(line, &s) != 0) continue;
            svc_upsert_slot_t *e = svc_upsert_find(&map, s.hash);
            if (!e) continue;
            storage_service_meta_view_t item;
            get(items, e->item_idx, &item);
            storage_service_meta_t inorm;
            normalize_service_view(&item, &inorm);
            if (strcmp(inorm.hash, s.hash) != 0 ||
                strcmp(inorm.path, s.path) != 0 ||
                strcmp(inorm.name, s.name) != 0) {
                changed = 1;
            }
            e->emitted = 1;
        }
        free(line);
        if (ferror(fp)) {
            fclose(fp);
            svc_upsert_free_map(&map);
            close(meta_fd);
            return STORAGE_ERR_IO;
        }
        fclose(fp);
    }
    for (size_t i = 0; i < map.order_count; i++) {
        svc_upsert_slot_t *e = &map.slots[map.order[i]];
        if (!e->emitted) changed = 1;
        e->emitted = 0;
    }
    if (!changed) {
        svc_upsert_free_map(&map);
        close(meta_fd);
        return STORAGE_OK;
    }
    /* Pass 2: stream unique existing rows (updated in place if provided),
       then append unseen input items in first-occurrence order. */
    char tmp[256];
    int tfd = atomic_temp_create_at(meta_fd, "services.tsv", tmp);
    if (tfd < 0) {
        svc_upsert_free_map(&map);
        close(meta_fd);
        return STORAGE_ERR_IO;
    }
    cleanup_hash_set_t seen;
    memset(&seen, 0, sizeof(seen));
    rc = STORAGE_OK;
    fd = open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    if (fd < 0 && errno != ENOENT) {
        rc = STORAGE_ERR_IO;
    } else if (fd >= 0) {
        FILE *fp = fdopen(fd, "rb");
        if (!fp) {
            close(fd);
            rc = STORAGE_ERR_IO;
        } else {
            char *line = NULL;
            size_t cap = 0;
            ssize_t nread;
            while (rc == STORAGE_OK &&
                   (nread = getline(&line, &cap, fp)) != -1) {
                if ((size_t)nread > STORAGE_LINE_MAX ||
                    memchr(line, '\0', (size_t)nread) != NULL) {
                    continue;
                }
                while (nread > 0 &&
                       (line[nread - 1] == '\n' ||
                        line[nread - 1] == '\r')) {
                    line[--nread] = '\0';
                }
                if (nread == 0) continue;
                storage_service_meta_t s;
                if (parse_service_line(line, &s) != 0) continue;
                svc_upsert_slot_t *e = svc_upsert_find(&map, s.hash);
                if (e) {
                    if (e->emitted) continue;
                    storage_service_meta_view_t item;
                    get(items, e->item_idx, &item);
                    storage_service_meta_t inorm;
                    normalize_service_view(&item, &inorm);
                    rc = write_service_line_fd(tfd, &inorm);
                    e->emitted = 1;
                } else {
                    if (cleanup_set_contains(&seen, s.hash)) continue;
                    if (cleanup_set_add(&seen, s.hash) != 0) {
                        rc = STORAGE_ERR_NOMEM;
                        break;
                    }
                    rc = write_service_line_fd(tfd, &s);
                }
            }
            free(line);
            if (rc == STORAGE_OK && ferror(fp)) rc = STORAGE_ERR_IO;
            fclose(fp);
        }
    }
    for (size_t i = 0; rc == STORAGE_OK && i < map.order_count; i++) {
        svc_upsert_slot_t *e = &map.slots[map.order[i]];
        if (e->emitted) continue;
        storage_service_meta_view_t item;
        get(items, e->item_idx, &item);
        storage_service_meta_t inorm;
        normalize_service_view(&item, &inorm);
        rc = write_service_line_fd(tfd, &inorm);
    }
    cleanup_set_free(&seen);
    if (rc == STORAGE_OK && fsync(tfd) != 0) rc = STORAGE_ERR_IO;
    if (close(tfd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK &&
        renameat(meta_fd, tmp, meta_fd, "services.tsv") != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) {
        (void)unlinkat(meta_fd, tmp, 0);
    } else {
        int frc = fsync(meta_fd);
        int saved = errno;
        if (frc != 0 && saved != EINVAL && saved != EROFS && saved != EBADF) {
            rc = STORAGE_ERR_IO;
        }
    }
    svc_upsert_free_map(&map);
    close(meta_fd);
    return rc;
}

int storage_meta_upsert_services(const char *storage_dir,
                                 const storage_service_meta_t *items,
                                 size_t count) {
    return upsert_services_source(storage_dir, items, svc_get_meta_item,
                                  count);
}

int storage_meta_upsert_services_view(const char *storage_dir,
                                      const storage_service_meta_view_t *items,
                                      size_t count) {
    return upsert_services_source(storage_dir, items, svc_get_view_item,
                                  count);
}

static int meta_lookup_mount_root(int rootfd, const char *hash,
                                  storage_mount_meta_t *out) {
    if (rootfd < 0 || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    int meta_fd = open_storage_subdir_at(rootfd, "meta");
    if (meta_fd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv_at(meta_fd, "mounts.tsv", &rows, &row_count);
    close(meta_fd);
    if (rc != STORAGE_OK) return rc;
    int found = 0;
    for (size_t i = 0; i < row_count; i++) {
        storage_mount_meta_t m;
        if (parse_mount_row(&rows[i], &m) != 0) continue;
        if (strcmp(m.hash, norm) == 0) {
            if (out) *out = m;
            found = 1;
            break;
        }
    }
    free_tsv_rows(rows, row_count);
    return found;
}

int storage_meta_lookup_mount(const char *storage_dir, const char *hash,
                              storage_mount_meta_t *out) {
    if (!storage_dir || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int rc = meta_lookup_mount_root(rootfd, hash, out);
    close(rootfd);
    return rc;
}

int storage_meta_lookup_mount_at(int rootfd, const char *hash,
                                 storage_mount_meta_t *out) {
    return meta_lookup_mount_root(rootfd, hash, out);
}

static int meta_lookup_service_root(int rootfd, const char *hash,
                                    storage_service_meta_t *out) {
    if (rootfd < 0 || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    int meta_fd = open_storage_subdir_at(rootfd, "meta");
    if (meta_fd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int fd = open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    int saved = errno;
    close(meta_fd);
    if (fd < 0) return saved == ENOENT ? 0 : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int found = 0;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        if ((size_t)nread > STORAGE_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        while (nread > 0 &&
               (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        if (nread == 0) continue;
        const char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        size_t hlen = (size_t)(tab1 - line);
        if (hlen == 0 || hlen >= STORAGE_HASH_HEX_SIZE) continue;
        char raw[STORAGE_HASH_HEX_SIZE];
        memcpy(raw, line, hlen);
        raw[hlen] = '\0';
        char hnorm[STORAGE_HASH_HEX_SIZE];
        if (normalize_hash_hex(raw, hnorm) != 0) continue;
        if (strcmp(hnorm, norm) != 0) continue;
        storage_service_meta_t s;
        if (parse_service_line(line, &s) == 0) {
            if (out) *out = s;
            found = 1;
            break;
        }
    }
    free(line);
    if (ferror(fp) && !found) found = STORAGE_ERR_IO;
    fclose(fp);
    return found;
}

int storage_meta_lookup_service(const char *storage_dir, const char *hash,
                                storage_service_meta_t *out) {
    if (!storage_dir || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int rc = meta_lookup_service_root(rootfd, hash, out);
    close(rootfd);
    return rc;
}

int storage_meta_lookup_service_at(int rootfd, const char *hash,
                                   storage_service_meta_t *out) {
    return meta_lookup_service_root(rootfd, hash, out);
}

/* ---------------- export metadata index ---------------- */

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char *a;
    char *b;
    char *c;
    char *d;
} meta_index_row_t;

struct storage_meta_index {
    storage_kind_t kind;
    meta_index_row_t *rows;
    size_t count;
    size_t cap;
    size_t *slots; /* row index + 1, 0 empty */
    size_t slot_cap;
};

static int meta_index_rehash(storage_meta_index_t *idx, size_t ncap) {
    size_t *slots = (size_t *)calloc(ncap, sizeof(*slots));
    if (!slots) return -1;
    for (size_t i = 0; i < idx->count; i++) {
        size_t pos = (size_t)storage_hash_fnv1a64(idx->rows[i].hash) &
                     (ncap - 1);
        while (slots[pos]) pos = (pos + 1) & (ncap - 1);
        slots[pos] = i + 1;
    }
    free(idx->slots);
    idx->slots = slots;
    idx->slot_cap = ncap;
    return 0;
}

static int meta_index_add(storage_meta_index_t *idx, const char *hash,
                          const char *a, const char *b, const char *c,
                          const char *d) {
    if (!idx || !hash || !a || !b) return -1;
    if (!idx->slots) {
        if (meta_index_rehash(idx, 64) != 0) return -1;
    } else if ((idx->count + 1) * 10 >= idx->slot_cap * 7) {
        if (meta_index_rehash(idx, idx->slot_cap * 2) != 0) return -1;
    }
    size_t pos = (size_t)storage_hash_fnv1a64(hash) & (idx->slot_cap - 1);
    while (idx->slots[pos]) {
        if (strcmp(idx->rows[idx->slots[pos] - 1].hash, hash) == 0) {
            return 0; /* first valid row wins, like the lookup paths */
        }
        pos = (pos + 1) & (idx->slot_cap - 1);
    }
    if (idx->count == idx->cap) {
        size_t ncap = idx->cap ? idx->cap * 2 : 16;
        meta_index_row_t *rows = (meta_index_row_t *)realloc(
            idx->rows, ncap * sizeof(*rows));
        if (!rows) return -1;
        idx->rows = rows;
        idx->cap = ncap;
    }
    char *sa = strdup(a);
    char *sb = strdup(b);
    char *sc = c ? strdup(c) : NULL;
    char *sd = d ? strdup(d) : NULL;
    if (!sa || !sb || (c && !sc) || (d && !sd)) {
        free(sa);
        free(sb);
        free(sc);
        free(sd);
        return -1;
    }
    meta_index_row_t *row = &idx->rows[idx->count];
    memset(row, 0, sizeof(*row));
    copy_field(row->hash, sizeof(row->hash), hash);
    row->a = sa;
    row->b = sb;
    row->c = sc;
    row->d = sd;
    idx->count++;
    idx->slots[pos] = idx->count;
    return 0;
}

static const meta_index_row_t *meta_index_find(
    const storage_meta_index_t *idx, const char *hash) {
    if (!idx || !idx->slots || !hash) return NULL;
    size_t pos = (size_t)storage_hash_fnv1a64(hash) & (idx->slot_cap - 1);
    for (size_t n = 0; n < idx->slot_cap; n++) {
        size_t v = idx->slots[pos];
        if (!v) return NULL;
        const meta_index_row_t *row = &idx->rows[v - 1];
        if (strcmp(row->hash, hash) == 0) return row;
        pos = (pos + 1) & (idx->slot_cap - 1);
    }
    return NULL;
}

static int meta_index_load_mounts(int meta_fd, storage_meta_index_t *idx) {
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv_at(meta_fd, "mounts.tsv", &rows, &row_count);
    if (rc != STORAGE_OK) return rc;
    for (size_t i = 0; i < row_count; i++) {
        storage_mount_meta_t m;
        if (parse_mount_row(&rows[i], &m) != 0) continue;
        if (meta_index_add(idx, m.hash, m.key, m.mount, m.device, m.fstype) !=
            0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
    }
    free_tsv_rows(rows, row_count);
    return rc;
}

static int meta_index_load_services(int meta_fd, storage_meta_index_t *idx) {
    int fd = open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    if (fd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int rc = STORAGE_OK;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        if ((size_t)nread > STORAGE_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        while (nread > 0 &&
               (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        if (nread == 0) continue;
        const char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        size_t hlen = (size_t)(tab1 - line);
        if (hlen == 0 || hlen >= STORAGE_HASH_HEX_SIZE) continue;
        char raw[STORAGE_HASH_HEX_SIZE];
        memcpy(raw, line, hlen);
        raw[hlen] = '\0';
        char hnorm[STORAGE_HASH_HEX_SIZE];
        if (normalize_hash_hex(raw, hnorm) != 0) continue;
        storage_service_meta_t s;
        if (parse_service_line(line, &s) != 0) continue;
        if (meta_index_add(idx, hnorm, s.path, s.name, NULL, NULL) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
    }
    free(line);
    if (rc == STORAGE_OK && ferror(fp)) rc = STORAGE_ERR_IO;
    fclose(fp);
    return rc;
}

int storage_meta_index_load_at(int rootfd, storage_kind_t kind,
                               storage_meta_index_t **out) {
    if (!out || rootfd < 0 ||
        (kind != STORAGE_KIND_MOUNT && kind != STORAGE_KIND_SERVICE)) {
        return STORAGE_ERR_INVALID;
    }
    *out = NULL;
    storage_meta_index_t *idx =
        (storage_meta_index_t *)calloc(1, sizeof(*idx));
    if (!idx) return STORAGE_ERR_NOMEM;
    idx->kind = kind;
    int meta_fd = open_storage_subdir_at(rootfd, "meta");
    if (meta_fd < 0) {
        if (errno == ENOENT) {
            *out = idx;
            return STORAGE_OK;
        }
        free(idx);
        return STORAGE_ERR_IO;
    }
    int rc = kind == STORAGE_KIND_MOUNT ? meta_index_load_mounts(meta_fd, idx)
                                        : meta_index_load_services(meta_fd, idx);
    close(meta_fd);
    if (rc != STORAGE_OK) {
        storage_meta_index_free(idx);
        return rc;
    }
    *out = idx;
    return STORAGE_OK;
}

int storage_meta_index_lookup_mount(const storage_meta_index_t *idx,
                                    const char *hash,
                                    storage_mount_meta_t *out) {
    if (!idx || idx->kind != STORAGE_KIND_MOUNT ||
        !storage_is_hash_hex(hash)) {
        return STORAGE_ERR_INVALID;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    const meta_index_row_t *row = meta_index_find(idx, norm);
    if (!row) return 0;
    if (out) {
        memset(out, 0, sizeof(*out));
        copy_field(out->hash, sizeof(out->hash), row->hash);
        copy_field(out->key, sizeof(out->key), row->a);
        copy_field(out->mount, sizeof(out->mount), row->b);
        copy_field(out->device, sizeof(out->device), row->c);
        copy_field(out->fstype, sizeof(out->fstype), row->d);
    }
    return 1;
}

int storage_meta_index_lookup_service(const storage_meta_index_t *idx,
                                      const char *hash,
                                      storage_service_meta_t *out) {
    if (!idx || idx->kind != STORAGE_KIND_SERVICE ||
        !storage_is_hash_hex(hash)) {
        return STORAGE_ERR_INVALID;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    const meta_index_row_t *row = meta_index_find(idx, norm);
    if (!row) return 0;
    if (out) {
        memset(out, 0, sizeof(*out));
        copy_field(out->hash, sizeof(out->hash), row->hash);
        copy_field(out->path, sizeof(out->path), row->a);
        copy_field(out->name, sizeof(out->name), row->b);
    }
    return 1;
}

void storage_meta_index_free(storage_meta_index_t *idx) {
    if (!idx) return;
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->rows[i].a);
        free(idx->rows[i].b);
        free(idx->rows[i].c);
        free(idx->rows[i].d);
    }
    free(idx->rows);
    free(idx->slots);
    free(idx);
}

/* ---------------- event log ---------------- */

static int valid_event_level(const char *level) {
    return level && (strcmp(level, "info") == 0 || strcmp(level, "warn") == 0 ||
                     strcmp(level, "error") == 0);
}

int storage_event_append(const char *storage_dir, int64_t ts, const char *type,
                         const char *level, const char *message,
                         const storage_event_extra_t *extra) {
    if (!storage_dir || !type || type[0] == '\0' || ts < 0) {
        return STORAGE_ERR_INVALID;
    }
    const char *use_level = valid_event_level(level) ? level : "info";
    char iso[64];
    util_format_local_iso8601(ts, iso, sizeof(iso));
    dbuf_t b;
    dbuf_init(&b);
    dbuf_appendf(&b, "{\"ts\":%lld,\"time\":\"", (long long)ts);
    dbuf_json_escape(&b, iso);
    dbuf_puts(&b, "\",\"type\":\"");
    dbuf_json_escape_display(&b, type);
    dbuf_puts(&b, "\",\"level\":\"");
    dbuf_json_escape_display(&b, use_level);
    dbuf_puts(&b, "\",\"message\":\"");
    dbuf_json_escape_display(&b, message ? message : "");
    dbuf_putc(&b, '"');
    if (extra) {
        if (extra->rule) {
            dbuf_puts(&b, ",\"rule\":\"");
            dbuf_json_escape_display(&b, extra->rule);
            dbuf_putc(&b, '"');
        }
        if (extra->alert_level) {
            dbuf_puts(&b, ",\"alert_level\":\"");
            dbuf_json_escape_display(&b, extra->alert_level);
            dbuf_putc(&b, '"');
        }
        if (extra->has_value) {
            if (isfinite(extra->value)) {
                dbuf_puts(&b, ",\"value\":");
                dbuf_append_double_c(&b, "%.6g", extra->value);
            } else {
                dbuf_puts(&b, ",\"value\":null");
            }
        }
        if (extra->has_threshold) {
            if (isfinite(extra->threshold)) {
                dbuf_puts(&b, ",\"threshold\":");
                dbuf_append_double_c(&b, "%.6g", extra->threshold);
            } else {
                dbuf_puts(&b, ",\"threshold\":null");
            }
        }
        if (extra->has_duration) {
            if (isfinite(extra->duration_seconds)) {
                dbuf_puts(&b, ",\"duration_seconds\":");
                dbuf_append_double_c(&b, "%.3f", extra->duration_seconds);
            } else {
                dbuf_puts(&b, ",\"duration_seconds\":null");
            }
        }
        if (extra->has_gap_seconds && isfinite(extra->gap_seconds)) {
            dbuf_puts(&b, ",\"gap_seconds\":");
            dbuf_append_double_c(&b, "%.3f", extra->gap_seconds);
        }
        if (extra->has_delta_seconds && isfinite(extra->delta_seconds)) {
            dbuf_puts(&b, ",\"delta_seconds\":");
            dbuf_append_double_c(&b, "%.3f", extra->delta_seconds);
        }
        if (extra->has_reason) {
            dbuf_puts(&b, ",\"reason\":\"");
            dbuf_json_escape_display(&b, extra->reason ? extra->reason : "");
            dbuf_putc(&b, '"');
        }
        if (extra->has_report_date) {
            dbuf_puts(&b, ",\"report_date\":\"");
            dbuf_json_escape_display(&b,
                                     extra->report_date ? extra->report_date
                                                        : "");
            dbuf_putc(&b, '"');
        }
        if (extra->has_counts) {
            dbuf_appendf(&b,
                         ",\"history_removed\":%zu,\"events_removed\":%zu,"
                         "\"reports_removed\":%zu,\"meta_removed\":%zu",
                         extra->history_removed, extra->events_removed,
                         extra->reports_removed, extra->meta_removed);
        }
    }
    dbuf_puts(&b, "}\n");
    if (b.oom) {
        dbuf_free(&b);
        return STORAGE_ERR_NOMEM;
    }
    char date[STORAGE_DATE_LEN];
    util_format_local_date(ts, date);
    char filename[128];
    snprintf(filename, sizeof(filename), "events-%s.log", date);
    int efd = open_subdir_checked(storage_dir, "events", 1);
    if (efd < 0) {
        dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    append_test_dir_barrier();
    int fd = open_regular_at(efd, filename, O_RDWR | O_CREAT);
    if (fd < 0) {
        close(efd);
        dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    /* Keep the validated events dirfd only through openat; the opened regular
       file fd is then used for flock, tail repair and append. */
    close(efd);
    int lock_rc = 0;
    int lock_errno = 0;
    if (util_test_env("MTRTOOL_TEST_EVENT_FLOCK_FAIL")) {
        errno = EIO;
        lock_rc = -1;
        lock_errno = EIO;
    } else {
        lock_rc = flock_ex_bounded(fd, STORAGE_APPEND_LOCK_WAIT_MS);
        lock_errno = errno;
    }
    if (lock_rc != 0) {
        /* Never inspect/repair/append the event log without holding the
           writer lock. */
        close(fd);
        dbuf_free(&b);
        return (lock_errno == ETIMEDOUT || lock_errno == EINTR)
                   ? STORAGE_ERR_LOCKED
                   : STORAGE_ERR_IO;
    }
    struct stat est;
    if (fstat(fd, &est) != 0 || !S_ISREG(est.st_mode)) {
        close(fd);
        dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    /* Serialized append: if a prior interrupted/disk-full write left a
       partial line without a trailing newline, truncate back to the last
       complete line boundary so the new event starts a valid JSONL line. */
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) {
        rc = STORAGE_ERR_IO;
    } else if (end > 0) {
        char last = '\n';
        if (lseek(fd, end - 1, SEEK_SET) < 0 ||
            read(fd, &last, 1) != 1) {
            rc = STORAGE_ERR_IO;
        } else if (last != '\n') {
            off_t keep = 0;
            int found = 0;
            char chunk[4096];
            off_t pos = end;
            while (pos > 0 && !found) {
                size_t want = pos > (off_t)sizeof(chunk)
                                  ? sizeof(chunk)
                                  : (size_t)pos;
                pos -= (off_t)want;
                if (lseek(fd, pos, SEEK_SET) < 0 ||
                    read(fd, chunk, want) != (ssize_t)want) {
                    rc = STORAGE_ERR_IO;
                    break;
                }
                for (ssize_t i = (ssize_t)want - 1; i >= 0; i--) {
                    if (chunk[i] == '\n') {
                        keep = pos + i + 1;
                        found = 1;
                        break;
                    }
                }
            }
            if (rc == STORAGE_OK && ftruncate(fd, keep) != 0) {
                rc = STORAGE_ERR_IO;
            }
        }
    }
    if (rc == STORAGE_OK && lseek(fd, 0, SEEK_END) < 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK &&
        write_all_fd(fd, (const uint8_t *)b.buf, b.len) != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && fsync(fd) != 0) {
        rc = STORAGE_ERR_IO;
    }
    (void)flock(fd, LOCK_UN);
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    dbuf_free(&b);
    return rc;
}

/* Strict validation that a complete event line is one JSON object (leading
 * and trailing JSON whitespace allowed, any other trailing bytes rejected).
 * Strings must be valid UTF-8 with valid JSON escapes/surrogate pairs; raw
 * control bytes are rejected; nesting depth is bounded. */
static void event_json_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    *pp = p;
}

static int event_json_utf8_advance(const unsigned char *s, size_t *adv) {
    unsigned char c = s[0];
    if (c < 0x80) {
        *adv = 1;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        if (s[1] < 0x80 || s[1] > 0xBF) return 0;
        *adv = 2;
        return 1;
    }
    if (c == 0xE0) {
        if (s[1] < 0xA0 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
        if (s[1] < 0x80 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xED) {
        if (s[1] < 0x80 || s[1] > 0x9F || s[2] < 0x80 || s[2] > 0xBF) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xF0) {
        if (s[1] < 0x90 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF ||
            s[3] < 0x80 || s[3] > 0xBF) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c >= 0xF1 && c <= 0xF3) {
        if (s[1] < 0x80 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF ||
            s[3] < 0x80 || s[3] > 0xBF) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c == 0xF4) {
        if (s[1] < 0x80 || s[1] > 0x8F || s[2] < 0x80 || s[2] > 0xBF ||
            s[3] < 0x80 || s[3] > 0xBF) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    return 0;
}

static int event_json_hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        unsigned d;
        if (c >= '0' && c <= '9') {
            d = (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (unsigned)(c - 'A' + 10);
        } else {
            return 0;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 1;
}

static int event_json_parse_string(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    for (;;) {
        unsigned char c = (unsigned char)*p;
        if (c == '\0' || c < 0x20) return 0;
        if (c == '"') {
            *pp = p + 1;
            return 1;
        }
        if (c == '\\') {
            p++;
            char esc = *p;
            if (!esc) return 0;
            if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' ||
                esc == 'f' || esc == 'n' || esc == 'r' || esc == 't') {
                p++;
                continue;
            }
            if (esc != 'u') return 0;
            unsigned cp = 0;
            if (!event_json_hex4(p + 1, &cp)) return 0;
            p += 5;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (p[0] != '\\' || p[1] != 'u') return 0;
                unsigned lo = 0;
                if (!event_json_hex4(p + 2, &lo) || lo < 0xDC00 ||
                    lo > 0xDFFF) {
                    return 0;
                }
                p += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                return 0;
            }
            continue;
        }
        if (c >= 0x80) {
            size_t adv = 0;
            if (!event_json_utf8_advance((const unsigned char *)p, &adv)) {
                return 0;
            }
            p += adv;
            continue;
        }
        p++;
    }
}

static int event_json_parse_number(const char **pp) {
    const char *p = *pp;
    if (*p == '-') p++;
    if (*p == '0') {
        p++;
        if (*p >= '0' && *p <= '9') return 0;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return 0;
    }
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    *pp = p;
    return 1;
}

static int event_json_skip_value(const char **pp, int depth) {
    if (depth > 32) return 0;
    event_json_skip_ws(pp);
    const char *p = *pp;
    if (*p == '"') return event_json_parse_string(pp);
    if (*p == '{') {
        p++;
        *pp = p;
        event_json_skip_ws(pp);
        if (**pp == '}') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            event_json_skip_ws(pp);
            if (!event_json_parse_string(pp)) return 0;
            event_json_skip_ws(pp);
            if (**pp != ':') return 0;
            (*pp)++;
            if (!event_json_skip_value(pp, depth + 1)) return 0;
            event_json_skip_ws(pp);
            if (**pp == ',') {
                (*pp)++;
                continue;
            }
            if (**pp == '}') {
                (*pp)++;
                return 1;
            }
            return 0;
        }
    }
    if (*p == '[') {
        p++;
        *pp = p;
        event_json_skip_ws(pp);
        if (**pp == ']') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            if (!event_json_skip_value(pp, depth + 1)) return 0;
            event_json_skip_ws(pp);
            if (**pp == ',') {
                (*pp)++;
                continue;
            }
            if (**pp == ']') {
                (*pp)++;
                return 1;
            }
            return 0;
        }
    }
    if (strncmp(p, "true", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (strncmp(p, "false", 5) == 0) {
        *pp = p + 5;
        return 1;
    }
    if (strncmp(p, "null", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        return event_json_parse_number(pp);
    }
    return 0;
}

static int event_json_object_valid(const char *line) {
    const char *p = line;
    event_json_skip_ws(&p);
    if (*p != '{') return 0;
    if (!event_json_skip_value(&p, 0)) return 0;
    event_json_skip_ws(&p);
    return *p == '\0';
}

int storage_read_event_lines(const char *storage_dir, int64_t start,
                             int64_t end, storage_event_line_cb_t cb,
                             void *user, storage_read_stats_t *stats) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    int efd = open_subdir_checked(storage_dir, "events", 0);
    if (efd < 0) {
        return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    char start_date[STORAGE_DATE_LEN], end_date[STORAGE_DATE_LEN];
    int64_t days = date_range_for(start, end, start_date, end_date);
    if (days <= 0) {
        close(efd);
        return STORAGE_ERR_INVALID;
    }
    char date[STORAGE_DATE_LEN];
    memcpy(date, start_date, sizeof(date));
    int scan_incomplete = 0;
    for (int64_t i = 0; i < days; i++) {
        char filename[128];
        snprintf(filename, sizeof(filename), "events-%s.log", date);
        int fd = open_regular_at(efd, filename, O_RDONLY);
        if (fd < 0) {
            if (errno == ENOENT) {
                if (stats) stats->files_missing++;
            } else {
                /* Keep scanning later dates: an unreadable old log must not
                   hide newer delivery evidence. */
                scan_incomplete = 1;
                if (stats) stats->files_unreadable++;
            }
        } else {
            FILE *fp = fdopen(fd, "rb");
            if (!fp) {
                close(fd);
                scan_incomplete = 1;
                if (stats) stats->files_unreadable++;
            } else {
                if (stats) stats->files_opened++;
                char *line = NULL;
                size_t cap = 0;
                ssize_t nread;
                while ((nread = getline(&line, &cap, fp)) != -1) {
                    /* A trailing fragment without a newline is an
                       interrupted write, not a complete event record. */
                    int complete =
                        (nread > 0 && line[nread - 1] == '\n');
                    if (!complete) break;
                    /* Reject overlong event lines as a whole (never parse a
                       truncated prefix) and skip embedded-NUL lines. */
                    if ((size_t)nread > STORAGE_LINE_MAX) {
                        if (stats) stats->lines_rejected++;
                        continue;
                    }
                    /* Validate the full getline buffer before passing a C
                       string to callbacks: embedded NUL bytes could truncate
                       a binary/corrupt line into an apparently valid JSON
                       prefix (e.g. object + NUL + garbage). */
                    if (memchr(line, '\0', (size_t)nread) != NULL) {
                        if (stats) stats->lines_rejected++;
                        continue;
                    }
                    while (nread > 0 &&
                           (line[nread - 1] == '\n' ||
                            line[nread - 1] == '\r')) {
                        line[--nread] = '\0';
                    }
                    if (nread == 0) continue;
                    /* Count only lines that are one complete valid JSON
                       object (trailing whitespace allowed); malformed lines
                       with garbage suffixes must not pollute event counts. */
                    if (!event_json_object_valid(line)) {
                        if (stats) stats->lines_rejected++;
                        continue;
                    }
                    if (stats) stats->records_read++;
                    int crc = cb(line, user);
                    if (crc != 0) {
                        free(line);
                        fclose(fp);
                        close(efd);
                        return crc;
                    }
                }
                free(line);
                if (ferror(fp)) {
                    scan_incomplete = 1;
                    if (stats) stats->files_unreadable++;
                }
                fclose(fp);
            }
        }
        if (i + 1 < days) {
            char next[STORAGE_DATE_LEN];
            if (util_date_add_days(date, 1, next) != 0) {
                close(efd);
                return STORAGE_ERR_INVALID;
            }
            memcpy(date, next, sizeof(date));
        }
    }
    close(efd);
    return scan_incomplete ? STORAGE_ERR_IO : STORAGE_OK;
}

/* ---------------- state file ---------------- */

void storage_state_init(storage_state_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

static void trim_eol(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

/* State dates are persisted as YYYY-MM-DD; invalid/corrupt values must be
 * ignored (treated as unsent) so receipt/event reconciliation can recover. */
static int state_dash_date_valid(const char *s) {
    if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') return 0;
    char d8[9];
    d8[0] = s[0]; d8[1] = s[1]; d8[2] = s[2]; d8[3] = s[3];
    d8[4] = s[5]; d8[5] = s[6]; d8[6] = s[8]; d8[7] = s[9];
    d8[8] = '\0';
    return util_date_valid(d8);
}

int storage_state_load(const char *storage_dir, storage_state_t *st) {
    if (!storage_dir || !st) return STORAGE_ERR_INVALID;
    storage_state_init(st);
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int fd = open_regular_at(rootfd, "state", O_RDONLY);
    int saved = errno;
    close(rootfd);
    if (fd < 0) return saved == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    /* Test-only slow-state injection (and optional barrier marker). */
    {
        const char *dms = util_test_env("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        const char *bdir = util_test_env("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        long ms = dms && *dms ? strtol(dms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (bdir && *bdir) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", bdir);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (bfd >= 0) close(bfd);
            }
        }
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int rc = STORAGE_OK;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        if ((size_t)nread > STORAGE_STATE_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        trim_eol(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if (strcmp(key, "last_report_date") == 0) {
            if (val[0] == '\0' || state_dash_date_valid(val)) {
                copy_field(st->last_report_date,
                           sizeof(st->last_report_date), val);
            }
        } else if (strcmp(key, "pending_report_date") == 0) {
            if (val[0] == '\0' || state_dash_date_valid(val)) {
                copy_field(st->pending_report_date,
                           sizeof(st->pending_report_date), val);
            }
        } else if (strcmp(key, "report_fail_count") == 0) {
            errno = 0;
            char *end = NULL;
            long v = strtol(val, &end, 10);
            if (errno == 0 && end != val && *end == '\0' && v >= 0 &&
                v <= 1000000) {
                st->report_fail_count = (int)v;
            }
        } else if (strcmp(key, "report_last_attempt_epoch") == 0) {
            errno = 0;
            char *end = NULL;
            long long v = strtoll(val, &end, 10);
            if (errno == 0 && end != val && *end == '\0' && v >= 0) {
                st->report_last_attempt_epoch = (int64_t)v;
            }
        }
    }
    if (ferror(fp)) rc = STORAGE_ERR_IO;
    free(line);
    fclose(fp);
    return rc;
}

int storage_state_save(const char *storage_dir, const storage_state_t *st) {
    if (!storage_dir || !st) return STORAGE_ERR_INVALID;
    char errbuf[256];
    if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) != STORAGE_OK) {
        return STORAGE_ERR_IO;
    }
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return STORAGE_ERR_IO;
    dbuf_t b;
    dbuf_init(&b);
    dbuf_appendf(&b, "last_report_date=%s\n", st->last_report_date);
    dbuf_appendf(&b, "pending_report_date=%s\n", st->pending_report_date);
    dbuf_appendf(&b, "report_fail_count=%d\n", st->report_fail_count);
    dbuf_appendf(&b, "report_last_attempt_epoch=%lld\n",
                 (long long)st->report_last_attempt_epoch);
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = write_atomic_text_at(rootfd, "state", b.buf ? b.buf : "", b.len);
    }
    dbuf_free(&b);
    close(rootfd);
    return rc;
}

/* ---------------- single-instance lock ---------------- */

void storage_lock_init(storage_lock_t *lock) {
    if (!lock) return;
    lock->fd = -1;
    lock->path[0] = '\0';
    lock->root_path[0] = '\0';
}

static int lock_acquire_named(const char *storage_dir, const char *filename,
                              int wait_ms, storage_lock_t *lock) {
    if (!storage_dir || !lock) return STORAGE_ERR_INVALID;
    storage_lock_init(lock);
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), storage_dir, filename) != 0) {
        return STORAGE_ERR_INVALID;
    }
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0 && errno == ENOENT) {
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            return STORAGE_ERR_IO;
        }
        rootfd = open_storage_root_dir(storage_dir);
    }
    if (rootfd < 0) return STORAGE_ERR_IO;
    int fd = openat(rootfd, filename,
                    O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
                    0600);
    if (fd < 0 && errno == ENOENT) {
        close(rootfd);
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            return STORAGE_ERR_IO;
        }
        rootfd = open_storage_root_dir(storage_dir);
        if (rootfd < 0) return STORAGE_ERR_IO;
        fd = openat(rootfd, filename,
                    O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
                    0600);
    }
    if (fd < 0) {
        close(rootfd);
        return STORAGE_ERR_IO;
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        int flags = LOCK_EX;
        if (wait_ms >= 0) flags |= LOCK_NB;
        if (flock(fd, flags) == 0) break;
        int saved = errno;
        if (saved == EINTR) {
            if (wait_ms < 0) continue;
            close(fd);
            close(rootfd);
            return STORAGE_ERR_LOCKED;
        }
        if (saved == EWOULDBLOCK || saved == EAGAIN) {
            if (wait_ms == 0) {
                close(fd);
                close(rootfd);
                return STORAGE_ERR_LOCKED;
            }
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                              (now.tv_nsec - start.tv_nsec) / 1000000L;
            if (wait_ms > 0 && elapsed_ms >= wait_ms) {
                close(fd);
                close(rootfd);
                return STORAGE_ERR_LOCKED;
            }
            struct timespec pause = {0, 20 * 1000 * 1000};
            if (nanosleep(&pause, NULL) != 0 && errno == EINTR) {
                close(fd);
                close(rootfd);
                return STORAGE_ERR_LOCKED;
            }
            continue;
        }
        close(fd);
        close(rootfd);
        return STORAGE_ERR_IO;
    }
    /* Validate the opened entry (not a symlink, regular file, no hidden
       hard-link alias) before truncating/rwriting the PID. */
    struct stat lst;
    if (fstat(fd, &lst) != 0 || !S_ISREG(lst.st_mode) ||
        lst.st_nlink != 1 || lst.st_uid != geteuid() ||
        (lst.st_mode & (mode_t)0022) != 0) {
        close(fd);
        close(rootfd);
        return STORAGE_ERR_IO;
    }
    if (ftruncate(fd, 0) == 0) {
        char pidbuf[32];
        int n = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)getpid());
        if (n > 0) (void)!write(fd, pidbuf, (size_t)n);
    }
    char root_path[STORAGE_PATH_MAX];
    root_path[0] = '\0';
    if (storage_register_active_root(storage_dir, &rootfd, root_path,
                                      sizeof(root_path)) != 0) {
        if (rootfd >= 0) close(rootfd);
        close(fd);
        return STORAGE_ERR_IO;
    }
    lock->fd = fd;
    copy_field(lock->path, sizeof(lock->path), path);
    copy_field(lock->root_path, sizeof(lock->root_path), root_path);
    return STORAGE_OK;
}

int storage_lock_acquire(const char *storage_dir, storage_lock_t *lock) {
    return lock_acquire_named(storage_dir, "lock", 0, lock);
}

int storage_report_lock_acquire(const char *storage_dir, int wait_ms,
                                storage_lock_t *lock) {
    return lock_acquire_named(storage_dir, "report.lock", wait_ms, lock);
}

void storage_lock_release(storage_lock_t *lock) {
    if (!lock) return;
    if (lock->fd >= 0) {
        close(lock->fd);
        lock->fd = -1;
    }
    if (lock->root_path[0] != '\0') {
        storage_release_active_root(lock->root_path);
    }
    lock->path[0] = '\0';
    lock->root_path[0] = '\0';
}

/* ---------------- retention cleanup ---------------- */

static int file_date_age_gt(const char *file_date, const char *today,
                            int retention_days) {
    int diff = util_date_diff_days(today, file_date);
    if (diff == INT_MIN) return 0;
    return diff > retention_days;
}


static int open_storage_subdir_at(int rootfd, const char *sub) {
    int fd = openat(rootfd, sub,
                    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        close(fd);
        errno = ENOTDIR;
        return -1;
    }
    return fd;
}

/*
 * Strict filename matchers for retention cleanup. Only exact formats written
 * by this library are eligible; unrelated dated files are never deleted.
 * history kind: 0 host, 1 disk, 2 mount, 3 svc. Returns 1 and fills date/hash
 * (hash only for kind 2/3) on a strict match.
 */
static int strict_history_name(const char *filename, int *out_kind,
                               char date[STORAGE_DATE_LEN],
                               char hash[STORAGE_HASH_HEX_SIZE]) {
    size_t len = strlen(filename);
    if (out_kind) *out_kind = -1;
    if (hash) hash[0] = '\0';
    /* host-YYYYMMDD.bin */
    if (len == 5 + 8 + 4 && strncmp(filename, "host-", 5) == 0 &&
        strcmp(filename + 13, ".bin") == 0) {
        memcpy(date, filename + 5, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) return 0;
        if (out_kind) *out_kind = 0;
        return 1;
    }
    /* disk-<name>-YYYYMMDD.bin */
    if (len > 5 + 1 + 8 + 4 && strncmp(filename, "disk-", 5) == 0 &&
        strcmp(filename + len - 4, ".bin") == 0 &&
        filename[len - 13] == '-') {
        size_t nlen = len - 18;
        char dev[STORAGE_DEVICE_MAX];
        if (nlen == 0 || nlen >= sizeof(dev)) return 0;
        memcpy(dev, filename + 5, nlen);
        dev[nlen] = '\0';
        if (!valid_device_name(dev)) return 0;
        memcpy(date, filename + len - 12, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) return 0;
        if (out_kind) *out_kind = 1;
        return 1;
    }
    /* mount-<16hex>-YYYYMMDD.bin */
    if (len == 35 && strncmp(filename, "mount-", 6) == 0 &&
        filename[22] == '-' && strcmp(filename + 31, ".bin") == 0) {
        char h[STORAGE_HASH_HEX_SIZE];
        memcpy(h, filename + 6, 16);
        h[16] = '\0';
        for (int i = 0; i < 16; i++) {
            if (!(isdigit((unsigned char)h[i]) ||
                  (h[i] >= 'a' && h[i] <= 'f'))) {
                return 0;
            }
        }
        memcpy(date, filename + 23, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) return 0;
        if (hash) memcpy(hash, h, sizeof(h));
        if (out_kind) *out_kind = 2;
        return 1;
    }
    /* svc-<16hex>-YYYYMMDD.bin */
    if (len == 33 && strncmp(filename, "svc-", 4) == 0 &&
        filename[20] == '-' && strcmp(filename + 29, ".bin") == 0) {
        char h[STORAGE_HASH_HEX_SIZE];
        memcpy(h, filename + 4, 16);
        h[16] = '\0';
        for (int i = 0; i < 16; i++) {
            if (!(isdigit((unsigned char)h[i]) ||
                  (h[i] >= 'a' && h[i] <= 'f'))) {
                return 0;
            }
        }
        memcpy(date, filename + 21, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) return 0;
        if (hash) memcpy(hash, h, sizeof(h));
        if (out_kind) *out_kind = 3;
        return 1;
    }
    return 0;
}

static int strict_events_name(const char *filename,
                              char date[STORAGE_DATE_LEN]) {
    size_t len = strlen(filename);
    if (len != 19 || strncmp(filename, "events-", 7) != 0 ||
        strcmp(filename + 15, ".log") != 0) {
        return 0;
    }
    memcpy(date, filename + 7, 8);
    date[8] = '\0';
    return util_date_valid(date);
}

static int strict_report_name(const char *filename,
                              char date[STORAGE_DATE_LEN]) {
    size_t len = strlen(filename);
    if (len != 24 || strncmp(filename, "report-", 7) != 0 ||
        filename[15] != '-' || strcmp(filename + 20, ".txt") != 0) {
        return 0;
    }
    for (int i = 16; i < 20; i++) {
        if (!isdigit((unsigned char)filename[i])) return 0;
    }
    int hh = (filename[16] - '0') * 10 + (filename[17] - '0');
    int mm = (filename[18] - '0') * 10 + (filename[19] - '0');
    if (hh > 23 || mm > 59) return 0;
    memcpy(date, filename + 7, 8);
    date[8] = '\0';
    return util_date_valid(date);
}

/*
 * Enumerate an opened directory fd by name via fdopendir(), deleting strict
 * matching files older than retention via unlinkat() relative to that known
 * dirfd (never re-resolving a path). Returns 0 on success, -1 on readdir
 * error (errno preserved).
 */
static int cleanup_dir_by_type(int dirfd, int kind, const char *today,
                               int retention_days, size_t *removed,
                               size_t *errors) {
    int dupfd = dup(dirfd);
    if (dupfd < 0) return -1;
    DIR *dir = fdopendir(dupfd);
    if (!dir) {
        close(dupfd);
        return -1;
    }
    int saved = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) {
            saved = errno;
            break;
        }
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        char date[STORAGE_DATE_LEN];
        int match = 0;
        if (kind == 0) {
            int hkind = -1;
            match = strict_history_name(name, &hkind, date, NULL) &&
                    hkind >= 0;
        } else if (kind == 1) {
            match = strict_events_name(name, date);
        } else {
            match = strict_report_name(name, date);
        }
        if (!match) continue;
        if (!file_date_age_gt(date, today, retention_days)) continue;
        if (unlinkat(dirfd, name, 0) == 0) {
            if (removed) (*removed)++;
        } else if (errno != ENOENT) {
            if (errors) (*errors)++;
        }
    }
    closedir(dir);
    if (saved != 0) {
        errno = saved;
        return -1;
    }
    return 0;
}

/* Stream one meta TSV file through a temporary atomic file, keeping only
 * rows whose hash is in the reference set. Memory is bounded by one line plus
 * the reference hash set (no per-row fixed-size path structures). */
static int cleanup_prune_meta_at(int meta_fd, const char *name,
                                 const cleanup_hash_set_t *refs,
                                 int min_cols, size_t *removed,
                                 size_t *errors) {
    int fd = open_regular_at(meta_fd, name, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) return STORAGE_OK;
        if (errors) (*errors)++;
        return STORAGE_ERR_IO;
    }
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        if (errors) (*errors)++;
        return STORAGE_ERR_IO;
    }
    char tmp[256];
    int tfd = atomic_temp_create_at(meta_fd, name, tmp);
    if (tfd < 0) {
        fclose(fp);
        if (errors) (*errors)++;
        return STORAGE_ERR_IO;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int rc = STORAGE_OK;
    size_t local_removed = 0;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        if ((size_t)nread > STORAGE_LINE_MAX ||
            memchr(line, '\0', (size_t)nread) != NULL) {
            continue;
        }
        while (nread > 0 &&
               (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        if (nread == 0) continue;
        const char *tab = strchr(line, '\t');
        int tabs = 0;
        for (const char *p = line; *p; p++) {
            if (*p == '\t') tabs++;
        }
        if (!tab || tabs + 1 < min_cols) continue;
        size_t hl = (size_t)(tab - line);
        if (hl == 0 || hl >= STORAGE_HASH_HEX_SIZE) continue;
        char raw[STORAGE_HASH_HEX_SIZE];
        memcpy(raw, line, hl);
        raw[hl] = '\0';
        char norm[STORAGE_HASH_HEX_SIZE];
        if (normalize_hash_hex(raw, norm) != 0) continue;
        if (cleanup_set_contains(refs, norm)) {
            if (write_all_fd(tfd, (const uint8_t *)line, (size_t)nread) != 0 ||
                write_all_fd(tfd, (const uint8_t *)"\n", 1) != 0) {
                rc = STORAGE_ERR_IO;
                break;
            }
        } else {
            local_removed++;
        }
    }
    free(line);
    if (ferror(fp) && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    fclose(fp);
    if (rc != STORAGE_OK || local_removed == 0) {
        close(tfd);
        (void)unlinkat(meta_fd, tmp, 0);
        if (rc != STORAGE_OK && errors) (*errors)++;
        return rc;
    }
    if (fsync(tfd) != 0) rc = STORAGE_ERR_IO;
    if (close(tfd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK &&
        renameat(meta_fd, tmp, meta_fd, name) != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) {
        (void)unlinkat(meta_fd, tmp, 0);
        if (errors) (*errors)++;
        return rc;
    }
    int frc = fsync(meta_fd);
    int saved = errno;
    if (frc != 0 && saved != EINVAL && saved != EROFS && saved != EBADF) {
        if (errors) (*errors)++;
        return STORAGE_ERR_IO;
    }
    if (removed) *removed += local_removed;
    return STORAGE_OK;
}

int storage_cleanup(const char *storage_dir, int raw_retention_days,
                    int event_retention_days, int report_retention_days,
                    int64_t now_epoch, storage_cleanup_result_t *result) {
    if (result) memset(result, 0, sizeof(*result));
    if (!storage_dir || raw_retention_days < 1 || event_retention_days < 1 ||
        report_retention_days < 1 || now_epoch < 0) {
        return STORAGE_ERR_INVALID;
    }
    char today[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, today);
    if (!util_date_valid(today)) return STORAGE_ERR_INVALID;
    size_t history_removed = 0, events_removed = 0, reports_removed = 0;
    size_t errors = 0;
    size_t mount_removed = 0, service_removed = 0;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) {
        if (errno == ENOENT) {
            return STORAGE_OK;
        }
        if (result) result->errors = 1;
        return STORAGE_ERR_IO;
    }
    int history_scan_ok = 0;

    /* History files. */
    {
        int hfd = open_storage_subdir_at(rootfd, "history");
        if (hfd >= 0) {
            if (cleanup_dir_by_type(hfd, 0, today, raw_retention_days,
                                    &history_removed, &errors) != 0) {
                errors++;
                history_scan_ok = 0;
            } else {
                history_scan_ok = 1;
            }
            close(hfd);
        } else if (errno != ENOENT) {
            errors++;
        }
    }
    /* Event files. */
    {
        int efd = open_storage_subdir_at(rootfd, "events");
        if (efd >= 0) {
            if (cleanup_dir_by_type(efd, 1, today, event_retention_days,
                                    &events_removed, &errors) != 0) {
                errors++;
            }
            close(efd);
        } else if (errno != ENOENT) {
            errors++;
        }
    }
    /* Report archive files. */
    {
        int rfd = open_storage_subdir_at(rootfd, "reports");
        if (rfd >= 0) {
            if (cleanup_dir_by_type(rfd, 2, today, report_retention_days,
                                    &reports_removed, &errors) != 0) {
                errors++;
            }
            close(rfd);
        } else if (errno != ENOENT) {
            errors++;
        }
    }

    /* Meta cleanup: keep only entries referenced by remaining history files.
       Only prune when the full history scan and meta directory validation
       complete successfully; never drop names on a partial scan. */
    {
        int meta_fd = -1;
        int meta_ok = 0;
        if (history_scan_ok) {
            meta_fd = open_storage_subdir_at(rootfd, "meta");
            if (meta_fd >= 0) {
                meta_ok = 1;
                /* Test-only synchronization barrier: signals that the
                   validated meta dirfd is open, then waits for the test to
                   swap the path before metadata is read/rewritten. */
                const char *barrier =
                    util_test_env("MTRTOOL_TEST_CLEANUP_META_BARRIER");
                if (barrier && barrier[0] != '\0') {
                    char ready[STORAGE_PATH_MAX], go[STORAGE_PATH_MAX];
                    int rn = snprintf(ready, sizeof(ready),
                                      "%s/ready", barrier);
                    int gn =
                        snprintf(go, sizeof(go), "%s/go", barrier);
                    if (rn > 0 && (size_t)rn < sizeof(ready) && gn > 0 &&
                        (size_t)gn < sizeof(go)) {
                        int bfd = open(ready,
                                       O_WRONLY | O_CREAT | O_TRUNC |
                                           O_CLOEXEC,
                                       0600);
                        if (bfd >= 0) close(bfd);
                        for (int bi = 0; bi < 1000; bi++) {
                            if (access(go, F_OK) == 0) break;
                            usleep(10000);
                        }
                    }
                }
            } else if (errno != ENOENT) {
                errors++;
            }
        }
        cleanup_hash_set_t mount_refs, svc_refs;
        memset(&mount_refs, 0, sizeof(mount_refs));
        memset(&svc_refs, 0, sizeof(svc_refs));
        int scan_ok = 0;
        if (history_scan_ok && meta_ok) {
            int hfd2 = open_storage_subdir_at(rootfd, "history");
            if (hfd2 >= 0) {
                int dupfd = dup(hfd2);
                DIR *dir = dupfd >= 0 ? fdopendir(dupfd) : NULL;
                if (!dir) {
                    if (dupfd >= 0) close(dupfd);
                } else {
                    scan_ok = 1;
                    for (;;) {
                        errno = 0;
                        struct dirent *ent = readdir(dir);
                        if (!ent) {
                            if (errno != 0) scan_ok = 0;
                            break;
                        }
                        int hkind = -1;
                        char date[STORAGE_DATE_LEN];
                        char hash[STORAGE_HASH_HEX_SIZE];
                        if (!strict_history_name(ent->d_name, &hkind, date,
                                                 hash)) {
                            continue;
                        }
                        cleanup_hash_set_t *set =
                            hkind == 2 ? &mount_refs
                                       : (hkind == 3 ? &svc_refs : NULL);
                        if (!set || cleanup_set_contains(set, hash)) continue;
                        if (cleanup_set_add(set, hash) != 0) {
                            scan_ok = 0;
                            break;
                        }
                    }
                    closedir(dir);
                }
                close(hfd2);
            }
        } else {
            scan_ok = 0;
        }
        if (!scan_ok) {
            /* Incomplete reference scan: skip meta pruning and report error. */
            if (history_scan_ok && meta_ok) errors++;
        } else {
            size_t local_removed = 0;
            if (cleanup_prune_meta_at(meta_fd, "mounts.tsv", &mount_refs, 5,
                                      &local_removed, &errors) == STORAGE_OK) {
                mount_removed += local_removed;
            }
            local_removed = 0;
            if (cleanup_prune_meta_at(meta_fd, "services.tsv", &svc_refs, 3,
                                      &local_removed, &errors) == STORAGE_OK) {
                service_removed += local_removed;
            }
        }
        cleanup_set_free(&mount_refs);
        cleanup_set_free(&svc_refs);
        if (meta_fd >= 0) close(meta_fd);
    }
    close(rootfd);

    if (result) {
        result->history_removed = history_removed;
        result->events_removed = events_removed;
        result->reports_removed = reports_removed;
        result->mount_meta_removed = mount_removed;
        result->service_meta_removed = service_removed;
        result->errors = errors;
    }
    return errors > 0 ? STORAGE_ERR_IO : STORAGE_OK;
}
