#define _GNU_SOURCE
#include "report.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "feishu.h"
#include "history.h"
#include "storage_internal.h"
#include "util.h"

/*
 * mtrtool v0.4a daily health report.
 * Architecture reference: docs/architecture-v0.4.md section 5.
 */
#include "report_internal.h"

void report_state_format_today_date(int64_t now_epoch, char out[16]) {
    char date8[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, date8);
    if (strlen(date8) == 8) {
        snprintf(out, 16, "%.4s-%.2s-%.2s", date8, date8 + 4, date8 + 6);
    } else {
        out[0] = '\0';
    }
}

double report_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

int report_state_write_all_fd(int fd, const char *buf, size_t len) {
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

/* Test-only fault injection preserved from storage_ensure_dirs() for pinned
 * root writes: production pinned-root writes fsync their own directories;
 * the test hook deterministically simulates a root fsync failure. */
static int report_pinned_root_fsync_check(const char *storage_dir,
                                          char *errbuf, size_t errbuf_sz) {
#ifdef MTRTOOL_TEST_HOOKS
    const char *rfe = util_test_env("MTRTOOL_TEST_ROOT_FSYNC_ERRNO");
    if (rfe && *rfe) {
        errno = atoi(rfe);
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%.200s: root fsync failed: %.200s",
                     storage_dir ? storage_dir : "",
                     strerror(errno));
        }
        return -1;
    }
#else
    (void)storage_dir;
    (void)errbuf;
    (void)errbuf_sz;
#endif
    return 0;
}

/* Atomic write relative to a validated storage root or subdirectory dirfd.
 * A final symlink entry is replaced by renameat (the symlink target is never
 * followed/truncated). */
static int storage_write_atomic_in_root(int rootfd_in,
                                        const char *storage_dir,
                                        const char *subdir, const char *name,
                                        const char *data, size_t len,
                                        char *path_out, size_t path_sz,
                                        char *errbuf, size_t errbuf_sz) {
    char errdetail[256];
    int rootfd = rootfd_in;
    int own_root = 0;
    if (rootfd >= 0 &&
        report_pinned_root_fsync_check(storage_dir, errbuf, errbuf_sz) != 0) {
        return STORAGE_ERR_IO;
    }
    if (rootfd < 0) {
        if (storage_ensure_dirs(storage_dir, errdetail,
                                sizeof(errdetail)) != STORAGE_OK) {
            snprintf(errbuf, errbuf_sz, "%s", errdetail);
            return STORAGE_ERR_IO;
        }
        rootfd = storage_open_root(storage_dir);
        if (rootfd < 0) {
            snprintf(errbuf, errbuf_sz, "%.200s: %.200s", storage_dir,
                     strerror(errno));
            return STORAGE_ERR_IO;
        }
        own_root = 1;
    }
    int rfd = rootfd;
    if (subdir) {
        rfd = openat(rootfd, subdir,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (rfd < 0 && errno == ENOENT && own_root) {
            int saved = errno;
            close(rootfd);
            if (storage_ensure_dirs(storage_dir, errdetail,
                                    sizeof(errdetail)) != STORAGE_OK) {
                snprintf(errbuf, errbuf_sz, "%s", errdetail);
                return STORAGE_ERR_IO;
            }
            rootfd = storage_open_root(storage_dir);
            if (rootfd < 0) {
                snprintf(errbuf, errbuf_sz, "%.200s: %.200s", storage_dir,
                         strerror(errno));
                return STORAGE_ERR_IO;
            }
            own_root = 1;
            rfd = openat(rootfd, subdir,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (rfd < 0) {
                int s2 = errno ? errno : saved;
                close(rootfd);
                snprintf(errbuf, errbuf_sz, "%.200s/%s: %.200s",
                         storage_dir, subdir, strerror(s2));
                return STORAGE_ERR_IO;
            }
        } else if (rfd < 0 && errno == ENOENT) {
            /* Pinned root: create the reports/events subdir under the pinned
               root only, never through a re-resolved path. */
            if (mkdirat(rootfd, subdir, 0700) != 0 && errno != EEXIST) {
                int saved = errno;
                snprintf(errbuf, errbuf_sz, "%.200s/%s: %.200s",
                         storage_dir, subdir, strerror(saved));
                return STORAGE_ERR_IO;
            }
            if (fsync(rootfd) != 0 && errno != EINVAL && errno != EROFS) {
                snprintf(errbuf, errbuf_sz, "%.200s: fsync failed: %.200s",
                         storage_dir, strerror(errno));
                return STORAGE_ERR_IO;
            }
            rfd = openat(rootfd, subdir,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (rfd < 0) {
                int saved = errno;
                snprintf(errbuf, errbuf_sz, "%.200s/%s: %.200s",
                         storage_dir, subdir, strerror(saved));
                return STORAGE_ERR_IO;
            }
        } else if (rfd < 0) {
            int saved = errno;
            if (own_root) close(rootfd);
            snprintf(errbuf, errbuf_sz, "%.200s/%s: %.200s", storage_dir,
                     subdir, strerror(saved));
            return STORAGE_ERR_IO;
        } else if (own_root) {
            close(rootfd);
        }
    }
    struct stat st;
    if (fstat(rfd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        close(rfd);
        snprintf(errbuf, errbuf_sz, "%.200s: not a directory", storage_dir);
        return STORAGE_ERR_IO;
    }
    static unsigned long seq = 0;
    char tmp[256];
    int fd = -1;
    const char *forced = util_test_env("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME");
    for (int attempt = 0; attempt < 128; attempt++) {
        if (attempt == 0 && forced && forced[0] != '\0') {
            if (snprintf(tmp, sizeof(tmp), "%s", forced) >=
                (int)sizeof(tmp)) {
                close(rfd);
                snprintf(errbuf, errbuf_sz, "temporary name too long");
                return STORAGE_ERR_INVALID;
            }
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int tn = snprintf(tmp, sizeof(tmp), ".tmp-%s-%ld-%lu-%ld-%d",
                              name, (long)getpid(), ++seq,
                              (long)ts.tv_nsec, attempt);
            if (tn < 0 || (size_t)tn >= sizeof(tmp)) {
                close(rfd);
                snprintf(errbuf, errbuf_sz, "temporary name too long");
                return STORAGE_ERR_INVALID;
            }
        }
        fd = openat(rfd, tmp,
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                    0600);
        if (fd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (fd < 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        close(rfd);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    if (report_state_write_all_fd(fd, data, len) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        rc = STORAGE_ERR_IO;
    } else if (fsync(fd) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        rc = STORAGE_ERR_IO;
    }
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK && renameat(rfd, tmp, rfd, name) != 0) {
        snprintf(errbuf, errbuf_sz, "%.200s/%s%s%s: %.200s", storage_dir,
                 subdir ? subdir : "", subdir ? "/" : "", name,
                 strerror(errno));
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) {
        (void)unlinkat(rfd, tmp, 0);
        close(rfd);
        return rc;
    }
    int frc = fsync(rfd);
    int saved = errno;
    close(rfd);
    if (frc != 0 && saved != EINVAL && saved != EROFS && saved != EBADF) {
        return STORAGE_ERR_IO;
    }
    if (path_out && path_sz > 0) {
        int n = snprintf(path_out, path_sz, "%s/%s%s%s", storage_dir,
                         subdir ? subdir : "", subdir ? "/" : "", name);
        if (n < 0 || (size_t)n >= path_sz) {
            snprintf(errbuf, errbuf_sz, "output path too long");
            return STORAGE_ERR_INVALID;
        }
    }
    return STORAGE_OK;
}

static int storage_write_atomic_in(const char *storage_dir,
                                   const char *subdir, const char *name,
                                   const char *data, size_t len,
                                   char *path_out, size_t path_sz,
                                   char *errbuf, size_t errbuf_sz) {
    return storage_write_atomic_in_root(-1, storage_dir, subdir, name, data,
                                        len, path_out, path_sz, errbuf,
                                        errbuf_sz);
}

static int reports_dir_write_atomic_root(int rootfd,
                                         const char *storage_dir,
                                         const char *name, const char *data,
                                         size_t len, char *path_out,
                                         size_t path_sz, char *errbuf,
                                         size_t errbuf_sz) {
    return storage_write_atomic_in_root(rootfd, storage_dir, "reports", name,
                                        data, len, path_out, path_sz, errbuf,
                                        errbuf_sz);
}

static int report_archive_write_root(int rootfd, const char *storage_dir,
                                     int64_t now_epoch, const char *text,
                                     char *path_out, size_t path_sz,
                                     char *errbuf, size_t errbuf_sz) {
    char date8[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, date8);
    int hh = 0, mm = 0;
    if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0 ||
        !util_date_valid(date8)) {
        snprintf(errbuf, errbuf_sz, "invalid local time");
        return STORAGE_ERR_INVALID;
    }
    char name[128];
    snprintf(name, sizeof(name), "report-%s-%02d%02d.txt", date8, hh, mm);
    return reports_dir_write_atomic_root(rootfd, storage_dir, name, text,
                                         strlen(text), path_out, path_sz,
                                         errbuf, errbuf_sz);
}

int report_archive_write(const char *storage_dir, int64_t now_epoch,
                                const char *text, char *path_out,
                                size_t path_sz, char *errbuf,
                                size_t errbuf_sz) {
    return report_archive_write_root(-1, storage_dir, now_epoch, text,
                                     path_out, path_sz, errbuf, errbuf_sz);
}

int report_archive_write_at(const config_t *cfg, int rootfd,
                            int64_t now_epoch, const char *text,
                            char *path_out, size_t path_sz, char *errbuf,
                            size_t errbuf_sz) {
    if (!cfg) {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "invalid cfg");
        return STORAGE_ERR_INVALID;
    }
    return report_archive_write_root(rootfd, cfg->storage_dir, now_epoch,
                                     text, path_out, path_sz, errbuf,
                                     errbuf_sz);
}

/* Diagnostic/report event appends run in a short-lived helper process so a
 * slow event-log lock or fsync can never block the daemon main loop or an
 * independent CLI report indefinitely. The helper closes every inherited fd
 * (including the parent's report.lock fd) before opening the event log; the
 * bounded submitter kills/reaps it after REPORT_EVENT_HELPER_BUDGET_MS and
 * records a degradation warning while preserving all durable report state.
 * The same runtime budget/deadline constants are shared with the daemon/CLI
 * async diagnostic-event queue in report_async.c. */

static void report_event_degrade(i18n_lang_t lang, const char *type) {
    char msg[512];
    i18n_format_for(lang, msg, sizeof(msg), "report.warn.event_dropped",
                    type && type[0] ? type : "event");
    fputs(msg, stderr);
    fflush(stderr);
}

void report_event_not_persisted(i18n_lang_t lang, const char *type) {
    report_event_degrade(lang, type);
}

static void report_event_helper_child(const config_t *cfg, int64_t ts,
                                      const char *type, const char *level,
                                      const char *message,
                                      const storage_event_extra_t *extra,
                                      pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    close(0);
    close(1);
    close(2);
    int nfd = open("/dev/null", O_RDWR);
    if (nfd >= 0) {
        (void)dup2(nfd, STDIN_FILENO);
        (void)dup2(nfd, STDOUT_FILENO);
        (void)dup2(nfd, STDERR_FILENO);
        if (nfd > STDERR_FILENO) close(nfd);
    }
    util_close_fds_from(3);
    int rc = storage_event_append(cfg->storage_dir, ts, type, level, message,
                                  extra);
    _exit(rc == STORAGE_OK ? 0 : 1);
}

static pid_t report_event_fork(const config_t *cfg, int64_t ts,
                               const char *type, const char *level,
                               const char *message,
                               const storage_event_extra_t *extra) {
    if (!cfg || !cfg->storage_enabled) return -1;
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        report_event_helper_child(cfg, ts, type, level, message, extra,
                                  parent_pid);
        _exit(1);
    }
    return pid;
}

static int report_event_submit_raw(const config_t *cfg, i18n_lang_t lang,
                                   int64_t now_epoch, const char *type,
                                   const char *level, const char *message,
                                   const storage_event_extra_t *extra) {
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    pid_t pid = report_event_fork(cfg, now_epoch, type, level, message, extra);
    if (pid < 0) {
        report_event_degrade(lang, type);
        return STORAGE_ERR_IO;
    }
    double start = report_mono_ms();
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return STORAGE_OK;
            report_event_degrade(lang, type);
            return STORAGE_ERR_IO;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            report_event_degrade(lang, type);
            return STORAGE_ERR_IO;
        }
        if (report_mono_ms() - start >=
            (double)REPORT_EVENT_HELPER_BUDGET_MS) {
            (void)kill(pid, SIGKILL);
            for (int i = 0; i < REPORT_EVENT_REAP_GRACE_MS; i++) {
                int wst = 0;
                pid_t wr = waitpid(pid, &wst, WNOHANG);
                if (wr == pid || (wr < 0 && errno == ECHILD)) break;
                usleep(1000);
            }
            report_event_degrade(lang, type);
            return STORAGE_ERR_LOCKED;
        }
        usleep(2000);
    }
}

static int report_event_ret(const config_t *cfg, i18n_lang_t lang,
                            int64_t now_epoch, const char *type,
                            const char *level, const char *message_key,
                            const char *reason) {
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    if (reason) {
        extra.has_reason = 1;
        extra.reason = reason;
    }
    return report_event_submit_raw(cfg, lang, now_epoch, type, level,
                                   i18n_get_for(lang, message_key), &extra);
}

void report_event(const config_t *cfg, i18n_lang_t lang,
                         int64_t now_epoch, const char *type,
                         const char *level, const char *message_key,
                         const char *reason) {
    (void)report_event_ret(cfg, lang, now_epoch, type, level, message_key,
                           reason);
}

static void report_state_save_error_event_extra(
    const char *detail, storage_event_extra_t *extra) {
    memset(extra, 0, sizeof(*extra));
    extra->has_reason = 1;
    extra->reason = detail ? detail : "";
}

void report_state_save_error_event(const config_t *cfg,
                                          i18n_lang_t lang,
                                          int64_t now_epoch,
                                          const char *detail) {
    if (!cfg || !cfg->storage_enabled) return;
    storage_event_extra_t extra;
    report_state_save_error_event_extra(detail, &extra);
    (void)report_event_submit_raw(cfg, lang, now_epoch, "storage_error",
                                  "error",
                                  i18n_get_for(lang, "event.storage_error"),
                                  &extra);
}

pid_t report_state_save_error_event_spawn(const config_t *cfg,
                                          i18n_lang_t lang,
                                          int64_t now_epoch,
                                          const char *detail) {
    if (!cfg || !cfg->storage_enabled) return -1;
    storage_event_extra_t extra;
    report_state_save_error_event_extra(detail, &extra);
    return report_event_fork(cfg, now_epoch, "storage_error", "error",
                             i18n_get_for(lang, "event.storage_error"),
                             &extra);
}

#define REPORT_RECEIPT_NAME "report.receipt"

static int storage_read_file_root(int rootfd_in, const char *storage_dir,
                                  const char *subdir, const char *name,
                                  char *buf, size_t bufsz) {
    if (!name || !buf || bufsz == 0) return -1;
    buf[0] = '\0';
    int rootfd = rootfd_in;
    int own_root = 0;
    if (rootfd < 0) {
        if (!storage_dir) return -1;
        rootfd = storage_open_root(storage_dir);
        if (rootfd < 0) return errno == ENOENT ? 0 : -1;
        own_root = 1;
    }
    int rfd = rootfd;
    if (subdir) {
        rfd = openat(rootfd, subdir,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int re = errno;
        if (own_root) close(rootfd);
        if (rfd < 0) return re == ENOENT ? 0 : -1;
    }
    int fd = openat(rfd, name,
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int fe = errno;
    if (subdir || own_root) close(rfd);
    if (fd < 0) return fe == ENOENT ? 0 : -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    size_t total = 0;
    while (total + 1 < bufsz) {
        ssize_t r = read(fd, buf + total, bufsz - 1 - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    close(fd);
    buf[total] = '\0';
    return 1;
}

static int report_valid_dash_date(const char *s) {
    if (!s || strlen(s) != 10) return 0;
    if (s[4] != '-' || s[7] != '-') return 0;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        if (!isdigit((unsigned char)s[i])) return 0;
    }
    int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 +
            (s[3] - '0');
    int m = (s[5] - '0') * 10 + (s[6] - '0');
    int d = (s[8] - '0') * 10 + (s[9] - '0');
    if (y < 1 || m < 1 || m > 12 || d < 1) return 0;
    static const int mdays[12] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
    int dim = mdays[m - 1];
    if (m == 2) {
        int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
        if (leap) dim = 29;
    }
    return d <= dim;
}

/* Strict JSON token scanning for report_sent delivery records. Only a
 * complete top-level JSON object with valid field types/calendar dates is
 * accepted as delivery proof. */
static int json_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    *pp = p;
    return 0;
}

static int json_utf8_advance(const unsigned char *s, size_t *adv) {
    unsigned char c = s[0];
    if (c < 0x80) {
        *adv = 1;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        if (!s[1] || (s[1] & 0xC0) != 0x80) return 0;
        *adv = 2;
        return 1;
    }
    if (c == 0xE0) {
        if (!s[1] || !s[2] || s[1] < 0xA0 || s[1] > 0xBF ||
            (s[2] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
        if (!s[1] || !s[2] || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xED) {
        if (!s[1] || !s[2] || s[1] < 0x80 || s[1] > 0x9F ||
            (s[2] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xF0) {
        if (!s[1] || !s[2] || !s[3] || s[1] < 0x90 || s[1] > 0xBF ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c >= 0xF1 && c <= 0xF3) {
        if (!s[1] || !s[2] || !s[3] || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c == 0xF4) {
        if (!s[1] || !s[2] || !s[3] || s[1] < 0x80 || s[1] > 0x8F ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    return 0;
}

static int json_hex4(const char *p, unsigned *out) {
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

/* Parse a JSON string. When out is non-NULL the decoded ASCII bytes are
 * written (non-ASCII decoded escapes become '?', which fails date/hash/type
 * comparisons); overlong decoded values are rejected. With out==NULL the
 * string is fully validated only. */
static int json_parse_string(const char **pp, char *out, size_t outsz) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            if (out) {
                if (o >= outsz) return 0;
                out[o] = '\0';
            }
            *pp = p + 1;
            return 1;
        }
        if (c < 0x20) return 0;
        if (c == '\\') {
            p++;
            char esc = *p;
            if (!esc) return 0;
            char decoded = 0;
            if (esc == '"' || esc == '\\' || esc == '/') {
                decoded = esc;
                p++;
            } else if (esc == 'b') {
                decoded = '\b';
                p++;
            } else if (esc == 'f') {
                decoded = '\f';
                p++;
            } else if (esc == 'n') {
                decoded = '\n';
                p++;
            } else if (esc == 'r') {
                decoded = '\r';
                p++;
            } else if (esc == 't') {
                decoded = '\t';
                p++;
            } else if (esc == 'u') {
                unsigned cp = 0;
                if (!json_hex4(p + 1, &cp)) return 0;
                p += 5;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (p[0] != '\\' || p[1] != 'u') return 0;
                    unsigned lo = 0;
                    if (!json_hex4(p + 2, &lo) || lo < 0xDC00 ||
                        lo > 0xDFFF) {
                        return 0;
                    }
                    p += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return 0;
                }
                decoded = (cp >= 0x20 && cp < 0x7F) ? (char)cp : '?';
            } else {
                return 0;
            }
            if (out) {
                if (decoded == '\0') return 0;
                if (o + 1 >= outsz) return 0;
                out[o++] = decoded;
            }
            continue;
        }
        if (c >= 0x80) {
            size_t adv = 0;
            if (!json_utf8_advance((const unsigned char *)p, &adv)) return 0;
            if (out) {
                if (o + 1 >= outsz) return 0;
                out[o++] = '?';
            }
            p += adv;
            continue;
        }
        if (out) {
            if (o + 1 >= outsz) return 0;
            out[o++] = (char)c;
        }
        p++;
    }
    return 0;
}

static int json_parse_number(const char **pp, int want_int, int64_t *out_val) {
    const char *p = *pp;
    const char *start = p;
    int neg = 0;
    if (*p == '-') {
        neg = 1;
        p++;
    }
    if (*p == '0') {
        p++;
        if (*p >= '0' && *p <= '9') return 0;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return 0;
    }
    int is_int = 1;
    if (*p == '.') {
        is_int = 0;
        p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        is_int = 0;
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (want_int) {
        if (!is_int) return 0;
        size_t digits = (size_t)(p - start - (neg ? 1 : 0));
        if (digits > 18) return 0;
        int64_t v = 0;
        for (const char *q = start + (neg ? 1 : 0); q < p; q++) {
            v = v * 10 + (*q - '0');
        }
        if (neg) v = -v;
        if (out_val) *out_val = v;
    }
    *pp = p;
    return 1;
}

static int json_skip_value(const char **pp, int depth) {
    if (depth > 16) return 0;
    json_skip_ws(pp);
    const char *p = *pp;
    if (*p == '"') return json_parse_string(pp, NULL, 0);
    if (*p == '{') {
        p++;
        *pp = p;
        json_skip_ws(pp);
        if (**pp == '}') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            json_skip_ws(pp);
            if (!json_parse_string(pp, NULL, 0)) return 0;
            json_skip_ws(pp);
            if (**pp != ':') return 0;
            (*pp)++;
            if (!json_skip_value(pp, depth + 1)) return 0;
            json_skip_ws(pp);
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
        json_skip_ws(pp);
        if (**pp == ']') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            if (!json_skip_value(pp, depth + 1)) return 0;
            json_skip_ws(pp);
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
        return json_parse_number(pp, 0, NULL);
    }
    return 0;
}

/* Return 1 if line is a complete, valid top-level report_sent JSON object;
 * date_out receives report_date (or legacy local date of integer ts). */
static int report_parse_sent_line(const char *line, char date_out[16]) {
    const char *p = line;
    json_skip_ws(&p);
    if (*p != '{') return 0;
    p++;
    int has_type = 0, has_ts = 0, has_time = 0, has_level = 0,
        has_message = 0, has_rd = 0;
    int64_t ts = 0;
    char typebuf[64], datebuf[16];
    json_skip_ws(&p);
    if (*p == '}') {
        p++;
    } else {
        for (;;) {
            json_skip_ws(&p);
            char key[64];
            if (!json_parse_string(&p, key, sizeof(key))) return 0;
            json_skip_ws(&p);
            if (*p != ':') return 0;
            p++;
            json_skip_ws(&p);
            if (strcmp(key, "type") == 0) {
                if (has_type) return 0;
                if (!json_parse_string(&p, typebuf, sizeof(typebuf))) {
                    return 0;
                }
                has_type = 1;
            } else if (strcmp(key, "ts") == 0) {
                if (has_ts) return 0;
                if (!json_parse_number(&p, 1, &ts)) return 0;
                has_ts = 1;
            } else if (strcmp(key, "time") == 0 ||
                       strcmp(key, "level") == 0 ||
                       strcmp(key, "message") == 0) {
                int *flag = strcmp(key, "time") == 0
                                ? &has_time
                                : (strcmp(key, "level") == 0 ? &has_level
                                                             : &has_message);
                if (*flag) return 0;
                if (!json_parse_string(&p, NULL, 0)) return 0;
                *flag = 1;
            } else if (strcmp(key, "report_date") == 0) {
                if (has_rd) return 0;
                if (!json_parse_string(&p, datebuf, sizeof(datebuf))) {
                    return 0;
                }
                if (!report_valid_dash_date(datebuf)) return 0;
                has_rd = 1;
            } else {
                if (!json_skip_value(&p, 1)) return 0;
            }
            json_skip_ws(&p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == '}') {
                p++;
                break;
            }
            return 0;
        }
    }
    json_skip_ws(&p);
    if (*p != '\0') return 0;
    if (!has_type || !has_ts || !has_time || !has_level || !has_message) {
        return 0;
    }
    if (strcmp(typebuf, "report_sent") != 0) return 0;
    if (ts < 0) return 0;
    if (has_rd) {
        snprintf(date_out, 16, "%s", datebuf);
    } else {
        char date8[STORAGE_DATE_LEN];
        util_format_local_date(ts, date8);
        if (strlen(date8) != 8) return 0;
        snprintf(date_out, 16, "%.4s-%.2s-%.2s", date8, date8 + 4,
                 date8 + 6);
        if (!report_valid_dash_date(date_out)) return 0;
    }
    return 1;
}

static int report_receipt_read_date_at(const config_t *cfg, int rootfd,
                                       char date[16]) {
    date[0] = '\0';
    if (!cfg || !cfg->storage_enabled) return 0;
    char buf[STORAGE_PATH_MAX + 256];
    int r = storage_read_file_root(rootfd, cfg->storage_dir, NULL,
                                   REPORT_RECEIPT_NAME, buf, sizeof(buf));
    if (r <= 0) return r;
    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "date=", 5) == 0 &&
            report_valid_dash_date(line + 5)) {
            snprintf(date, 16, "%s", line + 5);
            return 1;
        }
        if (!nl) break;
        line = nl + 1;
    }
    return 0;
}

static int report_receipt_write_impl(const config_t *cfg, int rootfd,
                                     const char *today_date,
                                     int64_t now_epoch,
                                     const char *archive_path, char *errbuf,
                                     size_t errbuf_sz) {
    char content[STORAGE_PATH_MAX + 128];
    int n = snprintf(content, sizeof(content),
                     "date=%s\nts=%lld\narchive=%s\n", today_date,
                     (long long)now_epoch,
                     archive_path ? archive_path : "");
    if (n < 0 || (size_t)n >= sizeof(content)) {
        snprintf(errbuf, errbuf_sz, "receipt content too long");
        return STORAGE_ERR_INVALID;
    }
    {
        const char *bdir = util_test_env("MTRTOOL_TEST_RECEIPT_BARRIER");
        if (bdir && *bdir) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", bdir);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (bfd >= 0) close(bfd);
            }
        }
        const char *dms = util_test_env("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        long ms = dms && *dms ? strtol(dms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
    if (rootfd >= 0) {
        int rc = storage_write_atomic_text_at(rootfd, REPORT_RECEIPT_NAME,
                                              content, (size_t)n);
        if (rc != STORAGE_OK && errbuf && errbuf_sz) {
            int saved = errno ? errno : EIO;
            snprintf(errbuf, errbuf_sz, "%.200s/%s: %.200s",
                     cfg->storage_dir, REPORT_RECEIPT_NAME,
                     strerror(saved));
        }
        return rc;
    }
    return storage_write_atomic_in(cfg->storage_dir, NULL,
                                   REPORT_RECEIPT_NAME, content, (size_t)n,
                                   NULL, 0, errbuf, errbuf_sz);
}

static int report_receipt_write(const config_t *cfg, const char *today_date,
                                int64_t now_epoch, const char *archive_path,
                                char *errbuf, size_t errbuf_sz) {
    return report_receipt_write_impl(cfg, -1, today_date, now_epoch,
                                     archive_path, errbuf, errbuf_sz);
}


#define REPORT_RECORDS_DIR "report-state"
#define REPORT_RECORD_VERSION 1
#define REPORT_RECORD_MAX_BYTES 512


static const char *report_record_status_str(int status) {
    switch (status) {
    case REPORT_REC_STATUS_INTENT: return "intent";
    case REPORT_REC_STATUS_UNKNOWN: return "unknown";
    case REPORT_REC_STATUS_FAILED: return "failed";
    case REPORT_REC_STATUS_DELIVERED: return "delivered";
    default: return NULL;
    }
}

static int report_record_status_parse(const char *s) {
    if (!s) return 0;
    if (strcmp(s, "intent") == 0) return REPORT_REC_STATUS_INTENT;
    if (strcmp(s, "unknown") == 0) return REPORT_REC_STATUS_UNKNOWN;
    if (strcmp(s, "failed") == 0) return REPORT_REC_STATUS_FAILED;
    if (strcmp(s, "delivered") == 0) return REPORT_REC_STATUS_DELIVERED;
    return 0;
}

uint64_t report_record_token_new(int64_t now_epoch) {
    static uint64_t seq = 0;
    seq++;
    uint64_t v = ((uint64_t)(uint32_t)getpid() << 32) ^
                 (uint64_t)(now_epoch < 0 ? 0 : now_epoch) ^
                 (seq * 0x9e3779b97f4a7c15ULL);
    if (v == 0) v = 1;
    return v;
}

/* Open <root>/report-state relative to an already validated/pinned root dirfd
 * with no-follow semantics. When create=0 a missing directory returns
 * STORAGE_OK with *out_fd=-1. Directory creation requires a successful strict
 * fsync of the pinned storage root. */
static int report_records_dir_open_at(int rootfd, int create, int *out_fd) {
    if (out_fd) *out_fd = -1;
    if (rootfd < 0 || !out_fd) return STORAGE_ERR_INVALID;
    int dfd = openat(rootfd, REPORT_RECORDS_DIR,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0 && errno == ENOENT && create) {
        if (mkdirat(rootfd, REPORT_RECORDS_DIR, 0700) != 0 && errno != EEXIST) {
            return STORAGE_ERR_IO;
        }
        if (fsync(rootfd) != 0) {
            return STORAGE_ERR_IO;
        }
        dfd = openat(rootfd, REPORT_RECORDS_DIR,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    }
    int saved = errno;
    if (dfd < 0) {
        if (saved == ENOENT) return STORAGE_OK;
        /* Wrong entry type / no-follow symlink at report-state is a
           deterministic store-corruption condition, not transient I/O. */
        if (saved == ENOTDIR || saved == ELOOP) {
            errno = saved;
            return STORAGE_ERR_CORRUPT;
        }
        errno = saved;
        return STORAGE_ERR_IO;
    }
    *out_fd = dfd;
    return STORAGE_OK;
}

/* Open <storage>/report-state with validated-root + no-follow semantics. */
static int report_records_dir_open(const config_t *cfg, int create,
                                   int *out_fd) {
    if (out_fd) *out_fd = -1;
    if (!cfg || !cfg->storage_enabled || !out_fd) return STORAGE_ERR_INVALID;
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = report_records_dir_open_at(rootfd, create, out_fd);
    close(rootfd);
    return rc;
}

static int report_record_parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s || s[0] == '-' || s[0] == '+') return -1;
    /* Canonical decimal: reject leading zeros such as "01"/"00". */
    if (s[0] == '0' && s[1] != '\0') return -1;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int report_record_parse_i64(const char *s, int64_t *out) {
    if (!s || !*s || s[0] == '-' || s[0] == '+') return -1;
    if (s[0] == '0' && s[1] != '\0') return -1;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' ||
        v > (unsigned long long)INT64_MAX) {
        return -1;
    }
    *out = (int64_t)v;
    return 0;
}

static int report_record_encode(const report_date_record_t *rec, char *buf,
                                size_t bufsz) {
    if (!rec || !buf || bufsz == 0) return -1;
    const char *st = report_record_status_str(rec->status);
    if (!st || !report_valid_dash_date(rec->date) || rec->attempt < 1 ||
        rec->attempt > 1000000 || rec->started_ts < 0 ||
        rec->updated_ts < rec->started_ts || rec->prev_attempt < 0 ||
        rec->prev_attempt > 1000000) {
        return -1;
    }
    if (rec->prev_attempt == 0) {
        if (rec->prev_started_ts != 0 || rec->prev_updated_ts != 0) return -1;
    } else if (rec->prev_started_ts <= 0 ||
               rec->prev_updated_ts < rec->prev_started_ts) {
        return -1;
    }
    if ((rec->status == REPORT_REC_STATUS_FAILED ||
         rec->status == REPORT_REC_STATUS_DELIVERED) &&
        rec->prev_attempt != 0) {
        return -1;
    }
    int n = snprintf(buf, bufsz,
                     "version=%d\n"
                     "date=%s\n"
                     "status=%s\n"
                     "attempt=%d\n"
                     "started_ts=%lld\n"
                     "updated_ts=%lld\n"
                     "token=%llu\n"
                     "prev_attempt=%d\n"
                     "prev_started_ts=%lld\n"
                     "prev_updated_ts=%lld\n",
                     REPORT_RECORD_VERSION, rec->date, st, rec->attempt,
                     (long long)rec->started_ts, (long long)rec->updated_ts,
                     (unsigned long long)rec->token, rec->prev_attempt,
                     (long long)rec->prev_started_ts,
                     (long long)rec->prev_updated_ts);
    if (n < 0 || (size_t)n >= bufsz) return -1;
    return n;
}

/* Strict canonical parser: exact field order, no duplicate/unknown/extra
 * lines, final newline required, embedded NUL rejected, trailing/truncated
 * bytes rejected. */
static int report_record_decode(const char *buf, size_t len,
                                const char *expect_date,
                                report_date_record_t *out) {
    if (!buf || !out || len == 0 || len > REPORT_RECORD_MAX_BYTES) return -1;
    if (memchr(buf, '\0', len) != NULL) return -1;
    if (buf[len - 1] != '\n') return -1;
    char tmp[REPORT_RECORD_MAX_BYTES + 1];
    memcpy(tmp, buf, len);
    tmp[len] = '\0';
    static const char *const keys[10] = {
        "version", "date", "status", "attempt", "started_ts", "updated_ts",
        "token", "prev_attempt", "prev_started_ts", "prev_updated_ts"};
    char vals[10][24];
    memset(vals, 0, sizeof(vals));
    char *p = tmp;
    int line_no = 0;
    while (*p) {
        if (line_no >= 10) return -1;
        char *nl = strchr(p, '\n');
        if (!nl) return -1;
        *nl = '\0';
        size_t ll = (size_t)(nl - p);
        if (ll == 0) return -1;
        char *eq = strchr(p, '=');
        if (!eq || strchr(eq + 1, '=') != NULL) return -1;
        *eq = '\0';
        if (strcmp(p, keys[line_no]) != 0) return -1;
        const char *v = eq + 1;
        size_t vl = (size_t)(nl - v);
        if (vl == 0 || vl >= sizeof(vals[0])) return -1;
        memcpy(vals[line_no], v, vl);
        vals[line_no][vl] = '\0';
        line_no++;
        p = nl + 1;
    }
    if (line_no != 10) return -1;
    uint64_t version = 0;
    if (report_record_parse_u64(vals[0], &version) != 0 ||
        version != REPORT_RECORD_VERSION) {
        return -1;
    }
    report_date_record_t r;
    memset(&r, 0, sizeof(r));
    if (!report_valid_dash_date(vals[1])) return -1;
    memcpy(r.date, vals[1], 10);
    r.date[10] = '\0';
    if (expect_date && strcmp(r.date, expect_date) != 0) return -1;
    r.status = report_record_status_parse(vals[2]);
    if (!r.status) return -1;
    uint64_t attempt = 0;
    if (report_record_parse_u64(vals[3], &attempt) != 0 || attempt < 1 ||
        attempt > 1000000) {
        return -1;
    }
    r.attempt = (int)attempt;
    if (report_record_parse_i64(vals[4], &r.started_ts) != 0 ||
        report_record_parse_i64(vals[5], &r.updated_ts) != 0 ||
        r.updated_ts < r.started_ts) {
        return -1;
    }
    if (report_record_parse_u64(vals[6], &r.token) != 0) return -1;
    uint64_t pattempt = 0;
    if (report_record_parse_u64(vals[7], &pattempt) != 0 ||
        pattempt > 1000000) {
        return -1;
    }
    r.prev_attempt = (int)pattempt;
    if (report_record_parse_i64(vals[8], &r.prev_started_ts) != 0 ||
        report_record_parse_i64(vals[9], &r.prev_updated_ts) != 0) {
        return -1;
    }
    if (r.prev_attempt == 0) {
        if (r.prev_started_ts != 0 || r.prev_updated_ts != 0) return -1;
    } else if (r.prev_started_ts <= 0 ||
               r.prev_updated_ts < r.prev_started_ts) {
        return -1;
    }
    if ((r.status == REPORT_REC_STATUS_FAILED ||
         r.status == REPORT_REC_STATUS_DELIVERED) &&
        r.prev_attempt != 0) {
        return -1;
    }
    *out = r;
    return 0;
}

#ifdef MTRTOOL_TEST_HOOKS
/* Test-only injected record read failure: COUNT > 0 fails the first COUNT
 * reads, COUNT < 0 fails every read (transient vs permanent REPORT_REC_IO). */
static int report_test_record_read_fail(void) {
    const char *c = util_test_env("MTRTOOL_TEST_RECORD_READ_FAIL_COUNT");
    static long used = 0;
    static char last[32];
    if (!c || *c == '\0') {
        used = 0;
        last[0] = '\0';
        return 0;
    }
    if (strcmp(c, last) != 0) {
        snprintf(last, sizeof(last), "%s", c);
        used = 0;
    }
    long limit = strtol(c, NULL, 10);
    if (limit == 0) return 0;
    if (limit > 0 && used >= limit) return 0;
    used++;
    const char *e = util_test_env("MTRTOOL_TEST_RECORD_READ_ERRNO");
    errno = (e && *e) ? atoi(e) : EIO;
    return 1;
}
#endif

#ifdef MTRTOOL_TEST_HOOKS
static int report_test_record_fstat_fail(void) {
    const char *c = util_test_env("MTRTOOL_TEST_RECORD_FSTAT_FAIL_COUNT");
    static long used = 0;
    static char last[32];
    if (!c || *c == '\0') {
        used = 0;
        last[0] = '\0';
        return 0;
    }
    if (strcmp(c, last) != 0) {
        snprintf(last, sizeof(last), "%s", c);
        used = 0;
    }
    long limit = strtol(c, NULL, 10);
    if (limit == 0) return 0;
    if (limit > 0 && used >= limit) return 0;
    used++;
    const char *e = util_test_env("MTRTOOL_TEST_RECORD_FSTAT_ERRNO");
    errno = (e && *e) ? atoi(e) : EIO;
    return 1;
}
#endif

static int report_record_read_at(int dirfd, const char *name,
                                 report_date_record_t *out, int *found) {
    if (found) *found = 0;
    if (dirfd < 0 || !name || !out) return REPORT_REC_IO;
#ifdef MTRTOOL_TEST_HOOKS
    if (report_test_record_read_fail()) return REPORT_REC_IO;
#endif
    int fd = openat(dirfd, name,
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? REPORT_REC_NONE : REPORT_REC_IO;
    struct stat st;
    memset(&st, 0, sizeof(st));
#ifdef MTRTOOL_TEST_HOOKS
    if (report_test_record_fstat_fail()) {
        close(fd);
        return REPORT_REC_IO;
    }
#endif
    /* System-call failures (fstat/read/close) are retryable transient I/O
       errors; only a readable entry that violates the record type/owner/
       mode/size/format invariants is deterministically corrupt. */
    if (fstat(fd, &st) != 0) {
        close(fd);
        return REPORT_REC_IO;
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        st.st_uid != geteuid() || (st.st_mode & (mode_t)0022) != 0 ||
        st.st_size <= 0 || st.st_size > REPORT_RECORD_MAX_BYTES) {
        close(fd);
        return REPORT_REC_CORRUPT;
    }
    char buf[REPORT_RECORD_MAX_BYTES];
    size_t total = 0;
    size_t want = (size_t)st.st_size;
    while (total < want && total < sizeof(buf)) {
        ssize_t r = read(fd, buf + total, sizeof(buf) - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return REPORT_REC_IO;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    char extra;
    ssize_t er;
    do {
        er = read(fd, &extra, 1);
    } while (er < 0 && errno == EINTR);
    int er_saved = errno;
    int close_rc = close(fd);
    if (er < 0) {
        errno = er_saved;
        return REPORT_REC_IO;
    }
    if (close_rc != 0) return REPORT_REC_IO;
    if (er > 0 || total != want) return REPORT_REC_CORRUPT;
    if (report_record_decode(buf, total, name, out) != 0)
        return REPORT_REC_CORRUPT;
    if (found) *found = 1;
    return REPORT_REC_OK;
}

int report_record_load_at(const config_t *cfg, int rootfd, const char *date,
                          report_date_record_t *out, int *found) {
    if (found) *found = 0;
    if (!cfg || !date || !report_valid_dash_date(date))
        return REPORT_REC_CORRUPT;
    if (!cfg->storage_enabled || rootfd < 0) return REPORT_REC_IO;
    int dfd = -1;
    int rc = report_records_dir_open_at(rootfd, 0, &dfd);
    if (rc == STORAGE_ERR_CORRUPT) return REPORT_REC_CORRUPT;
    if (rc != STORAGE_OK) return REPORT_REC_IO;
    if (dfd < 0) return REPORT_REC_NONE;
    int r = report_record_read_at(dfd, date, out, found);
    close(dfd);
    return r;
}

int report_record_load(const config_t *cfg, const char *date,
                       report_date_record_t *out, int *found) {
    if (found) *found = 0;
    if (!cfg || !date || !report_valid_dash_date(date))
        return REPORT_REC_CORRUPT;
    if (!cfg->storage_enabled) return REPORT_REC_IO;
    int rootfd = storage_open_root(cfg->storage_dir);
    if (rootfd < 0)
        return errno == ENOENT ? REPORT_REC_NONE : REPORT_REC_IO;
    int r = report_record_load_at(cfg, rootfd, date, out, found);
    close(rootfd);
    return r;
}

/* Strict date-record write: full-byte write + fsync(file) + close + renameat
 * + fsync(directory), with no ignored fsync error codes. rootfd >= 0 pins
 * every lookup/fsync/rename to that validated storage root; rootfd < 0
 * resolves the path through storage_open_root(). */
static int report_record_write_impl(const config_t *cfg, int rootfd,
                                    const report_date_record_t *rec,
                                    char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    if (!cfg || !rec) return STORAGE_ERR_INVALID;
    char content[REPORT_RECORD_MAX_BYTES];
    int n = report_record_encode(rec, content, sizeof(content));
    if (n <= 0) {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "record invalid");
        return STORAGE_ERR_INVALID;
    }
    int dfd = -1;
    int open_rc;
    if (rootfd >= 0 &&
        report_pinned_root_fsync_check(cfg->storage_dir, errbuf,
                                       errbuf_sz) != 0) {
        return STORAGE_ERR_IO;
    }
    if (rootfd >= 0) {
        open_rc = report_records_dir_open_at(rootfd, 1, &dfd);
    } else {
        open_rc = report_records_dir_open(cfg, 1, &dfd);
    }
    if (open_rc != STORAGE_OK || dfd < 0) {
        int saved = errno;
        if (saved == 0) saved = EIO;
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state directory open failed: %s",
                     strerror(saved));
        }
        return STORAGE_ERR_IO;
    }
    char tmp[96];
    int tfd = -1;
    for (int i = 0; i < 16; i++) {
        snprintf(tmp, sizeof(tmp), ".tmp-%s-%d-%d", rec->date, (int)getpid(),
                 i);
        tfd = openat(dfd, tmp,
                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                     0600);
        if (tfd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (tfd < 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state temp create failed: %s",
                     strerror(errno));
        }
        close(dfd);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    if (report_state_write_all_fd(tfd, content, (size_t)n) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state write failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && fsync(tfd) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state file fsync failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (close(tfd) != 0 && rc == STORAGE_OK) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state close failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && renameat(dfd, tmp, dfd, rec->date) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state rename failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) (void)unlinkat(dfd, tmp, 0);
    if (rc == STORAGE_OK) {
#ifdef MTRTOOL_TEST_HOOKS
        const char *fdms =
            util_test_env("MTRTOOL_TEST_RECORD_DIR_FSYNC_DELAY_MS");
        if (fdms && *fdms) {
            long ms = strtol(fdms, NULL, 10);
            if (ms < 0) ms = 0;
            if (ms > 30000) ms = 30000;
            if (ms > 0) usleep((useconds_t)ms * 1000u);
        }
#endif
        const char *fe = util_test_env("MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO");
        int ferc = 0;
        if (fe && *fe) {
            errno = atoi(fe);
            ferc = -1;
        } else {
            ferc = fsync(dfd);
        }
        if (ferc != 0) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz,
                         "state directory fsync failed: %s",
                         strerror(errno));
            }
            rc = STORAGE_ERR_IO;
        }
    }
    close(dfd);
    return rc;
}

int report_record_write(const config_t *cfg,
                        const report_date_record_t *rec, char *errbuf,
                        size_t errbuf_sz) {
    return report_record_write_impl(cfg, -1, rec, errbuf, errbuf_sz);
}

int report_record_write_at(const config_t *cfg, int rootfd,
                           const report_date_record_t *rec, char *errbuf,
                           size_t errbuf_sz) {
    return report_record_write_impl(cfg, rootfd, rec, errbuf, errbuf_sz);
}

static int report_record_remove_impl(const config_t *cfg, int rootfd,
                                     const char *date, char *errbuf,
                                     size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    if (!cfg || !date || !report_valid_dash_date(date))
        return STORAGE_ERR_INVALID;
    int dfd = -1;
    int open_rc = rootfd >= 0
                      ? report_records_dir_open_at(rootfd, 0, &dfd)
                      : report_records_dir_open(cfg, 0, &dfd);
    if (open_rc != STORAGE_OK)
        return STORAGE_ERR_IO;
    if (dfd < 0) return STORAGE_OK;
    int rc = STORAGE_OK;
    if (unlinkat(dfd, date, 0) != 0 && errno != ENOENT) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state remove failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK && fsync(dfd) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "state directory fsync failed: %s",
                     strerror(errno));
        }
        rc = STORAGE_ERR_IO;
    }
    close(dfd);
    return rc;
}

static int report_record_remove(const config_t *cfg, const char *date,
                                char *errbuf, size_t errbuf_sz) {
    return report_record_remove_impl(cfg, -1, date, errbuf, errbuf_sz);
}

static void report_corrupt_append(char *dst, size_t dstsz, const char *name) {
    if (!dst || dstsz == 0 || !name || !name[0]) return;
    char clean[80];
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name;
         *p && o + 1 < sizeof(clean); p++) {
        clean[o++] = (*p < 0x20 || *p == 0x7f) ? '?' : (char)*p;
    }
    clean[o] = '\0';
    size_t cur = strlen(dst);
    size_t need = strlen(clean) + (cur ? 2 : 0);
    if (cur + need + 1 > dstsz) return;
    if (cur) {
        dst[cur++] = ',';
        dst[cur++] = ' ';
        dst[cur] = '\0';
    }
    memcpy(dst + cur, clean, strlen(clean) + 1);
}

/* Scan all date records: capture today's record, maximum delivered date,
 * detect any corrupt/unreadable/unknown entries conservatively, and record
 * the actual failing entry names (not the caller's today filename). */
static int report_record_scan_at(const config_t *cfg, int rootfd,
                                 const char *today,
                                 report_date_record_t *today_rec,
                                 int *today_found,
                                 char max_delivered[16], int *any_corrupt,
                                 char *corrupt_entry, size_t corrupt_entry_sz,
                                 int *io_error) {
    if (today_found) *today_found = 0;
    if (max_delivered) max_delivered[0] = '\0';
    if (any_corrupt) *any_corrupt = 0;
    if (corrupt_entry && corrupt_entry_sz) corrupt_entry[0] = '\0';
    if (io_error) *io_error = 0;
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    int dfd = -1;
    int open_rc = rootfd >= 0 ? report_records_dir_open_at(rootfd, 0, &dfd)
                              : report_records_dir_open(cfg, 0, &dfd);
    if (open_rc == STORAGE_ERR_CORRUPT) {
        if (any_corrupt) *any_corrupt = 1;
        if (corrupt_entry) {
            report_corrupt_append(corrupt_entry, corrupt_entry_sz,
                                  REPORT_RECORDS_DIR);
        }
        return STORAGE_OK;
    }
    if (open_rc != STORAGE_OK) {
        if (io_error) *io_error = 1;
        return STORAGE_ERR_IO;
    }
    if (dfd < 0) return STORAGE_OK;
    int dupfd = dup(dfd);
    if (dupfd < 0) {
        close(dfd);
        if (io_error) *io_error = 1;
        return STORAGE_ERR_IO;
    }
    DIR *dir = fdopendir(dupfd);
    if (!dir) {
        close(dupfd);
        close(dfd);
        if (io_error) *io_error = 1;
        return STORAGE_ERR_IO;
    }
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) {
            if (errno != 0 && io_error) *io_error = 1;
            break;
        }
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (strncmp(name, ".tmp-", 5) == 0) continue;
        if (strlen(name) != 10 || !report_valid_dash_date(name)) {
            if (any_corrupt) *any_corrupt = 1;
            if (corrupt_entry) {
                report_corrupt_append(corrupt_entry, corrupt_entry_sz, name);
            }
            continue;
        }
        report_date_record_t rec;
        int found = 0;
        int r = report_record_read_at(dfd, name, &rec, &found);
        if (r == REPORT_REC_IO) {
            /* Transient/permanent system-call read error: never classify the
               entry as deterministically corrupt; the caller retries within
               its bounded budget and otherwise fails conservatively. */
            if (io_error) *io_error = 1;
            continue;
        }
        if (r != REPORT_REC_OK || !found) {
            if (any_corrupt) *any_corrupt = 1;
            if (corrupt_entry) {
                report_corrupt_append(corrupt_entry, corrupt_entry_sz, name);
            }
            continue;
        }
        if (today_rec && today && strcmp(name, today) == 0) {
            *today_rec = rec;
            if (today_found) *today_found = 1;
        }
        if (rec.status == REPORT_REC_STATUS_DELIVERED && max_delivered &&
            (max_delivered[0] == '\0' ||
             strcmp(rec.date, max_delivered) > 0)) {
            snprintf(max_delivered, 16, "%s", rec.date);
        }
    }
    closedir(dir);
    close(dfd);
    return STORAGE_OK;
}

static int report_record_restore_cancelled_intent_impl(const config_t *cfg,
                                                       int rootfd,
                                                       const char *date,
                                                       uint64_t token,
                                                       char *errbuf,
                                                       size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    report_date_record_t rec;
    int found = 0;
    int r = rootfd >= 0 ? report_record_load_at(cfg, rootfd, date, &rec, &found)
                        : report_record_load(cfg, date, &rec, &found);
    if (r == REPORT_REC_NONE || (r == REPORT_REC_OK && !found)) {
        return STORAGE_OK;
    }
    if (r != REPORT_REC_OK) return STORAGE_ERR_IO;
    if (rec.status != REPORT_REC_STATUS_INTENT || rec.token != token) {
        return STORAGE_OK; /* unexpected/pre-existing record: leave intact */
    }
    if (rec.prev_attempt > 0) {
        report_date_record_t prev;
        memset(&prev, 0, sizeof(prev));
        snprintf(prev.date, sizeof(prev.date), "%s", rec.date);
        prev.status = REPORT_REC_STATUS_FAILED;
        prev.attempt = rec.prev_attempt;
        prev.started_ts = rec.prev_started_ts;
        prev.updated_ts = rec.prev_updated_ts;
        prev.token = rec.token;
        return rootfd >= 0
                   ? report_record_write_at(cfg, rootfd, &prev, errbuf,
                                            errbuf_sz)
                   : report_record_write(cfg, &prev, errbuf, errbuf_sz);
    }
    return rootfd >= 0
               ? report_record_remove_impl(cfg, rootfd, date, errbuf,
                                           errbuf_sz)
               : report_record_remove(cfg, date, errbuf, errbuf_sz);
}

int report_record_restore_cancelled_intent(const config_t *cfg,
                                           const char *date, uint64_t token,
                                           char *errbuf, size_t errbuf_sz) {
    return report_record_restore_cancelled_intent_impl(cfg, -1, date, token,
                                                       errbuf, errbuf_sz);
}

int report_record_restore_cancelled_intent_at(const config_t *cfg, int rootfd,
                                              const char *date, uint64_t token,
                                              char *errbuf, size_t errbuf_sz) {
    return report_record_restore_cancelled_intent_impl(
        cfg, rootfd, date, token, errbuf, errbuf_sz);
}

/* Transition a date to failed, conservatively merging with any existing
 * stronger record. A delivered/unknown record is never downgraded; a newer
 * attempt is never overwritten; when protect_intent is set an existing intent
 * record is preserved too (a prep worker may have persisted it before dying
 * without returning a usable header). *out_applied is set to 1 only when a
 * failed record was actually written. */
static int report_record_transition_failed_impl(
    const config_t *cfg, int rootfd, const char *date, int attempt,
    int64_t started_ts, int64_t updated_ts, uint64_t token,
    int protect_intent, int *out_applied, char *errbuf, size_t errbuf_sz) {
    if (out_applied) *out_applied = 0;
    if (updated_ts < started_ts) updated_ts = started_ts;
    report_date_record_t cur;
    int found = 0;
    int lr = rootfd >= 0 ? report_record_load_at(cfg, rootfd, date, &cur, &found)
                         : report_record_load(cfg, date, &cur, &found);
    if (lr == REPORT_REC_CORRUPT) {
        /* Existing evidence is deterministically corrupt: preserve it
           untouched and signal a conservative non-retryable terminal so
           callers never report persistence as complete. */
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz,
                     "existing report state record is corrupt");
        }
        return STORAGE_ERR_CORRUPT;
    }
    if (lr == REPORT_REC_IO) {
        /* Transient read error: retryable, never acknowledged as success. */
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "report state record read failed");
        }
        return STORAGE_ERR_IO;
    }
    if (lr == REPORT_REC_OK && found) {
        if (cur.status == REPORT_REC_STATUS_DELIVERED ||
            cur.status == REPORT_REC_STATUS_UNKNOWN ||
            (protect_intent && cur.status == REPORT_REC_STATUS_INTENT)) {
            return STORAGE_OK;
        }
        if (cur.attempt > attempt ||
            (cur.attempt == attempt && cur.updated_ts > updated_ts)) {
            return STORAGE_OK;
        }
    }
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_FAILED;
    rec.attempt = attempt > 0 ? attempt : 1;
    rec.started_ts = started_ts >= 0 ? started_ts : updated_ts;
    rec.updated_ts = updated_ts;
    rec.token = token;
    int wrc = rootfd >= 0
                  ? report_record_write_at(cfg, rootfd, &rec, errbuf,
                                           errbuf_sz)
                  : report_record_write(cfg, &rec, errbuf, errbuf_sz);
    if (wrc == STORAGE_OK && out_applied) *out_applied = 1;
    return wrc;
}

int report_record_transition_failed(const config_t *cfg, const char *date,
                                    int attempt, int64_t started_ts,
                                    int64_t updated_ts, uint64_t token,
                                    int protect_intent, int *out_applied,
                                    char *errbuf, size_t errbuf_sz) {
    return report_record_transition_failed_impl(
        cfg, -1, date, attempt, started_ts, updated_ts, token, protect_intent,
        out_applied, errbuf, errbuf_sz);
}

int report_record_transition_failed_at(const config_t *cfg, int rootfd,
                                       const char *date, int attempt,
                                       int64_t started_ts,
                                       int64_t updated_ts, uint64_t token,
                                       int protect_intent, int *out_applied,
                                       char *errbuf, size_t errbuf_sz) {
    return report_record_transition_failed_impl(
        cfg, rootfd, date, attempt, started_ts, updated_ts, token,
        protect_intent, out_applied, errbuf, errbuf_sz);
}

static int report_record_transition_delivered_impl(
    const config_t *cfg, int rootfd, const char *date, int attempt,
    int64_t started_ts, int64_t updated_ts, uint64_t token, char *errbuf,
    size_t errbuf_sz) {
    if (updated_ts < started_ts) updated_ts = started_ts;
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_DELIVERED;
    rec.attempt = attempt > 0 ? attempt : 1;
    rec.started_ts = started_ts >= 0 ? started_ts : updated_ts;
    rec.updated_ts = updated_ts;
    rec.token = token;
    return rootfd >= 0
               ? report_record_write_at(cfg, rootfd, &rec, errbuf, errbuf_sz)
               : report_record_write(cfg, &rec, errbuf, errbuf_sz);
}

int report_record_transition_delivered(const config_t *cfg,
                                       const char *date, int attempt,
                                       int64_t started_ts,
                                       int64_t updated_ts, uint64_t token,
                                       char *errbuf, size_t errbuf_sz) {
    return report_record_transition_delivered_impl(
        cfg, -1, date, attempt, started_ts, updated_ts, token, errbuf,
        errbuf_sz);
}

int report_record_transition_delivered_at(const config_t *cfg, int rootfd,
                                          const char *date, int attempt,
                                          int64_t started_ts,
                                          int64_t updated_ts, uint64_t token,
                                          char *errbuf, size_t errbuf_sz) {
    return report_record_transition_delivered_impl(
        cfg, rootfd, date, attempt, started_ts, updated_ts, token, errbuf,
        errbuf_sz);
}

/* Ambiguous/cancelled in-flight send: preserve durable intent/unknown, never
 * downgrade to failed or delete. */
static int report_record_transition_unknown_impl(const config_t *cfg,
                                                 int rootfd, const char *date,
                                                 int attempt,
                                                 int64_t started_ts,
                                                 int64_t updated_ts,
                                                 uint64_t token, char *errbuf,
                                                 size_t errbuf_sz) {
    if (updated_ts < started_ts) updated_ts = started_ts;
    report_date_record_t cur;
    int found = 0;
    int r = rootfd >= 0 ? report_record_load_at(cfg, rootfd, date, &cur, &found)
                        : report_record_load(cfg, date, &cur, &found);
    if (r == REPORT_REC_CORRUPT) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz,
                     "existing report state record is corrupt");
        }
        return STORAGE_ERR_CORRUPT;
    }
    if (r == REPORT_REC_IO) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "report state record read failed");
        }
        return STORAGE_ERR_IO;
    }
    if (r == REPORT_REC_OK && found) {
        if (cur.status == REPORT_REC_STATUS_DELIVERED ||
            cur.status == REPORT_REC_STATUS_FAILED) {
            return STORAGE_OK; /* a definite transition already won */
        }
        cur.status = REPORT_REC_STATUS_UNKNOWN;
        if (updated_ts > cur.updated_ts) cur.updated_ts = updated_ts;
        return rootfd >= 0
                   ? report_record_write_at(cfg, rootfd, &cur, errbuf,
                                            errbuf_sz)
                   : report_record_write(cfg, &cur, errbuf, errbuf_sz);
    }
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_UNKNOWN;
    rec.attempt = attempt > 0 ? attempt : 1;
    rec.started_ts = started_ts >= 0 ? started_ts : updated_ts;
    rec.updated_ts = updated_ts;
    rec.token = token;
    return rootfd >= 0
               ? report_record_write_at(cfg, rootfd, &rec, errbuf, errbuf_sz)
               : report_record_write(cfg, &rec, errbuf, errbuf_sz);
}

int report_record_transition_unknown(const config_t *cfg, const char *date,
                                     int attempt, int64_t started_ts,
                                     int64_t updated_ts, uint64_t token,
                                     char *errbuf, size_t errbuf_sz) {
    return report_record_transition_unknown_impl(
        cfg, -1, date, attempt, started_ts, updated_ts, token, errbuf,
        errbuf_sz);
}

int report_record_transition_unknown_at(const config_t *cfg, int rootfd,
                                        const char *date, int attempt,
                                        int64_t started_ts,
                                        int64_t updated_ts, uint64_t token,
                                        char *errbuf, size_t errbuf_sz) {
    return report_record_transition_unknown_impl(
        cfg, rootfd, date, attempt, started_ts, updated_ts, token, errbuf,
        errbuf_sz);
}

typedef struct {
    char best[16];
} report_sent_scan_t;

static int report_sent_scan_cb(const char *line, void *user) {
    report_sent_scan_t *sc = (report_sent_scan_t *)user;
    if (!line) return 0;
    char dash[16];
    if (!report_parse_sent_line(line, dash)) return 0;
    if (strcmp(dash, sc->best) > 0) {
        snprintf(sc->best, sizeof(sc->best), "%s", dash);
    }
    return 0;
}

int report_save_state_checked(const config_t *cfg, i18n_lang_t lang,
                                     int64_t now_epoch,
                                     const storage_state_t *state,
                                     char *detail, size_t detail_sz);

/*
 * Reconcile delivery proof (receipt file + report_sent events) into state
 * under report.lock. Sets state->last_report_date to the newest proven sent
 * date and attempts to persist it; a failed save is reported through
 * *out_save_failed but the in-memory watermark is still updated so the
 * caller never resends a delivered report.
 */
void report_reconcile_locked_at(const config_t *cfg, int rootfd,
                                i18n_lang_t lang, storage_state_t *state,
                                int64_t now_epoch, int *out_save_failed,
                                char *detail, size_t detail_sz,
                                int *out_incomplete,
                                char out_receipt_date[16],
                                char out_event_best[16]) {
    if (out_save_failed) *out_save_failed = 0;
    if (out_incomplete) *out_incomplete = 0;
    if (out_receipt_date) out_receipt_date[0] = '\0';
    if (out_event_best) out_event_best[0] = '\0';
    if (detail && detail_sz) detail[0] = '\0';
    if (!cfg || !state) return;
    report_sent_scan_t sc;
    memset(&sc, 0, sizeof(sc));
    report_sent_scan_t evsc;
    memset(&evsc, 0, sizeof(evsc));
    int incomplete = 0;
    int rr = report_receipt_read_date_at(cfg, rootfd, sc.best);
    if (rr > 0 && out_receipt_date) {
        snprintf(out_receipt_date, 16, "%s", sc.best);
    }
    if (rr < 0) {
        incomplete = 1;
        if (cfg->storage_enabled) {
            report_state_save_error_event(cfg, lang, now_epoch,
                                          "receipt read: failed");
        }
    }
    if (cfg->storage_enabled) {
        int scan_days = cfg->event_retention_days > 0
                            ? cfg->event_retention_days
                            : 30;
        if (scan_days > 366) scan_days = 366;
        int64_t start = now_epoch - (int64_t)scan_days * 86400;
        if (start < 0) start = 0;
        storage_read_stats_t est;
        storage_read_stats_reset(&est);
        int erc = rootfd >= 0
                      ? storage_read_event_lines_at(
                            rootfd, cfg->storage_dir, start,
                            now_epoch + 86400, report_sent_scan_cb, &evsc,
                            &est)
                      : storage_read_event_lines(
                            cfg->storage_dir, start, now_epoch + 86400,
                            report_sent_scan_cb, &evsc, &est);
        if (erc != STORAGE_OK) {
            incomplete = 1;
            report_state_save_error_event(cfg, lang, now_epoch,
                                          "event log scan incomplete");
        }
        if (out_event_best) {
            snprintf(out_event_best, 16, "%s", evsc.best);
        }
        if (evsc.best[0] != '\0' &&
            (sc.best[0] == '\0' || strcmp(evsc.best, sc.best) > 0)) {
            snprintf(sc.best, sizeof(sc.best), "%s", evsc.best);
        }
    }
    if (out_incomplete) *out_incomplete = incomplete;
    if (sc.best[0] == '\0') return;
    if (state->last_report_date[0] != '\0' &&
        strcmp(sc.best, state->last_report_date) <= 0) {
        return;
    }
    snprintf(state->last_report_date, sizeof(state->last_report_date), "%s",
             sc.best);
    if (state->pending_report_date[0] != '\0' &&
        strcmp(state->pending_report_date, sc.best) <= 0) {
        state->pending_report_date[0] = '\0';
        state->report_fail_count = 0;
        state->report_last_attempt_epoch = 0;
    }
    char det[64];
    int src = rootfd >= 0
                  ? report_save_state_checked_at(cfg, rootfd, lang, now_epoch,
                                                 state, det, sizeof(det))
                  : report_save_state_checked(cfg, lang, now_epoch, state,
                                              det, sizeof(det));
    if (src != STORAGE_OK) {
        if (out_save_failed) *out_save_failed = 1;
        if (detail && detail_sz) snprintf(detail, detail_sz, "%s", det);
    }
}

void report_reconcile_locked(const config_t *cfg, i18n_lang_t lang,
                             storage_state_t *state, int64_t now_epoch,
                             int *out_save_failed, char *detail,
                             size_t detail_sz, int *out_incomplete,
                             char out_receipt_date[16],
                             char out_event_best[16]) {
    report_reconcile_locked_at(cfg, -1, lang, state, now_epoch,
                               out_save_failed, detail, detail_sz,
                               out_incomplete, out_receipt_date,
                               out_event_best);
}

static void report_state_mark_sent(storage_state_t *state,
                                   const char *today_date) {
    /* Never move the sent-date watermark backwards. */
    if (state->last_report_date[0] == '\0' ||
        strcmp(today_date, state->last_report_date) > 0) {
        snprintf(state->last_report_date, sizeof(state->last_report_date),
                 "%s", today_date);
    }
    state->pending_report_date[0] = '\0';
    state->report_fail_count = 0;
    state->report_last_attempt_epoch = 0;
}

/* Sync legacy state cache from an authoritative per-date failed record. */
void report_state_set_failed_exact(storage_state_t *state,
                                          const char *date, int attempt,
                                          int64_t failed_ts) {
    if (strcmp(state->pending_report_date, date) != 0) {
        state->report_fail_count = 0;
    }
    snprintf(state->pending_report_date, sizeof(state->pending_report_date),
             "%s", date);
    state->report_fail_count = attempt > 0 ? attempt : 1;
    state->report_last_attempt_epoch = failed_ts;
    if (state->last_report_date[0] != '\0' &&
        strcmp(state->pending_report_date, state->last_report_date) <= 0) {
        state->pending_report_date[0] = '\0';
        state->report_fail_count = 0;
        state->report_last_attempt_epoch = 0;
    }
}

/* Save state and record an explicit storage_error event on failure. */
int report_save_state_checked_at(const config_t *cfg, int rootfd,
                                 i18n_lang_t lang, int64_t now_epoch,
                                 const storage_state_t *state, char *detail,
                                 size_t detail_sz) {
    int rc = rootfd >= 0 ? storage_state_save_at(rootfd, state)
                         : storage_state_save(cfg->storage_dir, state);
    if (rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "%s", storage_strerror(rc));
        report_state_save_error_event(cfg, lang, now_epoch, detail);
    }
    return rc;
}

int report_save_state_checked(const config_t *cfg, i18n_lang_t lang,
                                     int64_t now_epoch,
                                     const storage_state_t *state,
                                     char *detail, size_t detail_sz) {
    return report_save_state_checked_at(cfg, -1, lang, now_epoch, state,
                                        detail, detail_sz);
}

/* Test-only signal: confirms finalize reached the point after receipt/state
 * were persisted (success) or before the failure event append. */
void report_finalize_test_barrier(void) {
    const char *dir = util_test_env("MTRTOOL_TEST_FINALIZE_BARRIER");
    if (!dir || dir[0] == '\0') return;
    char path[STORAGE_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/ready", dir);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) close(fd);
}

/* Append the report_sent event (last, after durable receipt/state proof). */
int report_delivery_event(const config_t *cfg, i18n_lang_t lang,
                                 int64_t now_epoch, const char *today_date,
                                 char *detail, size_t detail_sz) {
    if (!cfg->storage_enabled) return STORAGE_OK;
    storage_event_extra_t evx;
    memset(&evx, 0, sizeof(evx));
    evx.has_report_date = 1;
    evx.report_date = today_date;
    int ev_rc = report_event_submit_raw(
        cfg, lang, now_epoch, "report_sent", "info",
        i18n_get_for(lang, "event.report_sent"), &evx);
    if (ev_rc != STORAGE_OK && detail && detail_sz) {
        snprintf(detail, detail_sz, "report_sent event: %s",
                 storage_strerror(ev_rc));
    }
    return ev_rc;
}

static void report_decision_save_state_at(const config_t *cfg, int rootfd,
                                          storage_state_t *state,
                                          report_record_decision_t *d) {
    int rc = rootfd >= 0 ? storage_state_save_at(rootfd, state)
                         : storage_state_save(cfg->storage_dir, state);
    if (rc != STORAGE_OK && !d->state_save_failed) {
        d->state_save_failed = 1;
        snprintf(d->state_error, sizeof(d->state_error), "%s",
                 storage_strerror(rc));
    }
}

/* Legacy pre-date-keyed storage (<dir>/report.pending, written by version
 * a5e9326). Old daemons recorded status=attempt before contacting Feishu, so
 * a leftover attempt/delivered marker can represent a delivery that may have
 * succeeded. On upgrade, migrate uncertain legacy attempts to a date-keyed
 * unknown record (conservative refusal with manual operator handling),
 * failed markers to a failed record (preserving backoff/cap), and delivered
 * markers to delivered proof. */
#define REPORT_LEGACY_PENDING_NAME "report.pending"

typedef struct {
    char date[16];
    int attempt;
    int64_t attempt_ts;
    int status; /* REPORT_REC_* status value */
} report_legacy_pending_t;

/* 1 valid, 0 absent, -1 unreadable/malformed. */
static int report_legacy_pending_read(const config_t *cfg, int rootfd,
                                      report_legacy_pending_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!cfg || !cfg->storage_enabled || !out) return 0;
    char buf[1024];
    int r = storage_read_file_root(rootfd, cfg->storage_dir, NULL,
                                   REPORT_LEGACY_PENDING_NAME, buf,
                                   sizeof(buf));
    if (r == 0) return 0;
    if (r < 0) return -1;
    char date[16] = "", status[16] = "";
    int attempt = 0;
    int64_t ats = -1;
    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        size_t ll = strlen(line);
        while (ll > 0 && line[ll - 1] == '\r') line[--ll] = '\0';
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            const char *key = line;
            const char *val = eq + 1;
            if (strcmp(key, "date") == 0) {
                snprintf(date, sizeof(date), "%s", val);
            } else if (strcmp(key, "status") == 0) {
                snprintf(status, sizeof(status), "%s", val);
            } else if (strcmp(key, "attempt") == 0) {
                char *end = NULL;
                errno = 0;
                long v = strtol(val, &end, 10);
                if (errno == 0 && end != val && *end == '\0' && v >= 1 &&
                    v <= 1000000) {
                    attempt = (int)v;
                }
            } else if (strcmp(key, "attempt_ts") == 0) {
                char *end = NULL;
                errno = 0;
                long long v = strtoll(val, &end, 10);
                if (errno == 0 && end != val && *end == '\0' && v >= 0) {
                    ats = (int64_t)v;
                }
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
    if (!report_valid_dash_date(date) || attempt < 1 || ats < 0) return -1;
    int st = 0;
    if (strcmp(status, "attempt") == 0) {
        st = REPORT_REC_STATUS_UNKNOWN;
    } else if (strcmp(status, "failed") == 0) {
        st = REPORT_REC_STATUS_FAILED;
    } else if (strcmp(status, "delivered") == 0) {
        st = REPORT_REC_STATUS_DELIVERED;
    } else {
        return -1;
    }
    snprintf(out->date, sizeof(out->date), "%s", date);
    out->attempt = attempt;
    out->attempt_ts = ats;
    out->status = st;
    return 1;
}

static uint64_t report_legacy_pending_token(int attempt, int64_t ts) {
    uint64_t v = ((uint64_t)(uint32_t)attempt << 32) ^
                 (uint64_t)(ts < 0 ? 0 : ts) ^ 0x9e3779b97f4a7c15ULL;
    return v ? v : 1;
}

static int report_legacy_pending_clear(const config_t *cfg, int rootfd_in) {
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    int rootfd = rootfd_in;
    int own = 0;
    if (rootfd < 0) {
        rootfd = storage_open_root(cfg->storage_dir);
        if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
        own = 1;
    }
    int rc = STORAGE_OK;
    if (unlinkat(rootfd, REPORT_LEGACY_PENDING_NAME, 0) != 0 &&
        errno != ENOENT) {
        rc = STORAGE_ERR_IO;
    } else if (fsync(rootfd) != 0 && errno != EINVAL && errno != EROFS) {
        rc = STORAGE_ERR_IO;
    }
    if (own) close(rootfd);
    return rc;
}

/* Backfill a delivered date record for a legacy proof date when the
 * date-keyed record is absent (REPORT_REC_NONE or OK/!found). Existing
 * records (including corrupt ones) are left untouched. */
static void report_legacy_backfill_date_at(const config_t *cfg, int rootfd,
                                           const char *date,
                                           int64_t now_epoch) {
    if (!cfg || !cfg->storage_enabled || !date ||
        !report_valid_dash_date(date) || now_epoch < 0) {
        return;
    }
    report_date_record_t cur;
    int found = 0;
    int r = rootfd >= 0
                ? report_record_load_at(cfg, rootfd, date, &cur, &found)
                : report_record_load(cfg, date, &cur, &found);
    if (!(r == REPORT_REC_NONE || (r == REPORT_REC_OK && !found))) return;
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", date);
    rec.status = REPORT_REC_STATUS_DELIVERED;
    rec.attempt = 1;
    rec.started_ts = now_epoch;
    rec.updated_ts = now_epoch;
    rec.token = 0;
    char pe[64];
    if (rootfd >= 0) {
        (void)report_record_write_at(cfg, rootfd, &rec, pe, sizeof(pe));
    } else {
        (void)report_record_write(cfg, &rec, pe, sizeof(pe));
    }
}

void report_legacy_backfill_proofs_at(const config_t *cfg, int rootfd,
                                      const storage_state_t *state,
                                      const char *receipt_date,
                                      const char *event_best_date,
                                      int64_t now_epoch) {
    if (!cfg || !cfg->storage_enabled) return;
    if (state && state->last_report_date[0] != '\0') {
        report_legacy_backfill_date_at(cfg, rootfd, state->last_report_date,
                                       now_epoch);
    }
    if (receipt_date && receipt_date[0] != '\0') {
        report_legacy_backfill_date_at(cfg, rootfd, receipt_date, now_epoch);
    }
    if (event_best_date && event_best_date[0] != '\0') {
        report_legacy_backfill_date_at(cfg, rootfd, event_best_date,
                                       now_epoch);
    }
}

void report_legacy_backfill_proofs(const config_t *cfg,
                                   const storage_state_t *state,
                                   const char *receipt_date,
                                   const char *event_best_date,
                                   int64_t now_epoch) {
    report_legacy_backfill_proofs_at(cfg, -1, state, receipt_date,
                                     event_best_date, now_epoch);
}

/* Migrate <dir>/report.pending into report-state before the scan/decision.
 * Returns 1 when the caller must conservatively refuse sending this run
 * (migration write failed), 0 otherwise. Sets *dirty if legacy state was
 * already superseded and the pending marker was cleared. */
static int report_legacy_pending_migrate(const config_t *cfg, int rootfd,
                                         int64_t now_epoch,
                                         storage_state_t *state,
                                         report_record_decision_t *d) {
    report_legacy_pending_t lp;
    int lpr = report_legacy_pending_read(cfg, rootfd, &lp);
    if (lpr == 0) return 0;
    char today[16];
    report_state_format_today_date(now_epoch, today);
    int proven_today =
        state && state->last_report_date[0] != '\0' && today[0] != '\0' &&
        strcmp(state->last_report_date, today) >= 0;
    if (lpr < 0) {
        if (proven_today) {
            (void)report_legacy_pending_clear(cfg, rootfd);
            return 0;
        }
        /* Malformed legacy marker: conservatively block today as unknown. */
        report_date_record_t cur;
        int found = 0;
        int lr = report_record_load_at(cfg, rootfd, today, &cur, &found);
        if (lr == REPORT_REC_OK && found) {
            if (cur.status == REPORT_REC_STATUS_DELIVERED ||
                cur.status == REPORT_REC_STATUS_UNKNOWN ||
                cur.status == REPORT_REC_STATUS_INTENT) {
                (void)report_legacy_pending_clear(cfg, rootfd);
                return 0;
            }
        } else if (lr == REPORT_REC_CORRUPT) {
            d->corrupt = 1;
            snprintf(d->corrupt_entry, sizeof(d->corrupt_entry),
                     "report.pending");
            return 1;
        } else if (lr == REPORT_REC_IO) {
            d->state_io = 1;
            snprintf(d->record_date, sizeof(d->record_date), "%s", today);
            return 1;
        }
        report_date_record_t rec;
        memset(&rec, 0, sizeof(rec));
        snprintf(rec.date, sizeof(rec.date), "%s", today);
        rec.status = REPORT_REC_STATUS_UNKNOWN;
        rec.attempt = 1;
        rec.started_ts = now_epoch;
        rec.updated_ts = now_epoch;
        rec.token = report_legacy_pending_token(1, now_epoch);
        char pe[CONFIG_STR_MAX];
        pe[0] = '\0';
        if (report_record_write_at(cfg, rootfd, &rec, pe, sizeof(pe)) !=
            STORAGE_OK) {
            d->state_io = 1;
            snprintf(d->record_date, sizeof(d->record_date), "%s", today);
            return 1;
        }
        (void)report_legacy_pending_clear(cfg, rootfd);
        return 0;
    }
    if (state && state->last_report_date[0] != '\0' &&
        strcmp(lp.date, state->last_report_date) <= 0) {
        /* Delivery watermark covers the legacy marker's date. */
        (void)report_legacy_pending_clear(cfg, rootfd);
        return 0;
    }
    report_date_record_t cur;
    int found = 0;
    int lr = report_record_load_at(cfg, rootfd, lp.date, &cur, &found);
    if (lr == REPORT_REC_CORRUPT) {
        d->corrupt = 1;
        snprintf(d->corrupt_entry, sizeof(d->corrupt_entry), "%s", lp.date);
        return 1;
    }
    if (lr == REPORT_REC_IO) {
        d->state_io = 1;
        snprintf(d->record_date, sizeof(d->record_date), "%s", lp.date);
        return 1;
    }
    int have = (lr == REPORT_REC_OK && found);
    if (have) {
        if (lp.status == REPORT_REC_STATUS_DELIVERED) {
            if (cur.status == REPORT_REC_STATUS_DELIVERED) {
                (void)report_legacy_pending_clear(cfg, rootfd);
                return 0;
            }
        } else if (cur.status == REPORT_REC_STATUS_DELIVERED ||
                   cur.status == REPORT_REC_STATUS_UNKNOWN ||
                   cur.status == REPORT_REC_STATUS_INTENT) {
            /* Existing record is already at least as strong. */
            (void)report_legacy_pending_clear(cfg, rootfd);
            return 0;
        } else if (lp.status == REPORT_REC_STATUS_FAILED &&
                   cur.status == REPORT_REC_STATUS_FAILED &&
                   cur.attempt >= lp.attempt &&
                   cur.updated_ts >= lp.attempt_ts) {
            (void)report_legacy_pending_clear(cfg, rootfd);
            return 0;
        }
    }
    report_date_record_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.date, sizeof(rec.date), "%s", lp.date);
    rec.status = lp.status;
    rec.attempt = lp.attempt;
    if (have && rec.attempt < cur.attempt) rec.attempt = cur.attempt;
    rec.started_ts = lp.attempt_ts;
    if (have && cur.started_ts > rec.started_ts && cur.started_ts <= lp.attempt_ts) {
        rec.started_ts = cur.started_ts;
    }
    int64_t upd = lp.attempt_ts;
    if (lp.status == REPORT_REC_STATUS_UNKNOWN &&
        now_epoch > upd) {
        upd = now_epoch;
    }
    if (have && cur.updated_ts > upd && rec.attempt == cur.attempt) {
        upd = cur.updated_ts;
    }
    if (upd < rec.started_ts) upd = rec.started_ts;
    rec.updated_ts = upd;
    rec.token = report_legacy_pending_token(lp.attempt, lp.attempt_ts);
    char pe[CONFIG_STR_MAX];
    pe[0] = '\0';
    if (report_record_write_at(cfg, rootfd, &rec, pe, sizeof(pe)) !=
        STORAGE_OK) {
        d->state_io = 1;
        snprintf(d->record_date, sizeof(d->record_date), "%s", lp.date);
        return 1;
    }
    (void)report_legacy_pending_clear(cfg, rootfd);
    return 0;
}

/* Date-keyed scheduling decision shared by daemon prep and manual send.
 * Caller has already merged/reconciled receipt+event proofs into state.
 * rootfd >= 0 pins every record/state lookup and write to the validated
 * storage root bound to the held report.lock instead of re-resolving paths. */
static void report_record_decide_root(const config_t *cfg, int rootfd,
                                    int64_t now_epoch,
                                    storage_state_t *state, int manual,
                                    int daily_hour, int daily_min,
                                    int retry_interval_seconds,
                                    int max_attempts,
                                    report_record_decision_t *d) {
    memset(d, 0, sizeof(*d));
    char today[16];
    report_state_format_today_date(now_epoch, today);
    if (!today[0]) {
        d->not_due = 1;
        return;
    }
    if (report_legacy_pending_migrate(cfg, rootfd, now_epoch, state, d)) return;
    if (state && state->last_report_date[0] != '\0') {
        report_legacy_backfill_date_at(cfg, rootfd, state->last_report_date,
                                       now_epoch);
    }
    report_date_record_t today_rec;
    memset(&today_rec, 0, sizeof(today_rec));
    int today_found = 0;
    char max_delivered[16];
    char corrupt_entry[128];
    corrupt_entry[0] = '\0';
    int corrupt = 0, io_error = 0;
    report_record_scan_at(cfg, rootfd, today, &today_rec, &today_found,
                          max_delivered, &corrupt, corrupt_entry,
                          sizeof(corrupt_entry), &io_error);
    if (corrupt || io_error) {
        if (corrupt) {
            d->corrupt = 1;
            if (corrupt_entry[0]) {
                snprintf(d->corrupt_entry, sizeof(d->corrupt_entry), "%s",
                         corrupt_entry);
            }
        }
        if (io_error) d->state_io = 1;
        snprintf(d->record_date, sizeof(d->record_date), "%s", today);
        return;
    }
    int dirty = 0;
    if (max_delivered[0] &&
        strcmp(max_delivered, state->last_report_date) > 0) {
        snprintf(state->last_report_date, sizeof(state->last_report_date),
                 "%s", max_delivered);
        if (state->pending_report_date[0] != '\0' &&
            strcmp(state->pending_report_date,
                   state->last_report_date) <= 0) {
            state->pending_report_date[0] = '\0';
            state->report_fail_count = 0;
            state->report_last_attempt_epoch = 0;
        }
        dirty = 1;
    }
    if (state->last_report_date[0] != '\0' &&
        strcmp(today, state->last_report_date) <= 0) {
        if (dirty) report_decision_save_state_at(cfg, rootfd, state, d);
        d->already_sent = 1;
        return;
    }
    if (today_found) {
        if (today_rec.status == REPORT_REC_STATUS_DELIVERED) {
            if (dirty) report_decision_save_state_at(cfg, rootfd, state, d);
            d->already_sent = 1;
            return;
        }
        if (today_rec.status == REPORT_REC_STATUS_INTENT ||
            today_rec.status == REPORT_REC_STATUS_UNKNOWN) {
            if (dirty) report_decision_save_state_at(cfg, rootfd, state, d);
            d->unconfirmed = 1;
            snprintf(d->record_date, sizeof(d->record_date), "%s",
                     today_rec.date);
            snprintf(d->detail, sizeof(d->detail), "%s",
                     today_rec.status == REPORT_REC_STATUS_UNKNOWN
                         ? "unknown"
                         : "intent");
            return;
        }
        if (today_rec.status == REPORT_REC_STATUS_FAILED) {
            int need_state =
                !(strcmp(state->pending_report_date, today_rec.date) == 0 &&
                  state->report_fail_count == today_rec.attempt &&
                  state->report_last_attempt_epoch == today_rec.updated_ts);
            if (need_state) {
                snprintf(state->pending_report_date,
                         sizeof(state->pending_report_date), "%s",
                         today_rec.date);
                state->report_fail_count = today_rec.attempt;
                state->report_last_attempt_epoch = today_rec.updated_ts;
                dirty = 1;
            }
            int cap = today_rec.attempt >= max_attempts;
            int backoff =
                !(today_rec.updated_ts > 0 && now_epoch >= today_rec.updated_ts &&
                  now_epoch - today_rec.updated_ts >= retry_interval_seconds);
            if (dirty) report_decision_save_state_at(cfg, rootfd, state, d);
            if (cap || backoff) {
                snprintf(d->record_date, sizeof(d->record_date), "%s",
                         today_rec.date);
                if (manual) {
                    d->backoff = 1;
                } else {
                    d->not_due = 1;
                }
                return;
            }
            d->eligible = 1;
            d->is_retry = 1;
            d->attempt_num = today_rec.attempt + 1;
            d->prev_attempt = today_rec.attempt;
            d->prev_started_ts = today_rec.started_ts;
            d->prev_updated_ts = today_rec.updated_ts;
            return;
        }
    }
    if (strcmp(state->pending_report_date, today) == 0) {
        int attempts = state->report_fail_count;
        int64_t fts = state->report_last_attempt_epoch;
        int cap = attempts >= max_attempts;
        int backoff =
            fts > 0 &&
            !(now_epoch >= fts &&
              now_epoch - fts >= retry_interval_seconds);
        if (cap || backoff) {
            if (manual) {
                d->backoff = 1;
            } else {
                d->not_due = 1;
            }
            snprintf(d->record_date, sizeof(d->record_date), "%s", today);
            return;
        }
        d->eligible = 1;
        d->is_retry = attempts > 0 ? 1 : 0;
        d->attempt_num = attempts + 1;
        if (attempts > 0) {
            d->prev_attempt = attempts;
            d->prev_started_ts = fts > 0 ? fts : now_epoch;
            d->prev_updated_ts = fts > 0 ? fts : now_epoch;
        }
        return;
    }
    if (!manual) {
        int hh = 0, mm = 0;
        if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0 ||
            hh * 60 + mm < daily_hour * 60 + daily_min) {
            if (dirty) report_decision_save_state_at(cfg, rootfd, state, d);
            d->not_due = 1;
            return;
        }
    }
    if (dirty) report_decision_save_state_at(cfg, rootfd, state, d);
    d->eligible = 1;
    d->attempt_num = 1;
}


void report_record_decide(const config_t *cfg, int64_t now_epoch,
                                 storage_state_t *state, int manual,
                                 int daily_hour, int daily_min,
                                 int retry_interval_seconds, int max_attempts,
                                 report_record_decision_t *d) {
    report_record_decide_root(cfg, -1, now_epoch, state, manual, daily_hour,
                            daily_min, retry_interval_seconds, max_attempts,
                            d);
}

void report_record_decide_at(const config_t *cfg, int rootfd,
                                    int64_t now_epoch,
                                    storage_state_t *state, int manual,
                                    int daily_hour, int daily_min,
                                    int retry_interval_seconds,
                                    int max_attempts,
                                    report_record_decision_t *d) {
    report_record_decide_root(cfg, rootfd, now_epoch, state, manual, daily_hour,
                            daily_min, retry_interval_seconds, max_attempts,
                            d);
}

void report_persist_delivery_proof_raw(
    const config_t *cfg, int rootfd, int64_t now_epoch,
    const char *today_date, const char *archive_path,
    storage_state_t *state, int *out_rec_rc, char *rec_detail,
    size_t rec_detail_sz, int *out_sav_rc, char *state_detail,
    size_t state_detail_sz) {
    if (rec_detail && rec_detail_sz) rec_detail[0] = '\0';
    if (state_detail && state_detail_sz) state_detail[0] = '\0';
    int rec_rc = rootfd >= 0
                     ? report_receipt_write_impl(cfg, rootfd, today_date,
                                                 now_epoch, archive_path,
                                                 rec_detail, rec_detail_sz)
                     : report_receipt_write(cfg, today_date, now_epoch,
                                            archive_path, rec_detail,
                                            rec_detail_sz);
    report_state_mark_sent(state, today_date);
    int sav_rc = rootfd >= 0 ? storage_state_save_at(rootfd, state)
                             : storage_state_save(cfg->storage_dir, state);
    if (sav_rc != STORAGE_OK && state_detail && state_detail_sz) {
        snprintf(state_detail, state_detail_sz, "%s",
                 storage_strerror(sav_rc));
    }
    if (out_rec_rc) *out_rec_rc = rec_rc;
    if (out_sav_rc) *out_sav_rc = sav_rc;
}

void report_finalize_detail(int rec_rc, const char *rec_err,
                                   int sav_rc, const char *state_err,
                                   int ev_rc, const char *ev_detail,
                                   char *detail, size_t detail_sz) {
    if (!detail || detail_sz == 0) return;
    detail[0] = '\0';
    if (sav_rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "%s",
                 state_err && state_err[0] ? state_err
                                           : storage_strerror(sav_rc));
    } else if (rec_rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "receipt: %.200s",
                 rec_err && rec_err[0] ? rec_err
                                       : storage_strerror(rec_rc));
    } else if (ev_rc != STORAGE_OK) {
        snprintf(detail, detail_sz, "%s",
                 ev_detail && ev_detail[0] ? ev_detail
                                           : storage_strerror(ev_rc));
    }
}

/* Sync report path: receipt -> state -> report_sent, then diagnostic events.
 * (The async finalize child uses the split raw proof helper + stage protocol.) */
int report_deliver_and_persist(const config_t *cfg, int rootfd,
                                      i18n_lang_t lang,
                                      int64_t now_epoch,
                                      const char *today_date,
                                      const char *archive_path,
                                      storage_state_t *state, int barrier,
                                      char *detail, size_t detail_sz,
                                      int *out_state_save_failed,
                                      int *out_proof_persisted) {
    if (detail && detail_sz) detail[0] = '\0';
    if (out_state_save_failed) *out_state_save_failed = 0;
    if (out_proof_persisted) *out_proof_persisted = 0;
    char rec_err[CONFIG_STR_MAX], state_err[64];
    int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
    report_persist_delivery_proof_raw(cfg, rootfd, now_epoch, today_date,
                                      archive_path, state, &rec_rc, rec_err,
                                      sizeof(rec_err), &sav_rc, state_err,
                                      sizeof(state_err));
    if (barrier) report_finalize_test_barrier();
    char ev_detail[CONFIG_STR_MAX];
    ev_detail[0] = '\0';
    int ev_rc = report_delivery_event(cfg, lang, now_epoch, today_date,
                                      ev_detail, sizeof(ev_detail));
    int proof_ok = (rec_rc == STORAGE_OK || ev_rc == STORAGE_OK);
    int ssf = (sav_rc != STORAGE_OK || !proof_ok) ? 1 : 0;
    report_finalize_detail(rec_rc, rec_err, sav_rc, state_err, ev_rc,
                           ev_detail, detail, detail_sz);
    if (rec_rc != STORAGE_OK || ev_rc != STORAGE_OK ||
        sav_rc != STORAGE_OK) {
        char errtmp[CONFIG_STR_MAX];
        snprintf(errtmp, sizeof(errtmp), "%s",
                 detail && detail[0] ? detail
                                     : "delivery proof event write failed");
        report_state_save_error_event(cfg, lang, now_epoch, errtmp);
    }
    if (out_state_save_failed) *out_state_save_failed = ssf;
    if (out_proof_persisted) {
        *out_proof_persisted = (rec_rc == STORAGE_OK || sav_rc == STORAGE_OK);
    }
    return ssf ? STORAGE_ERR_IO : STORAGE_OK;
}

void report_fill_result_common(report_attempt_result_t *res,
                                      int64_t now_epoch) {
    memset(res, 0, sizeof(*res));
    res->now_epoch = now_epoch;
    res->window_end = now_epoch;
    res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
    if (res->window_start < 0) res->window_start = 0;
    report_state_format_today_date(now_epoch, res->today_date);
    res->attempted = 1;
}
