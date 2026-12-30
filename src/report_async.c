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
#include "util.h"

/*
 * mtrtool v0.4a daily health report.
 * Architecture reference: docs/architecture-v0.4.md section 5.
 */
#include "report_internal.h"

#define REPORT_PREP_MAGIC 0x4d545250u
#define REPORT_PHASE_NONE 0
#define REPORT_PHASE_PREP 1
#define REPORT_PHASE_SEND 2
#define REPORT_PHASE_FINALIZE 3
#define REPORT_FINALIZE_MAGIC 0x4d545246u
#define REPORT_MODE_REPORT 0
#define REPORT_MODE_RECONCILE 1
#define REPORT_FINALIZE_SENT 0
#define REPORT_FINALIZE_SEND_FAILED 1
#define REPORT_FINALIZE_PREP_FAILED 2
#define REPORT_FINALIZE_SKIPPED 3
#define REPORT_FINALIZE_UNKNOWN 4

/* Bounded retry/time budgets for the normal (non-shutdown) finalizer path.
 * Shutdown cancel keeps its own ~3 s persistence wait in
 * report_cancel_finish_finalize(). */
#define REPORT_FINALIZE_RECORD_RETRY_MS 50
#define REPORT_FINALIZE_RECORD_BUDGET_MS 2000
#define REPORT_FINALIZE_NORMAL_BUDGET_MS 5000
#define REPORT_FINALIZE_LAUNCH_BUDGET_MS 3000
#define REPORT_FINALIZE_NORMAL_LAUNCH_RETRY_MS 100
#define REPORT_FINALIZE_LAUNCH_RETRY_MS 100
#define REPORT_FINALIZE_RELAUNCH_MAX 8
#define REPORT_FINALIZE_RELAUNCH_BUDGET_MS 3000
#define REPORT_FINALIZE_TAIL_BUDGET_MS 1000

typedef struct {
    uint32_t magic;
    int32_t rc;
    int32_t has_data;
    int32_t archived;
    uint32_t text_len;
    int32_t mode;
    int32_t already_sent;
    int32_t not_due;
    int32_t reconcile_incomplete;
    int32_t lock_failed;
    int32_t lock_held;
    int32_t state_save_failed;
    int32_t pending_unconfirmed;
    int32_t state_corrupt;
    int32_t intent_failed;
    int32_t attempt_num;
    int64_t attempt_ts;
    uint64_t attempt_token;
    int32_t prev_attempt;
    int64_t prev_started_ts;
    int64_t prev_updated_ts;
    char pending_date[16];
    char corrupt_entry[128];
    int32_t has_state;
    report_meta_t meta;
    storage_state_t state;
    int64_t now_epoch;
    char today_date[16];
    char archive_path[STORAGE_PATH_MAX];
    char error[CONFIG_STR_MAX];
    char state_error[CONFIG_STR_MAX];
} report_prep_msg_t;

typedef struct {
    pid_t pid;
    int fd;
    int control_fd;
    report_prep_msg_t msg;
    size_t header_got;
    char *text;
    size_t text_got;
    size_t text_need;
    int have_header;
    int done_reading;
    int failed;
    int exited;
    int status;
} report_prep_t;

typedef struct {
    uint32_t magic;
    int32_t stage; /* 1 = durable proof/state ready, 2 = final result */
    int32_t outcome;
    int32_t success_sent;
    int32_t skipped;
    int32_t proof_failed;
    int32_t state_save_failed;
    int32_t state_dirty;
    int32_t has_state;
    int32_t durable_failure;
    storage_state_t state;
    char error[CONFIG_STR_MAX];
    char detail[CONFIG_STR_MAX];
} report_finalize_msg_t;

typedef struct {
    pid_t pid;
    int fd;
    report_finalize_msg_t msg;
    size_t got;
    int done;
    int failed;
    int exited;
    int status;
    int proof_ready;
    report_finalize_msg_t proof_msg;
    int record_ready;
    double record_ready_mono;
    report_finalize_msg_t record_msg;
    int persist_failed;
    int persist_reported;
    char persist_detail[CONFIG_STR_MAX];
    int attempt_num;
    int64_t attempt_ts;
    uint64_t attempt_token;
    int launch_pending;
    double started_mono_ms;
    double next_launch_mono;
    int launch_attempts;
    int relaunch_count;
    int32_t outcome;
    int64_t now_epoch;
    char today_date[16];
    char archive_path[STORAGE_PATH_MAX];
    char reason[CONFIG_STR_MAX];
    storage_state_t state;
} report_finalize_t;

static void report_release_lock(report_async_t *ctx) {
    if (!ctx) return;
    if (ctx->lock_holder_fd >= 0) {
        close(ctx->lock_holder_fd);
        ctx->lock_holder_fd = -1;
    }
    if (ctx->lock_holder_pid > 0) {
        int st = 0;
        pid_t r = 0;
        for (int i = 0; i < 50; i++) {
            r = waitpid(ctx->lock_holder_pid, &st, WNOHANG);
            if (r == ctx->lock_holder_pid || (r < 0 && errno == ECHILD)) {
                ctx->lock_holder_pid = 0;
                break;
            }
            usleep(1000);
        }
        if (ctx->lock_holder_pid > 0) {
            kill(ctx->lock_holder_pid, SIGKILL);
            do {
                r = waitpid(ctx->lock_holder_pid, &st, 0);
            } while (r < 0 && errno == EINTR);
            ctx->lock_holder_pid = 0;
        }
    }
    if (ctx->lock_sock >= 0) {
        close(ctx->lock_sock);
        ctx->lock_sock = -1;
    }
    if (ctx->lock_fd >= 0) {
        close(ctx->lock_fd);
        ctx->lock_fd = -1;
    }
    if (ctx->lock_root_path[0] != '\0') {
        storage_active_root_release(ctx->lock_root_path);
        ctx->lock_root_path[0] = '\0';
    }
    if (ctx->lock_held) {
        ctx->lock_held = 0;
    }
    ctx->lock_fd_failed = 0;
}

/* Transfer a locked report.lock fd together with its pinned validated storage
 * root dirfd to the daemon main process so child death (including SIGTERM
 * from a control-group stop) cannot drop the lock while delivery proof/failure
 * state is still being persisted, and the root identity stays bound to the
 * lock fd across path replacement. */
static int report_send_lock_fd(int sock, int fd, int rootfd) {
    char byte = 'L';
    struct iovec iov;
    iov.iov_base = &byte;
    iov.iov_len = 1;
    int fds[2] = {fd, rootfd};
    char cbuf[CMSG_SPACE(2 * sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(2 * sizeof(int));
    memcpy(CMSG_DATA(c), fds, 2 * sizeof(int));
    ssize_t r;
    do {
        r = sendmsg(sock, &mh, MSG_NOSIGNAL);
    } while (r < 0 && errno == EINTR);
    return r == 1 ? 0 : -1;
}

#define REPORT_LOCK_FD_CMSG_MAX 4

static void report_close_received_fds(int *fds, int count) {
    for (int i = 0; i < count; i++) {
        if (fds[i] >= 0) close(fds[i]);
    }
}

/* Extract every installed SCM_RIGHTS descriptor from a received message and
 * report whether the ancillary layout was valid. All descriptors (including
 * extras and partially delivered ones) are returned to the caller so every
 * failure path can close them; a partially delivered SCM_RIGHTS message may
 * already have installed its first fd while setting MSG_CTRUNC. */
static void report_collect_cmsg_fds(struct msghdr *mh, int *fds, int max,
                                    int *out_count, int *out_invalid) {
    int count = 0;
    int invalid = 0;
    int saw_rights = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(mh); c;
         c = CMSG_NXTHDR(mh, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
            invalid = 1;
            continue;
        }
        saw_rights = 1;
        if (c->cmsg_len < CMSG_LEN(0) ||
            (char *)c < (char *)mh->msg_control ||
            (size_t)((char *)c - (char *)mh->msg_control) >
                mh->msg_controllen ||
            c->cmsg_len >
                mh->msg_controllen -
                    (size_t)((char *)c - (char *)mh->msg_control)) {
            invalid = 1;
            continue;
        }
        size_t payload = (size_t)c->cmsg_len - CMSG_LEN(0);
        if (payload % sizeof(int) != 0) invalid = 1;
        size_t n = payload / sizeof(int);
        const int *data = (const int *)CMSG_DATA(c);
        for (size_t i = 0; i < n; i++) {
            int fd = data[i];
            if (fd < 0) {
                invalid = 1;
                continue;
            }
            if (count < max) {
                fds[count++] = fd;
            } else {
                close(fd);
                invalid = 1;
            }
        }
    }
    if (!saw_rights) invalid = 1;
    *out_count = count;
    *out_invalid = invalid;
}

static void report_try_recv_lock_fd(const config_t *cfg, report_async_t *ctx) {
    if (!cfg || !ctx || ctx->lock_sock < 0 || ctx->lock_fd >= 0 ||
        ctx->lock_fd_failed) {
        return;
    }
    for (int attempt = 0; attempt < 16; attempt++) {
        char byte = 0;
        struct iovec iov;
        iov.iov_base = &byte;
        iov.iov_len = 1;
        char cbuf[CMSG_SPACE(REPORT_LOCK_FD_CMSG_MAX * sizeof(int))];
        memset(cbuf, 0, sizeof(cbuf));
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = cbuf;
        mh.msg_controllen = sizeof(cbuf);
        ssize_t r = recvmsg(ctx->lock_sock, &mh,
                            MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                ctx->lock_fd_failed = 1;
                close(ctx->lock_sock);
                ctx->lock_sock = -1;
            }
            break;
        }
        int rcv_fds[REPORT_LOCK_FD_CMSG_MAX];
        int rcv_count = 0;
        int cmsg_invalid = 0;
        report_collect_cmsg_fds(&mh, rcv_fds, REPORT_LOCK_FD_CMSG_MAX,
                                &rcv_count, &cmsg_invalid);
        if (r == 0) {
            report_close_received_fds(rcv_fds, rcv_count);
            close(ctx->lock_sock);
            ctx->lock_sock = -1;
            break;
        }
        /* Any truncation, extra/missing/invalid cmsg, or partial kernel
           delivery is a refusal: close every installed descriptor (including
           a previously installed lock fd) so report.lock is never leaked. */
        if ((mh.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) != 0 || r != 1 ||
            cmsg_invalid || rcv_count != 2) {
            report_close_received_fds(rcv_fds, rcv_count);
            ctx->lock_fd_failed = 1;
            close(ctx->lock_sock);
            ctx->lock_sock = -1;
            break;
        }
        {
            const char *tr =
                util_test_env("MTRTOOL_TEST_LOCK_FD_TRUNCATE");
            if (tr && *tr) {
                report_close_received_fds(rcv_fds, rcv_count);
                ctx->lock_fd_failed = 1;
                close(ctx->lock_sock);
                ctx->lock_sock = -1;
                break;
            }
        }
        if (ctx->lock_fd < 0) {
            char root_key[STORAGE_PATH_MAX];
            root_key[0] = '\0';
            if (storage_active_root_adopt(cfg->storage_dir, rcv_fds[1],
                                          root_key, sizeof(root_key)) != 0) {
                report_close_received_fds(rcv_fds, rcv_count);
                ctx->lock_fd_failed = 1;
                close(ctx->lock_sock);
                ctx->lock_sock = -1;
                break;
            }
            ctx->lock_fd = rcv_fds[0];
            snprintf(ctx->lock_root_path, sizeof(ctx->lock_root_path), "%s",
                     root_key);
            ctx->lock_held = 1;
            close(ctx->lock_sock);
            ctx->lock_sock = -1;
            break;
        }
        report_close_received_fds(rcv_fds, rcv_count);
        break;
    }
}

static void report_prep_free(report_prep_t *pr) {
    if (!pr) return;
    if (pr->fd >= 0) close(pr->fd);
    if (pr->control_fd >= 0) close(pr->control_fd);
    free(pr->text);
    free(pr);
}

/* Restore only this attempt's matching-token intent (or remove it when there
 * was no previous failed attempt) while ensuring report.lock is held: use the
 * parent-held fd when available, otherwise acquire report.lock briefly. */
static int report_restore_cancelled_intent_locked(const config_t *cfg,
                                                  report_async_t *ctx,
                                                  int wait_ms, char *errbuf,
                                                  size_t errbuf_sz) {
    if (errbuf && errbuf_sz) errbuf[0] = '\0';
    if (!cfg || !ctx || ctx->today_date[0] == '\0' ||
        ctx->attempt_token == 0) {
        return STORAGE_OK;
    }
    if (ctx->lock_fd >= 0) {
        ctx->lock_held = 1;
        int rootfd = storage_active_root_dup_fd(cfg->storage_dir);
        if (rootfd >= 0) {
            int rrc = report_record_restore_cancelled_intent_at(
                cfg, rootfd, ctx->today_date, ctx->attempt_token, errbuf,
                errbuf_sz);
            close(rootfd);
            return rrc;
        }
        return report_record_restore_cancelled_intent(
            cfg, ctx->today_date, ctx->attempt_token, errbuf, errbuf_sz);
    }
    storage_lock_t lk;
    storage_lock_init(&lk);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, wait_ms, &lk);
    if (lrc != STORAGE_OK) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%s", storage_strerror(lrc));
        }
        return STORAGE_ERR_IO;
    }
    int rootfd = storage_active_root_dup_fd(cfg->storage_dir);
    int rrc = rootfd >= 0
                  ? report_record_restore_cancelled_intent_at(
                        cfg, rootfd, ctx->today_date, ctx->attempt_token,
                        errbuf, errbuf_sz)
                  : report_record_restore_cancelled_intent(
                        cfg, ctx->today_date, ctx->attempt_token, errbuf,
                        errbuf_sz);
    if (rootfd >= 0) close(rootfd);
    storage_lock_release(&lk);
    return rrc;
}

/* PREP_FAILED finalizers read/write the date record, so they must only run
 * while the parent really owns report.lock. If the prep worker died before
 * handing over the lock fd, either re-acquire the same report.lock or leave
 * the on-disk record untouched (safe failure). */
static int report_prep_ensure_lock(const config_t *cfg, report_async_t *ctx) {
    if (!cfg || !ctx) return 0;
    report_try_recv_lock_fd(cfg, ctx);
    if (ctx->lock_held && ctx->lock_fd >= 0) return 1;
    if (ctx->lock_sock >= 0) {
        close(ctx->lock_sock);
        ctx->lock_sock = -1;
    }
    storage_lock_t lk;
    storage_lock_init(&lk);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lk);
    if (lrc != STORAGE_OK) return 0;
    ctx->lock_fd = lk.fd;
    snprintf(ctx->lock_root_path, sizeof(ctx->lock_root_path), "%s",
             lk.root_path);
    lk.fd = -1;
    lk.path[0] = '\0';
    lk.root_path[0] = '\0';
    ctx->lock_held = 1;
    return 1;
}

static void report_prep_read(report_prep_t *pr) {
    if (!pr || pr->fd < 0 || pr->done_reading || pr->failed) return;
    size_t budget = 8192;
    while (budget > 0 && !pr->done_reading && !pr->failed) {
        if (!pr->have_header) {
            size_t need = sizeof(pr->msg) - pr->header_got;
            ssize_t r = read(pr->fd, ((char *)&pr->msg) + pr->header_got,
                             need);
            if (r > 0) {
                pr->header_got += (size_t)r;
                budget -= (size_t)r;
                if (pr->header_got == sizeof(pr->msg)) {
                    if (pr->msg.magic != REPORT_PREP_MAGIC ||
                        pr->msg.text_len > 4u * 1024u * 1024u) {
                        pr->failed = 1;
                        break;
                    }
                    pr->have_header = 1;
                    if (pr->msg.text_len > 0) {
                        pr->text = calloc((size_t)pr->msg.text_len + 1, 1);
                        if (!pr->text) {
                            pr->failed = 1;
                            break;
                        }
                        pr->text_need = pr->msg.text_len;
                    } else {
                        pr->done_reading = 1;
                        break;
                    }
                }
            } else if (r == 0) {
                pr->failed = 1;
                break;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                pr->failed = 1;
                break;
            }
        } else if (pr->text_got < pr->text_need) {
            size_t rem = pr->text_need - pr->text_got;
            if (rem > budget) rem = budget;
            ssize_t r = read(pr->fd, pr->text + pr->text_got, rem);
            if (r > 0) {
                pr->text_got += (size_t)r;
                budget -= (size_t)r;
                if (pr->text_got == pr->text_need) {
                    pr->done_reading = 1;
                    break;
                }
            } else if (r == 0) {
                pr->failed = 1;
                break;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                pr->failed = 1;
                break;
            }
        } else {
            pr->done_reading = 1;
            break;
        }
    }
    if ((pr->failed || pr->done_reading) && pr->fd >= 0) {
        close(pr->fd);
        pr->fd = -1;
    }
}

static int report_prep_step(report_prep_t *pr) {
    if (!pr) return 1;
    report_prep_read(pr);
    if (pr->pid > 0) {
        int st = 0;
        pid_t r = waitpid(pr->pid, &st, WNOHANG);
        if (r == pr->pid) {
            pr->pid = 0;
            pr->exited = 1;
            pr->status = st;
        } else if (r < 0 && errno == ECHILD) {
            pr->pid = 0;
            pr->exited = 1;
            pr->status = 1;
        } else if (r < 0 && errno != EINTR) {
            pr->pid = 0;
            pr->exited = 1;
            pr->status = 1;
        }
    }
    if (pr->failed) {
        if (pr->pid > 0) {
            int st = 0;
            pid_t r;
            do {
                r = waitpid(pr->pid, &st, 0);
            } while (r < 0 && errno == EINTR);
            pr->pid = 0;
            pr->exited = 1;
            pr->status = st;
        }
        return 1;
    }
    if (pr->done_reading) {
        if (pr->have_header && pr->msg.lock_held) return 1;
        return (pr->exited || pr->pid <= 0) ? 1 : 0;
    }
    return 0;
}


/* Report children close inherited stdio so they never write to the parent's
 * descriptors. Reopen /dev/null on 0/1/2 so those numbers are not recycled
 * as storage/report descriptors (fd 0 is a valid open() result). */
static void report_child_attach_null_stdio(void) {
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) return;
    (void)dup2(fd, STDIN_FILENO);
    (void)dup2(fd, STDOUT_FILENO);
    (void)dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO) close(fd);
}

/* Arm parent-death and close every inherited fd except keep_fd (moved to 3).
 * Children never inherit daemon instance/report lock fds or log files. */
static int report_child_sanitize_fds(int keep_fd, pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    /* Report workers are parent-controlled: ignore terminal signals so a
       systemd control-group stop (or process-group SIGTERM) cannot kill a
       finalizer/lock worker before delivery proof/state is persisted. */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int out_fd = -1;
    if (keep_fd >= 0) {
        if (keep_fd != 3) {
            if (dup2(keep_fd, 3) < 0) _exit(1);
            close(keep_fd);
        }
        out_fd = 3;
    }
    close(0);
    close(1);
    close(2);
    report_child_attach_null_stdio();
    unsigned int first = keep_fd >= 0 ? 4u : 3u;
#ifdef SYS_close_range
    if (syscall(SYS_close_range, first, ~0u, 0u) == 0) {
        return out_fd;
    }
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (unsigned int fd = first; fd < (unsigned int)maxfd; fd++) {
        close((int)fd);
    }
    return out_fd;
}

/* Sanitize a child keeping two fds (result write -> 3, control read -> 4). */
static int report_child_sanitize_fds2(int keep1, int keep2, pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int f1 = fcntl(keep1, F_DUPFD_CLOEXEC, 7);
    int f2 = fcntl(keep2, F_DUPFD_CLOEXEC, 8);
    if (f1 < 0 || f2 < 0) {
        if (f1 >= 0) close(f1);
        if (f2 >= 0) close(f2);
        _exit(1);
    }
    close(0);
    close(1);
    close(2);
    report_child_attach_null_stdio();
    if (dup2(f1, 3) < 0 || dup2(f2, 4) < 0) _exit(1);
    close(f1);
    close(f2);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 5u, ~0u, 0u) == 0) return 0;
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 5; fd < (int)maxfd; fd++) close(fd);
    return 0;
}

/* Sanitize a child keeping the result pipe -> 3 and a pinned storage root
 * dirfd -> 4. Returns 3 on success (or -1 on failure). */
static int report_child_sanitize_fds_root(int keep1, int keep2,
                                         pid_t parent_pid, int *out_root_fd) {
    if (out_root_fd) *out_root_fd = -1;
    if (keep2 < 0) return -1;
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int f1 = fcntl(keep1, F_DUPFD_CLOEXEC, 8);
    int f2 = fcntl(keep2, F_DUPFD_CLOEXEC, 9);
    if (f1 < 0 || f2 < 0) {
        if (f1 >= 0) close(f1);
        if (f2 >= 0) close(f2);
        _exit(1);
    }
    close(0);
    close(1);
    close(2);
    report_child_attach_null_stdio();
    if (dup2(f1, 3) < 0 || dup2(f2, 4) < 0) _exit(1);
    close(f1);
    close(f2);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 5u, ~0u, 0u) == 0) {
        if (out_root_fd) *out_root_fd = 4;
        return 3;
    }
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 5; fd < (int)maxfd; fd++) close(fd);
    if (out_root_fd) *out_root_fd = 4;
    return 3;
}

/* Sanitize a child keeping three fds: result write -> 3, control read -> 4,
 * lock-fd transfer socket -> 5. */
static int report_child_sanitize_fds3(int keep1, int keep2, int keep3,
                                      pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_DFL);
    int f1 = fcntl(keep1, F_DUPFD_CLOEXEC, 8);
    int f2 = fcntl(keep2, F_DUPFD_CLOEXEC, 9);
    int f3 = fcntl(keep3, F_DUPFD_CLOEXEC, 10);
    if (f1 < 0 || f2 < 0 || f3 < 0) {
        if (f1 >= 0) close(f1);
        if (f2 >= 0) close(f2);
        if (f3 >= 0) close(f3);
        _exit(1);
    }
    close(0);
    close(1);
    close(2);
    report_child_attach_null_stdio();
    if (dup2(f1, 3) < 0 || dup2(f2, 4) < 0 || dup2(f3, 5) < 0) _exit(1);
    close(f1);
    close(f2);
    close(f3);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 6u, ~0u, 0u) == 0) return 0;
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 6; fd < (int)maxfd; fd++) close(fd);
    return 0;
}

static void report_state_merge(const storage_state_t *disk,
                               const storage_state_t *mem,
                               storage_state_t *out) {
    *out = *disk;
    if (mem->last_report_date[0] != '\0' &&
        (out->last_report_date[0] == '\0' ||
         strcmp(mem->last_report_date, out->last_report_date) > 0)) {
        snprintf(out->last_report_date, sizeof(out->last_report_date), "%s",
                 mem->last_report_date);
    }
    int take_mem = 0;
    if (mem->pending_report_date[0] != '\0') {
        if (out->pending_report_date[0] == '\0') {
            take_mem = 1;
        } else {
            int64_t me = mem->report_last_attempt_epoch;
            int64_t de = out->report_last_attempt_epoch;
            if (me > de ||
                (me == de &&
                 strcmp(mem->pending_report_date,
                        out->pending_report_date) >= 0)) {
                take_mem = 1;
            }
        }
    }
    if (take_mem) {
        snprintf(out->pending_report_date, sizeof(out->pending_report_date),
                 "%s", mem->pending_report_date);
        out->report_fail_count = mem->report_fail_count;
        out->report_last_attempt_epoch = mem->report_last_attempt_epoch;
    }
    if (out->pending_report_date[0] != '\0' &&
        out->last_report_date[0] != '\0' &&
        strcmp(out->pending_report_date, out->last_report_date) <= 0) {
        out->pending_report_date[0] = '\0';
        out->report_fail_count = 0;
        out->report_last_attempt_epoch = 0;
    }
}

static void report_note_dirty(report_async_t *ctx, const storage_state_t *st,
                              const char *detail) {
    if (st) ctx->state = *st;
    ctx->state_dirty = 1;
    ctx->state_generation++;
    ctx->next_save_epoch = 0;
    if (detail && *detail) {
        (void)detail;
    }
}

static void report_mark_clean(report_async_t *ctx) {
    ctx->state_dirty = 0;
    ctx->state_generation++;
}

static void report_prep_write_msg(int fd, const report_prep_msg_t *msg) {
    (void)report_state_write_all_fd(fd, (const char *)msg, sizeof(*msg));
}

static void report_prep_child_exit_msg(int out_fd, int ctl_fd,
                                       storage_lock_t *lock,
                                       const report_prep_msg_t *msg,
                                       int release_lock) {
    report_prep_write_msg(out_fd, msg);
    close(out_fd);
    if (ctl_fd >= 0) close(ctl_fd);
    if (release_lock && lock) storage_lock_release(lock);
    _exit(0);
}

static void report_prep_child_run(const config_t *cfg, i18n_lang_t lang,
                                  int64_t now_epoch, int fd, int control_fd,
                                  int lock_sock_fd, pid_t parent_pid, int mode,
                                  const storage_state_t *seed_state,
                                  int seed_dirty, int daily_hour, int daily_min,
                                  int retry_interval_seconds, int max_attempts,
                                  uint64_t attempt_token, int manual) {
    int out_fd = -1;
    int ctl_fd = -1;
    int lock_sock_out = -1;
    if (control_fd >= 0 && lock_sock_fd >= 0) {
        if (report_child_sanitize_fds3(fd, control_fd, lock_sock_fd,
                                       parent_pid) != 0) {
            _exit(1);
        }
        out_fd = 3;
        ctl_fd = 4;
        lock_sock_out = 5;
    } else if (control_fd >= 0) {
        if (report_child_sanitize_fds2(fd, control_fd, parent_pid) != 0) {
            _exit(1);
        }
        out_fd = 3;
        ctl_fd = 4;
    } else {
        out_fd = report_child_sanitize_fds(fd, parent_pid);
        if (out_fd < 0) _exit(1);
    }
    report_prep_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_PREP_MAGIC;
    msg.mode = mode;
    msg.now_epoch = now_epoch;
    report_state_format_today_date(now_epoch, msg.today_date);

    if (mode == REPORT_MODE_RECONCILE) {
        storage_lock_t lock;
        storage_lock_init(&lock);
        int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lock);
        if (lrc != STORAGE_OK) {
            msg.rc = lrc == STORAGE_ERR_LOCKED ? STORAGE_ERR_LOCKED
                                               : STORAGE_ERR_IO;
            report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
        }
        storage_state_t st;
        storage_state_init(&st);
        if (storage_state_load(cfg->storage_dir, &st) != STORAGE_OK) {
            storage_state_init(&st);
        }
        int save_failed = 0, incomplete = 0;
        char detail[CONFIG_STR_MAX];
        detail[0] = '\0';
        char receipt_date[16], event_best[16];
        report_reconcile_locked(cfg, lang, &st, now_epoch, &save_failed,
                                detail, sizeof(detail), &incomplete,
                                receipt_date, event_best);
        report_legacy_backfill_proofs(cfg, &st, receipt_date, event_best,
                                      now_epoch);
        report_record_decision_t rdec;
        report_record_decide(cfg, now_epoch, &st, 1, 0, 0,
                             retry_interval_seconds, max_attempts, &rdec);
        if (rdec.state_save_failed && !save_failed) {
            save_failed = 1;
            snprintf(detail, sizeof(detail), "%s", rdec.state_error);
        }
        storage_lock_release(&lock);
        msg.rc = STORAGE_OK;
        msg.has_state = 1;
        msg.state = st;
        msg.reconcile_incomplete = incomplete;
        msg.state_save_failed = save_failed;
        msg.state_corrupt = rdec.corrupt;
        snprintf(msg.corrupt_entry, sizeof(msg.corrupt_entry), "%s",
                 rdec.corrupt_entry);
        snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }

    /* REPORT_MODE_REPORT: open/write PID on report.lock, load/merge state,
       reconcile receipt/events and decide due-ness entirely in this worker. */
    storage_lock_t lock;
    storage_lock_init(&lock);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lock);
    if (lrc != STORAGE_OK) {
        msg.lock_failed = 1;
        msg.lock_held = 0;
        msg.rc = lrc;
        if (lock_sock_out >= 0) close(lock_sock_out);
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    /* Test hook: terminate before delivering the lock fd to the parent so
       the parent has no confirmed report.lock ownership. */
#ifdef MTRTOOL_TEST_HOOKS
    {
        const char *ex = util_test_env("MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER");
        if (ex && *ex) {
            if (strcmp(ex, "1") != 0) {
                int mfd =
                    open(ex, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (mfd >= 0) close(mfd);
            }
            _exit(9);
        }
    }
#endif
    /* Hand the locked fd (same open file description) and the pinned
       validated storage root dirfd to the daemon main process; then drop this
       child's lock-fd copy so only the parent controls the lock lifetime while
       the child keeps its active-root registration for pinned generation
       writes until it exits. */
    int skip_lock_fd = 0;
    {
        const char *sk = util_test_env("MTRTOOL_TEST_PREP_SKIP_LOCK_FD");
        if (sk && *sk) skip_lock_fd = 1;
    }
    {
        const char *fdms =
            util_test_env("MTRTOOL_TEST_PREP_LOCK_FD_DELAY_MS");
        if (fdms && *fdms) {
            long ms = strtol(fdms, NULL, 10);
            if (ms > 30000) ms = 30000;
            if (ms > 0) usleep((useconds_t)ms * 1000u);
        }
    }
    int root_fd = -1;
    int send_failed = 0;
    int skipped_handoff = 0;
    if (lock_sock_out < 0) {
        send_failed = 1;
    } else if (skip_lock_fd) {
        skipped_handoff = 1;
    } else {
        root_fd = storage_lock_dup_root_fd(&lock);
        if (root_fd < 0 ||
            report_send_lock_fd(lock_sock_out, lock.fd, root_fd) != 0) {
            send_failed = 1;
        }
        if (root_fd >= 0) close(root_fd);
    }
    if (send_failed) {
        if (lock_sock_out >= 0) close(lock_sock_out);
        storage_lock_release(&lock);
        msg.lock_failed = 1;
        msg.lock_held = 0;
        msg.rc = STORAGE_ERR_IO;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    close(lock_sock_out);
    if (skipped_handoff) {
        /* Test hook: behave as if the fd was silently dropped (no lock fd
           owned by the parent) while the prep child still reports success. */
        storage_lock_release(&lock);
    } else {
        if (lock.fd >= 0) close(lock.fd);
        lock.fd = -1;
        lock.path[0] = '\0';
        lock.root_path[0] = '\0';
    }
    {
        const char *pms =
            util_test_env("MTRTOOL_TEST_PREP_STATE_LOAD_DELAY_MS");
        const char *pmb =
            util_test_env("MTRTOOL_TEST_PREP_STATE_LOAD_BARRIER");
        long ms = pms && *pms ? strtol(pms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (pmb && *pmb) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", pmb);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready,
                               O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (bfd >= 0) close(bfd);
            }
        }
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
    storage_state_t disk;
    storage_state_init(&disk);
    int load_failed = 0;
    if (storage_state_load(cfg->storage_dir, &disk) != STORAGE_OK) {
        storage_state_init(&disk);
        load_failed = 1;
    }
    storage_state_t combined;
    report_state_merge(&disk, seed_state, &combined);
    int effective_seed_dirty =
        (seed_dirty && memcmp(&combined, &disk, sizeof(combined)) != 0) ? 1
                                                                         : 0;
    if (load_failed) {
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    const char *delay = util_test_env("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
    if (delay && *delay) {
        long ms = strtol(delay, NULL, 10);
        if (ms > 0) {
            if (ms > 30000) ms = 30000;
            usleep((useconds_t)ms * 1000u);
        }
    }
    int save_failed = 0, incomplete = 0;
    char detail[CONFIG_STR_MAX];
    detail[0] = '\0';
    char receipt_date[16], event_best[16];
    report_reconcile_locked(cfg, lang, &combined, now_epoch, &save_failed,
                            detail, sizeof(detail), &incomplete,
                            receipt_date, event_best);
    report_legacy_backfill_proofs(cfg, &combined, receipt_date, event_best,
                                  now_epoch);
    if (effective_seed_dirty && !save_failed) {
        char sdet[64];
        if (report_save_state_checked(cfg, lang, now_epoch, &combined, sdet,
                                      sizeof(sdet)) != STORAGE_OK) {
            save_failed = 1;
            snprintf(detail, sizeof(detail), "%s", sdet);
        }
    }
    report_record_decision_t dec;
    report_record_decide(cfg, now_epoch, &combined, manual, daily_hour,
                         daily_min, retry_interval_seconds, max_attempts, &dec);
    if (dec.state_save_failed && !save_failed) {
        save_failed = 1;
        snprintf(detail, sizeof(detail), "%s", dec.state_error);
    }
    msg.has_state = 1;
    msg.state = combined;
    msg.state_save_failed = save_failed;
    msg.reconcile_incomplete = incomplete;
    snprintf(msg.state_error, sizeof(msg.state_error), "%s", detail);
    if (dec.corrupt) {
        msg.state_corrupt = 1;
        snprintf(msg.corrupt_entry, sizeof(msg.corrupt_entry), "%s",
                 dec.corrupt_entry);
        snprintf(msg.pending_date, sizeof(msg.pending_date), "%s",
                 msg.today_date);
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (dec.already_sent) {
        msg.already_sent = 1;
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (dec.unconfirmed) {
        msg.pending_unconfirmed = 1;
        snprintf(msg.pending_date, sizeof(msg.pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : msg.today_date);
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (dec.backoff || dec.not_due) {
        msg.not_due = 1;
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    if (incomplete) {
        /* Never treat an incomplete delivery-evidence scan as proof of "not
           sent": keep the report lock result non-sending for a retry interval
           and let the daemon continue sampling. */
        msg.rc = STORAGE_OK;
        msg.lock_held = 0;
        report_prep_child_exit_msg(out_fd, ctl_fd, NULL, &msg, 0);
    }
    msg.attempt_ts = now_epoch;
    msg.attempt_num = dec.attempt_num > 0 ? dec.attempt_num : 1;
    msg.attempt_token = attempt_token;
    msg.prev_attempt = dec.prev_attempt;
    msg.prev_started_ts = dec.prev_started_ts;
    msg.prev_updated_ts = dec.prev_updated_ts;
    char *text = NULL;
    report_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    int rc = report_generate(cfg, lang, now_epoch,
                             REPORT_DEFAULT_WINDOW_SECONDS, &text, &meta);
    msg.rc = rc;
    msg.meta = meta;
    if (rc != STORAGE_OK || !text) {
        msg.rc = rc != STORAGE_OK ? rc : STORAGE_ERR_IO;
        snprintf(msg.error, sizeof(msg.error), "%s", storage_strerror(msg.rc));
    } else {
        msg.has_data = meta.has_data ? 1 : 0;
        if (msg.has_data) {
            char err[CONFIG_STR_MAX];
            err[0] = '\0';
            if (report_archive_write(cfg->storage_dir, now_epoch, text,
                                     msg.archive_path,
                                     sizeof(msg.archive_path), err,
                                     sizeof(err)) != STORAGE_OK) {
                msg.archived = 0;
                snprintf(msg.error, sizeof(msg.error), "%.500s",
                         err[0] ? err : "archive failed");
            } else {
                msg.archived = 1;
                size_t tl = strlen(text);
                if (tl > 4u * 1024u * 1024u) {
                    msg.rc = STORAGE_ERR_INVALID;
                    msg.has_data = 0;
                    msg.archived = 0;
                    snprintf(msg.error, sizeof(msg.error), "report too large");
                } else {
                    msg.text_len = (uint32_t)tl;
                }
            }
        }
    }
    if (msg.rc == STORAGE_OK && msg.has_data && msg.archived &&
        msg.text_len > 0) {
        report_date_record_t irec;
        memset(&irec, 0, sizeof(irec));
        snprintf(irec.date, sizeof(irec.date), "%s", msg.today_date);
        irec.status = REPORT_REC_STATUS_INTENT;
        irec.attempt = msg.attempt_num;
        irec.started_ts = msg.attempt_ts;
        irec.updated_ts = msg.attempt_ts;
        irec.token = attempt_token;
        irec.prev_attempt = msg.prev_attempt;
        irec.prev_started_ts = msg.prev_started_ts;
        irec.prev_updated_ts = msg.prev_updated_ts;
        char perr[CONFIG_STR_MAX];
        perr[0] = '\0';
        if (report_record_write(cfg, &irec, perr, sizeof(perr)) !=
            STORAGE_OK) {
            msg.rc = STORAGE_ERR_IO;
            msg.intent_failed = 1;
            msg.has_data = 0;
            msg.archived = 0;
            msg.text_len = 0;
            snprintf(msg.error, sizeof(msg.error),
                     "cannot persist report state record: %.400s",
                     perr[0] ? perr : "storage error");
        }
    }
    if (msg.rc == STORAGE_OK && !msg.intent_failed) {
        const char *ib = util_test_env("MTRTOOL_TEST_PREP_INTENT_BARRIER");
        if (ib && *ib) {
            char ready[STORAGE_PATH_MAX], go[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/ready", ib);
            int gn = snprintf(go, sizeof(go), "%s/go", ib);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int rfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (rfd >= 0) close(rfd);
            }
            for (int i = 0; i < 3000; i++) {
                if (gn <= 0 || (size_t)gn >= sizeof(go) ||
                    access(go, F_OK) == 0) {
                    break;
                }
                usleep(10000);
            }
        }
    }
    /* Keep report.lock held by this child while the parent sends/finalizes;
       the parent releases it via the control pipe (EOF). */
    msg.lock_held = 1;
    report_prep_write_msg(out_fd, &msg);
    if (msg.rc == STORAGE_OK && msg.has_data && msg.archived &&
        msg.text_len > 0 && text) {
        (void)report_state_write_all_fd(out_fd, text, msg.text_len);
    }
    free(text);
    close(out_fd);
    /* Wait for parent release signal/EOF (bounded only by parent lifetime
       via PR_SET_PDEATHSIG). */
    char c;
    ssize_t rr;
    do {
        rr = read(ctl_fd, &c, 1);
    } while (rr < 0 && errno == EINTR);
    close(ctl_fd);
    _exit(0);
}

static void report_finalize_free(report_finalize_t *fz) {
    if (!fz) return;
    if (fz->fd >= 0) close(fz->fd);
    free(fz);
}

static void report_finalize_send_msg(int fd, const report_finalize_msg_t *msg) {
    (void)report_state_write_all_fd(fd, (const char *)msg, sizeof(*msg));
}

static int report_finalize_transition_record(const config_t *cfg, int rootfd,
                                             int outcome,
                                             const char *today_date,
                                             int64_t now_epoch,
                                             int attempt_num,
                                             int64_t attempt_ts,
                                             uint64_t token,
                                             int *out_applied, char *errbuf,
                                             size_t errbuf_sz) {
    if (out_applied) *out_applied = 1;
    int attempt = attempt_num > 0 ? attempt_num : 1;
    int64_t started = attempt_ts > 0 ? attempt_ts : now_epoch;
    if (outcome == REPORT_FINALIZE_SENT) {
        return report_record_transition_delivered_at(
            cfg, rootfd, today_date, attempt, started, now_epoch, token,
            errbuf, errbuf_sz);
    }
    if (outcome == REPORT_FINALIZE_SEND_FAILED ||
        outcome == REPORT_FINALIZE_PREP_FAILED) {
        return report_record_transition_failed_at(
            cfg, rootfd, today_date, attempt, started, now_epoch, token,
            outcome == REPORT_FINALIZE_PREP_FAILED, out_applied, errbuf,
            errbuf_sz);
    }
    if (outcome == REPORT_FINALIZE_UNKNOWN) {
        return report_record_transition_unknown_at(
            cfg, rootfd, today_date, attempt, started, now_epoch, token,
            errbuf, errbuf_sz);
    }
    return STORAGE_OK;
}

static void report_finalize_send_durable_failure(int out_fd, int outcome,
                                                 const char *detail) {
    report_finalize_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_FINALIZE_MAGIC;
    msg.stage = 2;
    msg.outcome = outcome;
    msg.durable_failure = 1;
    msg.proof_failed = 1;
    msg.success_sent = 0;
    msg.has_state = 0;
    msg.state_save_failed = 1;
    msg.state_dirty = 1;
    snprintf(msg.detail, sizeof(msg.detail), "%s",
             detail && detail[0] ? detail : "report state record not persisted");
    snprintf(msg.error, sizeof(msg.error),
             "report finalization failed: %.300s", msg.detail);
    report_finalize_send_msg(out_fd, &msg);
}

static void report_finalize_child_run(const config_t *cfg, i18n_lang_t lang,
                                      int64_t now_epoch, int outcome,
                                      const char *reason,
                                      const char *today_date,
                                      const char *archive_path,
                                      const storage_state_t *state_in,
                                      int attempt_num, int64_t attempt_ts,
                                      uint64_t token, int fd, int root_fd,
                                      pid_t parent_pid) {
    int pinned_root_fd = -1;
    int out_fd = report_child_sanitize_fds_root(fd, root_fd, parent_pid,
                                                &pinned_root_fd);
    if (out_fd < 0 || pinned_root_fd < 0) _exit(1);
#ifdef MTRTOOL_TEST_HOOKS
    {
        const char *die = util_test_env("MTRTOOL_TEST_FINALIZE_CHILD_EXIT");
        if (die && *die) _exit(1);
    }
#endif
    report_finalize_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = REPORT_FINALIZE_MAGIC;
    msg.stage = 1;
    msg.outcome = outcome;
    storage_state_t st;
    if (state_in) {
        st = *state_in;
    } else {
        storage_state_init(&st);
    }
    if (outcome == REPORT_FINALIZE_SKIPPED) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 1;
        msg.outcome = outcome;
        msg.skipped = 1;
        msg.success_sent = 0;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = 0;
        msg.state_dirty = 0;
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        msg.stage = 2;
        msg.skipped = 1;
        msg.success_sent = 0;
        report_finalize_send_msg(out_fd, &msg);
        report_event(cfg, lang, now_epoch, "report_skipped", "info",
                     "event.report_skipped", NULL);
        close(out_fd);
        _exit(0);
    }
    int f_attempt = attempt_num > 0 ? attempt_num : 1;
    int64_t f_ts = attempt_ts > 0 ? attempt_ts : now_epoch;
    int persist_reported = 0;
    char last_rec_err[CONFIG_STR_MAX];
    last_rec_err[0] = '\0';
    int had_retry = 0;
    int rec_applied = 0;
    double retry_start = report_mono_ms();
    for (;;) {
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int trc = report_finalize_transition_record(
            cfg, pinned_root_fd, outcome, today_date, now_epoch, f_attempt,
            f_ts, token, &rec_applied, rerr, sizeof(rerr));
        if (trc == STORAGE_OK) {
            break;
        }
        if (trc == STORAGE_ERR_CORRUPT) {
            /* Deterministically corrupt existing evidence: preserve it and
               terminate conservatively without stage-4 confirmation. */
            snprintf(last_rec_err, sizeof(last_rec_err), "%s",
                     rerr[0] ? rerr
                             : "existing report state record is corrupt");
            report_finalize_send_durable_failure(out_fd, outcome,
                                                 last_rec_err);
            report_state_save_error_event(cfg, lang, now_epoch,
                                          last_rec_err);
            close(out_fd);
            _exit(0);
        }
        had_retry = 1;
        snprintf(last_rec_err, sizeof(last_rec_err), "%s",
                 rerr[0] ? rerr : "report state record not persisted");
        if (!persist_reported) {
            report_finalize_msg_t pmsg;
            memset(&pmsg, 0, sizeof(pmsg));
            pmsg.magic = REPORT_FINALIZE_MAGIC;
            pmsg.stage = 3;
            pmsg.outcome = outcome;
            pmsg.success_sent = outcome == REPORT_FINALIZE_SENT ? 1 : 0;
            pmsg.has_state = outcome == REPORT_FINALIZE_SENT ||
                                     outcome == REPORT_FINALIZE_SEND_FAILED ||
                                     outcome == REPORT_FINALIZE_PREP_FAILED;
            pmsg.state = st;
            pmsg.state_save_failed = 1;
            pmsg.state_dirty = 1;
            pmsg.proof_failed = 1;
            snprintf(pmsg.detail, sizeof(pmsg.detail), "%s", last_rec_err);
            snprintf(pmsg.error, sizeof(pmsg.error),
                     "report state record not persisted: %.200s",
                     last_rec_err);
            report_finalize_send_msg(out_fd, &pmsg);
            persist_reported = 1;
        }
        if (report_mono_ms() - retry_start >=
            (double)REPORT_FINALIZE_RECORD_BUDGET_MS) {
            report_finalize_send_durable_failure(out_fd, outcome,
                                                 last_rec_err);
            report_state_save_error_event(cfg, lang, now_epoch,
                                          last_rec_err);
            close(out_fd);
            _exit(0);
        }
        usleep(REPORT_FINALIZE_RECORD_RETRY_MS * 1000);
    }
    /* Confirm only after the date record (including directory fsync) is
       durable. The parent may release shutdown before slower legacy receipt/
       state compatibility output finishes, but never before this ack. */
    {
        report_finalize_msg_t ack;
        memset(&ack, 0, sizeof(ack));
        ack.magic = REPORT_FINALIZE_MAGIC;
        ack.stage = 4;
        ack.outcome = outcome;
        ack.success_sent = outcome == REPORT_FINALIZE_SENT ? 1 : 0;
        ack.has_state = 0;
        report_finalize_send_msg(out_fd, &ack);
    }
    if (outcome == REPORT_FINALIZE_UNKNOWN) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 1;
        msg.outcome = outcome;
        msg.success_sent = 0;
        msg.has_state = 0;
        msg.proof_failed = 0;
        snprintf(msg.error, sizeof(msg.error), "%s",
                 reason && reason[0]
                     ? reason
                     : "report send canceled; delivery outcome unknown");
        report_finalize_send_msg(out_fd, &msg);
        msg.stage = 2;
        report_finalize_send_msg(out_fd, &msg);
        close(out_fd);
        _exit(0);
    }
    if (outcome == REPORT_FINALIZE_SENT) {
        char rec_err[CONFIG_STR_MAX], state_err[64];
        int rec_rc = STORAGE_OK, sav_rc = STORAGE_OK;
        rec_err[0] = '\0';
        state_err[0] = '\0';
        report_persist_delivery_proof_raw(
            cfg, pinned_root_fd, now_epoch, today_date, archive_path, &st,
            &rec_rc, rec_err, sizeof(rec_err), &sav_rc, state_err,
            sizeof(state_err));
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 1;
        msg.outcome = outcome;
        msg.success_sent = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        if (sav_rc != STORAGE_OK) {
            snprintf(msg.detail, sizeof(msg.detail), "%s", state_err);
        } else if (rec_rc != STORAGE_OK) {
            snprintf(msg.detail, sizeof(msg.detail), "receipt: %.200s",
                     rec_err[0] ? rec_err : storage_strerror(rec_rc));
        }
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        /* The date-keyed delivered record written above is the authoritative
           durable proof; receipt/state compatibility output and diagnostic
           events never gate the result or report.lock release. */
        int ssf = (sav_rc != STORAGE_OK) ? 1 : 0;
        char final_detail[CONFIG_STR_MAX];
        report_finalize_detail(rec_rc, rec_err, sav_rc, state_err, STORAGE_OK,
                               NULL, final_detail, sizeof(final_detail));
        memset(&msg, 0, sizeof(msg));
        msg.magic = REPORT_FINALIZE_MAGIC;
        msg.stage = 2;
        msg.outcome = outcome;
        msg.success_sent = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = ssf;
        msg.state_dirty = ssf;
        msg.proof_failed = 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", final_detail);
        if (ssf) {
            snprintf(msg.error, sizeof(msg.error), "%s",
                     final_detail[0] ? final_detail : last_rec_err);
        }
        report_finalize_send_msg(out_fd, &msg);
        char ev_detail[CONFIG_STR_MAX];
        ev_detail[0] = '\0';
        int ev_rc = report_delivery_event(cfg, lang, now_epoch, today_date,
                                          ev_detail, sizeof(ev_detail));
        if (rec_rc != STORAGE_OK || ev_rc != STORAGE_OK ||
            sav_rc != STORAGE_OK || had_retry) {
            char errtmp[CONFIG_STR_MAX];
            if (sav_rc != STORAGE_OK && state_err[0]) {
                snprintf(errtmp, sizeof(errtmp), "%s", state_err);
            } else if (rec_rc != STORAGE_OK && rec_err[0]) {
                snprintf(errtmp, sizeof(errtmp), "receipt: %.200s", rec_err);
            } else if (ev_rc != STORAGE_OK && ev_detail[0]) {
                snprintf(errtmp, sizeof(errtmp), "%s", ev_detail);
            } else if (last_rec_err[0]) {
                snprintf(errtmp, sizeof(errtmp), "%s", last_rec_err);
            } else {
                snprintf(errtmp, sizeof(errtmp),
                         "delivery proof event write failed");
            }
            report_state_save_error_event(cfg, lang, now_epoch, errtmp);
        }
    } else {
        snprintf(msg.error, sizeof(msg.error), "%s",
                 reason && reason[0]
                     ? reason
                     : (outcome == REPORT_FINALIZE_PREP_FAILED
                            ? "report preparation failed"
                            : "report send failed"));
        if (!rec_applied) {
            /* Existing delivered/unknown/intent record or a newer attempt is
               stronger: never downgrade it or write retry state for it. */
            memset(&msg, 0, sizeof(msg));
            msg.magic = REPORT_FINALIZE_MAGIC;
            msg.stage = 1;
            msg.outcome = outcome;
            msg.has_state = 0;
            msg.state_save_failed = 0;
            msg.state_dirty = 0;
            msg.proof_failed = 0;
            snprintf(msg.error, sizeof(msg.error), "%s",
                     reason && reason[0] ? reason : "report failed");
            report_finalize_send_msg(out_fd, &msg);
            report_finalize_test_barrier();
            msg.stage = 2;
            report_finalize_send_msg(out_fd, &msg);
            close(out_fd);
            _exit(0);
        }
        snprintf(st.pending_report_date, sizeof(st.pending_report_date), "%s",
                 today_date);
        st.report_fail_count = f_attempt;
        st.report_last_attempt_epoch = now_epoch;
        int sav_rc = storage_state_save(cfg->storage_dir, &st);
        char sd[64];
        sd[0] = '\0';
        if (sav_rc != STORAGE_OK) {
            snprintf(sd, sizeof(sd), "%s", storage_strerror(sav_rc));
        }
        msg.stage = 1;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", sd);
        report_finalize_send_msg(out_fd, &msg);
        report_finalize_test_barrier();
        msg.stage = 2;
        msg.has_state = 1;
        msg.state = st;
        msg.state_save_failed = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.state_dirty = (sav_rc != STORAGE_OK) ? 1 : 0;
        msg.proof_failed = 0;
        snprintf(msg.detail, sizeof(msg.detail), "%s", sd);
        report_finalize_send_msg(out_fd, &msg);
        report_event(cfg, lang, now_epoch, "report_failed", "error",
                     "event.report_failed", msg.error);
        if (sav_rc != STORAGE_OK || had_retry) {
            report_state_save_error_event(
                cfg, lang, now_epoch,
                sav_rc != STORAGE_OK ? sd : last_rec_err);
        }
    }
    close(out_fd);
    _exit(0);
}

static void report_finalize_read(report_finalize_t *fz) {
    if (!fz || fz->fd < 0 || fz->done || fz->failed) return;
    size_t budget = 8192;
    while (budget > 0 && !fz->done && !fz->failed) {
        size_t need = sizeof(fz->msg) - fz->got;
        size_t want = need < budget ? need : budget;
        ssize_t r = read(fz->fd, ((char *)&fz->msg) + fz->got, want);
        if (r > 0) {
            fz->got += (size_t)r;
            budget -= (size_t)r;
            if (fz->got == sizeof(fz->msg)) {
                if (fz->msg.magic != REPORT_FINALIZE_MAGIC ||
                    (fz->msg.stage != 1 && fz->msg.stage != 2 &&
                     fz->msg.stage != 3 && fz->msg.stage != 4)) {
                    fz->failed = 1;
                    break;
                }
                if (fz->msg.stage == 1) {
                    fz->proof_msg = fz->msg;
                    fz->proof_ready = 1;
                    memset(&fz->msg, 0, sizeof(fz->msg));
                    fz->got = 0;
                    continue;
                }
                if (fz->msg.stage == 3) {
                    fz->persist_failed = 1;
                    snprintf(fz->persist_detail,
                             sizeof(fz->persist_detail), "%s",
                             fz->msg.detail[0] ? fz->msg.detail
                                               : fz->msg.error);
                    memset(&fz->msg, 0, sizeof(fz->msg));
                    fz->got = 0;
                    continue;
                }
                if (fz->msg.stage == 4) {
                    fz->record_msg = fz->msg;
                    fz->record_ready = 1;
                    fz->record_ready_mono = report_mono_ms();
                    memset(&fz->msg, 0, sizeof(fz->msg));
                    fz->got = 0;
                    continue;
                }
                fz->done = 1;
                break;
            }
        } else if (r == 0) {
            fz->failed = 1;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            fz->failed = 1;
        }
    }
    if ((fz->done || fz->failed) && fz->fd >= 0) {
        close(fz->fd);
        fz->fd = -1;
    }
}

static void report_finalize_note_persist_failure(report_finalize_t *fz,
                                                i18n_lang_t lang) {
    if (!fz || !fz->persist_failed || fz->persist_reported) return;
    fz->persist_reported = 1;
    char msg[1024];
    i18n_format_for(lang, msg, sizeof(msg), "report.err.persist_retry",
                    fz->persist_detail[0] ? fz->persist_detail
                                          : "storage unavailable");
    fputs(msg, stderr);
    fflush(stderr);
}

static int report_finalize_step(report_finalize_t *fz) {
    if (!fz) return 1;
    report_finalize_read(fz);
    if (fz->pid > 0) {
        int st = 0;
        pid_t r = waitpid(fz->pid, &st, WNOHANG);
        if (r == fz->pid) {
            fz->pid = 0;
            fz->exited = 1;
            fz->status = st;
        } else if (r < 0 && errno == ECHILD) {
            fz->pid = 0;
            fz->exited = 1;
            fz->status = 1;
        } else if (r < 0 && errno != EINTR) {
            fz->pid = 0;
            fz->exited = 1;
            fz->status = 1;
        }
    }
    if (fz->failed) {
        if (fz->pid > 0) {
            kill(fz->pid, SIGKILL);
            int st = 0;
            for (int i = 0; i < 200; i++) {
                pid_t r = waitpid(fz->pid, &st, WNOHANG);
                if (r == fz->pid || (r < 0 && errno == ECHILD)) break;
                usleep(1000);
            }
            fz->pid = 0;
            fz->exited = 1;
            fz->status = st;
        }
        return 1;
    }
    /* A completed finalizer may still be appending its diagnostic event;
       report.lock must not wait for that. The caller detaches/reaps it. */
    if (fz->done) return 1;
    return 0;
}

static void report_finalize_reap_kill(report_finalize_t *fz) {
    if (!fz) return;
    if (fz->pid > 0) {
        (void)kill(fz->pid, SIGKILL);
        for (int i = 0; i < 200; i++) {
            int st = 0;
            pid_t r = waitpid(fz->pid, &st, WNOHANG);
            if (r == fz->pid || (r < 0 && errno == ECHILD)) break;
            usleep(1000);
        }
        fz->pid = 0;
    }
}

static void report_reap_detached(report_async_t *ctx, int kill_all) {
    if (!ctx) return;
    int kept = 0;
    for (int i = 0; i < ctx->detached_count; i++) {
        pid_t pid = ctx->detached_pids[i];
        if (pid <= 0) continue;
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) continue;
        if (kill_all) {
            (void)kill(pid, SIGKILL);
            for (int k = 0; k < 100; k++) {
                r = waitpid(pid, &st, WNOHANG);
                if (r == pid || (r < 0 && errno == ECHILD)) break;
                usleep(1000);
            }
            if (r == pid || (r < 0 && errno == ECHILD)) continue;
        }
        ctx->detached_pids[kept++] = pid;
    }
    for (int i = kept; i < ctx->detached_count; i++) {
        ctx->detached_pids[i] = 0;
    }
    ctx->detached_count = kept;
}

static void report_reap_event_pids(report_async_t *ctx, int wait_ms,
                                   int kill_remaining, int *out_killed) {
    if (out_killed) *out_killed = 0;
    if (!ctx) return;
    double deadline = report_mono_ms() + (double)(wait_ms > 0 ? wait_ms : 0);
    for (int i = 0; i < ctx->event_pid_count; i++) {
        pid_t pid = ctx->event_pids[i];
        if (pid <= 0) continue;
        for (;;) {
            int st = 0;
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) {
                ctx->event_pids[i] = 0;
                break;
            }
            if (r < 0 && errno == EINTR) continue;
            if (!kill_remaining) break;
            if (wait_ms <= 0 || report_mono_ms() >= deadline) {
                (void)kill(pid, SIGKILL);
                for (int k = 0; k < 100; k++) {
                    int wst = 0;
                    pid_t wr = waitpid(pid, &wst, WNOHANG);
                    if (wr == pid || (wr < 0 && errno == ECHILD)) break;
                    usleep(1000);
                }
                ctx->event_pids[i] = 0;
                if (out_killed) (*out_killed)++;
                break;
            }
            usleep(5000);
        }
    }
    int kept = 0;
    for (int i = 0; i < ctx->event_pid_count; i++) {
        if (ctx->event_pids[i] > 0) {
            ctx->event_pids[kept++] = ctx->event_pids[i];
        }
    }
    for (int i = kept; i < ctx->event_pid_count; i++) {
        ctx->event_pids[i] = 0;
    }
    ctx->event_pid_count = kept;
}

static void report_track_event_pid(report_async_t *ctx, pid_t pid) {
    if (!ctx || pid <= 0) return;
    int st = 0;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) return;
    for (int i = 0; i < (int)(sizeof(ctx->event_pids) /
                              sizeof(ctx->event_pids[0]));
         i++) {
        if (ctx->event_pids[i] <= 0) {
            ctx->event_pids[i] = pid;
            if (i >= ctx->event_pid_count) ctx->event_pid_count = i + 1;
            return;
        }
    }
    /* Extremely unlikely overflow: reap quickly rather than leak. */
    (void)kill(pid, SIGKILL);
    for (int k = 0; k < 100; k++) {
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) break;
        usleep(1000);
    }
}

static void report_detach_finalize_pid(report_async_t *ctx, pid_t pid) {
    if (!ctx || pid <= 0) return;
    int st = 0;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) return;
    for (int i = 0; i < (int)(sizeof(ctx->detached_pids) /
                              sizeof(ctx->detached_pids[0]));
         i++) {
        if (ctx->detached_pids[i] <= 0) {
            ctx->detached_pids[i] = pid;
            if (i >= ctx->detached_count) ctx->detached_count = i + 1;
            return;
        }
    }
    /* Extremely unlikely overflow: reap quickly rather than leak. */
    (void)kill(pid, SIGKILL);
    for (int k = 0; k < 100; k++) {
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) break;
        usleep(1000);
    }
}

static int report_test_fail_launch_once(void) {
    const char *e = util_test_env("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
    static int used = 0;
    if (!e || e[0] == '\0') {
        used = 0;
        return 0;
    }
    long n = strtol(e, NULL, 10);
    if (n > 0 && used < n) {
        used++;
        return 1;
    }
    return 0;
}

static int report_finalize_launch(const config_t *cfg, i18n_lang_t lang,
                                  report_finalize_t *fz) {
    if (!cfg || !fz) return -1;
    if (report_test_fail_launch_once()) return -1;
    int root_fd = storage_active_root_dup_fd(cfg->storage_dir);
    if (root_fd < 0) return -1;
    int pfd[2];
    if (pipe(pfd) != 0) {
        close(root_fd);
        return -1;
    }
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        close(root_fd);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        report_finalize_child_run(cfg, lang, fz->now_epoch, fz->outcome,
                                  fz->reason, fz->today_date, fz->archive_path,
                                  &fz->state, fz->attempt_num, fz->attempt_ts,
                                  fz->attempt_token, pfd[1], root_fd,
                                  parent_pid);
        _exit(1);
    }
    close(root_fd);
    close(pfd[1]);
    fz->pid = pid;
    fz->fd = pfd[0];
    fz->got = 0;
    fz->done = 0;
    fz->failed = 0;
    fz->exited = 0;
    fz->status = 0;
    fz->launch_pending = 0;
    return 0;
}

static int report_finalize_start_ex(const config_t *cfg, i18n_lang_t lang,
                                    int64_t now_epoch, int outcome,
                                    const char *reason,
                                    report_async_t *ctx) {
    if (!cfg || !ctx) return -1;
    report_finalize_t *fz = calloc(1, sizeof(*fz));
    if (!fz) return -1;
    fz->pid = 0;
    fz->fd = -1;
    fz->launch_pending = 1;
    fz->outcome = outcome;
    fz->now_epoch = now_epoch;
    snprintf(fz->today_date, sizeof(fz->today_date), "%s", ctx->today_date);
    snprintf(fz->archive_path, sizeof(fz->archive_path), "%s",
             ctx->archive_path);
    if (reason) snprintf(fz->reason, sizeof(fz->reason), "%s", reason);
    fz->attempt_num = ctx->attempt_num > 0 ? ctx->attempt_num : 1;
    fz->attempt_ts = ctx->attempt_ts >= 0 ? ctx->attempt_ts : now_epoch;
    fz->attempt_token = ctx->attempt_token;
    fz->state = ctx->state;
    fz->started_mono_ms = report_mono_ms();
    fz->next_launch_mono = 0;
    fz->launch_attempts = 0;
    fz->relaunch_count = 0;
    fz->record_ready_mono = 0;
    ctx->finalize = fz;
    ctx->phase = REPORT_PHASE_FINALIZE;
    if (report_finalize_launch(cfg, lang, fz) != 0) {
        fz->launch_pending = 1;
    }
    return 0;
}

void report_async_init(report_async_t *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    storage_state_init(&ctx->state);
    ctx->phase = REPORT_PHASE_NONE;
    ctx->prep = NULL;
    ctx->finalize = NULL;
    ctx->bg_reconcile = NULL;
    ctx->lock_holder_fd = -1;
    ctx->lock_fd = -1;
    ctx->lock_sock = -1;
}

#ifdef MTRTOOL_TEST_HOOKS
int report_test_recv_lock_fd(const char *storage_dir, int sock,
                             int *out_lock_fd, int *out_failed,
                             int *out_held, int *out_lock_sock) {
    config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (storage_dir) {
        snprintf(cfg.storage_dir, sizeof(cfg.storage_dir), "%s", storage_dir);
    }
    cfg.storage_enabled = 1;
    report_async_t ctx;
    report_async_init(&ctx);
    ctx.lock_sock = sock;
    report_try_recv_lock_fd(&cfg, &ctx);
    if (out_lock_fd) *out_lock_fd = ctx.lock_fd;
    if (out_failed) *out_failed = ctx.lock_fd_failed;
    if (out_held) *out_held = ctx.lock_held;
    if (out_lock_sock) *out_lock_sock = ctx.lock_sock;
    if (ctx.lock_root_path[0] != '\0') {
        storage_active_root_release(ctx.lock_root_path);
        ctx.lock_root_path[0] = '\0';
    }
    if (ctx.lock_fd >= 0) {
        close(ctx.lock_fd);
        ctx.lock_fd = -1;
    }
    if (ctx.lock_sock >= 0) {
        close(ctx.lock_sock);
        ctx.lock_sock = -1;
    }
    return 0;
}
#endif

int report_async_begin(const config_t *cfg, i18n_lang_t lang,
                       int64_t now_epoch, int daily_hour, int daily_min,
                       int retry_interval_seconds, int max_attempts,
                       int manual, report_async_t *ctx,
                       report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || now_epoch < 0) {
        return STORAGE_ERR_INVALID;
    }
    memset(res, 0, sizeof(*res));
    report_reap_detached(ctx, 0);
    report_reap_event_pids(ctx, 0, 0, NULL);
    if (ctx->in_flight) return 0;
    double mono = report_mono_ms();
    char today[16];
    report_state_format_today_date(now_epoch, today);
    if (ctx->scan_incomplete_until_mono > 0) {
        if (mono < ctx->scan_incomplete_until_mono) return 0;
        ctx->scan_incomplete_until_mono = 0;
    }
    if (ctx->corrupt_retry_until_mono > 0) {
        if (mono < ctx->corrupt_retry_until_mono) return 0;
        ctx->corrupt_retry_until_mono = 0;
    }
    if (ctx->pending_block_date[0] != '\0') {
        if (ctx->pending_block_until_mono > 0 &&
            mono >= ctx->pending_block_until_mono) {
            ctx->pending_block_date[0] = '\0';
            ctx->pending_block_until_mono = 0;
        } else if (strcmp(today, ctx->pending_block_date) == 0) {
            /* Suppress only the affected report date; clock rollback to a
               different date or later days is not blocked. */
            if (mono < ctx->pending_block_until_mono) return 0;
        }
    }
    if (ctx->next_begin_mono > 0) {
        if (mono < ctx->next_begin_mono) return 0;
        ctx->next_begin_mono = 0;
    }
    if (feishu_has_async()) return 0;
    /* Cheap, entirely local due check using the cached state/time. This is
       the sampling-loop fast path: no report.lock open/PID write, no state
       read/merge, no receipt/event reconciliation and no storage I/O. The
       async preparation worker repeats the check under report.lock. */
    if (!manual) {
        char tbuf[16];
        int is_retry = 0;
        if (!report_should_attempt(&ctx->state, now_epoch, daily_hour,
                                   daily_min, retry_interval_seconds,
                                   max_attempts, tbuf, &is_retry)) {
            return 0;
        }
    }
    uint64_t attempt_token = report_record_token_new(now_epoch);
    ctx->attempt_token = attempt_token;
    ctx->attempt_num = 0;
    ctx->attempt_ts = 0;
    int pfd[2], cpipe[2], lsock[2];
    if (pipe(pfd) != 0) return STORAGE_ERR_IO;
    if (pipe(cpipe) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return STORAGE_ERR_IO;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lsock) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        close(cpipe[0]);
        close(cpipe[1]);
        return STORAGE_ERR_IO;
    }
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    int sfl = fcntl(lsock[0], F_GETFL, 0);
    if (sfl >= 0) (void)fcntl(lsock[0], F_SETFL, sfl | O_NONBLOCK);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(cpipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(cpipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(lsock[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(lsock[1], F_SETFD, FD_CLOEXEC);
    pid_t parent_pid = getpid();
    int seed_dirty = ctx->state_dirty ? 1 : 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        close(cpipe[0]);
        close(cpipe[1]);
        close(lsock[0]);
        close(lsock[1]);
        return STORAGE_ERR_IO;
    }
    if (pid == 0) {
        close(pfd[0]);
        close(cpipe[1]);
        close(lsock[0]);
        report_prep_child_run(cfg, lang, now_epoch, pfd[1], cpipe[0],
                              lsock[1], parent_pid, REPORT_MODE_REPORT,
                              &ctx->state, seed_dirty, daily_hour, daily_min,
                              retry_interval_seconds, max_attempts,
                              attempt_token, manual);
        _exit(1);
    }
    close(pfd[1]);
    close(cpipe[0]);
    close(lsock[1]);
    report_prep_t *pr = calloc(1, sizeof(*pr));
    if (!pr) {
        kill(pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        close(pfd[0]);
        close(cpipe[1]);
        close(lsock[0]);
        return STORAGE_ERR_NOMEM;
    }
    ctx->lock_sock = lsock[0];
    pr->pid = pid;
    pr->fd = pfd[0];
    pr->control_fd = cpipe[1];
    ctx->prep = pr;
    ctx->phase = REPORT_PHASE_PREP;
    ctx->now_epoch = now_epoch;
    snprintf(ctx->today_date, sizeof(ctx->today_date), "%s", today);
    ctx->next_begin_epoch = 0;
    ctx->next_begin_mono = 0;
    ctx->in_flight = 1;
    res->attempted = 1;
    res->in_flight = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s", today);
    return STORAGE_OK;
}

static void report_async_apply_finalize_state(
    report_async_t *ctx, const report_finalize_msg_t *msg) {
    if (!msg->has_state) return;
    ctx->state = msg->state;
    if (msg->state_save_failed || msg->state_dirty) {
        report_note_dirty(ctx, &ctx->state, msg->detail);
    } else {
        report_mark_clean(ctx);
    }
}

static int report_async_queue_finalize(const config_t *cfg,
                                       i18n_lang_t lang, int64_t now_epoch,
                                       report_async_t *ctx,
                                       report_attempt_result_t *res,
                                       int outcome, const char *reason) {
    if (report_finalize_start_ex(cfg, lang, now_epoch, outcome, reason,
                                 ctx) == 0) {
        return 0;
    }
    report_fill_result_common(res, now_epoch);
    res->sent = 0;
    snprintf(res->error, sizeof(res->error), "%s",
             "report finalization queue failed");
    ctx->in_flight = 0;
    ctx->phase = REPORT_PHASE_NONE;
    report_release_lock(ctx);
    return 1;
}

static int report_async_queue_prep_failed(const config_t *cfg,
                                          i18n_lang_t lang, int64_t now_epoch,
                                          report_async_t *ctx,
                                          report_attempt_result_t *res,
                                          const char *reason) {
    if (report_prep_ensure_lock(cfg, ctx)) {
        return report_async_queue_finalize(
            cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_PREP_FAILED,
            reason);
    }
    /* No confirmed report.lock ownership: never launch a finalizer that
       could overwrite another sender's intent/delivered record without the
       lock. Record only a diagnostic and keep the on-disk evidence intact. */
    report_fill_result_common(res, now_epoch);
    if (ctx->today_date[0] != '\0') {
        snprintf(res->today_date, sizeof(res->today_date), "%s",
                 ctx->today_date);
    }
    res->attempted = 1;
    res->sent = 0;
    res->archived = 0;
    (void)reason;
    snprintf(res->error, sizeof(res->error),
             "prep failed; report.lock not held");
    ctx->next_begin_mono = report_mono_ms() + 1000.0;
    ctx->in_flight = 0;
    ctx->phase = REPORT_PHASE_NONE;
    report_release_lock(ctx);
    return 1;
}

/* Normal-path finalizer gave up within its bounded retry/time budget: keep
 * existing on-disk intent/evidence untouched, clear in-flight state, release
 * report.lock, suppress automatic retries of this date in this ctx, and log
 * a best-effort diagnostic event. */
static int report_async_durable_failure_terminal(
    const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
    report_async_t *ctx, report_attempt_result_t *res, const char *detail,
    int kill_child, int write_event) {
    report_fill_result_common(res, now_epoch);
    res->attempted = 1;
    res->sent = 0;
    res->state_save_failed = 1;
    res->durable_failure = 1;
    res->pending_unconfirmed = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s",
             ctx->today_date);
    snprintf(res->pending_date, sizeof(res->pending_date), "%s",
             ctx->today_date[0] ? ctx->today_date : res->today_date);
    res->archived = ctx->archive_path[0] ? 1 : 0;
    snprintf(res->archive_path, sizeof(res->archive_path), "%s",
             ctx->archive_path);
    const char *d = detail && detail[0] ? detail : "finalization failed";
    snprintf(res->error, sizeof(res->error), "report finalization failed: %.300s",
             d);
    snprintf(res->state_error, sizeof(res->state_error), "%.300s", d);
    if (res->today_date[0] != '\0') {
        snprintf(ctx->pending_block_date, sizeof(ctx->pending_block_date),
                 "%s", res->today_date);
        ctx->pending_block_until_mono =
            report_mono_ms() + 24.0 * 3600.0 * 1000.0;
    }
    report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
    pid_t fpid = 0;
    int fdone = 0;
    if (fz) {
        fpid = fz->pid;
        fdone = fz->done;
        if (kill_child && fz->pid > 0) report_finalize_reap_kill(fz);
        report_finalize_free(fz);
        ctx->finalize = NULL;
    }
    ctx->in_flight = 0;
    ctx->phase = REPORT_PHASE_NONE;
    report_release_lock(ctx);
    if (fdone && fpid > 0) report_detach_finalize_pid(ctx, fpid);
    if (write_event) {
        pid_t ep = report_state_save_error_event_spawn(cfg, lang, now_epoch,
                                                       d);
        if (ep > 0) {
            report_track_event_pid(ctx, ep);
        } else if (ep < 0 && cfg && cfg->storage_enabled) {
            report_event_not_persisted(lang, "storage_error");
        }
    }
    return 1;
}

int report_async_poll(const config_t *cfg, i18n_lang_t lang,
                      int64_t now_epoch, report_async_t *ctx,
                      report_attempt_result_t *res) {
    if (!cfg || !ctx || !res || !ctx->in_flight) return 0;
    report_reap_detached(ctx, 0);
    report_reap_event_pids(ctx, 0, 0, NULL);
    report_try_recv_lock_fd(cfg, ctx);
    if (ctx->phase == REPORT_PHASE_PREP) {
        report_prep_t *pr = (report_prep_t *)ctx->prep;
        if (!pr) {
            return report_async_queue_prep_failed(
                cfg, lang, now_epoch, ctx, res, "prep failed");
        }
        if (!report_prep_step(pr)) return 0;
        /* If an alert owns the single in-flight Feishu job, keep the
           prepared result and wait for it to be polled/finished; never
           attempt the report send while BUSY (which would consume an
           attempt). The daemon still polls the alert job while we are in
           preparation. */
        if (feishu_has_async()) return 0;
        report_fill_result_common(res, now_epoch);
        snprintf(res->today_date, sizeof(res->today_date), "%s",
                 ctx->today_date);
        if (pr->failed || !pr->have_header) {
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_prep_failed(
                cfg, lang, now_epoch, ctx, res, "prep failed");
        }
        report_prep_msg_t *pm = &pr->msg;
        if (pm->attempt_num > 0) ctx->attempt_num = pm->attempt_num;
        if (pm->attempt_ts > 0) ctx->attempt_ts = pm->attempt_ts;
        if (pm->attempt_token != 0) ctx->attempt_token = pm->attempt_token;
        if (pm->lock_held &&
            !(ctx->lock_held && ctx->lock_fd >= 0)) {
            /* The prep child claims the lock is held, but no lock fd was
               received (missing/truncated SCM_RIGHTS). Never start curl
               without confirming the lock; abort safely and restore this
               attempt's intent so the date remains retryable. */
            report_try_recv_lock_fd(cfg, ctx);
            if (!(ctx->lock_held && ctx->lock_fd >= 0)) {
                if (pr->control_fd >= 0) {
                    close(pr->control_fd);
                    pr->control_fd = -1;
                }
                if (pr->fd >= 0) {
                    close(pr->fd);
                    pr->fd = -1;
                }
                if (pr->pid > 0) {
                    (void)kill(pr->pid, SIGKILL);
                    int st = 0;
                    for (int i = 0; i < 2000; i++) {
                        pid_t r = waitpid(pr->pid, &st, WNOHANG);
                        if (r == pr->pid || (r < 0 && errno == ECHILD)) {
                            pr->pid = 0;
                            break;
                        }
                        usleep(1000);
                    }
                }
                report_prep_free(pr);
                ctx->prep = NULL;
                if (ctx->lock_sock >= 0) {
                    close(ctx->lock_sock);
                    ctx->lock_sock = -1;
                }
                char rerr[CONFIG_STR_MAX];
                rerr[0] = '\0';
                int rrc = report_restore_cancelled_intent_locked(
                    cfg, ctx, 1000, rerr, sizeof(rerr));
                res->attempted = 1;
                res->sent = 0;
                res->archived = 0;
                snprintf(res->error, sizeof(res->error), "%s",
                         "report lock fd not received; refusing send");
                if (rrc != STORAGE_OK) {
                    res->state_save_failed = 1;
                    snprintf(res->state_error,
                             sizeof(res->state_error), "%s",
                             rerr[0] ? rerr : "report state record failed");
                }
                ctx->next_begin_mono = report_mono_ms() + 1000.0;
                ctx->in_flight = 0;
                ctx->phase = REPORT_PHASE_NONE;
                report_release_lock(ctx);
                return 1;
            }
        }
        if (pm->lock_held) {
            ctx->lock_holder_pid = pr->pid;
            ctx->lock_holder_fd = pr->control_fd;
            pr->pid = 0;
            pr->control_fd = -1;
            ctx->lock_held = 1;
        }
        if (pm->has_state) {
            ctx->state = pm->state;
            if (pm->state_save_failed) {
                report_note_dirty(ctx, &ctx->state, pm->state_error);
            } else {
                report_mark_clean(ctx);
            }
        }
        if (pm->lock_failed) {
            res->attempted = 0;
            if (pm->rc == STORAGE_ERR_LOCKED) {
                ctx->next_begin_mono = report_mono_ms() + 1000.0;
            } else {
                res->error_code = pm->rc != STORAGE_OK ? pm->rc : STORAGE_ERR_IO;
                snprintf(res->error, sizeof(res->error), "%s",
                         storage_strerror(pm->rc));
                ctx->next_begin_mono = report_mono_ms() + 1000.0;
            }
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->not_due) {
            res->attempted = 0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->already_sent) {
            res->already_sent = 1;
            res->attempted = 0;
            if (pm->state_save_failed) {
                res->state_save_failed = 1;
                snprintf(res->error, sizeof(res->error), "%s",
                         pm->state_error);
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         pm->state_error);
            }
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->state_corrupt) {
            res->attempted = 0;
            res->state_corrupt = 1;
            snprintf(res->corrupt_entry, sizeof(res->corrupt_entry), "%s",
                     pm->corrupt_entry);
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     pm->pending_date[0] ? pm->pending_date
                                         : ctx->today_date);
            snprintf(res->error, sizeof(res->error), "%s",
                     "report state record corrupt/unreadable");
            ctx->corrupt_retry_until_mono = report_mono_ms() + 60000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->pending_unconfirmed) {
            res->attempted = 0;
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     pm->pending_date[0] ? pm->pending_date
                                         : ctx->today_date);
            snprintf(res->error, sizeof(res->error), "%s",
                     "unconfirmed report delivery requires manual decision");
            const char *pd = res->pending_date[0] ? res->pending_date
                                                  : ctx->today_date;
            snprintf(ctx->pending_block_date,
                     sizeof(ctx->pending_block_date), "%s", pd);
            ctx->pending_block_until_mono = report_mono_ms() + 60000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->intent_failed) {
            res->attempted = 1;
            res->sent = 0;
            res->archived = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     pm->error[0] ? pm->error
                                  : "report state record not persisted");
            ctx->next_begin_mono =
                report_mono_ms() +
                (double)REPORT_RETRY_INTERVAL_SECONDS * 1000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (pm->reconcile_incomplete) {
            res->attempted = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     "delivery evidence scan incomplete");
            ctx->scan_incomplete_until_mono = report_mono_ms() + 300000.0;
            report_prep_free(pr);
            ctx->prep = NULL;
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        res->meta = pm->meta;
        res->window_start = pm->meta.window_start;
        res->window_end = pm->meta.window_end;
        if (pm->rc != STORAGE_OK) {
            char err[CONFIG_STR_MAX];
            snprintf(err, sizeof(err), "%s",
                     pm->error[0] ? pm->error : storage_strerror(pm->rc));
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_prep_failed(cfg, lang, now_epoch, ctx,
                                                  res, err);
        }
        if (!pm->has_data) {
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_SKIPPED, NULL);
        }
        if (!pm->archived) {
            char err[CONFIG_STR_MAX];
            snprintf(err, sizeof(err), "%s",
                     pm->error[0] ? pm->error : "archive failed");
            res->archived = 0;
            report_prep_free(pr);
            ctx->prep = NULL;
            return report_async_queue_prep_failed(cfg, lang, now_epoch, ctx,
                                                  res, err);
        }
        res->archived = 1;
        snprintf(res->archive_path, sizeof(res->archive_path), "%s",
                 pm->archive_path);
        snprintf(ctx->archive_path, sizeof(ctx->archive_path), "%s",
                 pm->archive_path);
        char send_err[CONFIG_STR_MAX];
        send_err[0] = '\0';
        char *text = pr->text;
        pr->text = NULL;
        int src = feishu_send_text_async(cfg, text ? text : "", send_err,
                                         sizeof(send_err));
        free(text);
        report_prep_free(pr);
        ctx->prep = NULL;
        if (src != MTRTOOL_OK) {
            char err[CONFIG_STR_MAX];
            snprintf(err, sizeof(err), "%s",
                     send_err[0]
                         ? send_err
                         : mtrtool_status_str((mtrtool_status_t)src));
            return report_async_queue_finalize(
                cfg, lang, now_epoch, ctx, res, REPORT_FINALIZE_SEND_FAILED,
                err);
        }
        ctx->phase = REPORT_PHASE_SEND;
        return 0;
    }
    if (ctx->phase == REPORT_PHASE_FINALIZE) {
        report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
        if (!fz) {
            report_fill_result_common(res, now_epoch);
            res->archived = 1;
            snprintf(res->error, sizeof(res->error), "%s",
                     "report finalization failed");
            ctx->in_flight = 0;
            ctx->phase = REPORT_PHASE_NONE;
            report_release_lock(ctx);
            return 1;
        }
        if (fz->launch_pending) {
            double now = report_mono_ms();
            if (now < fz->next_launch_mono) return 0;
            if (report_finalize_launch(cfg, lang, fz) != 0) {
                fz->launch_pending = 1;
                fz->launch_attempts++;
                fz->next_launch_mono =
                    now + REPORT_FINALIZE_NORMAL_LAUNCH_RETRY_MS;
                if (now - fz->started_mono_ms >=
                        (double)REPORT_FINALIZE_LAUNCH_BUDGET_MS ||
                    fz->launch_attempts >= 1000) {
                    return report_async_durable_failure_terminal(
                        cfg, lang, now_epoch, ctx, res,
                        "finalizer launch failed", 1, 1);
                }
                return 0;
            }
            fz->launch_pending = 0;
            fz->next_launch_mono = 0;
        }
        if (!report_finalize_step(fz)) {
            report_finalize_note_persist_failure(fz, lang);
            double now = report_mono_ms();
            if (now - fz->started_mono_ms >=
                    (double)REPORT_FINALIZE_NORMAL_BUDGET_MS &&
                !fz->proof_ready && !fz->record_ready && !fz->done) {
                return report_async_durable_failure_terminal(
                    cfg, lang, now_epoch, ctx, res, "finalizer timed out", 1,
                    1);
            }
            if (now - fz->started_mono_ms >=
                (double)REPORT_FINALIZE_NORMAL_BUDGET_MS) {
                if (fz->pid > 0 && !fz->done) report_finalize_reap_kill(fz);
            } else {
                return 0;
            }
        } else {
            report_finalize_note_persist_failure(fz, lang);
        }
        if (fz->failed && !fz->done && !fz->proof_ready &&
            !fz->record_ready) {
            /* Finalizer died before a durable stage: relaunch it rather than
               releasing report.lock without proof/retry state, bounded by
               attempt count and time budget. */
            fz->relaunch_count++;
            if (fz->relaunch_count > REPORT_FINALIZE_RELAUNCH_MAX ||
                report_mono_ms() - fz->started_mono_ms >=
                    (double)REPORT_FINALIZE_RELAUNCH_BUDGET_MS) {
                return report_async_durable_failure_terminal(
                    cfg, lang, now_epoch, ctx, res,
                    "finalizer exited before persisting record", 0, 1);
            }
            fz->failed = 0;
            fz->exited = 0;
            fz->got = 0;
            fz->fd = -1;
            fz->pid = 0;
            fz->launch_pending = 1;
            fz->next_launch_mono =
                report_mono_ms() + REPORT_FINALIZE_NORMAL_LAUNCH_RETRY_MS;
            return 0;
        }
        report_fill_result_common(res, now_epoch);
        const report_finalize_msg_t *rm = NULL;
        if (fz->done) {
            rm = &fz->msg;
        } else if (fz->proof_ready) {
            rm = &fz->proof_msg;
        } else if (fz->record_ready) {
            rm = &fz->record_msg;
        }
        if (rm && rm->durable_failure) {
            char det[CONFIG_STR_MAX];
            snprintf(det, sizeof(det), "%s",
                     rm->error[0] ? rm->error : rm->detail);
            return report_async_durable_failure_terminal(
                cfg, lang, now_epoch, ctx, res, det, 0, 0);
        }
        int outcome = rm ? rm->outcome : REPORT_FINALIZE_SEND_FAILED;
        res->archived =
            (outcome == REPORT_FINALIZE_SENT ||
             outcome == REPORT_FINALIZE_SEND_FAILED)
                ? 1
                : 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s",
                 ctx->today_date);
        snprintf(res->archive_path, sizeof(res->archive_path), "%s",
                 ctx->archive_path);
        if (!rm) {
            res->sent = 0;
            snprintf(res->error, sizeof(res->error), "%s",
                     "report finalization failed");
        } else if (outcome == REPORT_FINALIZE_SENT) {
            if (rm->has_state) {
                report_async_apply_finalize_state(ctx, rm);
            }
            res->sent = 1;
            if (rm->state_save_failed) {
                res->state_save_failed = 1;
                snprintf(res->error, sizeof(res->error), "%s", rm->detail);
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         rm->detail);
            }
        } else if (outcome == REPORT_FINALIZE_SKIPPED) {
            if (rm->has_state) ctx->state = rm->state;
            res->no_data = 1;
            res->sent = 0;
        } else if (outcome == REPORT_FINALIZE_UNKNOWN) {
            res->sent = 0;
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     ctx->today_date);
            snprintf(ctx->pending_block_date,
                     sizeof(ctx->pending_block_date), "%s",
                     ctx->today_date);
            ctx->pending_block_until_mono = report_mono_ms() + 60000.0;
            snprintf(res->error, sizeof(res->error), "%s",
                     rm->error[0] ? rm->error
                                  : "delivery outcome unknown");
        } else {
            if (rm->has_state) report_async_apply_finalize_state(ctx, rm);
            res->sent = 0;
            snprintf(res->error, sizeof(res->error), "%s", rm->error);
            if (rm->state_save_failed) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         rm->detail);
            }
        }
        pid_t fpid = fz->pid;
        int fdone = fz->done;
        report_finalize_free(fz);
        ctx->finalize = NULL;
        if (fdone && fpid > 0) {
            report_detach_finalize_pid(ctx, fpid);
        }
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
        return 1;
    }
    if (ctx->phase != REPORT_PHASE_SEND) return 0;
    if (feishu_has_async()) {
        if (!feishu_poll_async()) return 0;
    }
    report_fill_result_common(res, now_epoch);
    res->archived = 1;
    snprintf(res->today_date, sizeof(res->today_date), "%s",
             ctx->today_date);
    snprintf(res->archive_path, sizeof(res->archive_path), "%s",
             ctx->archive_path);
    int send_success = (feishu_async_state() == FEISHU_ASYNC_SUCCESS);
    int send_definite_failure =
        send_success ? 0 : feishu_last_failure_definite();
    char reason[CONFIG_STR_MAX];
    reason[0] = '\0';
    if (!send_success) {
        const char *r = feishu_async_message();
        snprintf(reason, sizeof(reason), "%s",
                 r && r[0] ? r : mtrtool_status_str(MTRTOOL_ERR_IO));
    }
    int outcome;
    if (send_success) {
        outcome = REPORT_FINALIZE_SENT;
    } else if (send_definite_failure) {
        outcome = REPORT_FINALIZE_SEND_FAILED;
    } else {
        /* Timeout / interrupted / unusable response may still have reached
           Feishu: record unknown and never auto-retry this date. */
        outcome = REPORT_FINALIZE_UNKNOWN;
    }
    if (report_finalize_start_ex(cfg, lang, now_epoch, outcome,
                                 send_success ? NULL : reason, ctx) != 0) {
        res->sent = 0;
        snprintf(res->error, sizeof(res->error), "%s",
                 "report finalization queue failed");
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
        return 1;
    }
    return 0;
}

static void report_bg_reap_kill(int *pid) {
    if (!pid || *pid <= 0) return;
    int st = 0;
    pid_t r = waitpid(*pid, &st, WNOHANG);
    if (r == *pid || (r < 0 && errno == ECHILD)) {
        *pid = 0;
        return;
    }
    kill(*pid, SIGKILL);
    for (int i = 0; i < 20; i++) {
        r = waitpid(*pid, &st, WNOHANG);
        if (r == *pid || (r < 0 && errno == ECHILD)) break;
        usleep(1000);
    }
    *pid = 0;
}

static int report_finalize_poll_budget(report_finalize_t *fz, int budget_ms) {
    if (!fz) return 1;
    int loops = budget_ms / 5;
    if (loops < 1) loops = 1;
    for (int i = 0; i < loops; i++) {
        if (report_finalize_step(fz)) return 1;
        if (fz->pid <= 0 && !fz->done && !fz->failed) return 1;
        usleep(5000);
    }
    return report_finalize_step(fz);
}

static int report_finalize_apply_cancel_ctx(report_async_t *ctx,
                                           const report_finalize_msg_t *msg) {
    if (!ctx || !msg) return STORAGE_ERR_IO;
    int outcome = msg->outcome;
    int rc = STORAGE_OK;
    if (msg->durable_failure ||
        (outcome == REPORT_FINALIZE_SENT && msg->proof_failed)) {
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) return rc;
    if (outcome == REPORT_FINALIZE_SENT ||
        outcome == REPORT_FINALIZE_SEND_FAILED ||
        outcome == REPORT_FINALIZE_PREP_FAILED) {
        if (msg->has_state) report_async_apply_finalize_state(ctx, msg);
    } else if (outcome == REPORT_FINALIZE_SKIPPED && msg->has_state) {
        ctx->state = msg->state;
    }
    return STORAGE_OK;
}

#define REPORT_FINALIZE_PERSIST_WAIT_MS 3000

static int report_cancel_finish_finalize(const config_t *cfg,
                                         i18n_lang_t lang, int64_t now_epoch,
                                         report_async_t *ctx,
                                         report_finalize_t *fz,
                                         int event_budget_ms) {
    if (!fz) return STORAGE_OK;
    double start_ms = report_mono_ms();
    if (fz->launch_pending && cfg) {
        for (;;) {
            if (report_finalize_launch(cfg, lang, fz) == 0) {
                fz->launch_pending = 0;
                break;
            }
            fz->launch_pending = 1;
            if (report_mono_ms() - start_ms >=
                (double)REPORT_FINALIZE_LAUNCH_RETRY_MS) {
                break;
            }
            usleep(5000);
        }
    }
    if (fz->launch_pending) {
        snprintf(fz->persist_detail, sizeof(fz->persist_detail),
                 "finalizer launch failed");
        fz->persist_failed = 1;
        report_finalize_note_persist_failure(fz, lang);
        return STORAGE_ERR_IO;
    }
    double deadline = start_ms + (double)REPORT_FINALIZE_PERSIST_WAIT_MS;
    /* Wait for the finalizer's full result within the bounded budget so
       legacy receipt/state output can finish when it is fast, but stop
       waiting as soon as the worker proves a durable date record (stage 4)
       or reports failure. The stage-4 ack is only sent after the record's
       directory fsync succeeded, so it is safe durable proof; a merely
       visible un-fsynced record is never accepted. */
    if (!fz->record_ready && !fz->proof_ready && !fz->done && !fz->failed) {
        while (!fz->record_ready && !fz->proof_ready && !fz->done &&
               !fz->failed &&
               report_mono_ms() < deadline) {
            report_try_recv_lock_fd(cfg, ctx);
            (void)report_finalize_step(fz);
            report_finalize_note_persist_failure(fz, lang);
            if (fz->record_ready || fz->proof_ready || fz->done ||
                fz->failed)
                break;
            usleep(5000);
        }
    }
    if (fz->record_ready || fz->proof_ready || fz->done) {
        int rc = STORAGE_OK;
        int remaining = (int)(deadline - report_mono_ms());
        if (remaining < 0) remaining = 0;
        int poll_budget = event_budget_ms > 0 ? event_budget_ms : 0;
        if (poll_budget > remaining) poll_budget = remaining;
        /* Stage-4 confirms the durable date record. Legacy receipt/state
           output is best effort from here on: allow at most a short bounded
           grace period for it, never the whole shutdown budget. */
        if (fz->record_ready && !fz->proof_ready && !fz->done &&
            !fz->failed) {
            double tail = report_mono_ms() +
                          (double)REPORT_FINALIZE_TAIL_BUDGET_MS;
            if (tail > deadline) tail = deadline;
            while (!fz->proof_ready && !fz->done && !fz->failed &&
                   report_mono_ms() < tail) {
                (void)report_finalize_step(fz);
                report_finalize_note_persist_failure(fz, lang);
                if (fz->proof_ready || fz->done || fz->failed) break;
                usleep(5000);
            }
        }
        if (fz->proof_ready && !fz->record_ready && !fz->done &&
            !fz->failed && poll_budget > 0) {
            (void)report_finalize_poll_budget(fz, poll_budget);
        }
        if (fz->done && fz->pid > 0 && !fz->exited) {
            int ew = 0;
            double ws = report_mono_ms();
            while (fz->pid > 0 && !fz->exited && ew < poll_budget) {
                (void)report_finalize_step(fz);
                if (fz->pid <= 0 || fz->exited) break;
                usleep(5000);
                ew = (int)(report_mono_ms() - ws);
                if (ew <= 0) ew = 1;
            }
        }
        const report_finalize_msg_t *rm = NULL;
        if (fz->done) {
            rm = &fz->msg;
        } else if (fz->proof_ready) {
            rm = &fz->proof_msg;
        } else if (fz->record_ready) {
            rm = &fz->record_msg;
        }
        rc = report_finalize_apply_cancel_ctx(ctx, rm);
        if (fz->pid > 0) report_finalize_reap_kill(fz);
        return rc;
    }
    /* No durable acknowledgement within the bounded budget (slow/stuck fsync
       or worker died): never accept a merely visible record and never run a
       synchronous parent persistence fallback. */
    if (fz->pid > 0) {
        report_finalize_note_persist_failure(fz, lang);
        report_finalize_reap_kill(fz);
    }
    if (!fz->persist_failed) {
        snprintf(fz->persist_detail, sizeof(fz->persist_detail),
                 "finalization unconfirmed");
        fz->persist_failed = 1;
    }
    report_finalize_note_persist_failure(fz, lang);
    (void)now_epoch;
    return STORAGE_ERR_IO;
}

int report_async_cancel_at(const config_t *cfg, i18n_lang_t lang,
                           int64_t now_epoch, report_async_t *ctx) {
    if (!ctx) return STORAGE_OK;
    int cancel_rc = STORAGE_OK;
    report_try_recv_lock_fd(cfg, ctx);
    if (ctx->phase == REPORT_PHASE_PREP) {
        report_prep_t *pr = (report_prep_t *)ctx->prep;
        int child_terminated = 1;
        if (pr) {
            if (pr->fd >= 0) close(pr->fd);
            pr->fd = -1;
            if (pr->pid > 0) {
                pid_t pid = pr->pid;
                (void)kill(pid, SIGKILL);
                child_terminated = 0;
                for (int i = 0; i < 2000; i++) {
                    int st = 0;
                    report_try_recv_lock_fd(cfg, ctx);
                    pid_t r = waitpid(pid, &st, WNOHANG);
                    if (r == pr->pid || (r < 0 && errno == ECHILD)) {
                        pr->pid = 0;
                        child_terminated = 1;
                        break;
                    }
                    usleep(1000);
                }
                if (!child_terminated && pr->pid > 0) {
                    (void)kill(pr->pid, SIGKILL);
                    /* Bounded extra grace; never report success while the
                       prep worker is still alive. */
                    for (int i = 0; i < 1000; i++) {
                        int st = 0;
                        report_try_recv_lock_fd(cfg, ctx);
                        pid_t r = waitpid(pr->pid, &st, WNOHANG);
                        if (r == pr->pid || (r < 0 && errno == ECHILD)) {
                            pr->pid = 0;
                            child_terminated = 1;
                            break;
                        }
                        usleep(1000);
                    }
                }
            }
            /* Drain any lock fd sent right before/during SIGKILL. */
            for (int i = 0; i < 4 && ctx->lock_sock >= 0 &&
                            ctx->lock_fd < 0;
                 i++) {
                report_try_recv_lock_fd(cfg, ctx);
            }
            if (ctx->lock_sock >= 0 && ctx->lock_fd < 0) {
                close(ctx->lock_sock);
                ctx->lock_sock = -1;
            }
            report_prep_free(pr);
            ctx->prep = NULL;
        }
        if (!child_terminated) {
            cancel_rc = STORAGE_ERR_IO;
        } else if (ctx->today_date[0] != '\0' &&
                   ctx->attempt_token != 0) {
            /* Whether or not the lock fd arrived, this attempt never
               started curl: restore its matching intent (or remove it) under
               report.lock so the date remains retryable. */
            char rerr[CONFIG_STR_MAX];
            rerr[0] = '\0';
            if (report_restore_cancelled_intent_locked(
                    cfg, ctx, 1000, rerr, sizeof(rerr)) != STORAGE_OK) {
                cancel_rc = STORAGE_ERR_IO;
            }
        }
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
    } else if (ctx->phase == REPORT_PHASE_SEND) {
        int completed = 0;
        if (feishu_has_async()) {
            for (int i = 0; i < 8; i++) {
                if (feishu_poll_async()) {
                    completed = 1;
                    break;
                }
                if (!feishu_has_async()) break;
                usleep(1000);
            }
            if (!completed && !feishu_has_async()) {
                feishu_async_state_t st = feishu_async_state();
                if (st == FEISHU_ASYNC_SUCCESS ||
                    st == FEISHU_ASYNC_FAILED) {
                    completed = 1;
                }
            }
        } else {
            feishu_async_state_t st = feishu_async_state();
            if (st == FEISHU_ASYNC_SUCCESS || st == FEISHU_ASYNC_FAILED) {
                completed = 1;
            }
        }
        int success = completed && feishu_async_state() == FEISHU_ASYNC_SUCCESS;
        int failure_definite =
            (completed && !success) ? feishu_last_failure_definite() : 0;
        char reason[CONFIG_STR_MAX];
        reason[0] = '\0';
        int foutcome;
        if (completed) {
            if (!success) {
                const char *r = feishu_async_message();
                snprintf(reason, sizeof(reason), "%s",
                         r && r[0] ? r : mtrtool_status_str(MTRTOOL_ERR_IO));
            }
            if (success) {
                foutcome = REPORT_FINALIZE_SENT;
            } else if (failure_definite) {
                foutcome = REPORT_FINALIZE_SEND_FAILED;
            } else {
                foutcome = REPORT_FINALIZE_UNKNOWN;
            }
        } else {
            /* Curl may have reached Feishu while no response was captured:
               this is unknown, never a retryable failed/removed intent. */
            feishu_cancel_async();
            foutcome = REPORT_FINALIZE_UNKNOWN;
            snprintf(reason, sizeof(reason), "%s",
                     "send canceled; delivery outcome unknown");
        }
        if (cfg && report_finalize_start_ex(
                       cfg, lang, now_epoch, foutcome,
                       foutcome == REPORT_FINALIZE_SENT ? NULL : reason,
                       ctx) == 0) {
            report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
            int frc = report_cancel_finish_finalize(cfg, lang, now_epoch, ctx,
                                                    fz, 300);
            if (frc != STORAGE_OK) {
                cancel_rc = frc;
            }
            /* Always release the finalizer allocation and fds on every exit,
               including persistence failure (avoids LSan/fd leaks). */
            report_finalize_free(fz);
            ctx->finalize = NULL;
        } else if (cfg) {
            cancel_rc = STORAGE_ERR_IO;
        }
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
    } else if (ctx->phase == REPORT_PHASE_FINALIZE) {
        report_finalize_t *fz = (report_finalize_t *)ctx->finalize;
        if (fz) {
            int frc = report_cancel_finish_finalize(cfg, lang, now_epoch, ctx,
                                                    fz, 250);
            if (frc != STORAGE_OK) {
                cancel_rc = frc;
            }
            report_finalize_free(fz);
            ctx->finalize = NULL;
        }
        ctx->in_flight = 0;
        ctx->phase = REPORT_PHASE_NONE;
        report_release_lock(ctx);
    }
    report_bg_reap_kill(&ctx->reconcile_pid);
    if (ctx->bg_reconcile) {
        report_prep_t *pr = (report_prep_t *)ctx->bg_reconcile;
        if (pr->fd >= 0) close(pr->fd);
        pr->fd = -1;
        report_prep_free(pr);
        ctx->bg_reconcile = NULL;
    }
    report_bg_reap_kill(&ctx->save_pid);
    report_reap_detached(ctx, 1);
    int ev_killed = 0;
    report_reap_event_pids(ctx, 100, 1, &ev_killed);
    if (ev_killed > 0) report_event_not_persisted(lang, "storage_error");
    report_release_lock(ctx);
    if (cancel_rc != STORAGE_OK) {
        char emsg[512];
        i18n_format_for(lang, emsg, sizeof(emsg), "report.err.cancel_state",
                        storage_strerror(cancel_rc));
        fputs(emsg, stderr);
        fflush(stderr);
    }
    return cancel_rc;
}

int report_async_cancel(const config_t *cfg, i18n_lang_t lang,
                        report_async_t *ctx) {
    return report_async_cancel_at(cfg, lang, util_now_epoch(), ctx);
}

static int report_bg_start_reconcile(const config_t *cfg, i18n_lang_t lang,
                                     int64_t now_epoch, report_async_t *ctx) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        report_prep_child_run(cfg, lang, now_epoch, pfd[1], -1, -1,
                              parent_pid, REPORT_MODE_RECONCILE, NULL, 0, 0,
                              0, 0, 1, 0, 0);
        _exit(1);
    }
    close(pfd[1]);
    report_prep_t *pr = calloc(1, sizeof(*pr));
    if (!pr) {
        kill(pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        close(pfd[0]);
        return -1;
    }
    pr->pid = pid;
    pr->fd = pfd[0];
    pr->control_fd = -1;
    ctx->bg_reconcile = pr;
    ctx->reconcile_pid = pid;
    return 0;
}

static void report_bg_state_saver_child(const config_t *cfg,
                                        const storage_state_t *snapshot,
                                        pid_t parent_pid) {
    (void)report_child_sanitize_fds(-1, parent_pid);
    storage_lock_t lock;
    storage_lock_init(&lock);
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 0, &lock);
    if (lrc == STORAGE_ERR_LOCKED) _exit(2);
    if (lrc != STORAGE_OK) _exit(1);
    storage_state_t disk;
    storage_state_init(&disk);
    (void)storage_state_load(cfg->storage_dir, &disk);
    storage_state_t merged;
    report_state_merge(&disk, snapshot, &merged);
    int rc = storage_state_save(cfg->storage_dir, &merged);
    storage_lock_release(&lock);
    _exit(rc == STORAGE_OK ? 0 : 1);
}

static int report_bg_start_save(const config_t *cfg, report_async_t *ctx) {
    pid_t parent_pid = getpid();
    storage_state_t snapshot = ctx->state;
    uint64_t gen = ctx->state_generation;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        report_bg_state_saver_child(cfg, &snapshot, parent_pid);
        _exit(1);
    }
    ctx->save_pid = (int)pid;
    ctx->save_generation = gen;
    return 0;
}

void report_async_maintenance(const config_t *cfg, i18n_lang_t lang,
                              int64_t now_epoch, report_async_t *ctx) {
    if (!cfg || !ctx || !cfg->storage_enabled) return;
    report_reap_detached(ctx, 0);
    report_reap_event_pids(ctx, 0, 0, NULL);
    if (!ctx->reconcile_started && !ctx->in_flight) {
        ctx->reconcile_started = 1;
        if (report_bg_start_reconcile(cfg, lang, now_epoch, ctx) != 0) {
            ctx->next_reconcile_epoch = now_epoch + 1;
        }
    } else if (ctx->reconcile_started && !ctx->reconcile_done &&
               !ctx->bg_reconcile &&
               !ctx->in_flight && now_epoch >= ctx->next_reconcile_epoch) {
        if (report_bg_start_reconcile(cfg, lang, now_epoch, ctx) != 0) {
            ctx->next_reconcile_epoch = now_epoch + 1;
        }
    }
    if (ctx->bg_reconcile) {
        report_prep_t *pr = (report_prep_t *)ctx->bg_reconcile;
        if (report_prep_step(pr)) {
            if (!pr->failed && pr->have_header) {
                report_prep_msg_t *pm = &pr->msg;
                if (pm->rc == STORAGE_OK && pm->has_state) {
                    storage_state_t merged;
                    report_state_merge(&pm->state, &ctx->state, &merged);
                    ctx->state = merged;
                    if (pm->state_save_failed) {
                        report_note_dirty(ctx, &ctx->state, pm->state_error);
                    } else if (ctx->state_dirty) {
                        /* keep dirty; background saver persists merged */
                    } else {
                        report_mark_clean(ctx);
                    }
                    if (pm->reconcile_incomplete) {
                        ctx->scan_incomplete_until_mono =
                            report_mono_ms() + 300000.0;
                    }
                    ctx->reconcile_done = 1;
                } else if (pm->rc == STORAGE_ERR_LOCKED) {
                    ctx->next_reconcile_epoch = now_epoch + 1;
                } else {
                    ctx->next_reconcile_epoch = now_epoch + 1;
                }
            } else {
                ctx->next_reconcile_epoch = now_epoch + 1;
            }
            report_prep_free(pr);
            ctx->bg_reconcile = NULL;
            ctx->reconcile_pid = 0;
        }
    }
    if (ctx->save_pid > 0) {
        int st = 0;
        pid_t r = waitpid(ctx->save_pid, &st, WNOHANG);
        if (r == ctx->save_pid) {
            ctx->save_pid = 0;
            int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            if (ok) {
                if (ctx->state_generation == ctx->save_generation) {
                    report_mark_clean(ctx);
                } else {
                    ctx->next_save_epoch = now_epoch;
                }
            } else {
                ctx->next_save_epoch = now_epoch + 1;
            }
        } else if (r < 0 && errno == ECHILD) {
            ctx->save_pid = 0;
            ctx->next_save_epoch = now_epoch + 1;
        }
    }
    if (ctx->state_dirty && ctx->save_pid <= 0 && !ctx->in_flight &&
        now_epoch >= ctx->next_save_epoch) {
        if (report_bg_start_save(cfg, ctx) != 0) {
            ctx->next_save_epoch = now_epoch + 1;
        }
    }
}

int report_async_sending(const report_async_t *ctx) {
    return ctx && ctx->in_flight && ctx->phase == REPORT_PHASE_SEND;
}
