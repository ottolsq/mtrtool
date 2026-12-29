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
#include "storage_internal.h"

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

/* ---------------- paths / directories ---------------- */

static int path_join(char *out, size_t outsz, const char *dir,
                     const char *suffix) {
    if (!out || outsz == 0 || !dir || !suffix) return -1;
    int n = snprintf(out, outsz, "%s/%s", dir, suffix);
    if (n < 0 || (size_t)n >= outsz) return -1;
    return 0;
}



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

int open_storage_root_dir(const char *storage_dir) {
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

int storage_write_all_fd(int fd, const uint8_t *buf, size_t len) {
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
int storage_validate_regular_fd(int fd) {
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
int storage_flock_ex_bounded(int fd, int wait_ms) {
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
void storage_append_test_dir_barrier(void) {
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
int storage_open_regular_at(int dirfd, const char *name, int flags) {
    int fd = openat(dirfd, name,
                    flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
    if (storage_validate_regular_fd(fd) != 0) {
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
int storage_open_subdir_checked(const char *storage_dir, const char *sub,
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

int storage_append_record(const char *storage_dir, const char *relname,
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
    int hfd = storage_open_subdir_checked(storage_dir, "history", 1);
    if (hfd < 0) return STORAGE_ERR_IO;
    storage_append_test_dir_barrier();
    int fd = storage_open_regular_at(hfd, filename, O_RDWR | O_CREAT | O_APPEND);
    if (fd < 0) {
        close(hfd);
        return STORAGE_ERR_IO;
    }
    /* Keep the validated history dirfd open for the whole operation so a
       directory swap after open cannot redirect writes; the final entry was
       opened with O_NOFOLLOW and verified regular via fstat. */
    close(hfd);

    int lock_rc = storage_flock_ex_bounded(fd, STORAGE_APPEND_LOCK_WAIT_MS);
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
            hw = storage_write_all_fd(fd, hdr, sizeof(hdr));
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
    if (storage_write_all_fd(fd, recbuf, record_size) != 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if (close(fd) != 0) return STORAGE_ERR_IO;
    return STORAGE_OK;
}

/* ---------------- dynamic string buffer ---------------- */


void storage_dbuf_init(storage_dbuf_t *b) {
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

void storage_dbuf_free(storage_dbuf_t *b) {
    free(b->buf);
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

static int storage_dbuf_reserve(storage_dbuf_t *b, size_t extra) {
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

static void storage_dbuf_append_n(storage_dbuf_t *b, const char *s, size_t n) {
    if (storage_dbuf_reserve(b, n) != 0) return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

void storage_dbuf_puts(storage_dbuf_t *b, const char *s) {
    if (!s) return;
    storage_dbuf_append_n(b, s, strlen(s));
}

void storage_dbuf_putc(storage_dbuf_t *b, char c) {
    storage_dbuf_append_n(b, &c, 1);
}

void storage_dbuf_appendf(storage_dbuf_t *b, const char *fmt, ...) {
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
    if (storage_dbuf_reserve(b, (size_t)need) == 0) {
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

void storage_dbuf_json_escape(storage_dbuf_t *b, const char *s) {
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
                storage_dbuf_puts(b, "\xEF\xBF\xBD");
                p++;
                continue;
            }
            storage_dbuf_append_n(b, (const char *)p, seq);
            p += seq;
            continue;
        }
        switch (c) {
        case '"':
            storage_dbuf_puts(b, "\\\"");
            break;
        case '\\':
            storage_dbuf_puts(b, "\\\\");
            break;
        case '\b':
            storage_dbuf_puts(b, "\\b");
            break;
        case '\f':
            storage_dbuf_puts(b, "\\f");
            break;
        case '\n':
            storage_dbuf_puts(b, "\\n");
            break;
        case '\r':
            storage_dbuf_puts(b, "\\r");
            break;
        case '\t':
            storage_dbuf_puts(b, "\\t");
            break;
        default:
            if (c < 0x20 || c == 0x7f) {
                storage_dbuf_appendf(b, "\\u%04x", (unsigned)c);
            } else {
                storage_dbuf_putc(b, (char)c);
            }
            break;
        }
        p++;
    }
}

/* JSON-escape external text after visible sanitization: control characters,
 * bidi controls and invalid UTF-8 never reach the event log verbatim. */
void storage_dbuf_json_escape_display(storage_dbuf_t *b, const char *s) {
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
    storage_dbuf_json_escape(b, tmp);
    if (tmp != stack) free(tmp);
}

void storage_dbuf_append_double_c(storage_dbuf_t *b, const char *fmt, double v) {
    char tmp[64];
    util_format_double_c(tmp, sizeof(tmp), fmt, v);
    storage_dbuf_puts(b, tmp);
}

/* ---------------- meta TSV ---------------- */

void storage_tsv_escape_into(storage_dbuf_t *b, const char *s) {
    if (!s) return;
    for (const char *p = s; *p; p++) {
        switch (*p) {
        case '\\':
            storage_dbuf_puts(b, "\\\\");
            break;
        case '\t':
            storage_dbuf_puts(b, "\\t");
            break;
        case '\n':
            storage_dbuf_puts(b, "\\n");
            break;
        case '\r':
            storage_dbuf_puts(b, "\\r");
            break;
        default:
            storage_dbuf_putc(b, *p);
            break;
        }
    }
}

void storage_tsv_unescape_into(const char *src, size_t len, char *out,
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

static void tsv_fields_free(storage_tsv_fields_t *f) {
    for (size_t i = 0; i < f->count; i++) free(f->cols[i]);
    free(f->cols);
    memset(f, 0, sizeof(*f));
}

static int tsv_fields_push(storage_tsv_fields_t *f, const char *s, size_t len) {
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

static int parse_tsv_line(const char *line, storage_tsv_fields_t *out) {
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

static int load_tsv_stream(FILE *fp, storage_tsv_fields_t **out_rows,
                           size_t *out_count) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    storage_tsv_fields_t *rows = NULL;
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
        storage_tsv_fields_t fields;
        if (parse_tsv_line(line, &fields) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
        if (count == rcap) {
            size_t ncap = rcap ? rcap * 2 : 16;
            storage_tsv_fields_t *nr = realloc(rows, ncap * sizeof(storage_tsv_fields_t));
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
int storage_load_tsv_at(int dirfd, const char *name, storage_tsv_fields_t **out_rows,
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
    if (storage_validate_regular_fd(fd) != 0 || fstat(fd, &st) != 0 ||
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

void storage_free_tsv_rows(storage_tsv_fields_t *rows, size_t count) {
    for (size_t i = 0; i < count; i++) tsv_fields_free(&rows[i]);
    free(rows);
}

/* Atomic create/write/fsync/rename relative to an already validated
 * directory fd; never follows a final symlink in either temp or target. */
int storage_atomic_temp_create_at(int dirfd, const char *name, char tmp[256]) {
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

int storage_write_atomic_text_at(int dirfd, const char *name,
                                const char *content, size_t len) {
    char tmp[256];
    int fd = storage_atomic_temp_create_at(dirfd, name, tmp);
    if (fd < 0) return STORAGE_ERR_IO;
    int rc = STORAGE_OK;
    if (storage_write_all_fd(fd, (const uint8_t *)content, len) != 0) {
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

void storage_copy_field(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void storage_cleanup_set_free(storage_cleanup_hash_set_t *set) {
    free(set->keys);
    free(set->used);
    memset(set, 0, sizeof(*set));
}

static int storage_cleanup_set_grow(storage_cleanup_hash_set_t *set, size_t ncap) {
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

int storage_cleanup_set_contains(const storage_cleanup_hash_set_t *set,
                                const char *hash) {
    if (set->cap == 0) return 0;
    size_t slot = storage_hash_fnv1a64(hash) & (set->cap - 1);
    while (set->used[slot]) {
        if (strcmp(set->keys[slot], hash) == 0) return 1;
        slot = (slot + 1) & (set->cap - 1);
    }
    return 0;
}

int storage_cleanup_set_add(storage_cleanup_hash_set_t *set, const char *hash) {
    if (set->cap == 0) {
        if (storage_cleanup_set_grow(set, 64) != 0) return -1;
    } else if ((set->count + 1) * 10 >= set->cap * 7) {
        if (storage_cleanup_set_grow(set, set->cap * 2) != 0) return -1;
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
    storage_copy_field(lock->path, sizeof(lock->path), path);
    storage_copy_field(lock->root_path, sizeof(lock->root_path), root_path);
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


int open_storage_subdir_at(int rootfd, const char *sub) {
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
        if (!storage_valid_device_name(dev)) return 0;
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
                                 const storage_cleanup_hash_set_t *refs,
                                 int min_cols, size_t *removed,
                                 size_t *errors) {
    int fd = storage_open_regular_at(meta_fd, name, O_RDONLY);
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
    int tfd = storage_atomic_temp_create_at(meta_fd, name, tmp);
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
        if (storage_normalize_hash_hex(raw, norm) != 0) continue;
        if (storage_cleanup_set_contains(refs, norm)) {
            if (storage_write_all_fd(tfd, (const uint8_t *)line, (size_t)nread) != 0 ||
                storage_write_all_fd(tfd, (const uint8_t *)"\n", 1) != 0) {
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
        storage_cleanup_hash_set_t mount_refs, svc_refs;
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
                        storage_cleanup_hash_set_t *set =
                            hkind == 2 ? &mount_refs
                                       : (hkind == 3 ? &svc_refs : NULL);
                        if (!set || storage_cleanup_set_contains(set, hash)) continue;
                        if (storage_cleanup_set_add(set, hash) != 0) {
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
        storage_cleanup_set_free(&mount_refs);
        storage_cleanup_set_free(&svc_refs);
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
