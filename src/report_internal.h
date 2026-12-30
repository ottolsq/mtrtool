#ifndef MTRTOOL_REPORT_INTERNAL_H
#define MTRTOOL_REPORT_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "report.h"

/* Per-report-date durable state machine records. Each date has its own file
 * <storage>/report-state/YYYY-MM-DD, so D+1 writes can never overwrite or
 * remove D's evidence. Canonical record fields:
 *   version=1
 *   date=YYYY-MM-DD
 *   status=intent|unknown|failed|delivered
 *   attempt=<1..N>          initiated attempts for this date
 *   started_ts=<epoch>      when the attempt was prepared/started
 *   updated_ts=<epoch>      for failed: failure completion time; for
 *                           delivered/unknown: confirmation/transition time
 *   token=<u64>             attempt-generation nonce for pre-send cancel
 *   prev_attempt/prev_started_ts/prev_updated_ts
 *                           failed attempt metadata preserved across intent so
 *                           cancelling before curl startup restores it without
 *                           consuming an attempt.
 * Status semantics: intent/unknown never auto-resend (manual decision needed);
 * failed retains attempt count + 5 min backoff (completion timestamp) and
 * daily 3-attempt cap; delivered is durable delivery proof independent of the
 * legacy state watermark cache. */
typedef struct {
    char date[16];
    int status; /* see REPORT_REC_* status enum below */
    int attempt;
    int64_t started_ts;
    int64_t updated_ts;
    uint64_t token;
    int prev_attempt;
    int64_t prev_started_ts;
    int64_t prev_updated_ts;
} report_date_record_t;

#define REPORT_REC_STATUS_INTENT 1
#define REPORT_REC_STATUS_UNKNOWN 2
#define REPORT_REC_STATUS_FAILED 3
#define REPORT_REC_STATUS_DELIVERED 4

#define REPORT_REC_OK 0
#define REPORT_REC_NONE 1
#define REPORT_REC_CORRUPT 2
#define REPORT_REC_IO 3

/* Shared diagnostic-event helper budgets (daemon poll / CLI / shutdown). */
#define REPORT_EVENT_HELPER_BUDGET_MS 250
#define REPORT_EVENT_REAP_GRACE_MS 200
#define REPORT_EVENT_SHUTDOWN_GRACE_MS 100

/* Durable delivery proof step: receipt -> state watermark, without any
 * potentially blocking event append. Returns codes/errors for diagnostics. */
typedef struct {
    int corrupt;
    int state_io;
    int already_sent;
    int unconfirmed;
    int backoff;
    int not_due;
    int eligible;
    int is_retry;
    int attempt_num;
    int prev_attempt;
    int64_t prev_started_ts;
    int64_t prev_updated_ts;
    char record_date[16];
    char corrupt_entry[128];
    int state_save_failed;
    char state_error[CONFIG_STR_MAX];
    char detail[CONFIG_STR_MAX];
} report_record_decision_t;

void report_state_format_today_date(int64_t now_epoch, char out[16]);
double report_mono_ms(void);
int report_state_write_all_fd(int fd, const char *buf, size_t len);
int report_archive_write(const char *storage_dir, int64_t now_epoch,
                         const char *text, char *path_out, size_t path_sz,
                         char *errbuf, size_t errbuf_sz);
int report_archive_write_at(const config_t *cfg, int rootfd,
                            int64_t now_epoch, const char *text,
                            char *path_out, size_t path_sz, char *errbuf,
                            size_t errbuf_sz);
void report_event(const config_t *cfg, i18n_lang_t lang, int64_t now_epoch,
                  const char *type, const char *level, const char *message_key,
                  const char *reason);
void report_state_save_error_event(const config_t *cfg, i18n_lang_t lang,
                                   int64_t now_epoch, const char *detail);
/* Non-blocking variant for the daemon main loop: fork a short-lived helper
 * that appends the storage_error diagnostic event and returns its pid (or -1
 * when storage is disabled/fork failed). The caller reaps the pid. */
pid_t report_state_save_error_event_spawn(const config_t *cfg,
                                          i18n_lang_t lang,
                                          int64_t now_epoch,
                                          const char *detail);
void report_event_not_persisted(i18n_lang_t lang, const char *type);
uint64_t report_record_token_new(int64_t now_epoch);
int report_record_load(const config_t *cfg, const char *date,
                       report_date_record_t *out, int *found);
int report_record_load_at(const config_t *cfg, int rootfd, const char *date,
                          report_date_record_t *out, int *found);
int report_record_write(const config_t *cfg, const report_date_record_t *rec,
                        char *errbuf, size_t errbuf_sz);
int report_record_write_at(const config_t *cfg, int rootfd,
                           const report_date_record_t *rec, char *errbuf,
                           size_t errbuf_sz);
int report_record_restore_cancelled_intent(const config_t *cfg,
                                           const char *date, uint64_t token,
                                           char *errbuf, size_t errbuf_sz);
int report_record_restore_cancelled_intent_at(const config_t *cfg, int rootfd,
                                              const char *date, uint64_t token,
                                              char *errbuf, size_t errbuf_sz);
int report_record_transition_failed(const config_t *cfg, const char *date,
                                    int attempt, int64_t started_ts,
                                    int64_t updated_ts, uint64_t token,
                                    int protect_intent, int *out_applied,
                                    char *errbuf, size_t errbuf_sz);
int report_record_transition_failed_at(const config_t *cfg, int rootfd,
                                       const char *date, int attempt,
                                       int64_t started_ts,
                                       int64_t updated_ts, uint64_t token,
                                       int protect_intent, int *out_applied,
                                       char *errbuf, size_t errbuf_sz);
int report_record_transition_delivered(const config_t *cfg, const char *date,
                                       int attempt, int64_t started_ts,
                                       int64_t updated_ts, uint64_t token,
                                       char *errbuf, size_t errbuf_sz);
int report_record_transition_delivered_at(const config_t *cfg, int rootfd,
                                          const char *date, int attempt,
                                          int64_t started_ts,
                                          int64_t updated_ts, uint64_t token,
                                          char *errbuf, size_t errbuf_sz);
int report_record_transition_unknown(const config_t *cfg, const char *date,
                                     int attempt, int64_t started_ts,
                                     int64_t updated_ts, uint64_t token,
                                     char *errbuf, size_t errbuf_sz);
int report_record_transition_unknown_at(const config_t *cfg, int rootfd,
                                        const char *date, int attempt,
                                        int64_t started_ts,
                                        int64_t updated_ts, uint64_t token,
                                        char *errbuf, size_t errbuf_sz);
int report_save_state_checked(const config_t *cfg, i18n_lang_t lang,
                              int64_t now_epoch, const storage_state_t *state,
                              char *detail, size_t detail_sz);
int report_save_state_checked_at(const config_t *cfg, int rootfd,
                                 i18n_lang_t lang, int64_t now_epoch,
                                 const storage_state_t *state, char *detail,
                                 size_t detail_sz);
void report_reconcile_locked(const config_t *cfg, i18n_lang_t lang,
                             storage_state_t *state, int64_t now_epoch,
                             int *out_save_failed, char *detail,
                             size_t detail_sz, int *out_incomplete,
                             char out_receipt_date[16],
                             char out_event_best[16]);
void report_reconcile_locked_at(const config_t *cfg, int rootfd,
                                i18n_lang_t lang, storage_state_t *state,
                                int64_t now_epoch, int *out_save_failed,
                                char *detail, size_t detail_sz,
                                int *out_incomplete,
                                char out_receipt_date[16],
                                char out_event_best[16]);
void report_state_set_failed_exact(storage_state_t *state, const char *date,
                                   int attempt, int64_t failed_ts);
void report_finalize_test_barrier(void);
int report_delivery_event(const config_t *cfg, i18n_lang_t lang,
                          int64_t now_epoch, const char *today_date,
                          char *detail, size_t detail_sz);
void report_legacy_backfill_proofs(const config_t *cfg,
                                   const storage_state_t *state,
                                   const char *receipt_date,
                                   const char *event_best_date,
                                   int64_t now_epoch);
void report_legacy_backfill_proofs_at(const config_t *cfg, int rootfd,
                                      const storage_state_t *state,
                                      const char *receipt_date,
                                      const char *event_best_date,
                                      int64_t now_epoch);
void report_record_decide(const config_t *cfg, int64_t now_epoch,
                          storage_state_t *state, int manual, int daily_hour,
                          int daily_min, int retry_interval_seconds,
                          int max_attempts, report_record_decision_t *d);
void report_record_decide_at(const config_t *cfg, int rootfd,
                             int64_t now_epoch, storage_state_t *state,
                             int manual, int daily_hour, int daily_min,
                             int retry_interval_seconds, int max_attempts,
                             report_record_decision_t *d);
void report_persist_delivery_proof_raw(const config_t *cfg, int rootfd,
                                       int64_t now_epoch,
                                       const char *today_date,
                                       const char *archive_path,
                                       storage_state_t *state, int *out_rec_rc,
                                       char *rec_detail, size_t rec_detail_sz,
                                       int *out_sav_rc, char *state_detail,
                                       size_t state_detail_sz);
void report_finalize_detail(int rec_rc, const char *rec_err, int sav_rc,
                            const char *state_err, int ev_rc,
                            const char *ev_detail, char *detail,
                            size_t detail_sz);
int report_deliver_and_persist(const config_t *cfg, int rootfd,
                               i18n_lang_t lang,
                               int64_t now_epoch, const char *today_date,
                               const char *archive_path, storage_state_t *state,
                               int barrier, char *detail, size_t detail_sz,
                               int *out_state_save_failed,
                               int *out_proof_persisted);
void report_fill_result_common(report_attempt_result_t *res,
                               int64_t now_epoch);

#endif /* MTRTOOL_REPORT_INTERNAL_H */
