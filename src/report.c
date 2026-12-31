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

/* ---------------- state / scheduler / attempt ---------------- */

void report_daily_time_hm(const config_t *cfg, int *hour, int *minute) {
    int hh = 10, mm = 0;
    if (cfg && config_parse_hhmm(cfg->report_daily_time, &hh, &mm) != 0) {
        hh = 10;
        mm = 0;
    }
    if (hour) *hour = hh;
    if (minute) *minute = mm;
}

int report_should_attempt(const storage_state_t *state, int64_t now_epoch,
                          int daily_hour, int daily_min,
                          int retry_interval_seconds, int max_attempts,
                          char today_date[16], int *out_is_retry) {
    if (out_is_retry) *out_is_retry = 0;
    if (!state || now_epoch < 0 || daily_hour < 0 || daily_hour > 23 ||
        daily_min < 0 || daily_min > 59 || retry_interval_seconds < 0 ||
        max_attempts < 1) {
        return 0;
    }
    char today[16];
    report_state_format_today_date(now_epoch, today);
    if (today_date) {
        memcpy(today_date, today, 16);
    }
    if (today[0] == '\0') return 0;
    /* Non-decreasing high-water mark: suppress today and any earlier date
       (e.g. after a clock rollback) once a report has been sent. */
    if (state->last_report_date[0] != '\0' &&
        strcmp(today, state->last_report_date) <= 0) {
        return 0;
    }
    int hh = 0, mm = 0;
    if (util_local_hms(now_epoch, &hh, &mm, NULL) != 0) return 0;
    if (strcmp(state->pending_report_date, today) == 0) {
        if (state->report_fail_count >= max_attempts) return 0;
        if (state->report_last_attempt_epoch > 0) {
            int64_t elapsed = now_epoch - state->report_last_attempt_epoch;
            if (elapsed < retry_interval_seconds) return 0;
        }
        if (out_is_retry) *out_is_retry = 1;
        return 1;
    }
    if (hh * 60 + mm < daily_hour * 60 + daily_min) return 0;
    return 1;
}
/*
 * Core attempt logic; caller must hold report.lock and pass fresh state.
 * use_async starts the Feishu send asynchronously (in_flight=1) and leaves
 * state update/event emission for report_async_poll().
 */
static int report_core_begin(const config_t *cfg, int rootfd,
                             i18n_lang_t lang, int64_t now_epoch,
                             storage_state_t *state, int manual,
                             report_attempt_result_t *res,
                             const report_record_decision_t *dec) {
    (void)manual;
    report_fill_result_common(res, now_epoch);
    int attempt_num = dec && dec->attempt_num > 0 ? dec->attempt_num : 1;
    int prev_attempt = dec ? dec->prev_attempt : 0;
    int64_t prev_started = dec ? dec->prev_started_ts : 0;
    int64_t prev_updated = dec ? dec->prev_updated_ts : 0;
    uint64_t token = report_record_token_new(now_epoch);
    int64_t attempt_ts = now_epoch;
    double attempt_start_ms = report_mono_ms();
    char *text = NULL;
    int rc = report_generate(cfg, lang, now_epoch,
                             REPORT_DEFAULT_WINDOW_SECONDS, &text, &res->meta);
    if (rc != STORAGE_OK || !text) {
        snprintf(res->error, sizeof(res->error), "%s", storage_strerror(rc));
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int applied = 0;
        int rrc = report_record_transition_failed_at(
            cfg, rootfd, res->today_date, attempt_num, attempt_ts, now_epoch, token,
            1, &applied, rerr, sizeof(rerr));
        if (rrc == STORAGE_OK) {
            if (applied) {
                report_state_set_failed_exact(state, res->today_date,
                                              attempt_num, now_epoch);
            }
        } else {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rerr[0] ? rerr : "report state record failed");
        }
        if (applied) {
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            char detail[64];
            detail[0] = '\0';
            int saved_ok = report_save_state_checked_at(cfg, rootfd, lang, now_epoch,
                                                     state, detail,
                                                     sizeof(detail)) ==
                           STORAGE_OK;
            if (!saved_ok) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         detail);
            }
        }
        free(text);
        return rc != STORAGE_OK ? rc : STORAGE_ERR_IO;
    }
    res->window_start = res->meta.window_start;
    res->window_end = res->meta.window_end;
    if (!res->meta.has_data) {
        report_event(cfg, lang, now_epoch, "report_skipped", "info",
                     "event.report_skipped", NULL);
        res->no_data = 1;
        free(text);
        return STORAGE_OK;
    }

    char arch_err[CONFIG_STR_MAX];
    arch_err[0] = '\0';
    if (report_archive_write_at(cfg, rootfd, now_epoch, text,
                             res->archive_path, sizeof(res->archive_path),
                             arch_err, sizeof(arch_err)) != STORAGE_OK) {
        res->archived = 0;
        snprintf(res->error, sizeof(res->error), "%s", arch_err);
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int applied = 0;
        int rrc = report_record_transition_failed_at(
            cfg, rootfd, res->today_date, attempt_num, attempt_ts, now_epoch, token,
            1, &applied, rerr, sizeof(rerr));
        if (rrc == STORAGE_OK) {
            if (applied) {
                report_state_set_failed_exact(state, res->today_date,
                                              attempt_num, now_epoch);
            }
        } else {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rerr[0] ? rerr : "report state record failed");
        }
        if (applied) {
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            char detail[64];
            detail[0] = '\0';
            int saved_ok = report_save_state_checked_at(cfg, rootfd, lang, now_epoch,
                                                     state, detail,
                                                     sizeof(detail)) ==
                           STORAGE_OK;
            if (!saved_ok) {
                res->state_save_failed = 1;
                snprintf(res->state_error, sizeof(res->state_error), "%s",
                         detail);
            }
        }
        free(text);
        return STORAGE_OK;
    }
    res->archived = 1;

    /* Persist strict send-intent record before contacting Feishu; failure to
       persist refuses the send and records an error without consuming an
       attempt. */
    {
        report_date_record_t irec;
        memset(&irec, 0, sizeof(irec));
        snprintf(irec.date, sizeof(irec.date), "%s", res->today_date);
        irec.status = REPORT_REC_STATUS_INTENT;
        irec.attempt = attempt_num;
        irec.started_ts = attempt_ts;
        irec.updated_ts = attempt_ts;
        irec.token = token;
        irec.prev_attempt = prev_attempt;
        irec.prev_started_ts = prev_started;
        irec.prev_updated_ts = prev_updated;
        char perr[CONFIG_STR_MAX];
        perr[0] = '\0';
        if (report_record_write_at(cfg, rootfd, &irec, perr, sizeof(perr)) !=
            STORAGE_OK) {
            res->sent = 0;
            snprintf(res->error, sizeof(res->error),
                     "cannot persist report state record: %.400s",
                     perr[0] ? perr : "storage error");
            report_event(cfg, lang, now_epoch, "report_failed", "error",
                         "event.report_failed", res->error);
            free(text);
            return STORAGE_OK;
        }
    }

    char send_err[CONFIG_STR_MAX];
    send_err[0] = '\0';
    int src = feishu_send_text(cfg, text, send_err, sizeof(send_err));
    double send_elapsed_ms = report_mono_ms() - attempt_start_ms;
    int send_definite = feishu_last_failure_definite();
    free(text);
    if (src == MTRTOOL_OK) {
        res->sent = 1;
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int rrc = report_record_transition_delivered_at(
            cfg, rootfd, res->today_date, attempt_num, attempt_ts, now_epoch, token,
            rerr, sizeof(rerr));
        if (rrc != STORAGE_OK) {
            /* Delivery was confirmed but the durable delivered record could
               not be written; the intent record (if durable) remains and
               conservatively blocks resend. */
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error),
                     "delivered confirmation state record not persisted: %.400s",
                     rerr[0] ? rerr : "storage error");
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     res->error);
            return STORAGE_OK;
        }
        char detail[CONFIG_STR_MAX];
        detail[0] = '\0';
        int ssf = 0;
        int proof_persisted = 0;
        int drc = report_deliver_and_persist(
            cfg, rootfd, lang, now_epoch, res->today_date, res->archive_path,
            state, 0, detail, sizeof(detail), &ssf, &proof_persisted);
        (void)proof_persisted;
        if (drc != STORAGE_OK || ssf) {
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error), "%s", detail);
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     detail);
        }
        return STORAGE_OK;
    }
    res->sent = 0;
    int64_t send_elapsed_s =
        send_elapsed_ms > 0 ? (int64_t)(send_elapsed_ms / 1000.0) : 0;
    int64_t fail_complete_ts = now_epoch + send_elapsed_s;
    if (fail_complete_ts < now_epoch) fail_complete_ts = now_epoch;
    const char *send_msg =
        send_err[0] ? send_err : mtrtool_status_str((mtrtool_status_t)src);
    if (!send_definite) {
        /* Curl timed out or returned an unusable/interrupted response after
           possibly reaching Feishu: record uncertain evidence and never
           auto-retry this date. */
        snprintf(res->error, sizeof(res->error),
                 "report send outcome unknown: %.300s", send_msg);
        char rerr[CONFIG_STR_MAX];
        rerr[0] = '\0';
        int rrc = report_record_transition_unknown_at(
            cfg, rootfd, res->today_date, attempt_num, attempt_ts, fail_complete_ts,
            token, rerr, sizeof(rerr));
        if (rrc != STORAGE_OK) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rerr[0] ? rerr : "report state record not persisted");
        } else {
            res->pending_unconfirmed = 1;
            snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                     res->today_date);
        }
        return STORAGE_OK;
    }
    snprintf(res->error, sizeof(res->error), "%s",
             send_msg);
    char rerr[CONFIG_STR_MAX];
    rerr[0] = '\0';
    int applied = 0;
    int rrc = report_record_transition_failed_at(
        cfg, rootfd, res->today_date, attempt_num, attempt_ts, fail_complete_ts,
        token, 0, &applied, rerr, sizeof(rerr));
    if (rrc == STORAGE_OK) {
        if (applied) {
            report_state_set_failed_exact(state, res->today_date, attempt_num,
                                          fail_complete_ts);
        }
    } else {
        res->state_save_failed = 1;
        snprintf(res->state_error, sizeof(res->state_error), "%s",
                 rerr[0] ? rerr : "report state record failed");
    }
    if (applied) {
        report_event(cfg, lang, fail_complete_ts, "report_failed", "error",
                     "event.report_failed", res->error);
        char detail[64];
        detail[0] = '\0';
        int saved_ok = report_save_state_checked_at(cfg, rootfd, lang, fail_complete_ts,
                                                 state, detail,
                                                 sizeof(detail)) ==
                       STORAGE_OK;
        if (!saved_ok) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s", detail);
        }
    }
    return STORAGE_OK;
}
int report_reconcile_startup(const config_t *cfg, i18n_lang_t lang,
                             int64_t now_epoch) {
    if (!cfg || !cfg->storage_enabled || now_epoch < 0) return STORAGE_OK;
    storage_lock_t lock;
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 1000, &lock);
    if (lrc == STORAGE_ERR_LOCKED) return STORAGE_OK;
    if (lrc != STORAGE_OK) return lrc;
    int rootfd = storage_lock_dup_root_fd(&lock);
    storage_state_t fresh;
    storage_state_init(&fresh);
    int loadrc = rootfd >= 0 ? storage_state_load_at(rootfd, &fresh)
                             : storage_state_load(cfg->storage_dir, &fresh);
    if (loadrc != STORAGE_OK) {
        storage_state_init(&fresh);
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    int save_failed = 0, incomplete = 0;
    char detail[64];
    char receipt_date[16], event_best[16];
    report_reconcile_locked_at(cfg, rootfd, lang, &fresh, now_epoch,
                               &save_failed, detail, sizeof(detail),
                               &incomplete, receipt_date, event_best);
    report_legacy_backfill_proofs_at(cfg, rootfd, &fresh, receipt_date,
                                     event_best, now_epoch);
    report_record_decision_t rdec;
    report_record_decide_at(cfg, rootfd, now_epoch, &fresh, 1, 0, 0,
                            REPORT_RETRY_INTERVAL_SECONDS,
                            REPORT_RETRY_MAX_ATTEMPTS, &rdec);
    if (rootfd >= 0) close(rootfd);
    storage_lock_release(&lock);
    return STORAGE_OK;
}

int report_attempt(const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
                   storage_state_t *state, int manual,
                   report_attempt_result_t *res) {
    if (!cfg || !state || !res || now_epoch < 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    /* Serialize all report sends (daemon or manual) and reload fresh state
       under the same lock so concurrent processes cannot lose updates or
       resend the same day. */
    storage_lock_t lock;
    int lrc = storage_report_lock_acquire(cfg->storage_dir, 5000, &lock);
    if (lrc != STORAGE_OK) return lrc;
    int rootfd = storage_lock_dup_root_fd(&lock);
    storage_state_t fresh;
    storage_state_init(&fresh);
    int loadrc = rootfd >= 0 ? storage_state_load_at(rootfd, &fresh)
                             : storage_state_load(cfg->storage_dir, &fresh);
    if (loadrc != STORAGE_OK) {
        storage_state_init(&fresh);
        report_state_save_error_event(cfg, lang, now_epoch,
                                      "state load: failed");
    }
    int rec_save_failed = 0, rec_incomplete = 0;
    char rec_detail[64];
    char receipt_date[16], event_best[16];
    report_reconcile_locked_at(cfg, rootfd, lang, &fresh, now_epoch,
                               &rec_save_failed, rec_detail,
                               sizeof(rec_detail), &rec_incomplete,
                               receipt_date, event_best);
    report_legacy_backfill_proofs_at(cfg, rootfd, &fresh, receipt_date,
                                     event_best, now_epoch);
    char today[16];
    report_state_format_today_date(now_epoch, today);
    (void)manual;
    report_record_decision_t dec;
    double dec_start = report_mono_ms();
    for (;;) {
        report_record_decide_at(cfg, rootfd, now_epoch, &fresh, 1, 0, 0,
                                REPORT_RETRY_INTERVAL_SECONDS,
                                REPORT_RETRY_MAX_ATTEMPTS, &dec);
        if (!dec.state_io || dec.state_save_failed) break;
        if (report_mono_ms() - dec_start >= 2000.0) break;
        usleep(50 * 1000);
    }
    if (dec.state_save_failed) {
        rec_save_failed = 1;
        snprintf(rec_detail, sizeof(rec_detail), "%.63s", dec.state_error);
    }
    if (dec.corrupt) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        snprintf(res->corrupt_entry, sizeof(res->corrupt_entry), "%s",
                 dec.corrupt_entry);
        res->attempted = 0;
        res->state_corrupt = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "report state record corrupt/unreadable");
        *state = fresh;
        if (rootfd >= 0) close(rootfd);
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.state_io) {
        /* Permanent record read error: preserve evidence, never send, and
           report a conservative durable failure without treating intent as
           migrated. */
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        res->attempted = 1;
        res->sent = 0;
        res->durable_failure = 1;
        res->state_save_failed = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "report state record read failed");
        snprintf(res->state_error, sizeof(res->state_error), "%s",
                 "report state record read failed");
        *state = fresh;
        if (rootfd >= 0) close(rootfd);
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.unconfirmed) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        res->attempted = 0;
        res->pending_unconfirmed = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "unconfirmed report delivery requires manual decision");
        *state = fresh;
        if (rootfd >= 0) close(rootfd);
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.backoff) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        snprintf(res->pending_date, sizeof(res->pending_date), "%s",
                 dec.record_date[0] ? dec.record_date : today);
        res->attempted = 0;
        res->pending_backoff = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "failure retry backoff or max attempts");
        *state = fresh;
        if (rootfd >= 0) close(rootfd);
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (dec.already_sent) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        res->already_sent = 1;
        res->attempted = 0;
        if (rec_save_failed) {
            res->state_save_failed = 1;
            snprintf(res->error, sizeof(res->error), "%s", rec_detail);
        }
        *state = fresh;
        if (rootfd >= 0) close(rootfd);
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    if (rec_incomplete) {
        memset(res, 0, sizeof(*res));
        res->now_epoch = now_epoch;
        res->window_end = now_epoch;
        res->window_start = now_epoch - REPORT_DEFAULT_WINDOW_SECONDS;
        if (res->window_start < 0) res->window_start = 0;
        snprintf(res->today_date, sizeof(res->today_date), "%s", today);
        res->attempted = 1;
        snprintf(res->error, sizeof(res->error), "%s",
                 "delivery evidence scan incomplete");
        if (rec_save_failed) {
            res->state_save_failed = 1;
            snprintf(res->state_error, sizeof(res->state_error), "%s",
                     rec_detail);
        }
        *state = fresh;
        if (rootfd >= 0) close(rootfd);
        storage_lock_release(&lock);
        return STORAGE_OK;
    }
    int rc = report_core_begin(cfg, rootfd, lang, now_epoch, &fresh, manual,
                               res, &dec);
    *state = fresh;
    if (rootfd >= 0) close(rootfd);
    storage_lock_release(&lock);
    return rc;
}

int report_cli_run(const config_t *cfg, int send) {
    if (!cfg) return 1;
    i18n_lang_t lang = strcmp(cfg->language, "en") == 0 ? I18N_LANG_EN
                                                        : I18N_LANG_ZH;
    if (!cfg->storage_enabled) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.storage_disabled");
        fputs(msg, stderr);
        return 1;
    }
    int64_t now = util_now_epoch();
    if (!send) {
        char *text = NULL;
        report_meta_t meta;
        int rc = report_generate(cfg, lang, now,
                                 REPORT_DEFAULT_WINDOW_SECONDS, &text, &meta);
        if (rc != STORAGE_OK || !text) {
            char msg[512];
            i18n_format_for(lang, msg, sizeof(msg), "report.err.generate",
                            storage_strerror(rc));
            fputs(msg, stderr);
            return 1;
        }
        if (!meta.has_data) {
            char msg[512];
            i18n_format_for(lang, msg, sizeof(msg), "report.err.no_data");
            fputs(msg, stderr);
            free(text);
            return 1;
        }
        fputs(text, stdout);
        if (text[0] == '\0' || text[strlen(text) - 1] != '\n') {
            fputc('\n', stdout);
        }
        fflush(stdout);
        free(text);
        return 0;
    }
    char errdetail[256];
    if (storage_ensure_dirs(cfg->storage_dir, errdetail, sizeof(errdetail)) !=
        STORAGE_OK) {
        char msg[768];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.storage_init",
                        errdetail);
        fputs(msg, stderr);
        return 1;
    }
    storage_state_t state;
    storage_state_init(&state);
    report_attempt_result_t res;
    int rc = report_attempt(cfg, lang, now, &state, 1, &res);
    if (rc != STORAGE_OK) {
        if (rc == STORAGE_ERR_LOCKED) {
            char msg[512];
            i18n_format_for(lang, msg, sizeof(msg), "report.err.locked");
            fputs(msg, stderr);
            return 1;
        }
        char msg[768];
        i18n_format_for(lang, msg, sizeof(msg), "report.failed",
                        storage_strerror(rc));
        fputs(msg, stderr);
        return 1;
    }
    if (res.no_data) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.no_data");
        fputs(msg, stderr);
        return 1;
    }
    if (res.state_corrupt) {
        char msg[STORAGE_PATH_MAX + 1024];
        const char *ce = res.corrupt_entry[0]
                             ? res.corrupt_entry
                             : (res.pending_date[0] ? res.pending_date
                                                    : res.today_date);
        i18n_format_for(lang, msg, sizeof(msg), "report.err.state_corrupt",
                        ce, cfg->storage_dir, ce);
        fputs(msg, stderr);
        return 1;
    }
    if (res.pending_unconfirmed) {
        char msg[STORAGE_PATH_MAX + 1536];
        const char *pd = res.pending_date[0] ? res.pending_date
                                             : res.today_date;
        i18n_format_for(lang, msg, sizeof(msg),
                        "report.err.pending_unconfirmed", pd, pd,
                        cfg->storage_dir, pd);
        fputs(msg, stderr);
        return 1;
    }
    if (res.pending_backoff) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.pending_backoff",
                        res.pending_date[0] ? res.pending_date
                                            : res.today_date);
        fputs(msg, stderr);
        return 1;
    }
    if (res.already_sent) {
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.already_sent");
        fputs(msg, stderr);
        return 1;
    }
    if (!res.sent && res.state_save_failed) {
        char msg[2048];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.failed_state",
                        res.error, res.state_error);
        fputs(msg, stderr);
        return 1;
    }
    if (res.sent && res.state_save_failed) {
        char msg[1024];
        i18n_format_for(lang, msg, sizeof(msg), "report.err.state_save",
                        res.error);
        fputs(msg, stderr);
        return 1;
    }
    if (!res.sent) {
        char msg[1024];
        i18n_format_for(lang, msg, sizeof(msg), "report.failed", res.error);
        fputs(msg, stderr);
        return 1;
    }
    char msg[STORAGE_PATH_MAX + 128];
    i18n_format_for(lang, msg, sizeof(msg), "report.sent",
                    res.archive_path);
    fputs(msg, stdout);
    fflush(stdout);
    return 0;
}
