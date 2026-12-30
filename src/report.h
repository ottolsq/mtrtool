#ifndef MTRTOOL_REPORT_H
#define MTRTOOL_REPORT_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "common.h"
#include "config.h"
#include "i18n.h"
#include "storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mtrtool v0.4a daily health report (last 24 h) generation, archiving,
 * sending, persistence and retry scheduling.
 *
 * Architecture reference: docs/architecture-v0.4.md section 5.
 * The same report_generate() function is used by the daemon's daily report
 * and by `mtrtool report`. The report window is [now - window_seconds, now]
 * inclusive; when the earliest host record in that window is more than two
 * raw intervals after the requested start, the report uses the actual range
 * and notes that less than the full window is covered.
 */

#define REPORT_RETRY_MAX_ATTEMPTS 3
#define REPORT_RETRY_INTERVAL_SECONDS 300
#define REPORT_DEFAULT_WINDOW_SECONDS 86400

typedef struct {
    int has_data;
    int data_less_than_window;
    int64_t requested_start;
    int64_t window_start; /* effective display start */
    int64_t window_end;
    int64_t first_epoch;
    int64_t last_epoch;
    size_t host_records;
    size_t expected_records;
    size_t alert_triggered;
    size_t alert_escalated;
    size_t alert_recovered;
    size_t alert_send_failed;
    size_t sampling_gaps;
    size_t report_sent;
    size_t report_failed;
    size_t mount_count;
    size_t service_count;
    double avg_cpu_pct;
    double peak_cpu_pct;
    double avg_mem_used_mb;
    double peak_mem_used_mb;
    double avg_mem_util_pct;
    double peak_mem_util_pct;
} report_meta_t;

/*
 * Build the localized plain-text report for [now_epoch - window_seconds,
 * now_epoch]. Always allocates *out_text (caller frees) even when storage has
 * no data (meta->has_data == 0 and sections show "--"/no data). Returns
 * MTRTOOL_OK, or a negative status on OOM / storage I/O error.
 */
int report_generate(const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
                    int64_t window_seconds, char **out_text,
                    report_meta_t *meta);

/* Localized HH:MM helpers for [report] daily_time. */
void report_daily_time_hm(const config_t *cfg, int *hour, int *minute);

/*
 * Decide whether the daemon should attempt the daily report at now_epoch.
 * Returns 1 when due (fills today_date "YYYY-MM-DD"; *out_is_retry = 1 for a
 * pending retry of today's failed report, 0 for the first attempt/catch-up)
 * and 0 otherwise.
 *
 * Rules:
 *  - same local date is sent at most once (state->last_report_date);
 *  - first due check is local time >= daily_time, so a daemon started after
 *    daily_time catches up once when today's report has not been handled;
 *  - failures retry up to max_attempts total, at least retry_interval_seconds
 *    after the previous attempt (state persists pending date, count, epoch).
 */
int report_should_attempt(const storage_state_t *state, int64_t now_epoch,
                          int daily_hour, int daily_min,
                          int retry_interval_seconds, int max_attempts,
                          char today_date[16], int *out_is_retry);

typedef struct {
    int attempted;
    int sent;
    int no_data;
    int archived;
    int in_flight;        /* async Feishu send started; poll/report lock held */
    int state_save_failed;/* delivered but state persistence failed */
    int already_sent;     /* this local date already has delivery proof */
    int pending_unconfirmed; /* durable unknown/intent date record blocks resend */
    int pending_backoff;  /* failed date record enforces backoff/max cap */
    int state_corrupt;    /* strict date-record store is corrupt/unreadable */
    int durable_failure;  /* finalizer persistence/launch exhausted retry budget */
    char pending_date[16];
    char corrupt_entry[128]; /* actual corrupt/unreadable report-state entry */
    int64_t now_epoch;
    int64_t window_start;
    int64_t window_end;
    int error_code;       /* scheduling/attempt storage error when attempted==0 */
    char today_date[16];
    char archive_path[STORAGE_PATH_MAX];
    char error[CONFIG_STR_MAX];
    char state_error[CONFIG_STR_MAX];
    report_meta_t meta;
} report_attempt_result_t;

/*
 * Daemon-side asynchronous report state machine. Reuses the existing Feishu
 * async single-in-flight poll/cancel machinery, holds <dir>/report.lock
 * across state reload -> archive -> send -> state save, and retries state
 * persistence after a delivered report without resending the webhook.
 */
typedef struct {
    int in_flight;
    int lock_held;       /* report.lock is held (main-held fd or legacy holder) */
    int lock_fd;         /* main process-owned report.lock fd (SCM_RIGHTS) */
    char lock_root_path[STORAGE_PATH_MAX]; /* active-root key bound to lock_fd */
    int lock_sock;       /* parent end of prep-worker lock-fd transfer socket */
    int lock_fd_failed;  /* lock fd truncated/missing; refuse to send */
    int lock_holder_pid; /* prep child kept alive until parent releases lock */
    int lock_holder_fd;  /* control pipe write end: close to release holder */
    int64_t next_begin_epoch; /* cheap backoff after lock busy/error */
    int64_t pending_unconfirmed_until; /* cheap suppression after record block */
    double next_begin_mono; /* monotonic short backoff (not wall clock) */
    double scan_incomplete_until_mono; /* monotonic pacing after scan error */
    double corrupt_retry_until_mono; /* monotonic pacing after corrupt scan */
    char pending_block_date[16]; /* per-date unknown/intent suppression */
    double pending_block_until_mono;
    pid_t detached_pids[4]; /* finalized children appending diagnostic events */
    int detached_count;
    pid_t event_pids[4]; /* short-lived bounded diagnostic event helpers */
    int event_pid_count;
    int attempt_num;
    int64_t attempt_ts;
    uint64_t attempt_token;
    storage_state_t state;
    int state_dirty;
    uint64_t state_generation;
    int save_pid;
    uint64_t save_generation;
    int64_t next_save_epoch;
    int reconcile_started;
    int reconcile_done;
    int reconcile_pid;
    int64_t next_reconcile_epoch;
    int64_t scan_incomplete_until;
    void *bg_reconcile;   /* internal background reconciliation child */
    int64_t now_epoch;
    char today_date[16];
    char archive_path[STORAGE_PATH_MAX];
    int phase;            /* internal async preparation/send/finalize phase */
    void *prep;           /* internal report preparation child state */
    void *finalize;       /* internal async finalize-persistence child */
} report_async_t;

void report_async_init(report_async_t *ctx);

/*
 * Called by the daemon when no report operation is active and Feishu is
 * idle. Tries report.lock non-blocking, reloads state from disk, checks
 * report_should_attempt() (unless manual != 0), and starts an attempt.
 * Returns 0 when nothing was attempted (not due or lock busy), STORAGE_OK
 * when an attempt ran, or a negative status on storage error. If
 * res->in_flight == 1, the async send is in progress and report.lock is held
 * until report_async_poll() completes (or report_async_cancel()).
 */
int report_async_begin(const config_t *cfg, i18n_lang_t lang,
                       int64_t now_epoch, int daily_hour, int daily_min,
                       int retry_interval_seconds, int max_attempts,
                       int manual, report_async_t *ctx,
                       report_attempt_result_t *res);

/* Advance an in-flight async report send without blocking. Returns 1 when
 * the attempt completed during this call (res filled), 0 while still in
 * flight. On delivered-success + state-save failure res.state_save_failed is
 * set and ctx->state_dirty remains set for the background state saver. */
int report_async_poll(const config_t *cfg, i18n_lang_t lang,
                      int64_t now_epoch, report_async_t *ctx,
                      report_attempt_result_t *res);

/* Cancel (SIGKILL/reap) any in-flight report send and release the report
 * lock. Durable delivery/failure state must be confirmed by a bounded async
 * finalizer worker within the shutdown budget; the parent never performs
 * synchronous persistence fallback. Returns STORAGE_OK when the durable
 * record was acknowledged, or STORAGE_ERR_IO when persistence/finalizer
 * launch failed within the budget (on-disk intent/evidence is kept). */
int report_async_cancel(const config_t *cfg, i18n_lang_t lang,
                        report_async_t *ctx);

/* Like report_async_cancel(), but uses now_epoch as the current wall time for
 * any delivery/failure timestamp persisted during shutdown finalization
 * (daemon passes its current injected/real wall clock). */
int report_async_cancel_at(const config_t *cfg, i18n_lang_t lang,
                           int64_t now_epoch, report_async_t *ctx);

/*
 * Daemon loop maintenance (non-blocking, bounded per call): advances the
 * background startup delivery-receipt/report_sent event reconciliation child
 * and the background state-repair child, spawning/retrying them as needed.
 * Never scans event logs or fsyncs state in the caller's loop.
 */
void report_async_maintenance(const config_t *cfg, i18n_lang_t lang,
                              int64_t now_epoch, report_async_t *ctx);

/* 1 when this report attempt currently owns the in-flight Feishu curl job
 * (send phase); 0 during preparation or idle (an alert may own curl then). */
int report_async_sending(const report_async_t *ctx);

#ifdef MTRTOOL_TEST_HOOKS
/* Test-only: run the real lock-fd receiver once on a caller-supplied AF_UNIX
 * socket (used by the RLIMIT_NOFILE partial-SCM_RIGHTS regression helper) and
 * return the receiver's observable state. Any adopted lock fd / active-root
 * registration is released before returning. */
int report_test_recv_lock_fd(const char *storage_dir, int sock,
                             int *out_lock_fd, int *out_failed,
                             int *out_held, int *out_lock_sock);
#endif

/*
 * Generate + (when data exists) archive + send + persist state + write
 * report_sent/report_failed/report_skipped events for one attempt at
 * now_epoch. manual != 0 is used by `mtrtool report --send` (send regardless
 * of daily_time); scheduled daemon calls pass manual = 0.
 *
 * Archive path: reports/report-YYYYMMDD-HHMM.txt (local date/time of
 * now_epoch), written and fsynced before sending. On success state gets
 * last_report_date = today and pending/fail state is cleared; on failure the
 * pending date/count/last attempt epoch are persisted for the retry scheduler.
 * Serialized via <storage>/report.lock and reloads fresh state from disk
 * under that lock (copied back to *state on return). Returns STORAGE_OK when
 * the attempt completed (inspect res->sent/no_data/state_save_failed), or a
 * negative status on invalid arguments / storage directory / lock failure.
 */
int report_attempt(const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
                   storage_state_t *state, int manual,
                   report_attempt_result_t *res);

/*
 * Startup reconciliation under report.lock: if a durable delivery receipt or
 * a report_sent event proves that a report was delivered, backfill
 * state.last_report_date and persist it (retrying state save if it fails).
 */
int report_reconcile_startup(const config_t *cfg, i18n_lang_t lang,
                             int64_t now_epoch);

/*
 * `mtrtool report [--send]` CLI implementation. Without send: generate and
 * print to stdout only (no archive/state/events). With send: archive, send
 * via Feishu, update state and events. Prints localized diagnostics and
 * returns process exit code 0 (success) or 1 (error/no data).
 */
int report_cli_run(const config_t *cfg, int send);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_REPORT_H */
