#ifndef MTRTOOL_UI_MODEL_H
#define MTRTOOL_UI_MODEL_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "i18n.h"
#include "metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure, ncurses-independent helpers for the v0.4b five-page TUI:
 * pages, history ranges, nice axis ticks/units, time axis labels, donut
 * classification, Service name truncation and service sort key mapping.
 */

#define UI_PAGE_COUNT 5

typedef enum {
    UI_PAGE_SYSTEM = 0,
    UI_PAGE_NETWORK,
    UI_PAGE_DISKS,
    UI_PAGE_DISKIO,
    UI_PAGE_SERVICES
} ui_page_t;

const char *ui_page_title_key(int page);

/* ---------------- history ranges ---------------- */

int ui_range_from_config(config_range_t range);
int ui_range_cycle(int idx, int dir);
int ui_range_seconds(int idx);
int ui_range_bucket(int idx);
const char *ui_range_name(int idx);

/* ---------------- axes, units and ticks ---------------- */

typedef enum {
    UI_UNIT_PCT = 0,
    UI_UNIT_MB,   /* values supplied in MiB; labels auto K/M/G */
    UI_UNIT_MBPS, /* Mbps (labels compact M/G, title carries Mbps) */
    UI_UNIT_KBPS, /* KB/s (labels compact K/M, title carries KB/s) */
    UI_UNIT_MS,   /* milliseconds (labels include ms) */
    UI_UNIT_C,    /* degrees Celsius */
    UI_UNIT_PLAIN
} ui_unit_t;

/* Suffix used in chart titles (e.g. "%", "MB", "Mbps", "KB/s", "ms", "°C"). */
const char *ui_unit_suffix(ui_unit_t unit);

/* Compact axis tick label with unit suffix. */
void ui_axis_format_value(ui_unit_t unit, double value, char *out,
                          size_t outsz);
/* Slightly more precise summary value with unit suffix. */
void ui_format_summary_value(ui_unit_t unit, double value, char *out,
                             size_t outsz);

double ui_nice_step(double raw);
double ui_nice_ceil(double value);

#define UI_MAX_AXIS_TICKS 8
typedef struct {
    double value;
    char label[24];
} ui_axis_tick_t;

typedef struct {
    double min;
    double max;
    ui_unit_t unit;
    int tick_count;
    ui_axis_tick_t ticks[UI_MAX_AXIS_TICKS];
} ui_axis_t;

/*
 * Build a Y axis in [0, max]:
 *   fixed != 0 and finite fixed_max > 0: fixed resource bound [0, fixed_max];
 *   otherwise: auto nice scale, lower bound 0, upper bound covering
 *   max(data_max, extra_max) with headroom (extra_max is typically the max
 *   enabled warn/crit threshold; pass NAN when none).
 * max_ticks is the maximum number of labels (clamped to 2..UI_MAX_AXIS_TICKS).
 */
int ui_axis_build(int fixed, double fixed_max, double data_max,
                  double extra_max, ui_unit_t unit, int max_ticks,
                  ui_axis_t *out);

/* ---------------- X (time) axis ---------------- */

typedef struct {
    int64_t epoch;
    char label[16];
} ui_time_tick_t;

/* 1h/24h: local HH:MM; 7d: local MM-DD (date). */
void ui_time_axis_label(int range_idx, int64_t epoch, char *out,
                        size_t outsz);
void ui_format_clock(int64_t epoch, char *out, size_t outsz);

/* Evenly spaced time ticks across [start, end]. max_labels clamped to 2..5. */
int ui_time_ticks_build(int range_idx, int64_t start, int64_t end,
                        int max_labels, ui_time_tick_t *out, int out_cap);

/* ---------------- donut + truncation ---------------- */

typedef enum {
    UI_DONUT_OK = 0,
    UI_DONUT_WARN,
    UI_DONUT_CRIT,
    UI_DONUT_STALE,
    UI_DONUT_UNKNOWN
} ui_donut_class_t;

/* >90% crit (red), >85% warn (yellow), stale, unknown (no finite data). */
ui_donut_class_t ui_donut_classify(double use_pct, int stale, int have_data);

/* Truncate to max_cols display cells, appending U+2026 ellipsis if cut. */
size_t ui_truncate_ellipsis(const char *src, int max_cols, char *out,
                            size_t outsz);

/* ---------------- Services sort keys ---------------- */

typedef enum {
    UI_SORT_PID = 0,
    UI_SORT_NAME,
    UI_SORT_TASKS,
    UI_SORT_CPU,
    UI_SORT_MEMORY,
    UI_SORT_INPUT,
    UI_SORT_OUTPUT,
    UI_SORT_COUNT
} ui_sort_column_t;

const char *ui_sort_title_key(ui_sort_column_t col);
const char *ui_sort_arrow(int descending);

/*
 * Map a Services page key to a sort column:
 *   P PID (asc), n Name (asc), t Tasks (desc), c CPU (desc),
 *   m Memory (desc), i Input (desc), o Output (desc).
 * Lowercase 'p' is reserved for pause and is not a sort key.
 */
int ui_sort_key_to_column(int ch, ui_sort_column_t *out_col,
                          int *default_desc);
/* Returns the new descending flag; same column toggles direction. */
int ui_sort_key_toggle(ui_sort_column_t cur_col, int cur_desc,
                       ui_sort_column_t new_col, int default_desc);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UI_MODEL_H */
