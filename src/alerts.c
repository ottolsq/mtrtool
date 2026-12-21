#include "alerts.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "collectors.h"
#include "feishu.h"
#include "i18n.h"
#include "metrics.h"

/*
 * Alert state machine + watch daemon (v0.3).
 * Architecture reference: docs/architecture.md sections 9 and 10.
 */

/* ---------------- state machine ---------------- */

static void fill_event(alert_event_t *event, alert_event_type_t type,
                       alert_level_t level, double value, double threshold,
                       double duration, int rule_index) {
    event->type = type;
    event->level = level;
    event->value = value;
    event->threshold = threshold;
    event->duration_seconds = duration;
    event->rule_index = rule_index;
}

static void reset_to_ok(alert_rule_state_t *state) {
    state->state = ALERT_STATE_OK;
    state->level = ALERT_LEVEL_OK;
    state->pending_since = 0.0;
    state->firing_since = 0.0;
    state->last_sent_time = 0.0;
    state->last_sent_level = ALERT_LEVEL_OK;
}

static double breach_duration(const alert_rule_state_t *state, double now) {
    /* The state field decides whether pending_since is valid: monotonic now
     * may legitimately be 0 when PENDING starts, so 0 is not a sentinel. */
    if (state->state != ALERT_STATE_PENDING &&
        state->state != ALERT_STATE_FIRING) {
        return 0.0;
    }
    double d = now - state->pending_since;
    return d > 0.0 ? d : 0.0;
}

static double firing_duration(const alert_rule_state_t *state, double now) {
    /* fired_since is valid whenever the rule is in FIRING, including when it
     * is 0.0. */
    if (state->state != ALERT_STATE_FIRING) return 0.0;
    double d = now - state->firing_since;
    return d > 0.0 ? d : 0.0;
}

int alerts_init_rule(alert_rule_state_t *state, int rule_index,
                     const config_rule_t *cfg) {
    if (!state || !cfg) return MTRTOOL_ERR_INVALID_ARG;
    if (rule_index < 0 || rule_index >= CONFIG_RULE_COUNT) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (!isfinite(cfg->warn) || !isfinite(cfg->crit) || cfg->warn < 0.0 ||
        !(cfg->warn < cfg->crit) || cfg->for_seconds <= 0 ||
        cfg->cooldown_seconds <= 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    memset(state, 0, sizeof(*state));
    state->rule_index = rule_index;
    state->state = ALERT_STATE_OK;
    state->level = ALERT_LEVEL_OK;
    state->pending_since = 0.0;
    state->firing_since = 0.0;
    state->last_sent_time = 0.0;
    state->last_sent_level = ALERT_LEVEL_OK;
    return MTRTOOL_OK;
}

int alerts_evaluate(const config_rule_t *cfg, alert_rule_state_t *state,
                    double value, double now, alert_event_t *event) {
    if (!cfg || !state || !event) return MTRTOOL_ERR_INVALID_ARG;

    if (!cfg->enabled) {
        reset_to_ok(state);
        return 0;
    }
    if (!isfinite(value) || !isfinite(now)) {
        /* Unavailable data never changes state and is never treated as recovery. */
        return 0;
    }

    int idx = state->rule_index;
    double warn = cfg->warn;
    double crit = cfg->crit;

    switch (state->state) {
    case ALERT_STATE_OK:
        if (value >= warn) {
            state->state = ALERT_STATE_PENDING;
            state->level = ALERT_LEVEL_OK;
            state->pending_since = now;
            state->firing_since = 0.0;
            alert_level_t lv = (value >= crit) ? ALERT_LEVEL_CRIT : ALERT_LEVEL_WARN;
            double thr = (lv == ALERT_LEVEL_CRIT) ? crit : warn;
            fill_event(event, ALERT_EVENT_PENDING, lv, value, thr, 0.0, idx);
            return 1;
        }
        state->level = ALERT_LEVEL_OK;
        return 0;

    case ALERT_STATE_PENDING:
        if (value < warn) {
            reset_to_ok(state);
            return 0;
        }
        if (now - state->pending_since >= (double)cfg->for_seconds) {
            alert_level_t lv = (value >= crit) ? ALERT_LEVEL_CRIT : ALERT_LEVEL_WARN;
            double thr = (lv == ALERT_LEVEL_CRIT) ? crit : warn;
            state->state = ALERT_STATE_FIRING;
            state->level = lv;
            state->firing_since = now;
            state->last_sent_time = now;
            state->last_sent_level = lv;
            double dur = breach_duration(state, now);
            fill_event(event, ALERT_EVENT_FIRING, lv, value, thr, dur, idx);
            return 1;
        }
        return 0;

    case ALERT_STATE_FIRING:
        if (state->level == ALERT_LEVEL_WARN) {
            if (value <= warn) {
                double dur = firing_duration(state, now);
                reset_to_ok(state);
                fill_event(event, ALERT_EVENT_RECOVERED, ALERT_LEVEL_OK, value,
                           warn, dur, idx);
                return 1;
            }
            if (value >= crit) {
                state->level = ALERT_LEVEL_CRIT;
                state->last_sent_time = now;
                state->last_sent_level = ALERT_LEVEL_CRIT;
                double dur = breach_duration(state, now);
                fill_event(event, ALERT_EVENT_ESCALATED, ALERT_LEVEL_CRIT,
                           value, crit, dur, idx);
                return 1;
            }
            if (now - state->last_sent_time >= (double)cfg->cooldown_seconds) {
                state->last_sent_time = now;
                state->last_sent_level = ALERT_LEVEL_WARN;
                double dur = breach_duration(state, now);
                fill_event(event, ALERT_EVENT_FIRING, ALERT_LEVEL_WARN, value,
                           warn, dur, idx);
                return 1;
            }
            return 0;
        }

        /* FIRING (CRIT) */
        if (value <= warn) {
            double dur = firing_duration(state, now);
            reset_to_ok(state);
            fill_event(event, ALERT_EVENT_RECOVERED, ALERT_LEVEL_OK, value, warn,
                       dur, idx);
            return 1;
        }
        if (value <= crit) {
            /* Hysteresis downgrade: only re-notify once the cooldown elapsed. */
            state->level = ALERT_LEVEL_WARN;
            if (now - state->last_sent_time >= (double)cfg->cooldown_seconds) {
                state->last_sent_time = now;
                state->last_sent_level = ALERT_LEVEL_WARN;
                double dur = breach_duration(state, now);
                fill_event(event, ALERT_EVENT_FIRING, ALERT_LEVEL_WARN, value,
                           warn, dur, idx);
                return 1;
            }
            return 0;
        }
        if (now - state->last_sent_time >= (double)cfg->cooldown_seconds) {
            state->last_sent_time = now;
            state->last_sent_level = ALERT_LEVEL_CRIT;
            double dur = breach_duration(state, now);
            fill_event(event, ALERT_EVENT_FIRING, ALERT_LEVEL_CRIT, value, crit,
                       dur, idx);
            return 1;
        }
        return 0;
    }
    return 0;
}

/* ---------------- watch daemon ---------------- */

static volatile sig_atomic_t g_watch_stop = 0;

static void watch_signal_handler(int sig) {
    (void)sig;
    g_watch_stop = 1;
}

static i18n_lang_t cfg_lang(const config_t *cfg) {
    if (cfg && strcmp(cfg->language, "en") == 0) return I18N_LANG_EN;
    return I18N_LANG_ZH;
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

static void watch_stderr_lang(i18n_lang_t lang, const char *key) {
    fputs(i18n_get_for(lang, key), stderr);
    fflush(stderr);
}

static void copy_str_n(char *dst, size_t dstsz, const char *src) {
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
        copy_str_n(out, outsz, tmp);
    } else {
        copy_str_n(out, outsz, "unknown");
    }
}

/* Extract the rule value from a snapshot; returns 0 when unavailable/skipped. */
static int rule_sample_value(int rule_index, const metrics_snapshot_t *snap,
                             double *out) {
    unsigned int updated = snap->updated;
    switch (rule_index) {
    case CONFIG_RULE_CPU:
        if (!(updated & METRICS_UPDATE_FAST) || !isfinite(snap->cpu_util_pct)) {
            return 0;
        }
        *out = snap->cpu_util_pct;
        return 1;
    case CONFIG_RULE_MEMORY:
        if (!(updated & METRICS_UPDATE_FAST) || !isfinite(snap->mem_util_pct)) {
            return 0;
        }
        *out = snap->mem_util_pct;
        return 1;
    case CONFIG_RULE_SWAP:
        if (!(updated & METRICS_UPDATE_FAST) || !isfinite(snap->swap_util_pct)) {
            return 0;
        }
        *out = snap->swap_util_pct;
        return 1;
    case CONFIG_RULE_DISK: {
        if (!(updated & METRICS_UPDATE_DISK_USAGE)) return 0;
        double best = NAN;
        for (size_t i = 0; i < snap->disk_usage_count; i++) {
            const metrics_disk_usage_t *m = &snap->disk_usages[i];
            if (m->stale || !isfinite(m->use_pct)) continue;
            if (!isfinite(best) || m->use_pct > best) best = m->use_pct;
        }
        if (!isfinite(best)) return 0;
        *out = best;
        return 1;
    }
    case CONFIG_RULE_IO_BUSY:
        if (!(updated & METRICS_UPDATE_FAST) || !isfinite(snap->io_busy_pct)) {
            return 0;
        }
        *out = snap->io_busy_pct;
        return 1;
    case CONFIG_RULE_AWAIT: {
        if (!(updated & METRICS_UPDATE_FAST)) return 0;
        double best = NAN;
        for (size_t i = 0; i < snap->disk_io_count; i++) {
            double v = snap->disks[i].await_ms;
            if (!isfinite(v)) continue;
            if (!isfinite(best) || v > best) best = v;
        }
        if (!isfinite(best) && isfinite(snap->io_await_ms)) {
            best = snap->io_await_ms;
        }
        if (!isfinite(best)) return 0;
        *out = best;
        return 1;
    }
    default:
        return 0;
    }
}

typedef struct {
    int valid;
    feishu_alert_t alert;
} pending_alert_t;

typedef struct {
    const config_t *cfg;
    i18n_lang_t lang;
    char hostname[128];
    char inflight_rule[64];
    char inflight_event[64];
    char inflight_level[64];
    int inflight;
    pending_alert_t pending; /* single-slot latest-wins queue */
} watch_ctx_t;

static void alert_display_names(const watch_ctx_t *ws,
                                const feishu_alert_t *alert, char *rule,
                                size_t rule_sz, char *event, size_t event_sz,
                                char *level, size_t level_sz) {
    copy_str_n(rule, rule_sz, localized_rule(ws->lang, alert->rule_name));
    copy_str_n(event, event_sz, alert->message);
    copy_str_n(level, level_sz, level_label(ws->lang, alert->level));
}

static void log_send_failure(const watch_ctx_t *ws, const char *rule,
                             const char *event, const char *level,
                             const char *reason) {
    char line[768];
    i18n_format_for(ws->lang, line, sizeof(line), "watch.event.failed", rule,
                     event, level, reason ? reason : "");
    fputs(line, stderr);
    fflush(stderr);
}

/* Start a send when idle, otherwise queue the latest pending alert. */
static void dispatch_alert(watch_ctx_t *ws, const feishu_alert_t *alert) {
    if (feishu_has_async()) {
        ws->pending.alert = *alert;
        ws->pending.valid = 1;
        return;
    }
    char rule[64], event[64], level[64];
    alert_display_names(ws, alert, rule, sizeof(rule), event, sizeof(event),
                        level, sizeof(level));
    char err[256];
    int rc = feishu_send_alert(ws->cfg, alert, err, sizeof(err));
    if (rc == MTRTOOL_OK) {
        copy_str_n(ws->inflight_rule, sizeof(ws->inflight_rule), rule);
        copy_str_n(ws->inflight_event, sizeof(ws->inflight_event), event);
        copy_str_n(ws->inflight_level, sizeof(ws->inflight_level), level);
        ws->inflight = 1;
    } else if (rc == MTRTOOL_ERR_BUSY) {
        ws->pending.alert = *alert;
        ws->pending.valid = 1;
    } else {
        log_send_failure(ws, rule, event, level,
                         err[0] ? err : mtrtool_status_str((mtrtool_status_t)rc));
    }
}

static void finish_async_send(watch_ctx_t *ws) {
    if (feishu_async_state() == FEISHU_ASYNC_SUCCESS) {
        char line[512];
        i18n_format_for(ws->lang, line, sizeof(line), "watch.event.sent",
                         ws->inflight_rule, ws->inflight_event,
                         ws->inflight_level);
        fputs(line, stderr);
        fflush(stderr);
    } else {
        log_send_failure(ws, ws->inflight_rule, ws->inflight_event,
                         ws->inflight_level, feishu_async_message());
    }
    ws->inflight = 0;
    if (ws->pending.valid) {
        feishu_alert_t next = ws->pending.alert;
        ws->pending.valid = 0;
        dispatch_alert(ws, &next);
    }
}

int alerts_watch_run(const config_t *cfg) {
    if (!cfg) return MTRTOOL_ERR_INVALID_ARG;
    i18n_lang_t lang = cfg_lang(cfg);

    if (!cfg->alerts_enabled) {
        watch_stderr_lang(lang, "watch.err.alerts_disabled");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (cfg->feishu_webhook[0] == '\0') {
        watch_stderr_lang(lang, "watch.err.webhook_missing");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (!feishu_validate_webhook(cfg->feishu_webhook)) {
        watch_stderr_lang(lang, "watch.err.webhook_invalid");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (cfg->feishu_timeout_seconds <= 0) {
        watch_stderr_lang(lang, "watch.err.timeout_invalid");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    int enabled_rules = 0;
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        if (cfg->rules[i].enabled) enabled_rules++;
    }
    if (enabled_rules == 0) {
        watch_stderr_lang(lang, "watch.err.no_rules");
        return MTRTOOL_ERR_INVALID_ARG;
    }

    alert_rule_state_t states[CONFIG_RULE_COUNT];
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        int rc = alerts_init_rule(&states[i], i, &cfg->rules[i]);
        if (rc != MTRTOOL_OK) {
            char line[512];
            i18n_format_for(lang, line, sizeof(line), "watch.err.init_failed",
                             mtrtool_status_str((mtrtool_status_t)rc));
            fputs(line, stderr);
            fflush(stderr);
            return rc;
        }
    }

    collectors_ctx_t *ctx = collectors_ctx_create(cfg);
    if (!ctx) {
        char line[512];
        i18n_format_for(lang, line, sizeof(line), "watch.err.init_failed",
                         i18n_get_for(lang, "watch.err.oom"));
        fputs(line, stderr);
        fflush(stderr);
        return MTRTOOL_ERR_NOMEM;
    }

    g_watch_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = watch_signal_handler;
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

    watch_ctx_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.cfg = cfg;
    ws.lang = lang;
    hostname_buf(ws.hostname, sizeof(ws.hostname));

    char startmsg[512];
    i18n_format_for(lang, startmsg, sizeof(startmsg), "watch.started",
                     ws.hostname, enabled_rules);
    fputs(startmsg, stderr);
    fflush(stderr);

    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);

    while (!g_watch_stop) {
        if (collectors_ctx_has_async_work(ctx)) {
            (void)collectors_ctx_poll_async(ctx);
        }
        if (feishu_has_async()) {
            if (feishu_poll_async()) {
                finish_async_send(&ws);
            }
        }
        if (!feishu_has_async() && ws.pending.valid) {
            feishu_alert_t next = ws.pending.alert;
            ws.pending.valid = 0;
            dispatch_alert(&ws, &next);
        }

        double now = collectors_monotonic_now();
        double due = collectors_ctx_next_due(ctx);
        if (due <= 0.0 || now >= due - 1e-9) {
            char cerr[256];
            int crc = collectors_ctx_collect_at(ctx, now, &snap, cerr,
                                                sizeof(cerr));
            if (crc == MTRTOOL_OK) {
                for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
                    if (!cfg->rules[i].enabled) continue;
                    double value = 0.0;
                    if (!rule_sample_value(i, &snap, &value)) continue;
                    alert_event_t ev;
                    memset(&ev, 0, sizeof(ev));
                    int erc = alerts_evaluate(&cfg->rules[i], &states[i], value,
                                              now, &ev);
                    if (erc != 1) continue;
                    if (ev.type != ALERT_EVENT_FIRING &&
                        ev.type != ALERT_EVENT_ESCALATED &&
                        ev.type != ALERT_EVENT_RECOVERED) {
                        continue; /* PENDING is internal only */
                    }
                    feishu_alert_t fa;
                    memset(&fa, 0, sizeof(fa));
                    copy_str_n(fa.hostname, sizeof(fa.hostname), ws.hostname);
                    const char *raw_name = config_rule_name(i);
                    copy_str_n(fa.rule_name, sizeof(fa.rule_name),
                               raw_name ? raw_name : "");
                    fa.level = ev.level;
                    fa.value = ev.value;
                    fa.threshold = ev.threshold;
                    fa.duration_seconds = ev.duration_seconds;
                    fa.timestamp = (double)time(NULL);
                    snprintf(fa.message, sizeof(fa.message), "%s",
                             i18n_get_for(lang, event_key(ev.type)));
                    dispatch_alert(&ws, &fa);
                }
            }
        }

        if (g_watch_stop) break;
        double now2 = collectors_monotonic_now();
        double sleep_s = 0.1;
        if (feishu_has_async() || collectors_ctx_has_async_work(ctx) ||
            ws.pending.valid) {
            sleep_s = 0.05;
        }
        double next = collectors_ctx_next_due(ctx);
        if (next > 0.0) {
            double d = next - now2;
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

    feishu_cancel_async();
    collectors_ctx_destroy(ctx);
    if (have_int) sigaction(SIGINT, &old_int, NULL);
    if (have_term) sigaction(SIGTERM, &old_term, NULL);
    if (have_hup) sigaction(SIGHUP, &old_hup, NULL);
    if (have_pipe) sigaction(SIGPIPE, &old_pipe, NULL);
    return MTRTOOL_OK;
}
