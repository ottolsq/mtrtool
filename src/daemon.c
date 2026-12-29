#include "daemon.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "alerts.h"
#include "collectors.h"
#include "feishu.h"
#include "i18n.h"
#include "metrics.h"
#include "report.h"
#include "storage.h"
#include "util.h"

/*
 * mtrtool v0.4a persistent monitoring daemon.
 * Architecture reference: docs/architecture-v0.4.md section 5.
 */
#include "daemon_internal.h"

static volatile sig_atomic_t g_daemon_stop = 0;

static void daemon_signal_handler(int sig) {
    (void)sig;
    g_daemon_stop = 1;
}

static i18n_lang_t cfg_lang(const config_t *cfg) {
    if (cfg && strcmp(cfg->language, "en") == 0) return I18N_LANG_EN;
    return I18N_LANG_ZH;
}

void daemon_copy_str_n(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dstsz) n = dstsz - 1;
    if (n > 0 && src) memcpy(dst, src, n);
    dst[n] = '\0';
}

static void hostname_buf(char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    char tmp[256];
    if (gethostname(tmp, sizeof(tmp)) == 0 && tmp[0] != '\0') {
        tmp[sizeof(tmp) - 1] = '\0';
        daemon_copy_str_n(out, outsz, tmp);
    } else {
        daemon_copy_str_n(out, outsz, "unknown");
    }
}

static const char *localized_rule(i18n_lang_t lang, const char *raw) {
    static const char *const k_raw[] = {
        "cpu", "memory", "swap", "disk", "io_busy", "await"
    };
    static const char *const k_keys[] = {
        "alert.rule.cpu", "alert.rule.memory", "alert.rule.swap",
        "alert.rule.disk", "alert.rule.io_busy", "alert.rule.await"
    };
    if (raw) {
        for (size_t i = 0; i < sizeof(k_raw) / sizeof(k_raw[0]); i++) {
            if (strcmp(raw, k_raw[i]) == 0) return i18n_get_for(lang, k_keys[i]);
        }
        if (raw[0] != '\0') return raw;
    }
    return i18n_get_for(lang, "alert.msg.none");
}

static const char *level_label(i18n_lang_t lang, alert_level_t level) {
    switch (level) {
    case ALERT_LEVEL_OK:
        return i18n_get_for(lang, "alert.level.ok");
    case ALERT_LEVEL_WARN:
        return i18n_get_for(lang, "alert.level.warn");
    case ALERT_LEVEL_CRIT:
        return i18n_get_for(lang, "alert.level.crit");
    }
    return i18n_get_for(lang, "alert.msg.none");
}

static const char *alert_level_raw(alert_level_t level) {
    switch (level) {
    case ALERT_LEVEL_WARN:
        return "warn";
    case ALERT_LEVEL_CRIT:
        return "crit";
    case ALERT_LEVEL_OK:
    default:
        return "ok";
    }
}

static const char *event_key(alert_event_type_t type) {
    switch (type) {
    case ALERT_EVENT_PENDING:
        return "alert.event.pending";
    case ALERT_EVENT_FIRING:
        return "alert.event.firing";
    case ALERT_EVENT_ESCALATED:
        return "alert.event.escalated";
    case ALERT_EVENT_RECOVERED:
        return "alert.event.recovered";
    case ALERT_EVENT_NONE:
    default:
        return "alert.msg.none";
    }
}

/* varargs localized stderr line (format string comes from the i18n table). */
void daemon_stderr_fmt(i18n_lang_t lang, const char *key, ...) {
    const char *fmt = i18n_get_for(lang, key);
    char buf[2048];
    va_list ap;
    va_start(ap, key);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
    fflush(stderr);
}

/* ---------------- pure detection helpers ---------------- */

int daemon_clock_jump_delta(int64_t prev_wall, double prev_mono, int64_t wall,
                            double mono, double *out_delta) {
    double dwall = (double)(wall - prev_wall);
    double dmono = mono - prev_mono;
    double diff = dwall - dmono;
    if (fabs(diff) > 5.0) {
        if (out_delta) *out_delta = diff;
        return 1;
    }
    return 0;
}

int daemon_is_sampling_gap(double prev_mono, double mono,
                           int raw_interval_seconds, double *out_gap_seconds) {
    if (raw_interval_seconds <= 0) return 0;
    double gap = mono - prev_mono;
    if (gap > (double)raw_interval_seconds * 2.5) {
        if (out_gap_seconds) *out_gap_seconds = gap;
        return 1;
    }
    return 0;
}

int daemon_gap_tick_advance(double *last_healthy_mono, double mono,
                            int raw_interval_seconds,
                            double *out_gap_seconds) {
    if (!last_healthy_mono) return 0;
    int gap = daemon_is_sampling_gap(*last_healthy_mono, mono,
                                     raw_interval_seconds, out_gap_seconds);
    *last_healthy_mono = mono;
    return gap;
}

/* ---------------- alerts dispatch ---------------- */

typedef struct {
    int valid;
    feishu_alert_t alert;
} pending_alert_t;

typedef struct {
    const config_t *cfg;
    i18n_lang_t lang;
    char hostname[128];
    alert_rule_state_t states[CONFIG_RULE_COUNT];
    int inflight;
    char inflight_rule_raw[64];
    char inflight_rule_disp[64];
    char inflight_event[64];
    char inflight_level_disp[64];
    char inflight_level_raw[8];
    pending_alert_t pending;
} daemon_ctx_t;

static void alert_display_names(const daemon_ctx_t *dc,
                                const feishu_alert_t *alert, char *rule,
                                size_t rule_sz, char *event, size_t event_sz,
                                char *level, size_t level_sz) {
    daemon_copy_str_n(rule, rule_sz, localized_rule(dc->lang, alert->rule_name));
    daemon_copy_str_n(event, event_sz, alert->message);
    daemon_copy_str_n(level, level_sz, level_label(dc->lang, alert->level));
}

static void log_alert_send_failure(const daemon_ctx_t *dc, const char *rule,
                                   const char *event, const char *level,
                                   const char *reason) {
    daemon_stderr_fmt(dc->lang, "watch.event.failed", rule, event, level,
               reason ? reason : "");
}

static void log_alert_send_failure_event(const daemon_ctx_t *dc,
                                         int64_t wall, const char *rule_raw,
                                         const char *alert_level,
                                         const char *reason) {
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.rule = rule_raw;
    extra.alert_level = alert_level;
    extra.has_reason = 1;
    extra.reason = reason ? reason : "";
    daemon_event(dc->cfg, dc->lang, wall, "alert_send_failed", "error",
                 "event.alert_send_failed", &extra);
}

static void dispatch_alert(daemon_ctx_t *dc, const feishu_alert_t *alert,
                           int64_t wall) {
    if (feishu_has_async()) {
        dc->pending.alert = *alert;
        dc->pending.valid = 1;
        return;
    }
    char rule[64], event[64], level[64];
    alert_display_names(dc, alert, rule, sizeof(rule), event, sizeof(event),
                        level, sizeof(level));
    char err[256];
    err[0] = '\0';
    int rc = feishu_send_alert(dc->cfg, alert, err, sizeof(err));
    if (rc == MTRTOOL_OK) {
        daemon_copy_str_n(dc->inflight_rule_raw, sizeof(dc->inflight_rule_raw),
                   alert->rule_name);
        daemon_copy_str_n(dc->inflight_rule_disp, sizeof(dc->inflight_rule_disp),
                   rule);
        daemon_copy_str_n(dc->inflight_event, sizeof(dc->inflight_event), event);
        daemon_copy_str_n(dc->inflight_level_disp, sizeof(dc->inflight_level_disp),
                   level);
        daemon_copy_str_n(dc->inflight_level_raw, sizeof(dc->inflight_level_raw),
                   alert_level_raw(alert->level));
        dc->inflight = 1;
    } else if (rc == MTRTOOL_ERR_BUSY) {
        dc->pending.alert = *alert;
        dc->pending.valid = 1;
    } else {
        const char *reason =
            err[0] ? err : mtrtool_status_str((mtrtool_status_t)rc);
        log_alert_send_failure(dc, rule, event, level, reason);
        log_alert_send_failure_event(dc, wall, alert->rule_name,
                                     alert_level_raw(alert->level), reason);
    }
}

static void finish_async_send(daemon_ctx_t *dc, int64_t wall) {
    if (feishu_async_state() == FEISHU_ASYNC_SUCCESS) {
        daemon_stderr_fmt(dc->lang, "watch.event.sent", dc->inflight_rule_disp,
                   dc->inflight_event, dc->inflight_level_disp);
        storage_event_extra_t extra;
        memset(&extra, 0, sizeof(extra));
        extra.rule = dc->inflight_rule_raw;
        extra.alert_level = dc->inflight_level_raw;
        daemon_event(dc->cfg, dc->lang, wall, "alert_sent", "info",
                     "event.alert_sent", &extra);
    } else {
        const char *reason = feishu_async_message();
        log_alert_send_failure(dc, dc->inflight_rule_disp,
                               dc->inflight_event, dc->inflight_level_disp,
                               reason);
        log_alert_send_failure_event(dc, wall, dc->inflight_rule_raw,
                                     dc->inflight_level_raw, reason);
    }
    dc->inflight = 0;
    if (dc->pending.valid) {
        feishu_alert_t next = dc->pending.alert;
        dc->pending.valid = 0;
        dispatch_alert(dc, &next, wall);
    }
}

static void record_alert_event(daemon_ctx_t *dc, const alert_event_t *ev,
                               int64_t wall, const char *rule_raw) {
    const char *type = NULL;
    const char *msg_key = NULL;
    const char *log_level = "warn";
    switch (ev->type) {
    case ALERT_EVENT_FIRING:
        type = "alert_triggered";
        msg_key = "event.alert_triggered";
        log_level = "warn";
        break;
    case ALERT_EVENT_ESCALATED:
        type = "alert_escalated";
        msg_key = "event.alert_escalated";
        log_level = "warn";
        break;
    case ALERT_EVENT_RECOVERED:
        type = "alert_recovered";
        msg_key = "event.alert_recovered";
        log_level = "info";
        break;
    default:
        return;
    }
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.rule = rule_raw;
    extra.alert_level = alert_level_raw(ev->level);
    extra.has_value = 1;
    extra.value = ev->value;
    extra.has_threshold = 1;
    extra.threshold = ev->threshold;
    extra.has_duration = 1;
    extra.duration_seconds = ev->duration_seconds;
    daemon_event(dc->cfg, dc->lang, wall, type, log_level, msg_key, &extra);
}

/* ---------------- daemon main loop ---------------- */

int daemon_run(const config_t *cfg) {
    if (!cfg) return MTRTOOL_ERR_INVALID_ARG;
    i18n_lang_t lang = cfg_lang(cfg);
    int storage_enabled = cfg->storage_enabled ? 1 : 0;
    int enabled_rules = 0;
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        if (cfg->alerts_enabled && cfg->rules[i].enabled) enabled_rules++;
    }

    /* 1. Storage directory + single-instance lock. */
    storage_lock_t lock;
    storage_lock_init(&lock);
    char storage_err[256];
    storage_err[0] = '\0';
    if (storage_enabled) {
        if (storage_ensure_dirs(cfg->storage_dir, storage_err,
                                sizeof(storage_err)) != STORAGE_OK) {
            daemon_stderr_fmt(lang, "daemon.err.storage", storage_err);
            return MTRTOOL_ERR_IO;
        }
        int lrc = storage_lock_acquire(cfg->storage_dir, &lock);
        if (lrc == STORAGE_ERR_LOCKED) {
            daemon_stderr_fmt(lang, "daemon.err.locked", cfg->storage_dir);
            return MTRTOOL_ERR_BUSY;
        }
        if (lrc != STORAGE_OK) {
            daemon_stderr_fmt(lang, "daemon.err.lock", storage_strerror(lrc));
            return (int)lrc;
        }
    }

    /* 2. Collector ctx + alert rule states. */
    alert_rule_state_t states[CONFIG_RULE_COUNT];
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        int rc = alerts_init_rule(&states[i], i, &cfg->rules[i]);
        if (rc != MTRTOOL_OK) {
            daemon_stderr_fmt(lang, "daemon.err.init",
                       mtrtool_status_str((mtrtool_status_t)rc));
            if (storage_enabled) storage_lock_release(&lock);
            return rc;
        }
    }
    collectors_ctx_t *ctx = collectors_ctx_create(cfg);
    if (!ctx) {
        daemon_stderr_fmt(lang, "daemon.err.init",
                   i18n_get_for(lang, "watch.err.oom"));
        if (storage_enabled) storage_lock_release(&lock);
        return MTRTOOL_ERR_NOMEM;
    }

    daemon_ctx_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.cfg = cfg;
    dc.lang = lang;
    hostname_buf(dc.hostname, sizeof(dc.hostname));
    memcpy(dc.states, states, sizeof(states));

    /* 3. Signals: graceful stop on INT/TERM/HUP; ignore SIGPIPE. */
    g_daemon_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = daemon_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    struct sigaction old_int, old_term, old_hup, old_pipe;
    int have_int = sigaction(SIGINT, &sa, &old_int) == 0;
    int have_term = sigaction(SIGTERM, &sa, &old_term) == 0;
    int have_hup = sigaction(SIGHUP, &sa, &old_hup) == 0;
    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    int have_pipe = sigaction(SIGPIPE, &ign, &old_pipe) == 0;

    if (cfg->alerts_enabled) {
        if (cfg->feishu_webhook[0] == '\0') {
            daemon_stderr_fmt(lang, "daemon.warn.webhook_missing");
        } else if (!feishu_validate_webhook(cfg->feishu_webhook)) {
            daemon_stderr_fmt(lang, "daemon.warn.webhook_invalid");
        }
    }

    /* 4. Clock setup (test-only injection advances with the monotonic clock). */
    double mono_start = collectors_monotonic_now();
    int injected_clock = 0;
    int64_t injected_base = 0;
    if (util_test_now_env(&injected_base)) {
        injected_clock = 1;
    } else {
        injected_base = (int64_t)time(NULL);
    }
    int64_t start_wall =
        injected_clock
            ? injected_base + (int64_t)(collectors_monotonic_now() - mono_start)
            : (int64_t)time(NULL);
    collectors_ctx_set_wall_clock(ctx, injected_clock, injected_base,
                                  mono_start);

    /* 5. Event + startup cleanup (report state is re-read fresh under
       report.lock whenever a report is due). */
    daemon_event_queue_init(lang);
    throttle_t throttle;
    memset(&throttle, 0, sizeof(throttle));
    if (storage_enabled) {
        int evrc = daemon_event_sync(cfg, lang, start_wall, "daemon_start",
                                     "info", "event.daemon_start", NULL);
        if (evrc != STORAGE_OK) {
            daemon_stderr_fmt(lang, "daemon.err.event", storage_strerror(evrc));
            collectors_ctx_destroy(ctx);
            storage_lock_release(&lock);
            return MTRTOOL_ERR_IO;
        }
        daemon_run_cleanup(cfg, lang, start_wall, mono_start, &throttle, 1);
    }
    const char *storage_desc =
        storage_enabled ? cfg->storage_dir
                        : i18n_get_for(lang, "daemon.storage.disabled");
    daemon_stderr_fmt(lang, "daemon.started", dc.hostname, enabled_rules,
               storage_desc);

    /* Buffers reused each history tick. */
    storage_mount_meta_t *mount_meta =
        calloc(METRICS_MAX_MOUNTS, sizeof(storage_mount_meta_t));

    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);

    int raw_interval = cfg->raw_interval_seconds > 0
                           ? cfg->raw_interval_seconds
                           : 5;
    int daily_hour = 10, daily_min = 0;
    report_daily_time_hm(cfg, &daily_hour, &daily_min);
    history_state_t hist;
    memset(&hist, 0, sizeof(hist));
    hist.last_history_ok = 1;
    hist.last_healthy_mono = mono_start;
    report_async_t report_ctx;
    report_async_init(&report_ctx);
    char report_no_data_date[16];
    report_no_data_date[0] = '\0';
    int64_t report_no_data_until_wall = 0;
    double next_history = mono_start;
    double next_cleanup = mono_start + 3600.0;
    int processed_write = 0; /* first history write occurs on first loop */
    int have_clock_prev = 0;
    int64_t prev_wall = start_wall;
    double prev_mono = mono_start;
    char last_date[STORAGE_DATE_LEN];
    last_date[0] = '\0';
    char warned_no_storage_report[16];
    warned_no_storage_report[0] = '\0';

    while (!g_daemon_stop) {
        double mono = collectors_monotonic_now();
        int64_t wall = injected_clock
                           ? injected_base + (int64_t)(mono - mono_start)
                           : (int64_t)time(NULL);

        /* Async polling: report send and alert send share the single Feishu
           in-flight job, so only one owner polls it at a time. */
        if (collectors_ctx_has_async_work(ctx)) {
            (void)collectors_ctx_poll_async(ctx);
        }
        if (storage_enabled) {
            report_async_maintenance(cfg, lang, wall, &report_ctx);
            daemon_event_queue_poll(cfg, lang);
        }
        /* The single Feishu curl job belongs to whoever started it: while a
           report is only preparing, an alert curl may be in flight and must
           still be polled/finished here; once report send starts,
           report_async_poll owns polling it. */
        if (cfg->alerts_enabled && feishu_has_async() &&
            !report_async_sending(&report_ctx)) {
            if (feishu_poll_async()) {
                finish_async_send(&dc, wall);
            }
        }
        if (report_ctx.in_flight) {
            report_attempt_result_t rres;
            if (report_async_poll(cfg, lang, wall, &report_ctx, &rres)) {
                if (rres.state_corrupt) {
                    const char *sd =
                        rres.corrupt_entry[0]
                            ? rres.corrupt_entry
                            : (rres.pending_date[0] ? rres.pending_date
                                                    : rres.today_date);
                    daemon_stderr_fmt(lang, "daemon.report.state_corrupt", sd,
                               cfg->storage_dir, sd);
                } else if (rres.pending_unconfirmed) {
                    const char *pd = rres.pending_date[0]
                                         ? rres.pending_date
                                         : rres.today_date;
                    daemon_stderr_fmt(lang, "daemon.report.pending_unconfirmed", pd,
                               pd, cfg->storage_dir, pd);
                } else if (rres.already_sent) {
                    /* delivery proof reconciled; no log/send */
                } else if (rres.sent) {
                    if (rres.state_save_failed) {
                        daemon_stderr_fmt(lang, "daemon.report.state_failed",
                                   rres.error);
                    } else {
                        daemon_stderr_fmt(lang, "daemon.report.sent",
                                   rres.archive_path);
                    }
                } else if (rres.no_data) {
                    daemon_stderr_fmt(lang, "daemon.report.skipped");
                    daemon_copy_str_n(report_no_data_date,
                               sizeof(report_no_data_date),
                               rres.today_date);
                    report_no_data_until_wall =
                        wall + REPORT_RETRY_INTERVAL_SECONDS;
                } else if (!rres.attempted) {
                    if (rres.error_code != STORAGE_OK) {
                        daemon_storage_error(cfg, lang, wall, mono,
                                             &throttle, "report",
                                             rres.error_code);
                    }
                } else if (rres.state_save_failed) {
                    daemon_stderr_fmt(lang, "daemon.report.failed_state",
                               rres.error, rres.state_error);
                } else {
                    daemon_stderr_fmt(lang, "daemon.report.failed", rres.error);
                }
            }
        }
        if (cfg->alerts_enabled && !feishu_has_async() && dc.pending.valid) {
            feishu_alert_t next = dc.pending.alert;
            dc.pending.valid = 0;
            dispatch_alert(&dc, &next, wall);
        }

        /* Collector schedule + alert evaluation. */
        double due = collectors_ctx_next_due(ctx);
        if (due <= 0.0 || mono >= due - 1e-9) {
            char cerr[256];
            int crc = collectors_ctx_collect_at(ctx, mono, &snap, cerr,
                                                sizeof(cerr));
            if (crc == MTRTOOL_OK && cfg->alerts_enabled) {
                for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
                    if (!cfg->rules[i].enabled) continue;
                    double value = 0.0;
                    if (!alerts_rule_value(i, &snap, &value)) continue;
                    alert_event_t ev;
                    memset(&ev, 0, sizeof(ev));
                    int erc = alerts_evaluate(&cfg->rules[i], &dc.states[i],
                                              value, mono, &ev);
                    if (erc != 1) continue;
                    if (ev.type != ALERT_EVENT_FIRING &&
                        ev.type != ALERT_EVENT_ESCALATED &&
                        ev.type != ALERT_EVENT_RECOVERED) {
                        continue;
                    }
                    const char *raw_name = config_rule_name(i);
                    record_alert_event(&dc, &ev, wall,
                                       raw_name ? raw_name : "");
                    feishu_alert_t fa;
                    memset(&fa, 0, sizeof(fa));
                    daemon_copy_str_n(fa.hostname, sizeof(fa.hostname), dc.hostname);
                    daemon_copy_str_n(fa.rule_name, sizeof(fa.rule_name),
                               raw_name ? raw_name : "");
                    fa.level = ev.level;
                    fa.value = ev.value;
                    fa.threshold = ev.threshold;
                    fa.duration_seconds = ev.duration_seconds;
                    fa.timestamp = (double)wall;
                    snprintf(fa.message, sizeof(fa.message), "%s",
                             i18n_get_for(lang, event_key(ev.type)));
                    dispatch_alert(&dc, &fa, wall);
                }
            } else if (crc != MTRTOOL_OK) {
                /* Collector error: keep running; report through storage event. */
                daemon_storage_error(cfg, lang, wall, mono, &throttle,
                                     "collector", crc);
            }
        }

        /* History tick (monotonic schedule). */
        if (storage_enabled &&
            (!processed_write || mono >= next_history - 1e-9)) {
            history_write_result_t hres = daemon_write_history(
                cfg, ctx, &snap, wall, mono, lang, &hist, mount_meta,
                METRICS_MAX_MOUNTS, &throttle);
            if (hres.host_ok) {
                /* Detect stalls based on the interval since the last healthy
                   history write/tick, not merely since the last failed try. */
                daemon_note_healthy_tick(cfg, lang, wall, mono, raw_interval,
                                         &hist);
                hist.last_history_ok = 1;
            } else if (hres.attempted) {
                /* Host write failed: keep the previous healthy baseline so a
                   later successful write reports the full gap. */
                hist.last_history_ok = 0;
            } else if (hist.last_history_ok) {
                /* No new sample was due (raw_interval faster than the
                   sampling interval); still a healthy tick, but check the
                   loop stall before advancing the baseline so a pause that
                   ends before the next sample is due is still reported once. */
                daemon_note_healthy_tick(cfg, lang, wall, mono, raw_interval,
                                         &hist);
            }
            if (!processed_write) {
                processed_write = 1;
                next_history = mono + (double)raw_interval;
            } else {
                next_history += (double)raw_interval;
                if (next_history <= mono) {
                    next_history = mono + (double)raw_interval;
                }
            }
        }

        /* Hourly retention cleanup. */
        if (storage_enabled && mono >= next_cleanup) {
            daemon_run_cleanup(cfg, lang, wall, mono, &throttle, 0);
            /* Meta may have been pruned; resubmit active identities once. */
            daemon_history_svc_meta_clear(&hist.meta_cache);
            next_cleanup = mono + 3600.0;
        }

        /* Daily report scheduling. */
        if (cfg->report_enabled) {
            if (!storage_enabled) {
                char today8[STORAGE_DATE_LEN];
                util_format_local_date(wall, today8);
                char today_dash[16];
                snprintf(today_dash, sizeof(today_dash), "%.4s-%.2s-%.2s",
                         today8, today8 + 4, today8 + 6);
                int hh = 0, mm = 0;
                util_local_hms(wall, &hh, &mm, NULL);
                if (hh * 60 + mm >= daily_hour * 60 + daily_min &&
                    strcmp(warned_no_storage_report, today_dash) != 0) {
                    daemon_copy_str_n(warned_no_storage_report,
                               sizeof(warned_no_storage_report), today_dash);
                    daemon_stderr_fmt(lang, "daemon.warn.report_no_storage");
                }
            } else if (!report_ctx.in_flight && !feishu_has_async()) {
                char today8[STORAGE_DATE_LEN];
                util_format_local_date(wall, today8);
                char today_dash[16];
                snprintf(today_dash, sizeof(today_dash), "%.4s-%.2s-%.2s",
                         today8, today8 + 4, today8 + 6);
                int suppressed =
                    strcmp(report_no_data_date, today_dash) == 0 &&
                    wall < report_no_data_until_wall;
                if (!suppressed) {
                    report_attempt_result_t rres;
                    int rrc = report_async_begin(
                        cfg, lang, wall, daily_hour, daily_min,
                        REPORT_RETRY_INTERVAL_SECONDS,
                        REPORT_RETRY_MAX_ATTEMPTS, 0, &report_ctx, &rres);
                    if (rrc != STORAGE_OK) {
                        daemon_storage_error(cfg, lang, wall, mono,
                                             &throttle, "report", rrc);
                    } else if (rres.attempted) {
                        if (rres.no_data) {
                            daemon_stderr_fmt(lang, "daemon.report.skipped");
                            daemon_copy_str_n(report_no_data_date,
                                       sizeof(report_no_data_date),
                                       today_dash);
                            report_no_data_until_wall =
                                wall + REPORT_RETRY_INTERVAL_SECONDS;
                        } else if (rres.in_flight) {
                            /* completion handled by report_async_poll */
                        } else if (rres.state_save_failed) {
                            daemon_stderr_fmt(lang, "daemon.report.state_failed",
                                       rres.error);
                        } else if (rres.sent) {
                            daemon_stderr_fmt(lang, "daemon.report.sent",
                                       rres.archive_path);
                        } else {
                            daemon_stderr_fmt(lang, "daemon.report.failed",
                                       rres.error);
                        }
                    }
                }
            }
        }

        /* Clock jump detection (wall vs monotonic delta and date rollback). */
        if (storage_enabled) {
            double jump = 0.0;
            int jumped = 0;
            if (have_clock_prev &&
                daemon_clock_jump_delta(prev_wall, prev_mono, wall, mono,
                                        &jump)) {
                storage_event_extra_t extra;
                memset(&extra, 0, sizeof(extra));
                extra.has_delta_seconds = 1;
                extra.delta_seconds = jump;
                daemon_event(cfg, lang, wall, "clock_jump", "warn",
                             "event.clock_jump", &extra);
                jumped = 1;
            }
            char today8[STORAGE_DATE_LEN];
            util_format_local_date(wall, today8);
            if (!jumped && last_date[0] != '\0' &&
                util_date_valid(today8) &&
                strcmp(today8, last_date) < 0) {
                daemon_event(cfg, lang, wall, "clock_jump", "warn",
                             "event.clock_jump", NULL);
            }
            daemon_copy_str_n(last_date, sizeof(last_date), today8);
            prev_wall = wall;
            prev_mono = mono;
            have_clock_prev = 1;
        }

        if (g_daemon_stop) break;

        /* Wake at the earliest of collector due, history tick, report/cleanup
         * check, capped at 0.5 s so signals/report checks stay responsive. */
        double sleep_s = 0.5;
        if (storage_enabled) daemon_event_queue_poll(cfg, lang);
        if (feishu_has_async() || collectors_ctx_has_async_work(ctx) ||
            dc.pending.valid || report_ctx.in_flight ||
            report_ctx.bg_reconcile || report_ctx.save_pid > 0 ||
            daemon_event_queue_busy()) {
            sleep_s = 0.05;
        }
        double now2 = collectors_monotonic_now();
        double next = collectors_ctx_next_due(ctx);
        if (next > 0.0) {
            double d = next - now2;
            if (d > 0.0 && d < sleep_s) sleep_s = d;
        }
        if (storage_enabled && processed_write) {
            double d = next_history - now2;
            if (d > 0.0 && d < sleep_s) sleep_s = d;
        }
        if (sleep_s < 0.005) sleep_s = 0.005;
        struct timespec ts;
        ts.tv_sec = (time_t)sleep_s;
        ts.tv_nsec = (long)((sleep_s - (double)ts.tv_sec) * 1e9);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        nanosleep(&ts, NULL);
    }

    /* Graceful shutdown: cancel/reap children, write daemon_stop, release.
       Pass the current wall time so a completed-but-unpolled delivery is
       finalized under the actual completion date (even across midnight). */
    int64_t stop_wall = injected_clock
                            ? injected_base +
                                  (int64_t)(collectors_monotonic_now() -
                                            mono_start)
                            : (int64_t)time(NULL);
    int cancel_rc = report_async_cancel_at(cfg, lang, stop_wall, &report_ctx);
    if (cancel_rc != STORAGE_OK) {
        /* report_async_cancel_at printed the localized persistence-failure
           reason; exit 1 instead of silently losing proof/retry state. */
    }
    feishu_cancel_async();
    collectors_ctx_destroy(ctx);
    if (storage_enabled) {
        daemon_event_queue_shutdown(cfg, lang, 250);
        daemon_event_on_stop(cfg, lang, stop_wall, "daemon_stop", "info",
                             "event.daemon_stop", NULL);
    }
    daemon_stderr_fmt(lang, "daemon.stopped");
    daemon_history_svc_ts_map_free(&hist.svc_ts);
    daemon_history_svc_meta_clear(&hist.meta_cache);
    daemon_history_svc_meta_batch_free(&hist.meta_batch);
    free(mount_meta);
    if (storage_enabled) storage_lock_release(&lock);
    if (have_int) sigaction(SIGINT, &old_int, NULL);
    if (have_term) sigaction(SIGTERM, &old_term, NULL);
    if (have_hup) sigaction(SIGHUP, &old_hup, NULL);
    if (have_pipe) sigaction(SIGPIPE, &old_pipe, NULL);
    return cancel_rc == STORAGE_OK ? MTRTOOL_OK : MTRTOOL_ERR_IO;
}
