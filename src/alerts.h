#ifndef MTRTOOL_ALERTS_H
#define MTRTOOL_ALERTS_H

#include <stddef.h>

#include "common.h"
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Alert rule state machine (v0.1 skeleton: documented stubs).
 *
 * Architecture reference: docs/architecture.md section 9.
 * Planned states: OK -> PENDING -> WARN/CRIT with for_seconds, hysteresis
 * (recovery uses value <= warn, CRIT -> WARN uses value <= crit),
 * cooldown_seconds per rule/level, level escalation bypassing cooldown, and
 * recovery notifications. The watch daemon, not the TUI, sends alerts.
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
} alert_rule_state_t;

/* Initialize rule state from config (TODO section 9). */
int alerts_init_rule(alert_rule_state_t *state, int rule_index,
                     const config_rule_t *cfg);

/*
 * Evaluate one sample against a rule (TODO section 9).
 * Returns 1 and fills event when an alert event is produced, 0 when no event
 * is due, or a negative MTRTOOL_* error code on failure.
 */
int alerts_evaluate(const config_rule_t *cfg, alert_rule_state_t *state,
                    double value, double now, alert_event_t *event);

/* Background watch loop: sample, evaluate rules, dispatch Feishu alerts. TODO section 9. */
int alerts_watch_run(const config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_ALERTS_H */
