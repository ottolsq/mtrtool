#ifndef MTRTOOL_UI_H
#define MTRTOOL_UI_H

#include "common.h"
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ncursesw TUI (v0.1 skeleton: documented stub).
 *
 * Architecture reference: docs/architecture.md section 7.
 * Planned pages: 1 Overview, 2 Services, 3 Disk Details.
 * Planned keys: 1/2/3 switch page, left/right time window (60s/5min/15min),
 * l toggle zh/en, p pause, r clear window, ? help, q quit.
 * Uses alternate screen, handles KEY_RESIZE, and degrades to monochrome when
 * colors are unavailable.
 */

int ui_run(const config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UI_H */
