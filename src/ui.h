#ifndef MTRTOOL_UI_H
#define MTRTOOL_UI_H

#include "common.h"
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ncursesw TUI (v0.2: three pages, live zh/en, Braille charts).
 *
 * Architecture reference: docs/architecture.md section 7.
 * Pages: 1 Overview, 2 Services, 3 Disk Details.
 * Keys: 1/2/3 switch page, left/right time window (60s/5min/15min), up/down
 * scroll/select, c/m/i sort services, l toggle zh/en, p pause, r reset
 * history/baselines, ? help overlay, q quit.
 * Uses alternate screen, handles KEY_RESIZE, restores the terminal on
 * q/SIGINT/SIGTERM, requires a TTY with TERM != dumb, and degrades to
 * monochrome when colors are unavailable.
 */

int ui_run(const config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UI_H */
