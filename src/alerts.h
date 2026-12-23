#ifndef MTRTOOL_ALERTS_H
#define MTRTOOL_ALERTS_H

#include <stddef.h>

#include "common.h"
#include "config.h"
#include "metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Alert rule state machine and watch daemon (v0.3).
 *
 * Architecture reference: docs/architecture.md section 9.
 *
 * State machine (pure, no I/O, `now` is monotonic seconds):
 *   - disabled rule: no events; state is reset to OK and alerts_evaluate returns 0.
 *   - non-finite value: no state change and no event (returns 0); unavailable
 *     data is never treated as recovery.
 *   - OK: value >= warn -> PENDING (event ALERT_EVENT_PENDING, duration 0).
 *   - PENDING: value < warn -> OK quietly; once now - pending_since >=
 *     for_seconds -> FIRING(WARN/CRIT) with ALERT_EVENT_FIRING.
 *   - FIRING(WARN): value <= warn -> RECOVERED; value >= crit -> ESCALATED
 *     (bypasses cooldown); otherwise re-notify FIRING after cooldown_seconds.
 *   - FIRING(CRIT): value <= warn -> RECOVERED; value <= crit -> downgrade to
 *     FIRING(WARN), re-notify FIRING(WARN) only if cooldown elapsed; otherwise
 *     re-notify FIRING(CRIT) after cooldown_seconds.
 *
 * Timestamps start at 0 and monotonic `now` >= 0 is expected to increase;
 * `now == 0` is a valid pending/firing timestamp (validity is decided by the
 * state, never by testing a timestamp against 0 as a sentinel). The FIRING
 * transition sets last_sent_time = now explicitly, so the first firing is not
 * suppressed by the cooldown check.
 */

typedef enum {
    ALERT_STATE_OK = 0,
    ALERT_STATE_PENDING,
    ALERT_STATE_FIRING
} alert_state_t;

typedef enum {
    ALERT_LEVEL_OK = 0,
    ALERT_LEVEL_WARN,
    ALERT_LEVEL_CRIT
} alert_level_t;

typedef enum {
    ALERT_EVENT_NONE = 0,
    ALERT_EVENT_PENDING,
    ALERT_EVENT_FIRING,
    ALERT_EVENT_ESCALATED,
    ALERT_EVENT_RECOVERED
} alert_event_type_t;

typedef struct {
    alert_event_type_t type;
    alert_level_t level;
    double value;
    double threshold;
    double duration_seconds;
    int rule_index;
} alert_event_t;

typedef struct {
    int rule_index;
    alert_state_t state;
    alert_level_t level;
    double pending_since;
    double last_sent_time;
    alert_level_t last_sent_level;
    double firing_since; /* extension: when FIRING started (for recovery duration) */
} alert_rule_state_t;

/*
 * Initialize rule state. Returns MTRTOOL_OK, or MTRTOOL_ERR_INVALID_ARG when
 * state/cfg is NULL, rule_index is out of range, or the rule config is invalid
 * (for_seconds/cooldown_seconds <= 0, warn < 0, warn >= crit, non-finite).
 */
int alerts_init_rule(alert_rule_state_t *state, int rule_index,
                     const config_rule_t *cfg);

/*
 * Evaluate one sample against a rule.
 * Returns 1 and fully fills event when an alert event is produced, 0 when no
 * event is due (or the rule is disabled / the value is non-finite), or a
 * negative MTRTOOL_* error code on invalid arguments.
 *
 * Duration semantics: PENDING events report 0; FIRING/ESCALATED/cooldown
 * re-notifications report now - pending_since (time since the breach began);
 * RECOVERED reports now - firing_since (time spent firing, or 0).
 */
int alerts_evaluate(const config_rule_t *cfg, alert_rule_state_t *state,
                    double value, double now, alert_event_t *event);

/*
 * Extract the value watched by a rule from a snapshot (v0.4a daemon reuse of
 * the v0.3 watch mapping). Returns 1 and writes *out when a finite value is
 * available, 0 when unavailable/skipped.
 */
int alerts_rule_value(int rule_index, const metrics_snapshot_t *snap,
                      double *out);

/*
 * Background watch entry point (v0.3 name kept for compatibility). Since
 * v0.4a it is a compatibility alias for daemon_run(): sample, persist
 * history, evaluate enabled alerts and dispatch Feishu alerts asynchronously,
 * run the daily report, and exit 0 after a graceful SIGINT/SIGTERM/SIGHUP.
 * Returns MTRTOOL_OK on graceful stop or a negative status on setup failure.
 */
int alerts_watch_run(const config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_ALERTS_H */
