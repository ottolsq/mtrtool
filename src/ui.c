#include "ui.h"

#include <ctype.h>
#include <locale.h>
#include <math.h>
#include <ncurses.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "charts.h"
#include "collectors.h"
#include "i18n.h"
#include "metrics.h"
#include "util.h"

/*
 * ncursesw TUI (v0.2).
 *
 * Architecture reference: docs/architecture.md section 7.
 * Three pages: 1 Overview, 2 Services, 3 Disk Details. All labels, units,
 * help, placeholders and status text are bilingual (zh/en) and can be
 * switched live with 'l'. Charts use the UTF-8 Braille renderer in charts.c;
 * all text clipping/padding uses utf8_display_width so CJK columns align.
 */

/* terminfo preflight declarations (libtinfo, linked via ncursesw). Including
 * <term.h> would pollute identifiers like `lines` with macros. */
extern int setupterm(const char *term, int fildes, int *errret);
extern int del_curterm(void *oterm);
extern void *cur_term;

#define UI_COLOR_CYAN 1
#define UI_COLOR_GREEN 2
#define UI_COLOR_YELLOW 3
#define UI_COLOR_RED 4
#define UI_COLOR_MAGENTA 5

#define UI_MAX_CELLS 16
#define UI_HEADER_ROWS 1
#define UI_FOOTER_ROWS 2

typedef struct {
    int top;
    int bottom;
    int scroll;
} view_t;

typedef enum {
    VF_PCT = 0,
    VF_MS,
    VF_KBPS,
    VF_MBPS,
    VF_MB,
    VF_FLOAT1
} value_fmt_t;

typedef struct {
    const char *label;
    char value[96];
    const metric_ring_t *ring;
    double current;
    value_fmt_t fmt;
    int has_threshold;
    double warn;
    double crit;
    double gap_interval;
    int height;
} chart_cell_t;

typedef struct {
    config_t cfg;
    collectors_ctx_t *collectors;
    metrics_store_t store;
    metrics_snapshot_t snap;
    double display_now;
    int have_samples;
    int page;
    int window_idx;
    double windows[3];
    int window_count;
    int paused;
    int show_help;
    int help_scroll;
    int sort_mode;
    int selected;
    int scroll[3];
    double *chart_buf;
    double *chart_ts;
    size_t chart_buf_cap;
    char *chart_text;
    size_t chart_text_cap;
    unsigned char *chart_flags;
    size_t chart_flags_cap;
    int colors;
} ui_state_t;

static volatile sig_atomic_t g_ui_stop = 0;

static void handle_ui_signal(int sig) {
    (void)sig;
    g_ui_stop = 1;
}

/* ---------------- text drawing helpers ---------------- */

static int cp_attr(const ui_state_t *st, int pair, int extra) {
    if (st->colors && pair > 0) return COLOR_PAIR(pair) | extra;
    return extra;
}

static void draw_text_screen(int row, int col, int max_w, const char *text, int attr) {
    if (row < 0 || row >= LINES || col < 0 || col >= COLS || max_w <= 0 || !text) {
        return;
    }
    if (max_w > COLS - col) max_w = COLS - col;
    if (max_w <= 0) return;
    char tmp[1024];
    utf8_truncate_to_width(text, (size_t)max_w, tmp, sizeof(tmp));
    if (tmp[0] == '\0') return;
    attrset(attr);
    mvaddnstr(row, col, tmp, (int)strlen(tmp));
    attrset(A_NORMAL);
}

static void draw_spaces_screen(int row, int col, int width, int attr) {
    if (row < 0 || row >= LINES || col < 0 || col >= COLS || width <= 0) return;
    if (width > COLS - col) width = COLS - col;
    if (width <= 0) return;
    attrset(attr);
    mvhline(row, col, ' ', width);
    attrset(A_NORMAL);
}

static void draw_right_screen(int row, int right_exclusive, int max_w,
                              const char *text, int attr) {
    if (right_exclusive <= 0 || max_w <= 0 || !text) return;
    if (right_exclusive > COLS) right_exclusive = COLS;
    if (max_w > right_exclusive) max_w = right_exclusive;
    char tmp[512];
    utf8_truncate_to_width(text, (size_t)max_w, tmp, sizeof(tmp));
    int w = (int)utf8_display_width(tmp);
    if (w <= 0) return;
    int col = right_exclusive - w;
    if (col < 0) col = 0;
    draw_text_screen(row, col, w, tmp, attr);
}

static int view_screen_row(const view_t *view, int vrow) {
    int r = view->top + vrow - view->scroll;
    if (r < view->top || r > view->bottom) return -1;
    return r;
}

static void draw_text_v(const view_t *view, int vrow, int col, int max_w,
                        const char *text, int attr) {
    int sr = view_screen_row(view, vrow);
    if (sr < 0) return;
    draw_text_screen(sr, col, max_w, text, attr);
}

static void draw_left_right_v(const view_t *view, int vrow, int col, int width,
                              const char *left, const char *right,
                              int attr_left, int attr_right) {
    int sr = view_screen_row(view, vrow);
    if (sr < 0 || width <= 0) return;
    char rtmp[256];
    utf8_truncate_to_width(right ? right : "", (size_t)width, rtmp, sizeof(rtmp));
    int rw = (int)utf8_display_width(rtmp);
    if (rw > width) rw = width;
    int left_w = width - rw - (rw > 0 ? 1 : 0);
    if (left_w > 0 && left) {
        draw_text_screen(sr, col, left_w, left, attr_left);
    }
    if (rw > 0) {
        draw_text_screen(sr, col + width - rw, rw, rtmp, attr_right);
    }
}

/* ---------------- value formatting ---------------- */

static void format_cell_value(value_fmt_t fmt, double v, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    if (!isfinite(v)) {
        snprintf(out, outsz, "%s", i18n_get("common.na"));
        return;
    }
    switch (fmt) {
    case VF_PCT:
        snprintf(out, outsz, "%.1f%%", v);
        break;
    case VF_MS:
        format_ms(v, out, outsz);
        break;
    case VF_KBPS:
        snprintf(out, outsz, "%.1f KB/s", v);
        break;
    case VF_MBPS:
        snprintf(out, outsz, "%.2f Mbps", v);
        break;
    case VF_MB:
        snprintf(out, outsz, "%.1f MB", v);
        break;
    case VF_FLOAT1:
    default:
        snprintf(out, outsz, "%.1f", v);
        break;
    }
}

static void format_axis_value(value_fmt_t fmt, double v, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    if (!isfinite(v)) {
        snprintf(out, outsz, "%s", i18n_get("common.na"));
        return;
    }
    switch (fmt) {
    case VF_MBPS:
        snprintf(out, outsz, "%.2f", v);
        break;
    case VF_PCT:
    case VF_MS:
    case VF_KBPS:
    case VF_MB:
    case VF_FLOAT1:
    default:
        snprintf(out, outsz, "%.1f", v);
        break;
    }
}

static void format_window_label(double seconds, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    if (seconds >= 300.0 && fmod(seconds, 60.0) == 0.0) {
        snprintf(out, outsz, "%.0fm", seconds / 60.0);
    } else {
        snprintf(out, outsz, "%.0fs", seconds);
    }
}

void ui_format_gpu_memory(double used_mb, double total_mb, char *out,
                          size_t outsz) {
    if (!out || outsz == 0) return;
    char used_s[40], total_s[40];
    if (isfinite(used_mb)) {
        format_bytes(used_mb * 1024.0 * 1024.0, used_s, sizeof(used_s));
    } else {
        snprintf(used_s, sizeof(used_s), "%s", i18n_get("common.na"));
    }
    if (isfinite(total_mb)) {
        format_bytes(total_mb * 1024.0 * 1024.0, total_s, sizeof(total_s));
    } else {
        snprintf(total_s, sizeof(total_s), "%s", i18n_get("common.na"));
    }
    snprintf(out, outsz, "%.40s/%.40s", used_s, total_s);
}

/* ---------------- charts ---------------- */

static int value_pair(const chart_cell_t *cell) {
    if (!cell->has_threshold || !isfinite(cell->current)) return UI_COLOR_CYAN;
    if (cell->current >= cell->crit) return UI_COLOR_RED;
    if (cell->current >= cell->warn) return UI_COLOR_YELLOW;
    return UI_COLOR_GREEN;
}

int ui_chart_cell_class(unsigned char flags) {
    if (flags & BRAILLE_CELL_BREACH_CRIT) return 2;
    if (flags & BRAILLE_CELL_BREACH_WARN) return 1;
    /* Normal data wins over reference lines sharing the cell: a threshold
     * line must never recolor a non-breaching sample. */
    if (flags & BRAILLE_CELL_DATA) return 0;
    if (flags & BRAILLE_CELL_CRIT_LINE) return 4;
    if (flags & BRAILLE_CELL_WARN_LINE) return 3;
    return 0;
}

static int chart_flag_attr(const ui_state_t *st, unsigned char flags) {
    switch (ui_chart_cell_class(flags)) {
    case 2:
        return cp_attr(st, UI_COLOR_RED, A_BOLD);
    case 1:
        return cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
    case 4:
    case 3:
        /* Reference lines are neutral/dim; only actual breach data cells use
         * alert red/yellow. */
        return cp_attr(st, UI_COLOR_MAGENTA, A_DIM);
    case 0:
    default:
        return cp_attr(st, UI_COLOR_CYAN, 0);
    }
}

static void draw_chart_cell(ui_state_t *st, const view_t *view, int vrow, int col,
                            int width, int height, const chart_cell_t *cell,
                            double window) {
    if (width < 4 || height < 1) return;
    int pair = value_pair(cell);
    draw_left_right_v(view, vrow, col, width, cell->label, cell->value,
                      cp_attr(st, UI_COLOR_CYAN, A_BOLD),
                      cp_attr(st, pair, A_BOLD));
    if (height <= 1) return;
    int chart_h = height - 1;

    size_t n = 0;
    double *vals = st->chart_buf;
    double *ts = st->chart_ts;
    if (cell->ring && st->have_samples && st->chart_buf && st->chart_ts &&
        st->chart_buf_cap > 0) {
        n = metric_ring_window_timed(cell->ring, st->display_now, window, vals,
                                     ts, st->chart_buf_cap);
    }
    double min_v = NAN, max_v = NAN;
    int finite_count = 0;
    for (size_t i = 0; i < n; i++) {
        double v = vals[i];
        if (!isfinite(v)) continue;
        if (!finite_count) {
            min_v = max_v = v;
        } else {
            if (v < min_v) min_v = v;
            if (v > max_v) max_v = v;
        }
        finite_count++;
    }
    char max_s[32], min_s[32];
    if (finite_count > 0) {
        double axis_max = max_v;
        double axis_min = min_v;
        if (cell->has_threshold) {
            if (isfinite(cell->warn)) {
                if (cell->warn > axis_max) axis_max = cell->warn;
                if (cell->warn < axis_min) axis_min = cell->warn;
            }
            if (isfinite(cell->crit)) {
                if (cell->crit > axis_max) axis_max = cell->crit;
                if (cell->crit < axis_min) axis_min = cell->crit;
            }
        }
        format_axis_value(cell->fmt, axis_max, max_s, sizeof(max_s));
        format_axis_value(cell->fmt, axis_min, min_s, sizeof(min_s));
    } else {
        snprintf(max_s, sizeof(max_s), "--");
        snprintf(min_s, sizeof(min_s), "--");
    }
    int max_w = (int)utf8_display_width(max_s);
    int min_w = (int)utf8_display_width(min_s);
    int axis_w = max_w > min_w ? max_w : min_w;
    if (axis_w > width / 3 || width - axis_w - 1 < 4) axis_w = 0;
    int chart_col = col;
    int chart_w = width;
    if (axis_w > 0) {
        chart_col = col + axis_w + 1;
        chart_w = width - axis_w - 1;
    }
    if (chart_w < 1) return;

    if (axis_w > 0) {
        for (int r = 0; r < chart_h; r++) {
            const char *lbl = "";
            if (r == 0) {
                lbl = max_s;
            } else if (r == chart_h - 1) {
                lbl = min_s;
            }
            if (lbl[0] == '\0') continue;
            int sr = view_screen_row(view, vrow + 1 + r);
            if (sr < 0) continue;
            int lw = (int)utf8_display_width(lbl);
            if (lw > axis_w) lw = axis_w;
            draw_text_screen(sr, col + axis_w - lw, lw, lbl,
                             cp_attr(st, UI_COLOR_CYAN, A_DIM));
        }
    }

    size_t required = braille_chart_render_size(chart_w, chart_h);
    const char *canvas_out = NULL;
    const unsigned char *cell_flags = NULL;
    if (required > 0 && st->chart_text && required <= st->chart_text_cap) {
        double base_interval = cell->gap_interval > 0.0
                                   ? cell->gap_interval
                                   : (st->cfg.interval_seconds > 0
                                          ? (double)st->cfg.interval_seconds
                                          : 1.0);
        double max_gap = base_interval * 1.5;
        if (max_gap < 1.0) max_gap = 1.0;
        double start_t = st->display_now - window;
        double end_t = st->display_now;
        const double *series = n > 0 ? vals : NULL;
        const double *series_ts = (n > 0 && ts) ? ts : NULL;
        size_t cells_needed = (size_t)chart_w * (size_t)chart_h;
        int has_warn = cell->has_threshold && isfinite(cell->warn);
        int has_crit = cell->has_threshold && isfinite(cell->crit);
        if (cell->has_threshold && st->chart_flags &&
            st->chart_flags_cap >= cells_needed &&
            braille_chart_render_timed_thresholds(
                series_ts, series, n, start_t, end_t, max_gap, has_warn,
                cell->warn, has_crit, cell->crit, chart_w, chart_h,
                st->chart_text, st->chart_text_cap, st->chart_flags) == 0) {
            canvas_out = st->chart_text;
            cell_flags = st->chart_flags;
        } else if (braille_chart_render_timed(
                       series_ts, series, n, start_t, end_t, max_gap, chart_w,
                       chart_h, st->chart_text, st->chart_text_cap) == 0) {
            canvas_out = st->chart_text;
        }
    }
    if (!canvas_out) return;
    size_t total_len = strlen(canvas_out);
    size_t row_len = (size_t)chart_w * 3u;
    for (int r = 0; r < chart_h; r++) {
        int sr = view_screen_row(view, vrow + 1 + r);
        if (sr < 0) continue;
        size_t off = (size_t)r * (row_len + 1u);
        if (off + row_len > total_len) break;
        if (cell_flags) {
            int c = 0;
            while (c < chart_w) {
                unsigned char f = cell_flags[(size_t)r * (size_t)chart_w +
                                             (size_t)c];
                int attr = chart_flag_attr(st, f);
                int end = c + 1;
                while (end < chart_w &&
                       chart_flag_attr(st, cell_flags[(size_t)r *
                                                          (size_t)chart_w +
                                                      (size_t)end]) == attr) {
                    end++;
                }
                attrset(attr);
                mvaddnstr(sr, chart_col + c,
                          canvas_out + off + (size_t)c * 3u,
                          (end - c) * 3);
                attrset(A_NORMAL);
                c = end;
            }
        } else {
            attrset(cp_attr(st, UI_COLOR_CYAN, 0));
            mvaddnstr(sr, chart_col, canvas_out + off, (int)row_len);
            attrset(A_NORMAL);
        }
    }
}

/* ---------------- overview page ---------------- */

static void set_cell(chart_cell_t *cell, const char *label_key, value_fmt_t fmt,
                     double current, const metric_ring_t *ring, int height,
                     int has_threshold, double warn, double crit) {
    memset(cell, 0, sizeof(*cell));
    cell->label = i18n_get(label_key);
    cell->fmt = fmt;
    cell->current = current;
    format_cell_value(fmt, current, cell->value, sizeof(cell->value));
    cell->ring = ring;
    cell->height = height;
    cell->has_threshold = has_threshold;
    cell->warn = warn;
    cell->crit = crit;
}

static const metrics_disk_usage_t *pick_primary_mount(const metrics_snapshot_t *snap) {
    for (size_t i = 0; i < snap->disk_usage_count; i++) {
        if (strcmp(snap->disk_usages[i].mount, "/") == 0) return &snap->disk_usages[i];
    }
    if (snap->disk_usage_count > 0) return &snap->disk_usages[0];
    return NULL;
}

static void draw_overview(ui_state_t *st, view_t *view, double window) {
    chart_cell_t cells[UI_MAX_CELLS];
    char pub_label[192];
    char int_label[192];
    int gpu_idx = -1;
    int disk_usage_idx = -1;
    int n = 0;
    int cell_h = (LINES >= 28) ? 4 : 3;
    const metrics_snapshot_t *s = &st->snap;
    const config_rule_t *rules = st->cfg.rules;

    set_cell(&cells[n++], "label.cpu", VF_PCT, s->cpu_util_pct,
             metrics_store_series(&st->store, METRICS_SERIES_CPU_PCT), cell_h,
             rules[CONFIG_RULE_CPU].enabled, rules[CONFIG_RULE_CPU].warn,
             rules[CONFIG_RULE_CPU].crit);
    set_cell(&cells[n++], "label.mem_used", VF_MB, s->mem_used_mb,
             metrics_store_series(&st->store, METRICS_SERIES_MEM_USED_MB), cell_h,
             0, 0.0, 0.0);
    set_cell(&cells[n++], "label.mem_pct", VF_PCT, s->mem_util_pct,
             metrics_store_series(&st->store, METRICS_SERIES_MEM_PCT), cell_h,
             rules[CONFIG_RULE_MEMORY].enabled, rules[CONFIG_RULE_MEMORY].warn,
             rules[CONFIG_RULE_MEMORY].crit);
    set_cell(&cells[n++], "label.swap_used", VF_MB, s->swap_used_mb,
             metrics_store_series(&st->store, METRICS_SERIES_SWAP_USED_MB), cell_h,
             0, 0.0, 0.0);
    set_cell(&cells[n++], "label.swap_pct", VF_PCT, s->swap_util_pct,
             metrics_store_series(&st->store, METRICS_SERIES_SWAP_PCT), cell_h,
             rules[CONFIG_RULE_SWAP].enabled, rules[CONFIG_RULE_SWAP].warn,
             rules[CONFIG_RULE_SWAP].crit);

    if (s->gpu_present) {
        gpu_idx = n;
        chart_cell_t *gc = &cells[n++];
        set_cell(gc, "label.gpu", VF_PCT, s->gpu_util_pct,
                 metrics_store_series(&st->store, METRICS_SERIES_GPU_UTIL_PCT),
                 cell_h, 0, 0.0, 0.0);
        char util_s[32] = "--";
        char mem_s[96] = "--";
        char temp_s[32] = "--";
        if (isfinite(s->gpu_util_pct)) {
            snprintf(util_s, sizeof(util_s), "%.0f%%", s->gpu_util_pct);
        }
        ui_format_gpu_memory(s->gpu_mem_used_mb, s->gpu_mem_total_mb, mem_s,
                             sizeof(mem_s));
        if (isfinite(s->gpu_temp_c)) {
            snprintf(temp_s, sizeof(temp_s), "%.0fC", s->gpu_temp_c);
        }
        /* Each field is displayed independently; missing fields stay "--". */
        snprintf(gc->value, sizeof(gc->value), "%.20s %.40s %.20s",
                 util_s, mem_s, temp_s);
    } else {
        gpu_idx = n;
        chart_cell_t *gc = &cells[n++];
        set_cell(gc, "label.gpu", VF_FLOAT1, NAN, NULL, 1, 0, 0.0, 0.0);
        snprintf(gc->value, sizeof(gc->value), "%s", i18n_get("label.gpu.none"));
    }

    int pub_idx = n++;
    set_cell(&cells[pub_idx], "label.net.public_tx", VF_MBPS, s->net_public_tx_mbps,
             metrics_store_series(&st->store, METRICS_SERIES_NET_PUBLIC_MBPS),
             cell_h, 0, 0.0, 0.0);
    snprintf(pub_label, sizeof(pub_label), "%s (%.48s)",
             i18n_get("label.net.public_tx"), st->cfg.public_interfaces);
    cells[pub_idx].label = pub_label;
    int int_idx = n++;
    set_cell(&cells[int_idx], "label.net.internal_tx", VF_MBPS,
             s->net_internal_tx_mbps,
             metrics_store_series(&st->store, METRICS_SERIES_NET_INTERNAL_MBPS),
             cell_h, 0, 0.0, 0.0);
    snprintf(int_label, sizeof(int_label), "%s (%.48s)",
             i18n_get("label.net.internal_tx"), st->cfg.internal_interfaces);
    cells[int_idx].label = int_label;

    /* Disk usage: text with used/total plus root usage chart. */
    {
        const metrics_disk_usage_t *du = pick_primary_mount(s);
        disk_usage_idx = n;
        chart_cell_t *dc = &cells[n++];
        set_cell(dc, "label.disk.usage", VF_PCT, du ? du->use_pct : NAN,
                 du ? metrics_store_mount_series(&st->store, du->mount_key, 0)
                    : NULL,
                 cell_h, rules[CONFIG_RULE_DISK].enabled,
                 rules[CONFIG_RULE_DISK].warn, rules[CONFIG_RULE_DISK].crit);
        if (du && du->stale) {
            snprintf(dc->value, sizeof(dc->value), "%s [%s]",
                     i18n_get("common.na"), i18n_get("mount.stale"));
        } else if (du && isfinite(du->use_pct)) {
            char used_s[32], total_s[32];
            format_bytes(du->used_bytes, used_s, sizeof(used_s));
            format_bytes(du->total_bytes, total_s, sizeof(total_s));
            snprintf(dc->value, sizeof(dc->value), "%.1f%% %s/%s",
                     du->use_pct, used_s, total_s);
        } else {
            snprintf(dc->value, sizeof(dc->value), "%s", i18n_get("common.na"));
        }
    }

    set_cell(&cells[n++], "label.disk.read", VF_KBPS, s->disk_read_kbps,
             metrics_store_series(&st->store, METRICS_SERIES_DISK_READ_KBPS),
             cell_h, 0, 0.0, 0.0);
    set_cell(&cells[n++], "label.disk.write", VF_KBPS, s->disk_write_kbps,
             metrics_store_series(&st->store, METRICS_SERIES_DISK_WRITE_KBPS),
             cell_h, 0, 0.0, 0.0);
    set_cell(&cells[n++], "label.io.await", VF_MS, s->io_await_ms,
             metrics_store_series(&st->store, METRICS_SERIES_AWAIT_MS), cell_h,
             rules[CONFIG_RULE_AWAIT].enabled, rules[CONFIG_RULE_AWAIT].warn,
             rules[CONFIG_RULE_AWAIT].crit);
    set_cell(&cells[n++], "label.io.svctm", VF_MS, s->io_svctm_ms,
             metrics_store_series(&st->store, METRICS_SERIES_SVCTM_MS), cell_h,
             0, 0.0, 0.0);
    set_cell(&cells[n++], "label.io.busy.overview", VF_PCT, s->io_busy_pct,
             metrics_store_series(&st->store, METRICS_SERIES_BUSY_PCT), cell_h,
             rules[CONFIG_RULE_IO_BUSY].enabled,
             rules[CONFIG_RULE_IO_BUSY].warn, rules[CONFIG_RULE_IO_BUSY].crit);

    double fast_iv = st->cfg.interval_seconds > 0
                         ? (double)st->cfg.interval_seconds
                         : 1.0;
    for (int i = 0; i < n; i++) cells[i].gap_interval = fast_iv;
    if (gpu_idx >= 0) cells[gpu_idx].gap_interval = 2.0;
    if (disk_usage_idx >= 0) {
        cells[disk_usage_idx].gap_interval =
            st->cfg.disk_usage_seconds > 0
                ? (double)st->cfg.disk_usage_seconds
                : 5.0;
    }

    int content_h = view->bottom - view->top + 1;
    int cols = 2;
    if (COLS >= 105 && LINES >= 26) {
        cols = 3;
    } else if (COLS < 60) {
        cols = 1;
    }
    int rows = (n + cols - 1) / cols;
    int row_h[UI_MAX_CELLS];
    for (int r = 0; r < rows; r++) row_h[r] = 0;
    for (int i = 0; i < n; i++) {
        int r = i / cols;
        if (cells[i].height > row_h[r]) row_h[r] = cells[i].height;
    }
    int total_h = 0;
    for (int r = 0; r < rows; r++) total_h += row_h[r];
    int max_scroll = total_h > content_h ? total_h - content_h : 0;
    if (st->scroll[0] < 0) st->scroll[0] = 0;
    if (st->scroll[0] > max_scroll) st->scroll[0] = max_scroll;
    view->scroll = st->scroll[0];

    int cell_w = COLS / cols;
    int y = 0;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            int idx = r * cols + c;
            if (idx >= n) continue;
            int x = c * cell_w;
            int w = (c + 1 < cols) ? cell_w - 1 : COLS - x;
            if (w < 4) continue;
            draw_chart_cell(st, view, y, x, w, cells[idx].height, &cells[idx],
                            window);
        }
        y += row_h[r];
    }
}

/* ---------------- services page ---------------- */

static void draw_services(ui_state_t *st, const view_t *view) {
    int content_h = view->bottom - view->top + 1;
    if (content_h < 1) return;
    metrics_sort_services(st->snap.services, st->snap.service_count,
                          (metrics_sort_mode_t)st->sort_mode);

    int compact = COLS < 76;
    int w_tasks = compact ? 5 : 7;
    int w_cpu = compact ? 7 : 8;
    int w_mem = compact ? 9 : 11;
    int w_in = compact ? 9 : 12;
    int w_out = compact ? 9 : 12;
    int gaps = 5;
    int w_service = COLS - (w_tasks + w_cpu + w_mem + w_in + w_out + gaps);
    if (w_service < 6) w_service = 6;
    int x_tasks = w_service + 1;
    int x_cpu = x_tasks + w_tasks + 1;
    int x_mem = x_cpu + w_cpu + 1;
    int x_in = x_mem + w_mem + 1;
    int x_out = x_in + w_in + 1;
    int end_out = x_out + w_out;
    if (end_out > COLS) end_out = COLS;

    int header_sr = view_screen_row(view, 0);
    if (header_sr >= 0) {
        int hattr = cp_attr(st, UI_COLOR_CYAN, A_BOLD);
        draw_text_screen(header_sr, 0, w_service, i18n_get("table.service"), hattr);
        draw_right_screen(header_sr, x_tasks + w_tasks, w_tasks,
                          i18n_get("table.tasks"), hattr);
        draw_right_screen(header_sr, x_cpu + w_cpu, w_cpu,
                          i18n_get("table.cpu"), hattr);
        draw_right_screen(header_sr, x_mem + w_mem, w_mem,
                          i18n_get("table.memory"), hattr);
        draw_right_screen(header_sr, x_in + w_in, w_in,
                          i18n_get("table.input"), hattr);
        draw_right_screen(header_sr, end_out, w_out,
                          i18n_get("table.output"), hattr);
    }

    size_t count = st->snap.service_count;
    int visible = content_h - 1;
    if (visible < 1) visible = 1;
    if (count == 0) {
        st->selected = 0;
        st->scroll[1] = 0;
        draw_text_v(view, 1, 0, COLS, i18n_get("services.empty"),
                    cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
        return;
    }
    if (st->selected < 0) st->selected = 0;
    if (st->selected >= (int)count) st->selected = (int)count - 1;
    if (st->scroll[1] > (int)count - visible) {
        st->scroll[1] = (int)count - visible;
    }
    if (st->scroll[1] < 0) st->scroll[1] = 0;
    if (st->selected < st->scroll[1]) st->scroll[1] = st->selected;
    if (st->selected >= st->scroll[1] + visible) {
        st->scroll[1] = st->selected - visible + 1;
    }
    if (st->scroll[1] < 0) st->scroll[1] = 0;

    for (int row = 0; row < visible; row++) {
        int idx = st->scroll[1] + row;
        if (idx >= (int)count) break;
        int sr = view_screen_row(view, 1 + row);
        if (sr < 0) continue;
        int selected = (idx == st->selected);
        int attr = selected ? (A_REVERSE | A_BOLD) : 0;
        if (selected) draw_spaces_screen(sr, 0, COLS, attr);
        const metrics_service_t *svc = &st->snap.services[idx];
        draw_text_screen(sr, 0, w_service, svc->name, attr);
        char buf[64];
        snprintf(buf, sizeof(buf), "%u", svc->tasks);
        draw_right_screen(sr, x_tasks + w_tasks, w_tasks, buf, attr);
        format_cell_value(VF_PCT, svc->cpu_pct, buf, sizeof(buf));
        draw_right_screen(sr, x_cpu + w_cpu, w_cpu, buf, attr);
        format_bytes(svc->memory_bytes, buf, sizeof(buf));
        draw_right_screen(sr, x_mem + w_mem, w_mem, buf, attr);
        format_rate(svc->input_bps, buf, sizeof(buf));
        draw_right_screen(sr, x_in + w_in, w_in, buf, attr);
        format_rate(svc->output_bps, buf, sizeof(buf));
        draw_right_screen(sr, end_out, w_out, buf, attr);
    }
}

/* ---------------- disk details page ---------------- */

static void draw_disk_details(ui_state_t *st, view_t *view, double window) {
    int content_h = view->bottom - view->top + 1;
    int cols = 2;
    if (COLS >= 100) {
        cols = 3;
    } else if (COLS < 56) {
        cols = 1;
    }
    int chart_h = (LINES >= 28) ? 6 : 4;
    if (LINES < 20) chart_h = 3;
    int cell_h = chart_h + 1;
    int cell_w = COLS / cols;

    size_t dcount = st->snap.disk_io_count;
    int mcount = (int)st->snap.disk_usage_count;
    int rows_per_disk = (5 + cols - 1) / cols;
    int disk_block = 1 + rows_per_disk * cell_h;
    int total_h = (int)dcount * disk_block + 1 + (mcount > 0 ? mcount : 1);
    int max_scroll = total_h > content_h ? total_h - content_h : 0;
    if (st->scroll[2] < 0) st->scroll[2] = 0;
    if (st->scroll[2] > max_scroll) st->scroll[2] = max_scroll;
    view->scroll = st->scroll[2];

    int vrow = 0;
    if (dcount == 0) {
        draw_text_v(view, 0, 0, COLS, i18n_get("disk.empty"),
                    cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
        vrow = 1;
    }
    const config_rule_t *rules = st->cfg.rules;
    for (size_t di = 0; di < dcount; di++) {
        const metrics_disk_io_t *d = &st->snap.disks[di];
        char hdr[160];
        snprintf(hdr, sizeof(hdr), "%s: %.31s", i18n_get("disk.label"), d->name);
        draw_text_v(view, vrow, 0, COLS, hdr,
                    cp_attr(st, UI_COLOR_CYAN, A_BOLD));
        vrow++;
        chart_cell_t cells[5];
        int n = 0;
        set_cell(&cells[n++], "label.disk.read", VF_KBPS, d->read_kbps,
                 metrics_store_disk_series(&st->store, d->name,
                                           METRICS_DISK_SERIES_READ),
                 cell_h, 0, 0.0, 0.0);
        set_cell(&cells[n++], "label.disk.write", VF_KBPS, d->write_kbps,
                 metrics_store_disk_series(&st->store, d->name,
                                           METRICS_DISK_SERIES_WRITE),
                 cell_h, 0, 0.0, 0.0);
        set_cell(&cells[n++], "label.io.await", VF_MS, d->await_ms,
                 metrics_store_disk_series(&st->store, d->name,
                                           METRICS_DISK_SERIES_AWAIT),
                 cell_h, rules[CONFIG_RULE_AWAIT].enabled,
                 rules[CONFIG_RULE_AWAIT].warn, rules[CONFIG_RULE_AWAIT].crit);
        set_cell(&cells[n++], "label.io.svctm", VF_MS, d->svctm_ms,
                 metrics_store_disk_series(&st->store, d->name,
                                           METRICS_DISK_SERIES_SVCTM),
                 cell_h, 0, 0.0, 0.0);
        set_cell(&cells[n++], "label.io.busy", VF_PCT, d->busy_pct,
                 metrics_store_disk_series(&st->store, d->name,
                                           METRICS_DISK_SERIES_BUSY),
                 cell_h, rules[CONFIG_RULE_IO_BUSY].enabled,
                 rules[CONFIG_RULE_IO_BUSY].warn, rules[CONFIG_RULE_IO_BUSY].crit);
        for (int r = 0; r < rows_per_disk; r++) {
            for (int c = 0; c < cols; c++) {
                int idx = r * cols + c;
                if (idx >= n) continue;
                int x = c * cell_w;
                int w = (c + 1 < cols) ? cell_w - 1 : COLS - x;
                if (w < 4) continue;
                draw_chart_cell(st, view, vrow + r * cell_h, x, w, cell_h,
                                &cells[idx], window);
            }
        }
        vrow += rows_per_disk * cell_h;
    }

    draw_text_v(view, vrow, 0, COLS, i18n_get("mount.header"),
                cp_attr(st, UI_COLOR_CYAN, A_BOLD));
    vrow++;
    if (mcount == 0) {
        draw_text_v(view, vrow, 0, COLS, i18n_get("mount.empty"),
                    cp_attr(st, UI_COLOR_YELLOW, A_NORMAL));
        return;
    }
    for (int i = 0; i < mcount; i++) {
        const metrics_disk_usage_t *u = &st->snap.disk_usages[i];
        char used_s[32], total_s[32], pct_s[32];
        format_bytes(u->used_bytes, used_s, sizeof(used_s));
        format_bytes(u->total_bytes, total_s, sizeof(total_s));
        if (isfinite(u->use_pct)) {
            snprintf(pct_s, sizeof(pct_s), "%.1f%%", u->use_pct);
        } else {
            snprintf(pct_s, sizeof(pct_s), "%s", i18n_get("common.na"));
        }
        char stale_tag[40] = "";
        if (u->stale) {
            snprintf(stale_tag, sizeof(stale_tag), " [%s]",
                     i18n_get("mount.stale"));
        }
        char prefix[448];
        snprintf(prefix, sizeof(prefix), "%.24s %.10s %s / %s  %s%s ",
                 u->mount, u->fstype, used_s, total_s, pct_s, stale_tag);
        int prefix_w = (int)utf8_display_width(prefix);
        int bar_w = COLS > 70 ? 16 : 8;
        int rem = COLS - prefix_w - 2;
        if (rem < 2) {
            bar_w = 0;
        } else if (rem < bar_w) {
            bar_w = rem;
        }
        char line[512];
        if (bar_w > 0) {
            char bar[64];
            int p = 0;
            bar[p++] = '[';
            int fill = isfinite(u->use_pct)
                           ? (int)lround(u->use_pct / 100.0 * (double)bar_w)
                           : 0;
            if (fill < 0) fill = 0;
            if (fill > bar_w) fill = bar_w;
            for (int k = 0; k < bar_w; k++) {
                bar[p++] = (k < fill) ? '#' : '.';
            }
            bar[p++] = ']';
            bar[p] = '\0';
            snprintf(line, sizeof(line), "%.24s %.10s %s / %s  %s%s %s",
                     u->mount, u->fstype, used_s, total_s, pct_s, stale_tag,
                     bar);
        } else {
            snprintf(line, sizeof(line), "%.24s %.10s %s / %s  %s%s",
                     u->mount, u->fstype, used_s, total_s, pct_s, stale_tag);
        }
        int attr = cp_attr(st, UI_COLOR_CYAN, A_NORMAL);
        if (u->stale) {
            attr = cp_attr(st, UI_COLOR_YELLOW, A_NORMAL);
        } else if (rules[CONFIG_RULE_DISK].enabled && isfinite(u->use_pct)) {
            if (u->use_pct >= rules[CONFIG_RULE_DISK].crit) {
                attr = cp_attr(st, UI_COLOR_RED, A_BOLD);
            } else if (u->use_pct >= rules[CONFIG_RULE_DISK].warn) {
                attr = cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
            }
        }
        draw_text_v(view, vrow + i, 0, COLS, line, attr);
    }
}

/* ---------------- header, footer, help ---------------- */

static void draw_header(ui_state_t *st) {
    if (LINES < 1 || COLS <= 0) return;
    char host[256];
    if (gethostname(host, sizeof(host) - 1) != 0) {
        snprintf(host, sizeof(host), "localhost");
    } else {
        host[sizeof(host) - 1] = '\0';
    }
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char tbuf[64];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);
    char left[512];
    snprintf(left, sizeof(left), "mtrtool %s | %s | %s", MTRTOOL_VERSION,
             host, tbuf);
    const char *page_key = "page.overview";
    if (st->page == 1) page_key = "page.services";
    else if (st->page == 2) page_key = "page.disk";
    char right[160];
    snprintf(right, sizeof(right), "[%d/3] %s", st->page + 1,
             i18n_get(page_key));
    int rw = (int)utf8_display_width(right);
    if (rw > COLS) {
        draw_text_screen(0, 0, COLS, right, cp_attr(st, UI_COLOR_MAGENTA, A_BOLD));
        return;
    }
    int left_max = COLS - rw - 1;
    if (left_max > 0) {
        draw_text_screen(0, 0, left_max, left, cp_attr(st, UI_COLOR_CYAN, A_BOLD));
    }
    draw_text_screen(0, COLS - rw, rw, right, cp_attr(st, UI_COLOR_MAGENTA, A_BOLD));
}

static void draw_status(ui_state_t *st) {
    if (LINES < 2 || COLS <= 0) return;
    int row = LINES - 2;
    const char *lang_key = (i18n_get_lang() == I18N_LANG_EN) ? "lang.en" : "lang.zh";
    char win_s[32];
    format_window_label(st->windows[st->window_idx], win_s, sizeof(win_s));
    char line[512];
    snprintf(line, sizeof(line), "%s: %s  %s: %s  %s: %s",
             i18n_get("status.lang"), i18n_get(lang_key),
             i18n_get("status.window"), win_s,
             i18n_get("status.state"),
             i18n_get(st->paused ? "status.paused" : "status.running"));
    if (st->page == 1) {
        const char *sort_key = "sort.cpu";
        if (st->sort_mode == 1) sort_key = "sort.memory";
        else if (st->sort_mode == 2) sort_key = "sort.io";
        size_t len = strlen(line);
        if (len + 32 < sizeof(line)) {
            snprintf(line + len, sizeof(line) - len, "  %s: %s \xE2\x86\x93",
                     i18n_get("status.sort"), i18n_get(sort_key));
        }
    }
    int attr = st->paused ? cp_attr(st, UI_COLOR_YELLOW, A_BOLD)
                          : cp_attr(st, UI_COLOR_CYAN, A_NORMAL);
    draw_text_screen(row, 0, COLS, line, attr);
}

static void draw_footer(const ui_state_t *st) {
    if (LINES < 1 || COLS <= 0) return;
    int max_w = COLS > 1 ? COLS - 1 : COLS;
    draw_text_screen(LINES - 1, 0, max_w, i18n_get("keys.hint"),
                     cp_attr(st, UI_COLOR_CYAN, A_DIM));
}

static size_t wrap_next_bytes(const char *s, int width, int *cols_out) {
    if (cols_out) *cols_out = 0;
    if (!s || s[0] == '\0' || width <= 0) return 0;
    char tmp[1024];
    size_t take = utf8_truncate_to_width(s, (size_t)width, tmp, sizeof(tmp));
    size_t len = strlen(s);
    if (take == 0) {
        take = 1;
        while (s[take] != '\0' && ((unsigned char)s[take] & 0xC0) == 0x80) take++;
    }
    if (take < len) {
        size_t br = 0;
        for (size_t i = 0; i < take; i++) {
            if (s[i] == ' ') br = i;
        }
        if (br > 0) take = br;
    }
    if (cols_out) *cols_out = (int)utf8_display_width_n(s, take);
    return take;
}

static int count_wrapped_lines(const char *text, int width) {
    if (!text || width <= 0) return 1;
    int lines = 0;
    const char *p = text;
    while (*p != '\0') {
        while (*p == ' ') p++;
        if (*p == '\0') break;
        int cols = 0;
        size_t take = wrap_next_bytes(p, width, &cols);
        if (take == 0) break;
        lines++;
        p += take;
    }
    return lines > 0 ? lines : 1;
}

static void format_i18n_1(const char *key, const char *arg, char *out,
                          size_t outsz) {
    if (!out || outsz == 0) return;
    const char *fmt = i18n_get(key);
    const char *mark = strstr(fmt, "%s");
    if (!mark) {
        snprintf(out, outsz, "%.*s", (int)(outsz - 1), fmt);
        return;
    }
    size_t pre = (size_t)(mark - fmt);
    if (pre >= outsz) pre = outsz - 1;
    memcpy(out, fmt, pre);
    size_t pos = pre;
    const char *a = arg ? arg : "";
    size_t alen = strlen(a);
    if (pos + alen >= outsz) alen = outsz - 1 - pos;
    memcpy(out + pos, a, alen);
    pos += alen;
    const char *tail = mark + 2;
    size_t tlen = strlen(tail);
    if (pos + tlen >= outsz) tlen = outsz - 1 - pos;
    memcpy(out + pos, tail, tlen);
    pos += tlen;
    out[pos] = '\0';
}

static void draw_help(ui_state_t *st) {
    static const char *const k_hint_keys[] = {
        "help.key.page", "help.key.window", "help.key.scroll", "help.key.lang",
        "help.key.pause", "help.key.reset", "help.key.sort", "help.key.help",
        "help.key.quit"
    };
    const int hint_count = (int)(sizeof(k_hint_keys) / sizeof(k_hint_keys[0]));
    int box_w = COLS - 2;
    if (box_w > 76) box_w = 76;
    if (box_w < 10) box_w = COLS;
    if (box_w < 4) return;
    int text_w = box_w - 4;
    if (text_w < 1) return;

    char pub_list[CONFIG_STR_MAX + 128];
    char int_list[CONFIG_STR_MAX + 128];
    format_i18n_1("help.net.public_list", st->cfg.public_interfaces, pub_list,
                  sizeof(pub_list));
    format_i18n_1("help.net.internal_list", st->cfg.internal_interfaces,
                  int_list, sizeof(int_list));
    const char *texts[24];
    int attrs[24];
    int entry_count = 0;
    texts[entry_count] = i18n_get("help.title");
    attrs[entry_count++] = cp_attr(st, UI_COLOR_CYAN, A_BOLD);
    for (int i = 0; i < hint_count; i++) {
        texts[entry_count] = i18n_get(k_hint_keys[i]);
        attrs[entry_count++] = A_NORMAL;
    }
    texts[entry_count] = i18n_get("help.source");
    attrs[entry_count++] = A_DIM;
    texts[entry_count] = i18n_get("help.net.note");
    attrs[entry_count++] = A_DIM;
    texts[entry_count] = pub_list;
    attrs[entry_count++] = A_DIM;
    texts[entry_count] = int_list;
    attrs[entry_count++] = A_DIM;
    texts[entry_count] = i18n_get("help.disk.note");
    attrs[entry_count++] = A_DIM;

    int total_lines = 0;
    for (int i = 0; i < entry_count; i++) {
        total_lines += count_wrapped_lines(texts[i], text_w);
    }
    /* Two borders + one pinned scroll/close hint row. */
    int box_h = total_lines + 3;
    if (box_h > LINES - 1) box_h = LINES - 1;
    if (box_h < 4) return;
    int top = (LINES - box_h) / 2;
    if (top < 0) top = 0;
    int left = (COLS - box_w) / 2;
    if (left < 0) left = 0;

    for (int r = 0; r < box_h; r++) {
        draw_spaces_screen(top + r, left, box_w, A_NORMAL);
    }
    int border_attr = cp_attr(st, UI_COLOR_MAGENTA, A_BOLD);
    char border[160];
    int bw = box_w - 2;
    if (bw < 0) bw = 0;
    if (bw > (int)sizeof(border) - 3) bw = (int)sizeof(border) - 3;
    border[0] = '+';
    for (int i = 0; i < bw; i++) border[1 + i] = '-';
    border[1 + bw] = '+';
    border[2 + bw] = '\0';
    draw_text_screen(top, left, box_w, border, border_attr);
    draw_text_screen(top + box_h - 1, left, box_w, border, border_attr);
    for (int r = 1; r < box_h - 1; r++) {
        draw_text_screen(top + r, left, 1, "|", border_attr);
        draw_text_screen(top + r, left + box_w - 1, 1, "|", border_attr);
    }

    int content_h = box_h - 3;
    int max_scroll = total_lines > content_h ? total_lines - content_h : 0;
    if (st->help_scroll < 0) st->help_scroll = 0;
    if (st->help_scroll > max_scroll) st->help_scroll = max_scroll;

    int global_line = 0;
    int drawn = 0;
    for (int i = 0; i < entry_count && drawn < content_h; i++) {
        const char *p = texts[i];
        if (!p || p[0] == '\0') {
            if (global_line >= st->help_scroll && drawn < content_h) {
                draw_text_screen(top + 1 + drawn, left + 2, text_w, "",
                                 attrs[i]);
                drawn++;
            }
            global_line++;
            continue;
        }
        while (*p != '\0') {
            while (*p == ' ') p++;
            if (*p == '\0') break;
            int cols = 0;
            size_t take = wrap_next_bytes(p, text_w, &cols);
            if (take == 0) break;
            if (global_line >= st->help_scroll && drawn < content_h) {
                char chunk[1024];
                if (take >= sizeof(chunk)) take = sizeof(chunk) - 1;
                memcpy(chunk, p, take);
                chunk[take] = '\0';
                draw_text_screen(top + 1 + drawn, left + 2, text_w, chunk,
                                 attrs[i]);
                drawn++;
            }
            global_line++;
            p += take;
            if (drawn >= content_h) break;
        }
    }

    int hint_row = top + box_h - 2;
    int hint_w = text_w;
    if (max_scroll > 0 && hint_w > 12) hint_w -= 11;
    draw_text_screen(hint_row, left + 2, hint_w, i18n_get("help.close"),
                     cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
    if (max_scroll > 0) {
        int last = st->help_scroll + content_h;
        if (last > total_lines) last = total_lines;
        char ind[48];
        snprintf(ind, sizeof(ind), "%d-%d/%d", st->help_scroll + 1, last,
                 total_lines);
        draw_right_screen(hint_row, left + box_w - 1, 10, ind, A_DIM);
    }
}

static void draw_ui(ui_state_t *st) {
    erase();
    if (LINES <= 0 || COLS <= 0) return;
    draw_header(st);
    view_t view;
    view.top = UI_HEADER_ROWS;
    view.bottom = LINES - 1 - UI_FOOTER_ROWS;
    view.scroll = 0;
    if (COLS < 50 || LINES < 12 || view.bottom < view.top) {
        if (LINES > 4 && COLS > 0) {
            draw_text_screen(LINES / 2, 0, COLS, i18n_get("screen.too_small"),
                             cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
        }
    } else if (st->page == 0) {
        draw_overview(st, &view, st->windows[st->window_idx]);
    } else if (st->page == 1) {
        draw_services(st, &view);
    } else {
        draw_disk_details(st, &view, st->windows[st->window_idx]);
    }
    draw_status(st);
    draw_footer(st);
    if (st->show_help) draw_help(st);
}

/* ---------------- initialization and event loop ---------------- */

static void init_colors(ui_state_t *st) {
    st->colors = 0;
    if (!has_colors()) return;
    if (start_color() != OK) return;
    if (COLORS < 8) return;
    short bg = -1;
    if (use_default_colors() != OK) bg = COLOR_BLACK;
    if (init_pair(UI_COLOR_CYAN, COLOR_CYAN, bg) != OK ||
        init_pair(UI_COLOR_GREEN, COLOR_GREEN, bg) != OK ||
        init_pair(UI_COLOR_YELLOW, COLOR_YELLOW, bg) != OK ||
        init_pair(UI_COLOR_RED, COLOR_RED, bg) != OK ||
        init_pair(UI_COLOR_MAGENTA, COLOR_MAGENTA, bg) != OK) {
        return;
    }
    st->colors = 1;
}

static void ensure_chart_text(ui_state_t *st, int cols, int lines) {
    if (cols < 2) cols = 2;
    if (lines < 2) lines = 2;
    size_t need = braille_chart_render_size(cols, lines);
    if (need == 0) need = 64;
    if (need > st->chart_text_cap) {
        char *buf = (char *)realloc(st->chart_text, need);
        if (buf) {
            st->chart_text = buf;
            st->chart_text_cap = need;
        }
    }
    size_t need_cells = (size_t)cols * (size_t)lines;
    if (need_cells > st->chart_flags_cap) {
        unsigned char *flags =
            (unsigned char *)realloc(st->chart_flags, need_cells);
        if (flags) {
            st->chart_flags = flags;
            st->chart_flags_cap = need_cells;
        }
    }
}

static void init_windows(ui_state_t *st) {
    static const double k_steps[3] = {60.0, 300.0, 900.0};
    double hist = st->cfg.history_seconds > 0 ? (double)st->cfg.history_seconds
                                              : 60.0;
    st->window_count = 0;
    for (int i = 0; i < 3; i++) {
        double w = k_steps[i] < hist ? k_steps[i] : hist;
        if (w <= 0.0) w = hist;
        int dup = 0;
        for (int j = 0; j < st->window_count; j++) {
            if (fabs(st->windows[j] - w) < 0.5) dup = 1;
        }
        if (!dup && st->window_count < 3) {
            st->windows[st->window_count++] = w;
        }
    }
    if (st->window_count == 0) {
        st->windows[0] = 60.0;
        st->window_count = 1;
    }
    st->window_idx = 0;
}

static void cycle_window(ui_state_t *st, int dir) {
    if (st->window_count <= 1) return;
    int idx = st->window_idx + dir;
    while (idx < 0) idx += st->window_count;
    idx %= st->window_count;
    st->window_idx = idx;
}

static void free_ui_state(ui_state_t *st) {
    if (!st) return;
    if (st->collectors) collectors_ctx_destroy(st->collectors);
    metrics_store_free(&st->store);
    free(st->chart_buf);
    free(st->chart_ts);
    free(st->chart_text);
    free(st->chart_flags);
    free(st);
}

static void print_i18n_1(const char *key, const char *arg) {
    const char *fmt = i18n_get(key);
    const char *mark = strstr(fmt, "%s");
    if (!mark) {
        fputs(fmt, stderr);
        return;
    }
    fwrite(fmt, 1, (size_t)(mark - fmt), stderr);
    fputs(arg ? arg : "", stderr);
    fputs(mark + 2, stderr);
}

int ui_run(const config_t *cfg) {
    if (!cfg) return MTRTOOL_ERR_INVALID_ARG;
    setlocale(LC_ALL, "");
    if (util_locale_ensure_utf8() != 0) {
        fputs(i18n_get("error.no_utf8"), stderr);
        return MTRTOOL_ERR_LOCALE;
    }

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fputs(i18n_get("error.notty"), stderr);
        return MTRTOOL_ERR_NO_TTY;
    }
    const char *term = getenv("TERM");
    if (!term || term[0] == '\0' || strcmp(term, "dumb") == 0) {
        fputs(i18n_get("error.term_dumb"), stderr);
        return MTRTOOL_ERR_NO_TTY;
    }

    ui_state_t *st = (ui_state_t *)calloc(1, sizeof(*st));
    if (!st) return MTRTOOL_ERR_NOMEM;
    st->cfg = *cfg;
    st->collectors = collectors_ctx_create(cfg);
    if (!st->collectors) {
        free_ui_state(st);
        return MTRTOOL_ERR_NOMEM;
    }
    size_t cap = metrics_store_capacity_for_history(
        (double)cfg->history_seconds, (double)cfg->interval_seconds,
        (double)cfg->disk_usage_seconds, (double)cfg->services_seconds, 2.0);
    if (cap < 1) cap = 1;
    if (metrics_store_init(&st->store, cap) != 0) {
        free_ui_state(st);
        return MTRTOOL_ERR_NOMEM;
    }
    st->chart_buf_cap = cap;
    st->chart_buf = (double *)calloc(cap, sizeof(double));
    st->chart_ts = (double *)calloc(cap, sizeof(double));
    if (!st->chart_buf || !st->chart_ts) {
        free_ui_state(st);
        return MTRTOOL_ERR_NOMEM;
    }
    metrics_snapshot_init(&st->snap);
    init_windows(st);

    struct sigaction sa;
    struct sigaction old_int;
    struct sigaction old_term;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_ui_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);
    g_ui_stop = 0;

    /* Preflight terminfo with setupterm/del_curterm: unlike a failed
     * newterm(), this fails cleanly without ncurses internal leaks. */
    int term_err = 0;
    if (setupterm(term, STDOUT_FILENO, &term_err) != OK) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGTERM, &old_term, NULL);
        print_i18n_1("error.terminfo", term);
        free_ui_state(st);
        return MTRTOOL_ERR_TERM;
    }
    if (cur_term) (void)del_curterm(cur_term);
    SCREEN *screen = newterm(NULL, stdout, stdin);
    if (!screen) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGTERM, &old_term, NULL);
        print_i18n_1("error.terminfo", term);
        free_ui_state(st);
        return MTRTOOL_ERR_TERM;
    }
    cbreak();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    /* Accept normal-mode arrow sequences too (some PTY harnesses/terminals
     * emit CSI A/B/C/D even while keypad application mode is enabled). */
    define_key("\033[A", KEY_UP);
    define_key("\033[B", KEY_DOWN);
    define_key("\033[C", KEY_RIGHT);
    define_key("\033[D", KEY_LEFT);
    curs_set(0);
    set_escdelay(25);
    scrollok(stdscr, FALSE);
    intrflush(stdscr, FALSE);
    init_colors(st);
    ensure_chart_text(st, COLS, LINES);

    char errbuf[256];
    double next_sample = 0.0;
    int dirty = 1;

    while (!g_ui_stop) {
        double now = collectors_monotonic_now();
        if (!st->paused &&
            (!st->have_samples || now >= next_sample - 1e-6)) {
            metrics_snapshot_t snap;
            if (collectors_ctx_collect_at(st->collectors, now, &snap, errbuf,
                                          sizeof(errbuf)) == MTRTOOL_OK) {
                int changed = (snap.updated != 0) || !st->have_samples;
                st->snap = snap;
                if (changed) {
                    st->display_now = now;
                    st->have_samples = 1;
                    if (snap.updated != 0) {
                        metrics_store_push(&st->store, &snap);
                    }
                    dirty = 1;
                }
            }
            next_sample = collectors_ctx_next_due(st->collectors);
            if (!isfinite(next_sample) || next_sample <= now) {
                next_sample = now + 0.05;
            }
            dirty = 1;
        }
        if (g_ui_stop) break;

        if (st->paused) {
            /* Keep in-flight NVIDIA queries timed out/reaped while paused,
             * without sampling or publishing any snapshot. */
            (void)collectors_ctx_poll_async(st->collectors);
        }

        if (dirty) {
            draw_ui(st);
            refresh();
            dirty = 0;
        }

        int wait_ms = 500;
        if (!st->paused) {
            double now2 = collectors_monotonic_now();
            double rem = next_sample - now2;
            if (rem <= 0.0) {
                wait_ms = 1;
            } else {
                double ms = rem * 1000.0;
                if (ms > 1000.0) ms = 1000.0;
                wait_ms = (int)ceil(ms);
                if (wait_ms < 1) wait_ms = 1;
            }
        } else if (collectors_ctx_has_async_work(st->collectors)) {
            wait_ms = 50;
        }
        timeout(wait_ms);
        int ch = getch();
        if (ch == ERR) continue;
        if (ch == KEY_RESIZE) {
            ensure_chart_text(st, COLS, LINES);
            clearok(stdscr, TRUE);
            dirty = 1;
            continue;
        }
        if (st->show_help) {
            int handled = 1;
            if (ch == KEY_UP || ch == 'k') {
                if (st->help_scroll > 0) st->help_scroll--;
            } else if (ch == KEY_DOWN || ch == 'j') {
                st->help_scroll++;
            } else if (ch == KEY_PPAGE) {
                st->help_scroll = st->help_scroll > 10 ? st->help_scroll - 10
                                                       : 0;
            } else if (ch == KEY_NPAGE) {
                st->help_scroll += 10;
            } else {
                handled = 0;
            }
            if (handled) {
                /* Force a full repaint so scrolled help is unambiguous on
                 * terminals that optimize partial line/scroll updates. */
                clearok(stdscr, TRUE);
                dirty = 1;
                continue;
            }
            st->show_help = 0;
            st->help_scroll = 0;
            clearok(stdscr, TRUE);
            dirty = 1;
            continue;
        }
        switch (ch) {
        case '1':
            st->page = 0;
            dirty = 1;
            break;
        case '2':
            st->page = 1;
            dirty = 1;
            break;
        case '3':
            st->page = 2;
            dirty = 1;
            break;
        case KEY_LEFT:
            cycle_window(st, -1);
            dirty = 1;
            break;
        case KEY_RIGHT:
            cycle_window(st, 1);
            dirty = 1;
            break;
        case 'l':
        case 'L':
            i18n_set_lang(i18n_get_lang() == I18N_LANG_EN ? I18N_LANG_ZH
                                                          : I18N_LANG_EN);
            dirty = 1;
            break;
        case 'p':
        case 'P':
            st->paused = !st->paused;
            if (!st->paused) next_sample = 0.0;
            dirty = 1;
            break;
        case 'r':
        case 'R':
            metrics_store_clear(&st->store);
            collectors_ctx_reset(st->collectors);
            metrics_snapshot_init(&st->snap);
            st->have_samples = 0;
            st->display_now = 0.0;
            next_sample = 0.0;
            dirty = 1;
            break;
        case 'c':
        case 'C':
            st->sort_mode = 0;
            st->selected = 0;
            st->scroll[1] = 0;
            dirty = 1;
            break;
        case 'm':
        case 'M':
            st->sort_mode = 1;
            st->selected = 0;
            st->scroll[1] = 0;
            dirty = 1;
            break;
        case 'i':
        case 'I':
            st->sort_mode = 2;
            st->selected = 0;
            st->scroll[1] = 0;
            dirty = 1;
            break;
        case '?':
            st->show_help = 1;
            st->help_scroll = 0;
            clearok(stdscr, TRUE);
            dirty = 1;
            break;
        case KEY_UP:
            if (st->page == 1) {
                if (st->selected > 0) st->selected--;
            } else if (st->page >= 0 && st->page < 3) {
                if (st->scroll[st->page] > 0) st->scroll[st->page]--;
            }
            dirty = 1;
            break;
        case KEY_DOWN:
            if (st->page == 1) {
                if (st->selected + 1 < (int)st->snap.service_count) {
                    st->selected++;
                }
            } else if (st->page >= 0 && st->page < 3) {
                st->scroll[st->page]++;
            }
            dirty = 1;
            break;
        case 'q':
        case 'Q':
            g_ui_stop = 1;
            break;
        default:
            break;
        }
    }

    endwin();
    delscreen(screen);
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    free_ui_state(st);
    return MTRTOOL_OK;
}
