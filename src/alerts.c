#include "alerts.h"

/*
 * Alert state machine stubs (v0.1 skeleton).
 * Architecture reference: docs/architecture.md section 9.
 * TODO(v0.3): threshold + for_seconds + hysteresis + cooldown + escalation,
 * recovery notifications, and the watch daemon loop with monotonic clock.
 */

int alerts_init_rule(alert_rule_state_t *state, int rule_index,
                     const config_rule_t *cfg) {
    (void)state;
    (void)rule_index;
    (void)cfg;
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int alerts_evaluate(const config_rule_t *cfg, alert_rule_state_t *state,
                    double value, double now, alert_event_t *event) {
    (void)cfg;
    (void)state;
    (void)value;
    (void)now;
    (void)event;
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int alerts_watch_run(const config_t *cfg) {
    (void)cfg;
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}
