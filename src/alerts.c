#include "alerts.h"

#include <math.h>
#include <string.h>

#include "daemon.h"
#include "metrics.h"

/*
 * Alert state machine (v0.3). The v0.4a daemon loop lives in daemon.c and
 * reuses alerts_evaluate() and alerts_rule_value().
 * Architecture reference: docs/architecture.md sections 9 and 10;
 * docs/architecture-v0.4.md section 5.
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

int alerts_rule_value(int rule_index, const metrics_snapshot_t *snap,
                      double *out) {
    if (!snap || !out) return 0;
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
        if (!(updated & METRICS_UPDATE_FAST) ||
            !isfinite(snap->swap_util_pct)) {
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

int alerts_watch_run(const config_t *cfg) {
    /* v0.4a: watch is a compatibility alias for daemon. */
    return daemon_run(cfg);
}
