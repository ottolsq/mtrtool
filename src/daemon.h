#ifndef MTRTOOL_DAEMON_H
#define MTRTOOL_DAEMON_H

#include <stdint.h>

#include "common.h"
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mtrtool v0.4a persistent monitoring daemon (`mtrtool daemon`, with `watch`
 * kept as a compatibility alias). No TTY/curses dependency; samples with the
 * existing collectors, writes fixed-size history/meta, evaluates v0.3 alert
 * rules with async single-in-flight Feishu delivery, writes JSONL events,
 * runs daily 24 h reports and detects sampling gaps / clock jumps.
 * Architecture reference: docs/architecture-v0.4.md section 5.
 *
 * Prints its own localized diagnostics (including startup failures) to
 * stderr. Returns MTRTOOL_OK after a graceful SIGINT/SIGTERM/SIGHUP stop, or
 * a negative status on setup failure (storage dir not writable, lock held,
 * collector init failure).
 */
int daemon_run(const config_t *cfg);

/*
 * Pure detection helpers (exported for unit tests):
 *  - daemon_clock_jump_delta(): returns 1 and writes dwall-dmono to
 *    *out_delta when wall/monotonic deltas disagree by more than 5 s.
 *  - daemon_is_sampling_gap(): returns 1 and writes the monotonic gap seconds
 *    when the interval between two history writes exceeds
 *    raw_interval_seconds * 2.5.
 *  - daemon_gap_tick_advance(): checks the same gap for a healthy history
 *    tick and advances *last_healthy_mono to mono (returns 1 + gap on gap).
 */
int daemon_clock_jump_delta(int64_t prev_wall, double prev_mono, int64_t wall,
                            double mono, double *out_delta);
int daemon_is_sampling_gap(double prev_mono, double mono,
                           int raw_interval_seconds, double *out_gap_seconds);
int daemon_gap_tick_advance(double *last_healthy_mono, double mono,
                            int raw_interval_seconds, double *out_gap_seconds);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_DAEMON_H */
