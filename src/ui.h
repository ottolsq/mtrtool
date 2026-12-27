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

/* Return 1 when the page's charts merge stored history and its status line 1
 * shows the history notice (1 System, 2 Network & GPU, 4 Disk IO). Pages 3
 * Disks and 5 Services are real-time only and keep their own status hints. */
int page_uses_history_notice(int page);

/* Format GPU memory as "used/total", keeping each side independent ("--" when
 * that side is unavailable; e.g. "1.0 GB/--" or "--/8.0 GB"). */
void ui_format_gpu_memory(double used_mb, double total_mb, char *out,
                          size_t outsz);

/* Classify a Braille chart cell for coloring:
 * 0 normal/data, 1 warn breach, 2 crit breach, 3 warn ref-line only,
 * 4 crit ref-line only. Reference lines are neutral/dim; normal data cells
 * stay normal even when a reference line shares the same Braille cell, and
 * alert colors are reserved for cells containing actual breach samples. */
int ui_chart_cell_class(unsigned char flags);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UI_H */
