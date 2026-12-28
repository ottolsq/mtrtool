#include "ui.h"

#include <ctype.h>
#include <locale.h>
#include <math.h>
#include <ncurses.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "charts.h"
#include "collectors.h"
#include "i18n.h"
#include "logo.h"
#include "metrics.h"
#include "ui_data.h"
#include "ui_model.h"
#include "util.h"

/*
 * ncursesw TUI (v0.4b / version 0.5.5).
 *
 * Five pages with a fixed classic black/white/green terminal theme:
 *   1 System (CPU, Memory used/%, Swap used/%)
 *   2 Network & GPU (public/internal TX, GPU live charts or localized notice)
 *   3 Disks (per-mount Braille donut + legend, disk_usage_seconds auto + 'f' refresh)
 *   4 Disk IO (read/write/await/svctm/busy for aggregate or one disk via 'd')
 *   5 Services (PID/Service/Tasks/%CPU/Memory/Input/s/Output/s, every column
 *     sortable asc/desc, ellipsis truncation + selected full name/cgroup path)
 *
 * Charts show X time ticks, Y nice ticks with units, fixed resource bounds
 * where appropriate (CPU/mem%/swap%/disk busy/IO busy 0-100, mem/swap used
 * 0-total), threshold lines/annotations, current/min/max/avg summaries and
 * history 1h/24h/7d (10s/1m/5m buckets) merged with the live 1 s ring. Gaps
 * stay blank and are never fabricated. The TUI starts even when the daemon is
 * not running or storage is disabled/unreadable, showing a localized notice
 * and live data only.
 */

/* terminfo preflight declarations (libtinfo, linked via ncursesw). Including
 * <term.h> would pollute identifiers like `lines` with macros. */
extern int setupterm(const char *term, int fildes, int *errret);
extern int del_curterm(void *oterm);
extern void *cur_term;

#define UI_COLOR_WHITE 1
#define UI_COLOR_GREEN 2
#define UI_COLOR_GRAY 3
#define UI_COLOR_YELLOW 4
#define UI_COLOR_RED 5
#define UI_COLOR_CYAN 6

#define SPLASH_SECONDS 2.0
#define HISTORY_REFRESH_SECONDS 5.0
#define STATUS_MSG_SECONDS 3.0

#define UI_FRAME_TOP_ROW 1
#define UI_FOOTER_ROWS 1
#define UI_STATUS_ROWS 2

#define HELP_MAX_LINES 256
#define HELP_LINE_MAX 1024

typedef struct {
    int x;
    int y;
    int w;
    int h;
} rect_t;

typedef enum {
    SERIES_HOST = 0,
    SERIES_DISK,
    SERIES_LIVE
} series_kind_t;

typedef struct {
    const char *title;     /* if NULL, use title_key */
    const char *title_key;
    ui_unit_t unit;
    int fixed;
    double fixed_max;
    series_kind_t kind;
    int host_metric;
    const char *disk_name;
    int disk_metric;
    const metric_ring_t *live_ring;
    double current;
    int has_threshold;
    double warn;
    double crit;
} chart_spec_t;

typedef struct {
    config_t cfg;
    collectors_ctx_t *collectors;
    metrics_store_t store;
    metrics_snapshot_t snap;
    double display_now;
    int64_t display_wall_now;
    int have_samples;
    int page;
    int range_idx;
    int paused;
    int show_help;
    int help_scroll;
    int help_max_scroll;
    int show_splash;
    double splash_start;
    double start_mono;
    int colors;
    int true_gray;
    int sort_col;
    int sort_desc;
    int selected;
    int svc_scroll;
    int mount_scroll;
    int disk_sel; /* -1 aggregate, else index into snap.disks */
    int need_disk_history;
    double next_history_reload;
    ui_history_t hist;
    ui_series_t scratch;
    char *chart_text;
    size_t chart_text_cap;
    unsigned char *chart_flags;
    size_t chart_flags_cap;
    char status_msg[192];
    double status_msg_time;
    char notice_buf[256];
} ui_state_t;

static volatile sig_atomic_t g_ui_stop = 0;

static void handle_ui_signal(int sig) {
    (void)sig;
    g_ui_stop = 1;
}

/* ---------------- attribute helpers ---------------- */

static int cp_attr(const ui_state_t *st, int pair, int extra) {
    if (st->colors && pair > 0) {
        if (pair == UI_COLOR_GRAY && !st->true_gray) extra |= A_DIM;
        return COLOR_PAIR(pair) | extra;
    }
    switch (pair) {
    case UI_COLOR_GREEN:
    case UI_COLOR_YELLOW:
    case UI_COLOR_RED:
        return extra | A_BOLD;
    case UI_COLOR_GRAY:
        return extra | A_DIM;
    case UI_COLOR_CYAN:
        return extra | A_DIM;
    case UI_COLOR_WHITE:
    default:
        return extra;
    }
}

/* ---------------- text drawing helpers ---------------- */

static void draw_text_screen(int row, int col, int max_w, const char *text,
                             int attr) {
    if (row < 0 || row >= LINES || col < 0 || col >= COLS || max_w <= 0 ||
        !text) {
        return;
    }
    if (max_w > COLS - col) max_w = COLS - col;
    if (max_w <= 0) return;
    /* Defense in depth: never pass control/bidi/ESC sequences from any
     * external name to ncurses/terminal; display copies are sanitized here. */
    char safe[4096];
    util_sanitize_display(text, safe, sizeof(safe));
    char tmp[2048];
    utf8_truncate_to_width(safe, (size_t)max_w, tmp, sizeof(tmp));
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
    char safe[2048];
    util_sanitize_display(text, safe, sizeof(safe));
    char tmp[1024];
    utf8_truncate_to_width(safe, (size_t)max_w, tmp, sizeof(tmp));
    int w = (int)utf8_display_width(tmp);
    if (w <= 0) return;
    int col = right_exclusive - w;
    if (col < 0) col = 0;
    draw_text_screen(row, col, w, tmp, attr);
}

static void draw_hline_utf8(int row, int col, int width, const char *glyph,
                            int attr) {
    if (row < 0 || row >= LINES || col < 0 || col >= COLS || width <= 0) return;
    if (col + width > COLS) width = COLS - col;
    if (width <= 0) return;
    char buf[1536];
    size_t glen = strlen(glyph);
    int per = (int)((sizeof(buf) - 1) / glen);
    if (per < 1) return;
    if (per > 400) per = 400;
    size_t pos = 0;
    for (int i = 0; i < per; i++) {
        memcpy(buf + pos, glyph, glen);
        pos += glen;
    }
    buf[pos] = '\0';
    attrset(attr);
    for (int done = 0; done < width;) {
        int chunk = width - done;
        if (chunk > per) chunk = per;
        mvaddnstr(row, col + done, buf, (int)((size_t)chunk * glen));
        done += chunk;
    }
    attrset(A_NORMAL);
}

/* Draw box-drawing border rounded rectangle outline. */
static void draw_box(ui_state_t *st, int top, int left, int height, int width,
                     int attr) {
    (void)st;
    if (height < 2 || width < 2) return;
    draw_hline_utf8(top, left, width, "\xE2\x94\x80", attr);
    draw_hline_utf8(top + height - 1, left, width, "\xE2\x94\x80", attr);
    draw_text_screen(top, left, 1, "\xE2\x95\xAD", attr);
    draw_text_screen(top, left + width - 1, 1, "\xE2\x95\xAE", attr);
    draw_text_screen(top + height - 1, left, 1, "\xE2\x95\xB0", attr);
    draw_text_screen(top + height - 1, left + width - 1, 1, "\xE2\x95\xAF", attr);
    for (int r = 1; r < height - 1; r++) {
        draw_text_screen(top + r, left, 1, "\xE2\x94\x82", attr);
        draw_text_screen(top + r, left + width - 1, 1, "\xE2\x94\x82", attr);
    }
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

/* Draw text wrapped across at most max_lines rows; returns lines used. */
static int draw_wrapped_lines(int row, int col, int width, int max_lines,
                              const char *text, int attr) {
    if (!text || width <= 0 || max_lines <= 0) return 0;
    int used = 0;
    const char *p = text;
    while (*p != '\0' && used < max_lines) {
        while (*p == ' ') p++;
        if (*p == '\0') break;
        int cols = 0;
        size_t take = wrap_next_bytes(p, width, &cols);
        if (take == 0) break;
        char chunk[1024];
        if (take >= sizeof(chunk)) take = sizeof(chunk) - 1;
        memcpy(chunk, p, take);
        chunk[take] = '\0';
        if (used == max_lines - 1 && p[take] != '\0') {
            /* Last line and more text remains: fit ellipsis. */
            char cut[1024];
            ui_truncate_ellipsis(chunk, width, cut, sizeof(cut));
            draw_text_screen(row + used, col, width, cut, attr);
            used++;
            return used;
        }
        draw_text_screen(row + used, col, width, chunk, attr);
        used++;
        p += take;
    }
    return used;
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

/* ---------------- public helpers kept from v0.2/v0.3 ---------------- */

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

int page_uses_history_notice(int page) {
    return page == UI_PAGE_SYSTEM || page == UI_PAGE_NETWORK ||
           page == UI_PAGE_DISKIO;
}

/* ---------------- chart drawing ---------------- */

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

static int chart_flag_attr(const ui_state_t *st, unsigned char flags) {
    switch (ui_chart_cell_class(flags)) {
    case 2:
        return cp_attr(st, UI_COLOR_RED, A_BOLD);
    case 1:
        return cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
    case 4:
    case 3:
        return cp_attr(st, UI_COLOR_GRAY, A_DIM);
    case 0:
    default:
        return cp_attr(st, UI_COLOR_GREEN, 0);
    }
}

static int current_pair(const chart_spec_t *spec) {
    if (spec->has_threshold && isfinite(spec->current)) {
        if (isfinite(spec->crit) && spec->current >= spec->crit) {
            return UI_COLOR_RED;
        }
        if (isfinite(spec->warn) && spec->current >= spec->warn) {
            return UI_COLOR_YELLOW;
        }
    }
    return UI_COLOR_GREEN;
}

static void format_threshold_raw(double v, char *out, size_t outsz) {
    if (!isfinite(v)) {
        snprintf(out, outsz, "--");
    } else if (fabs(v - round(v)) < 0.05) {
        snprintf(out, outsz, "%.0f", v);
    } else {
        snprintf(out, outsz, "%.1f", v);
    }
}

static void draw_panel_title(ui_state_t *st, rect_t r, const char *left,
                             int left_pair, const char *value,
                             int value_pair, const char *right_note) {
    if (r.y < 0 || r.y >= LINES || r.w < 4) return;
    int rule_attr = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    draw_hline_utf8(r.y, r.x, r.w, "\xE2\x94\x80", rule_attr);
    int cx = r.x + 1;
    int max_col = r.x + r.w - 1;
    /* one leading space after the rule */
    if (cx < max_col) {
        draw_text_screen(r.y, cx, 1, " ", A_NORMAL);
        cx++;
    }
    if (left && left[0] && cx < max_col) {
        int avail = max_col - cx;
        char tmp[256];
        utf8_truncate_to_width(left, (size_t)avail, tmp, sizeof(tmp));
        int lw = (int)utf8_display_width(tmp);
        draw_text_screen(r.y, cx, lw, tmp, cp_attr(st, left_pair, A_BOLD));
        cx += lw;
    }
    int right_w = 0;
    if (right_note && right_note[0]) {
        right_w = (int)utf8_display_width(right_note);
        if (r.x + r.w - 1 - right_w - 2 <= cx) right_w = 0;
    }
    if (value && value[0] && cx < max_col) {
        int room = max_col - cx - (right_w > 0 ? right_w + 2 : 1);
        if (room > 0) {
            draw_text_screen(r.y, cx, 1, " ", A_NORMAL);
            cx++;
            char tmp[128];
            utf8_truncate_to_width(value, (size_t)room, tmp, sizeof(tmp));
            int vw = (int)utf8_display_width(tmp);
            draw_text_screen(r.y, cx, vw, tmp,
                             cp_attr(st, value_pair, A_BOLD));
            cx += vw;
        }
    }
    if (right_w > 0) {
        int nx = r.x + r.w - 1 - right_w - 1;
        if (nx > cx) {
            draw_text_screen(r.y, nx - 1, 1, " ", A_NORMAL);
            draw_text_screen(r.y, nx, right_w, right_note,
                             cp_attr(st, UI_COLOR_GRAY, A_DIM));
        }
    }
}

static void draw_chart_panel(ui_state_t *st, rect_t r,
                             const chart_spec_t *spec) {
    if (r.w < 14 || r.h < 4) return;
    double win_end = (double)st->display_wall_now;
    double win_start = win_end - (double)ui_range_seconds(st->range_idx);
    double live_gap = st->cfg.interval_seconds > 0
                          ? 3.0 * (double)st->cfg.interval_seconds
                          : 3.0;
    if (live_gap < 3.0) live_gap = 3.0;
    ui_series_t *s = &st->scratch;
    ui_series_clear(s);
    if (spec->kind == SERIES_HOST) {
        ui_series_build_host(s, &st->hist, spec->host_metric, spec->live_ring,
                             st->display_now, win_end, win_start, win_end,
                             live_gap);
    } else if (spec->kind == SERIES_DISK) {
        ui_series_build_disk(s, &st->hist, spec->disk_name, spec->disk_metric,
                             spec->live_ring, st->display_now, win_end,
                             win_start, win_end, live_gap);
    } else {
        ui_series_build_live(s, spec->live_ring, st->display_now, win_end,
                             win_start, win_end, live_gap);
    }
    double min_v = NAN, max_v = NAN, avg_v = NAN;
    size_t finite_count = 0;
    ui_series_stats(s, win_start, win_end, &min_v, &max_v, &avg_v,
                    &finite_count);
    double data_max = (finite_count > 0 && isfinite(max_v)) ? max_v : NAN;
    double extra = NAN;
    if (spec->has_threshold) {
        if (isfinite(spec->warn)) extra = spec->warn;
        if (isfinite(spec->crit) && (!isfinite(extra) || spec->crit > extra)) {
            extra = spec->crit;
        }
    }

    char title[256];
    const char *base = spec->title ? spec->title
                                   : (spec->title_key ? i18n_get(spec->title_key)
                                                      : "");
    const char *suffix = ui_unit_suffix(spec->unit);
    if (suffix && suffix[0]) {
        snprintf(title, sizeof(title), "%s (%s)", base, suffix);
    } else {
        snprintf(title, sizeof(title), "%s", base);
    }
    char cur_s[48];
    ui_format_summary_value(spec->unit, spec->current, cur_s, sizeof(cur_s));
    if (!isfinite(spec->current)) snprintf(cur_s, sizeof(cur_s), "--");
    char thresh_note[64] = "";
    if (spec->has_threshold) {
        char ws[24], cs[24];
        format_threshold_raw(spec->warn, ws, sizeof(ws));
        format_threshold_raw(spec->crit, cs, sizeof(cs));
        if (isfinite(spec->warn) && isfinite(spec->crit)) {
            snprintf(thresh_note, sizeof(thresh_note), "W%s C%s", ws, cs);
        } else if (isfinite(spec->warn)) {
            snprintf(thresh_note, sizeof(thresh_note), "W%s", ws);
        } else if (isfinite(spec->crit)) {
            snprintf(thresh_note, sizeof(thresh_note), "C%s", cs);
        }
    }
    draw_panel_title(st, r, title, UI_COLOR_GREEN, cur_s, current_pair(spec),
                     thresh_note);

    /* Summary line: min/max/avg */
    char mins[48], maxs[48], avgs[48], summary[192];
    ui_format_summary_value(spec->unit, min_v, mins, sizeof(mins));
    ui_format_summary_value(spec->unit, max_v, maxs, sizeof(maxs));
    ui_format_summary_value(spec->unit, avg_v, avgs, sizeof(avgs));
    if (finite_count == 0) {
        snprintf(mins, sizeof(mins), "--");
        snprintf(maxs, sizeof(maxs), "--");
        snprintf(avgs, sizeof(avgs), "--");
    }
    snprintf(summary, sizeof(summary), "min %s  max %s  avg %s", mins, maxs,
             avgs);
    draw_text_screen(r.y + 1, r.x + 1, r.w - 2, summary,
                     cp_attr(st, UI_COLOR_WHITE, 0));

    int chart_y = r.y + 2;
    int xaxis_y = r.y + r.h - 1;
    int chart_h = xaxis_y - chart_y;
    if (chart_h < 1) return;
    int max_ticks = chart_h >= 5 ? 5 : chart_h;
    ui_axis_t axis;
    ui_axis_build(spec->fixed, spec->fixed_max, data_max, extra, spec->unit,
                  max_ticks, &axis);
    int axis_w = 0;
    for (int i = 0; i < axis.tick_count; i++) {
        int w = (int)utf8_display_width(axis.ticks[i].label);
        if (w > axis_w) axis_w = w;
    }
    if (axis_w > r.w / 3 || r.w - axis_w - 1 < 6) axis_w = 0;
    int plot_x = r.x + (axis_w > 0 ? axis_w + 1 : 0);
    int plot_w = r.w - (axis_w > 0 ? axis_w + 1 : 0);
    if (plot_w < 4) return;

    if (axis_w > 0) {
        double span = axis.max - axis.min;
        for (int i = 0; i < axis.tick_count; i++) {
            int row_off = 0;
            if (span > 0.0) {
                double rowd =
                    (axis.max - axis.ticks[i].value) / span *
                    (double)(chart_h - 1);
                if (isfinite(rowd)) {
                    if (rowd < 0.0) rowd = 0.0;
                    if (rowd > (double)(chart_h - 1)) {
                        rowd = (double)(chart_h - 1);
                    }
                    row_off = (int)lround(rowd);
                }
            }
            if (row_off < 0) row_off = 0;
            if (row_off > chart_h - 1) row_off = chart_h - 1;
            int lw = (int)utf8_display_width(axis.ticks[i].label);
            if (lw > axis_w) lw = axis_w;
            draw_text_screen(chart_y + row_off, r.x + axis_w - lw, lw,
                             axis.ticks[i].label,
                             cp_attr(st, UI_COLOR_GRAY, A_DIM));
        }
    }

    ensure_chart_text(st, plot_w, chart_h);
    int use_warn = spec->has_threshold && isfinite(spec->warn);
    int use_crit = spec->has_threshold && isfinite(spec->crit);
    const char *canvas = NULL;
    const unsigned char *flags = NULL;
    if (st->chart_text && st->chart_flags &&
        st->chart_text_cap >= braille_chart_render_size(plot_w, chart_h) &&
        st->chart_flags_cap >= (size_t)plot_w * (size_t)chart_h &&
        braille_chart_render_scaled(
            s->ts, s->vals, s->count, win_start, win_end, 0.0, axis.min,
            axis.max, use_warn, spec->warn, use_crit, spec->crit, plot_w,
            chart_h, st->chart_text, st->chart_text_cap, st->chart_flags) ==
            0) {
        canvas = st->chart_text;
        flags = st->chart_flags;
    }
    if (canvas) {
        size_t total_len = strlen(canvas);
        size_t row_len = (size_t)plot_w * 3u;
        for (int row = 0; row < chart_h; row++) {
            size_t off = (size_t)row * (row_len + 1u);
            if (off + row_len > total_len) break;
            int c = 0;
            while (c < plot_w) {
                unsigned char f =
                    flags[(size_t)row * (size_t)plot_w + (size_t)c];
                int attr = chart_flag_attr(st, f);
                int end = c + 1;
                while (end < plot_w &&
                       chart_flag_attr(
                           st, flags[(size_t)row * (size_t)plot_w +
                                     (size_t)end]) == attr) {
                    end++;
                }
                attrset(attr);
                mvaddnstr(chart_y + row, plot_x + c,
                          canvas + off + (size_t)c * 3u, (end - c) * 3);
                attrset(A_NORMAL);
                c = end;
            }
        }
    }

    /* X time labels */
    int max_labels = plot_w >= 30 ? 5 : (plot_w >= 20 ? 3 : 2);
    ui_time_tick_t ticks[5];
    int64_t start_i;
    int64_t end_i;
    if (!isfinite(win_start)) {
        start_i = INT64_MIN;
    } else if (win_start <= (double)INT64_MIN) {
        start_i = INT64_MIN;
    } else if (win_start >= (double)INT64_MAX) {
        start_i = INT64_MAX;
    } else {
        start_i = (int64_t)floor(win_start);
    }
    if (!isfinite(win_end)) {
        end_i = INT64_MAX;
    } else if (win_end <= (double)INT64_MIN) {
        end_i = INT64_MIN;
    } else if (win_end >= (double)INT64_MAX) {
        end_i = INT64_MAX;
    } else {
        end_i = (int64_t)floor(win_end);
    }
    int tick_n = ui_time_ticks_build(st->range_idx, start_i, end_i,
                                     max_labels, ticks, 5);
    int last_end = plot_x - 1;
    double span = win_end - win_start;
    for (int i = 0; i < tick_n; i++) {
        int lw = (int)utf8_display_width(ticks[i].label);
        int center = plot_x;
        if (span > 0.0) {
            double frac = ((double)ticks[i].epoch - win_start) / span;
            if (!isfinite(frac)) frac = 0.0;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            double centerd =
                (double)plot_x + frac * (double)(plot_w - 1);
            if (isfinite(centerd)) {
                center = (int)lround(centerd);
            }
        }
        int col = center - lw / 2;
        if (col < plot_x) col = plot_x;
        if (col + lw > plot_x + plot_w) col = plot_x + plot_w - lw;
        if (col <= last_end) continue;
        draw_text_screen(xaxis_y, col, lw, ticks[i].label,
                         cp_attr(st, UI_COLOR_GRAY, A_DIM));
        last_end = col + lw;
    }
}

/* ---------------- system/network/disk-io pages ---------------- */

static void draw_info_panel(ui_state_t *st, rect_t r,
                            const char *const *lines, int line_count) {
    if (r.w < 14 || r.h < 3) return;
    draw_panel_title(st, r, i18n_get("info.title"), UI_COLOR_GREEN, NULL,
                     UI_COLOR_GREEN, NULL);
    int max_lines = r.h - 2;
    for (int i = 0; i < line_count && i < max_lines; i++) {
        draw_text_screen(r.y + 1 + i, r.x + 1, r.w - 2, lines[i],
                         cp_attr(st, UI_COLOR_WHITE, 0));
    }
}

static void build_info_lines_system(const ui_state_t *st, char lines[][192],
                                    int *count) {
    int n = 0;
    char l[192];
    double l1 = st->snap.load1, l5 = st->snap.load5, l15 = st->snap.load15;
    if (isfinite(l1) && isfinite(l5) && isfinite(l15)) {
        const char *fmt = i18n_get("info.load_fmt");
        snprintf(l, sizeof(l), fmt, l1, l5, l15);
    } else {
        snprintf(l, sizeof(l), "%s", i18n_get("label.load"));
    }
    snprintf(lines[n++], 192, "%s", l);
    char b[64];
    if (isfinite(st->snap.mem_total_mb) && st->snap.mem_total_mb > 0) {
        format_bytes(st->snap.mem_total_mb * 1024.0 * 1024.0, b, sizeof(b));
        const char *fmt = i18n_get("info.mem_total_fmt");
        snprintf(lines[n++], 192, fmt, b);
    }
    if (isfinite(st->snap.swap_total_mb) && st->snap.swap_total_mb > 0) {
        format_bytes(st->snap.swap_total_mb * 1024.0 * 1024.0, b, sizeof(b));
        const char *fmt = i18n_get("info.swap_total_fmt");
        snprintf(lines[n++], 192, fmt, b);
    }
    char bucket[16];
    snprintf(bucket, sizeof(bucket), "%ds", ui_range_bucket(st->range_idx));
    const char *fmt = i18n_get("info.range_fmt");
    snprintf(lines[n++], 192, fmt, ui_range_name(st->range_idx), bucket);
    *count = n;
}

static void build_info_lines_network(const ui_state_t *st, char lines[][192],
                                     int *count) {
    int n = 0;
    format_i18n_1("help.net.public_list", st->cfg.public_interfaces,
                  lines[n], 192);
    n++;
    format_i18n_1("help.net.internal_list", st->cfg.internal_interfaces,
                  lines[n], 192);
    n++;
    char bucket[16];
    snprintf(bucket, sizeof(bucket), "%ds", ui_range_bucket(st->range_idx));
    const char *fmt = i18n_get("info.range_fmt");
    snprintf(lines[n++], 192, fmt, ui_range_name(st->range_idx), bucket);
    *count = n;
}

static void draw_chart_grid(ui_state_t *st, rect_t content,
                            const chart_spec_t *specs, int count) {
    int cols = 2;
    if (content.w < 62) cols = 1;
    int rows = (count + cols - 1) / cols;
    if (rows < 1) return;
    for (int r = 0; r < rows; r++) {
        int y0 = content.y + r * content.h / rows;
        int y1 = content.y + (r + 1) * content.h / rows;
        for (int c = 0; c < cols; c++) {
            int idx = r * cols + c;
            if (idx >= count) break;
            int x0 = content.x + c * content.w / cols;
            int x1 = content.x + (c + 1) * content.w / cols;
            rect_t cell = {x0, y0, x1 - x0, y1 - y0};
            if (cell.w < 2) continue;
            draw_chart_panel(st, cell, &specs[idx]);
        }
    }
}

static void draw_page_system(ui_state_t *st, rect_t content) {
    const metrics_snapshot_t *s = &st->snap;
    const config_rule_t *rules = st->cfg.rules;
    chart_spec_t specs[5];
    int n = 0;
    memset(specs, 0, sizeof(specs));
    specs[n].title_key = "label.cpu";
    specs[n].unit = UI_UNIT_PCT;
    specs[n].fixed = 1;
    specs[n].fixed_max = 100.0;
    specs[n].kind = SERIES_HOST;
    specs[n].host_metric = HISTORY_HOST_CPU_PCT;
    specs[n].live_ring = metrics_store_series(&st->store, METRICS_SERIES_CPU_PCT);
    specs[n].current = s->cpu_util_pct;
    specs[n].has_threshold = rules[CONFIG_RULE_CPU].enabled;
    specs[n].warn = rules[CONFIG_RULE_CPU].warn;
    specs[n].crit = rules[CONFIG_RULE_CPU].crit;
    n++;
    specs[n].title_key = "label.mem_used";
    specs[n].unit = UI_UNIT_MB;
    specs[n].fixed = isfinite(s->mem_total_mb) && s->mem_total_mb > 0.0;
    specs[n].fixed_max = isfinite(s->mem_total_mb) ? s->mem_total_mb : NAN;
    specs[n].kind = SERIES_HOST;
    specs[n].host_metric = HISTORY_HOST_MEM_USED_MB;
    specs[n].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_MEM_USED_MB);
    specs[n].current = s->mem_used_mb;
    n++;
    specs[n].title_key = "label.mem_pct";
    specs[n].unit = UI_UNIT_PCT;
    specs[n].fixed = 1;
    specs[n].fixed_max = 100.0;
    specs[n].kind = SERIES_HOST;
    specs[n].host_metric = HISTORY_HOST_MEM_UTIL_PCT;
    specs[n].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_MEM_PCT);
    specs[n].current = s->mem_util_pct;
    specs[n].has_threshold = rules[CONFIG_RULE_MEMORY].enabled;
    specs[n].warn = rules[CONFIG_RULE_MEMORY].warn;
    specs[n].crit = rules[CONFIG_RULE_MEMORY].crit;
    n++;
    specs[n].title_key = "label.swap_used";
    specs[n].unit = UI_UNIT_MB;
    specs[n].fixed = isfinite(s->swap_total_mb) && s->swap_total_mb > 0.0;
    specs[n].fixed_max = isfinite(s->swap_total_mb) ? s->swap_total_mb : NAN;
    specs[n].kind = SERIES_HOST;
    specs[n].host_metric = HISTORY_HOST_SWAP_USED_MB;
    specs[n].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_SWAP_USED_MB);
    specs[n].current = s->swap_used_mb;
    n++;
    specs[n].title_key = "label.swap_pct";
    specs[n].unit = UI_UNIT_PCT;
    specs[n].fixed = 1;
    specs[n].fixed_max = 100.0;
    specs[n].kind = SERIES_HOST;
    specs[n].host_metric = HISTORY_HOST_SWAP_UTIL_PCT;
    specs[n].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_SWAP_PCT);
    specs[n].current = s->swap_util_pct;
    specs[n].has_threshold = rules[CONFIG_RULE_SWAP].enabled;
    specs[n].warn = rules[CONFIG_RULE_SWAP].warn;
    specs[n].crit = rules[CONFIG_RULE_SWAP].crit;
    n++;
    draw_chart_grid(st, content, specs, n);
    /* Info panel occupies the 6th grid slot when wide; at narrow widths it
     * is appended below the charts only if there is space. */
    if (content.w >= 62) {
        int rows = 3;
        int y0 = content.y + 2 * content.h / rows;
        int y1 = content.y + content.h;
        int x0 = content.x + content.w / 2;
        int x1 = content.x + content.w;
        rect_t cell = {x0, y0, x1 - x0, y1 - y0};
        char lines[4][192];
        int line_count = 0;
        build_info_lines_system(st, lines, &line_count);
        const char *ptrs[4];
        for (int i = 0; i < line_count; i++) ptrs[i] = lines[i];
        draw_info_panel(st, cell, ptrs, line_count);
    }
}

static void draw_gpu_none_panel(ui_state_t *st, rect_t r) {
    if (r.w < 14 || r.h < 3) return;
    draw_panel_title(st, r, i18n_get("label.gpu"), UI_COLOR_GREEN, NULL,
                     UI_COLOR_GREEN, NULL);
    char msg[128];
    snprintf(msg, sizeof(msg), "%s", i18n_get("label.gpu.none"));
    int row = r.y + r.h / 2;
    int w = (int)utf8_display_width(msg);
    int col = r.x + (r.w - w) / 2;
    if (col < r.x) col = r.x;
    draw_text_screen(row, col, r.w, msg, cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
    const char *note = i18n_get("help.gpu.note");
    draw_wrapped_lines(row + 1, r.x + 1, r.w - 2,
                       r.y + r.h - 1 - (row + 1), note,
                       cp_attr(st, UI_COLOR_GRAY, A_DIM));
}

static void draw_page_network(ui_state_t *st, rect_t content) {
    const metrics_snapshot_t *s = &st->snap;
    chart_spec_t specs[2];
    memset(specs, 0, sizeof(specs));
    for (int i = 0; i < 2; i++) {
        specs[i].title_key = i == 0 ? "label.net.public_tx"
                                    : "label.net.internal_tx";
        specs[i].unit = UI_UNIT_MBPS;
        specs[i].kind = SERIES_HOST;
        specs[i].host_metric = i == 0 ? HISTORY_HOST_NET_PUBLIC_TX_MBPS
                                      : HISTORY_HOST_NET_INTERNAL_TX_MBPS;
        specs[i].live_ring = metrics_store_series(
            &st->store, i == 0 ? METRICS_SERIES_NET_PUBLIC_MBPS
                               : METRICS_SERIES_NET_INTERNAL_MBPS);
        specs[i].current =
            i == 0 ? s->net_public_tx_mbps : s->net_internal_tx_mbps;
    }
    int first_h;
    if (s->gpu_present) {
        first_h = content.h / 3;
        if (first_h < 4) first_h = content.h;
    } else {
        first_h = content.h >= 12 ? content.h * 2 / 5 : content.h;
        if (first_h < 4) first_h = content.h;
    }
    rect_t top = {content.x, content.y, content.w, first_h};
    draw_chart_grid(st, top, specs, 2);
    rect_t rest = {content.x, content.y + first_h, content.w,
                   content.h - first_h};
    if (!s->gpu_present) {
        draw_gpu_none_panel(st, rest);
        return;
    }
    chart_spec_t gspecs[3];
    memset(gspecs, 0, sizeof(gspecs));
    gspecs[0].title_key = "label.gpu.util";
    gspecs[0].unit = UI_UNIT_PCT;
    gspecs[0].fixed = 1;
    gspecs[0].fixed_max = 100.0;
    gspecs[0].kind = SERIES_LIVE;
    gspecs[0].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_GPU_UTIL_PCT);
    gspecs[0].current = s->gpu_util_pct;
    gspecs[1].title_key = "label.gpu.mem";
    gspecs[1].unit = UI_UNIT_MB;
    gspecs[1].fixed = isfinite(s->gpu_mem_total_mb) && s->gpu_mem_total_mb > 0.0;
    gspecs[1].fixed_max = isfinite(s->gpu_mem_total_mb) ? s->gpu_mem_total_mb : NAN;
    gspecs[1].kind = SERIES_LIVE;
    gspecs[1].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_GPU_MEM_USED_MB);
    gspecs[1].current = s->gpu_mem_used_mb;
    gspecs[2].title_key = "label.gpu.temp";
    gspecs[2].unit = UI_UNIT_C;
    gspecs[2].kind = SERIES_LIVE;
    gspecs[2].live_ring =
        metrics_store_series(&st->store, METRICS_SERIES_GPU_TEMP_C);
    gspecs[2].current = s->gpu_temp_c;
    if (rest.w >= 62) {
        int rows = 2;
        for (int r = 0; r < rows; r++) {
            int y0 = rest.y + r * rest.h / rows;
            int y1 = rest.y + (r + 1) * rest.h / rows;
            for (int c = 0; c < 2; c++) {
                int idx = r * 2 + c;
                if (idx >= 3) break;
                int x0 = rest.x + c * rest.w / 2;
                int x1 = rest.x + (c + 1) * rest.w / 2;
                rect_t cell = {x0, y0, x1 - x0, y1 - y0};
                draw_chart_panel(st, cell, &gspecs[idx]);
            }
        }
        int y0 = rest.y + rest.h / 2;
        int x0 = rest.x + rest.w / 2;
        rect_t cell = {x0, y0, rest.x + rest.w - x0, rest.y + rest.h - y0};
        char lines[4][192];
        int line_count = 0;
        build_info_lines_network(st, lines, &line_count);
        const char *ptrs[4];
        for (int i = 0; i < line_count; i++) ptrs[i] = lines[i];
        draw_info_panel(st, cell, ptrs, line_count);
    } else {
        draw_chart_grid(st, rest, gspecs, 3);
    }
}

static void draw_page_diskio(ui_state_t *st, rect_t content) {
    const metrics_snapshot_t *s = &st->snap;
    const config_rule_t *rules = st->cfg.rules;
    const char *disk_name = NULL;
    int disk_sel = st->disk_sel;
    if (disk_sel >= (int)s->disk_io_count) disk_sel = (int)s->disk_io_count - 1;
    if (disk_sel < 0) disk_sel = -1;
    const metrics_disk_io_t *d = NULL;
    if (disk_sel >= 0 && (size_t)disk_sel < s->disk_io_count) {
        d = &s->disks[disk_sel];
        disk_name = d->name;
    }
    chart_spec_t specs[5];
    memset(specs, 0, sizeof(specs));
    double read_cur = d ? d->read_kbps : s->disk_read_kbps;
    double write_cur = d ? d->write_kbps : s->disk_write_kbps;
    double await_cur = d ? d->await_ms : s->io_await_ms;
    double svctm_cur = d ? d->svctm_ms : s->io_svctm_ms;
    double busy_cur = d ? d->busy_pct : s->io_busy_pct;
    const metric_ring_t *read_ring =
        d ? metrics_store_disk_series(&st->store, d->name,
                                      METRICS_DISK_SERIES_READ)
          : metrics_store_series(&st->store, METRICS_SERIES_DISK_READ_KBPS);
    const metric_ring_t *write_ring =
        d ? metrics_store_disk_series(&st->store, d->name,
                                      METRICS_DISK_SERIES_WRITE)
          : metrics_store_series(&st->store, METRICS_SERIES_DISK_WRITE_KBPS);
    const metric_ring_t *await_ring =
        d ? metrics_store_disk_series(&st->store, d->name,
                                      METRICS_DISK_SERIES_AWAIT)
          : metrics_store_series(&st->store, METRICS_SERIES_AWAIT_MS);
    const metric_ring_t *svctm_ring =
        d ? metrics_store_disk_series(&st->store, d->name,
                                      METRICS_DISK_SERIES_SVCTM)
          : metrics_store_series(&st->store, METRICS_SERIES_SVCTM_MS);
    const metric_ring_t *busy_ring =
        d ? metrics_store_disk_series(&st->store, d->name,
                                      METRICS_DISK_SERIES_BUSY)
          : metrics_store_series(&st->store, METRICS_SERIES_BUSY_PCT);
    int host_idx[5] = {HISTORY_HOST_DISK_READ_KBPS,
                       HISTORY_HOST_DISK_WRITE_KBPS,
                       HISTORY_HOST_IO_AWAIT_MS,
                       HISTORY_HOST_IO_SVCTM_MS,
                       HISTORY_HOST_IO_BUSY_PCT};
    int disk_idx[5] = {HISTORY_DISK_READ_KBPS, HISTORY_DISK_WRITE_KBPS,
                       HISTORY_DISK_AWAIT_MS, HISTORY_DISK_SVCTM_MS,
                       HISTORY_DISK_BUSY_PCT};
    const char *keys[5] = {"label.disk.read", "label.disk.write",
                           "label.io.await", "label.io.svctm",
                           "label.io.busy"};
    const double cur[5] = {read_cur, write_cur, await_cur, svctm_cur, busy_cur};
    const metric_ring_t *rings[5] = {read_ring, write_ring, await_ring,
                                     svctm_ring, busy_ring};
    for (int i = 0; i < 5; i++) {
        specs[i].title_key = keys[i];
        specs[i].unit = i == 0 || i == 1 ? UI_UNIT_KBPS
                         : i == 4          ? UI_UNIT_PCT
                                           : UI_UNIT_MS;
        if (i == 4) {
            specs[i].fixed = 1;
            specs[i].fixed_max = 100.0;
        }
        specs[i].kind = d ? SERIES_DISK : SERIES_HOST;
        specs[i].host_metric = host_idx[i];
        specs[i].disk_metric = disk_idx[i];
        specs[i].disk_name = disk_name;
        specs[i].live_ring = rings[i];
        specs[i].current = cur[i];
        if (i == 2) {
            specs[i].has_threshold = rules[CONFIG_RULE_AWAIT].enabled;
            specs[i].warn = rules[CONFIG_RULE_AWAIT].warn;
            specs[i].crit = rules[CONFIG_RULE_AWAIT].crit;
        } else if (i == 4) {
            specs[i].has_threshold = rules[CONFIG_RULE_IO_BUSY].enabled;
            specs[i].warn = rules[CONFIG_RULE_IO_BUSY].warn;
            specs[i].crit = rules[CONFIG_RULE_IO_BUSY].crit;
        }
    }
    draw_chart_grid(st, content, specs, 5);
    if (content.w >= 62) {
        int rows = 3;
        int y0 = content.y + 2 * content.h / rows;
        int y1 = content.y + content.h;
        int x0 = content.x + content.w / 2;
        int x1 = content.x + content.w;
        rect_t cell = {x0, y0, x1 - x0, y1 - y0};
        draw_panel_title(st, cell, i18n_get("diskio.legend"), UI_COLOR_GREEN,
                         NULL, UI_COLOR_GREEN, NULL);
        char lines[4][192];
        int n = 0;
        char sel[128];
        if (d) snprintf(sel, sizeof(sel), "%s", d->name);
        else snprintf(sel, sizeof(sel), "%s", i18n_get("diskio.aggregate"));
        const char *show_fmt = i18n_get("diskio.showing_fmt");
        snprintf(lines[n++], 192, show_fmt, sel);
        char disk_list[192] = "";
        size_t used = 0;
        for (size_t i = 0; i < s->disk_io_count && used + 16 < sizeof(disk_list);
             i++) {
            int w = snprintf(disk_list + used, sizeof(disk_list) - used, "%s%s",
                             i == 0 ? "" : ",",
                             s->disks[i].name[0] ? s->disks[i].name : "?");
            if (w < 0) break;
            used += (size_t)w;
        }
        if (used > 0) {
            char dlist[160];
            format_i18n_1("diskio.disks_fmt", disk_list, dlist, sizeof(dlist));
            snprintf(lines[n++], 192, "%s", dlist);
        }
        snprintf(lines[n++], 192, "%s", i18n_get("diskio.switch_hint"));
        for (int i = 0; i < n && i < cell.h - 2; i++) {
            draw_text_screen(cell.y + 1 + i, cell.x + 1, cell.w - 2, lines[i],
                             i == 0 ? cp_attr(st, UI_COLOR_GREEN, A_BOLD)
                                    : cp_attr(st, UI_COLOR_WHITE, 0));
        }
    }
}

/* ---------------- disks (mount donuts) page ---------------- */

static int format_pct_or_na(double pct, int stale, char *out, size_t outsz) {
    if (stale) {
        snprintf(out, outsz, "-- [%s]", i18n_get("mount.stale"));
        return 0;
    }
    if (!isfinite(pct)) {
        snprintf(out, outsz, "--");
        return 0;
    }
    snprintf(out, outsz, "%.1f%%", pct);
    return 1;
}

static void draw_mount_card(ui_state_t *st, rect_t card,
                            const metrics_disk_usage_t *u) {
    int stale = u->stale;
    int have = !stale && isfinite(u->use_pct);
    ui_donut_class_t cls = ui_donut_classify(u->use_pct, stale, have);
    int pair = UI_COLOR_GREEN;
    if (cls == UI_DONUT_CRIT) pair = UI_COLOR_RED;
    else if (cls == UI_DONUT_WARN) pair = UI_COLOR_YELLOW;
    else if (cls == UI_DONUT_STALE) pair = UI_COLOR_YELLOW;
    else if (cls == UI_DONUT_UNKNOWN) pair = UI_COLOR_GRAY;

    char title[192];
    snprintf(title, sizeof(title), "%s (%s)", u->mount, u->fstype);
    char cur_s[64];
    format_pct_or_na(u->use_pct, stale, cur_s, sizeof(cur_s));
    draw_panel_title(st, card, title, pair, cur_s, pair,
                     u->stale ? i18n_get("mount.stale") : NULL);
    int donut_h = card.h - 2; /* title row + bottom rule */
    if (donut_h < 1) return;
    int donut_w = card.w >= 36 ? 10 : 6;
    if (donut_w > card.w / 2) donut_w = card.w / 2;
    if (donut_w < 1) donut_w = 1;
    ensure_chart_text(st, donut_w, donut_h);
    double frac = have ? u->use_pct / 100.0 : NAN;
    if (st->chart_text &&
        st->chart_text_cap >= braille_canvas_render_size(donut_w, donut_h) &&
        braille_donut_render(frac, donut_w, donut_h, st->chart_text,
                             st->chart_text_cap) == 0) {
        size_t len = strlen(st->chart_text);
        size_t row_len = (size_t)donut_w * 3u;
        int attr = pair == UI_COLOR_RED
                       ? cp_attr(st, UI_COLOR_RED, A_BOLD)
                       : pair == UI_COLOR_YELLOW
                             ? cp_attr(st, UI_COLOR_YELLOW, A_BOLD)
                             : pair == UI_COLOR_GRAY
                                   ? cp_attr(st, UI_COLOR_GRAY, A_DIM)
                                   : cp_attr(st, UI_COLOR_GREEN, 0);
        for (int row = 0; row < donut_h; row++) {
            size_t off = (size_t)row * (row_len + 1u);
            if (off + row_len > len) break;
            attrset(attr);
            mvaddnstr(card.y + 1 + row, card.x + 1, st->chart_text + off,
                      (int)row_len);
            attrset(A_NORMAL);
        }
    }
    int lx = card.x + 1 + donut_w + 1;
    int lw = card.x + card.w - 1 - lx;
    if (lw < 4) return;
    int ly = card.y + 1;
    int max_lines = donut_h;
    char mount_label[192];
    snprintf(mount_label, sizeof(mount_label), "%s", u->mount);
    char used_s[48], total_s[48], usage_line[128];
    if (stale) {
        snprintf(used_s, sizeof(used_s), "--");
        snprintf(total_s, sizeof(total_s), "--");
        snprintf(usage_line, sizeof(usage_line), "-- [%s]",
                 i18n_get("mount.stale"));
    } else if (isfinite(u->used_bytes) && isfinite(u->total_bytes)) {
        format_bytes(u->used_bytes, used_s, sizeof(used_s));
        format_bytes(u->total_bytes, total_s, sizeof(total_s));
        snprintf(usage_line, sizeof(usage_line), "%s / %s", used_s, total_s);
    } else {
        snprintf(used_s, sizeof(used_s), "--");
        snprintf(total_s, sizeof(total_s), "--");
        snprintf(usage_line, sizeof(usage_line), "--");
    }
    int line_idx = 0;
    if (line_idx < max_lines) {
        draw_text_screen(ly + line_idx, lx, lw, mount_label,
                         cp_attr(st, pair, A_BOLD));
        line_idx++;
    }
    if (line_idx < max_lines) {
        draw_text_screen(ly + line_idx, lx, lw, usage_line,
                         cp_attr(st, UI_COLOR_WHITE, 0));
        line_idx++;
    }
    if (line_idx < max_lines) {
        char pct_line[96];
        if (stale || !isfinite(u->use_pct)) {
            snprintf(pct_line, sizeof(pct_line), "%s", cur_s);
        } else {
            snprintf(pct_line, sizeof(pct_line), "%.1f%%", u->use_pct);
        }
        draw_text_screen(ly + line_idx, lx, lw, pct_line, cp_attr(st, pair, A_BOLD));
        line_idx++;
    }
    if (line_idx < max_lines) {
        char dev_line[192];
        snprintf(dev_line, sizeof(dev_line), "%s", u->device);
        draw_text_screen(ly + line_idx, lx, lw, dev_line,
                         cp_attr(st, UI_COLOR_GRAY, A_DIM));
        line_idx++;
    }
    if (card.h >= 2) {
        draw_hline_utf8(card.y + card.h - 1, card.x, card.w,
                        "\xE2\x94\x80", cp_attr(st, UI_COLOR_GRAY, A_DIM));
    }
}

static void draw_page_disks(ui_state_t *st, rect_t content) {
    const metrics_snapshot_t *s = &st->snap;
    int count = (int)s->disk_usage_count;
    if (count == 0) {
        draw_text_screen(content.y + 1, content.x + 1, content.w,
                         i18n_get("mount.empty"),
                         cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
        return;
    }
    int cols = content.w >= 110 ? 3 : (content.w >= 60 ? 2 : 1);
    int card_h = content.h >= 22 ? 8 : 6;
    if (card_h > content.h) card_h = content.h;
    int visible_rows = content.h / card_h;
    if (visible_rows < 1) visible_rows = 1;
    int total_rows = (count + cols - 1) / cols;
    int max_scroll = total_rows > visible_rows ? total_rows - visible_rows : 0;
    if (st->mount_scroll < 0) st->mount_scroll = 0;
    if (st->mount_scroll > max_scroll) st->mount_scroll = max_scroll;
    for (int vr = 0; vr < visible_rows; vr++) {
        int row = st->mount_scroll + vr;
        if (row >= total_rows) break;
        for (int c = 0; c < cols; c++) {
            int idx = row * cols + c;
            if (idx >= count) break;
            int x0 = content.x + c * content.w / cols;
            int x1 = content.x + (c + 1) * content.w / cols;
            rect_t card = {x0, content.y + vr * card_h, x1 - x0, card_h};
            if (card.w < 20) continue;
            draw_mount_card(st, card, &s->disk_usages[idx]);
        }
    }
}

/* ---------------- services page ---------------- */

static const metrics_service_t *selected_service(ui_state_t *st) {
    if (st->snap.service_count == 0) return NULL;
    if (st->selected < 0) st->selected = 0;
    if (st->selected >= (int)st->snap.service_count) {
        st->selected = (int)st->snap.service_count - 1;
    }
    return &st->snap.services[st->selected];
}

static void draw_page_services(ui_state_t *st, rect_t content) {
    metrics_sort_services_by(st->snap.services, st->snap.service_count,
                             (metrics_svc_column_t)st->sort_col,
                             st->sort_desc);
    int compact = content.w < 76;
    int w_pid = 7;
    int w_tasks = 7;
    int w_cpu = 7;
    int w_mem = compact ? 8 : 9;
    int w_in = compact ? 9 : 10;
    int w_out = compact ? 9 : 10;
    int gaps = 6;
    int fixed = w_pid + w_tasks + w_cpu + w_mem + w_in + w_out + gaps;
    int w_service = content.w - fixed;
    if (w_service < 8) w_service = 8;
    int x_pid = content.x;
    int x_service = x_pid + w_pid + 1;
    int x_tasks = x_service + w_service + 1;
    int x_cpu = x_tasks + w_tasks + 1;
    int x_mem = x_cpu + w_cpu + 1;
    int x_in = x_mem + w_mem + 1;
    int x_out = x_in + w_in + 1;
    int end_out = x_out + w_out;
    if (end_out > content.x + content.w) end_out = content.x + content.w;

    int detail_h = content.h >= 20 ? 5 : 4;
    if (detail_h > content.h - 3) detail_h = content.h - 3;
    if (detail_h < 2) detail_h = 2;
    int table_h = content.h - detail_h;
    if (table_h < 2) table_h = 2;

    /* Header row */
    const i18n_lang_t lang = i18n_get_lang();
    (void)lang;
    int header_attr = cp_attr(st, UI_COLOR_GREEN, A_BOLD);
    int dim_attr = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    struct {
        const char *key;
        ui_sort_column_t col;
        int x;
        int w;
        int right_align;
    } cols[] = {
        {"table.pid", UI_SORT_PID, x_pid, w_pid, 1},
        {"table.service", UI_SORT_NAME, x_service, w_service, 0},
        {"table.tasks", UI_SORT_TASKS, x_tasks, w_tasks, 1},
        {"table.cpu", UI_SORT_CPU, x_cpu, w_cpu, 1},
        {"table.memory", UI_SORT_MEMORY, x_mem, w_mem, 1},
        {"table.input", UI_SORT_INPUT, x_in, w_in, 1},
        {"table.output", UI_SORT_OUTPUT, x_out, w_out, 1},
    };
    int hdr_y = content.y;
    int col_count = (int)(sizeof(cols) / sizeof(cols[0]));
    for (int i = 0; i < col_count; i++) {
        char label[128];
        int active = (cols[i].col == (ui_sort_column_t)st->sort_col);
        if (active) {
            snprintf(label, sizeof(label), "%s%s", i18n_get(cols[i].key),
                     ui_sort_arrow(st->sort_desc));
        } else {
            snprintf(label, sizeof(label), "%s", i18n_get(cols[i].key));
        }
        int attr = active ? header_attr : dim_attr;
        if (cols[i].right_align) {
            draw_right_screen(hdr_y, cols[i].x + cols[i].w, cols[i].w, label,
                              attr);
        } else {
            draw_text_screen(hdr_y, cols[i].x, cols[i].w, label, attr);
        }
    }
    draw_hline_utf8(hdr_y + 1, content.x, content.w, "\xE2\x94\x80", dim_attr);
    /* Shift table rows down to make room for the header + rule. */
    int body_y = content.y + 2;
    int visible = table_h - 2;
    if (visible < 1) visible = 1;

    size_t count = st->snap.service_count;
    if (count == 0) {
        st->selected = 0;
        st->svc_scroll = 0;
        draw_text_screen(body_y, content.x, content.w,
                         i18n_get("services.empty"),
                         cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
    } else {
        if (st->selected < 0) st->selected = 0;
        if (st->selected >= (int)count) st->selected = (int)count - 1;
        if (st->svc_scroll > (int)count - visible) {
            st->svc_scroll = (int)count - visible;
        }
        if (st->svc_scroll < 0) st->svc_scroll = 0;
        if (st->selected < st->svc_scroll) st->svc_scroll = st->selected;
        if (st->selected >= st->svc_scroll + visible) {
            st->svc_scroll = st->selected - visible + 1;
        }
        if (st->svc_scroll < 0) st->svc_scroll = 0;
        for (int row = 0; row < visible; row++) {
            int idx = st->svc_scroll + row;
            if (idx >= (int)count) break;
            int y = body_y + row;
            int is_sel = (idx == st->selected);
            int row_attr = is_sel
                               ? cp_attr(st, UI_COLOR_GREEN, A_REVERSE | A_BOLD)
                               : cp_attr(st, UI_COLOR_WHITE, 0);
            if (is_sel) {
                draw_spaces_screen(y, content.x, content.w, row_attr);
            }
            const metrics_service_t *svc = &st->snap.services[idx];
            char buf[128];
            if (svc->pid != 0) snprintf(buf, sizeof(buf), "%u", svc->pid);
            else snprintf(buf, sizeof(buf), "--");
            draw_right_screen(y, x_pid + w_pid, w_pid, buf, row_attr);
            char name_t[256];
            ui_truncate_ellipsis(svc->name, w_service, name_t, sizeof(name_t));
            draw_text_screen(y, x_service, w_service, name_t, row_attr);
            snprintf(buf, sizeof(buf), "%u", svc->tasks);
            draw_right_screen(y, x_tasks + w_tasks, w_tasks, buf, row_attr);
            if (isfinite(svc->cpu_pct)) {
                snprintf(buf, sizeof(buf), "%.1f%%", svc->cpu_pct);
            } else {
                snprintf(buf, sizeof(buf), "--");
            }
            draw_right_screen(y, x_cpu + w_cpu, w_cpu, buf, row_attr);
            format_bytes(svc->memory_bytes, buf, sizeof(buf));
            draw_right_screen(y, x_mem + w_mem, w_mem, buf, row_attr);
            format_rate(svc->input_bps, buf, sizeof(buf));
            draw_right_screen(y, x_in + w_in, w_in, buf, row_attr);
            format_rate(svc->output_bps, buf, sizeof(buf));
            draw_right_screen(y, end_out, w_out > 0 ? w_out : 0, buf,
                              row_attr);
        }
    }

    /* Detail area at the bottom of the content rectangle. */
    int detail_y = content.y + table_h;
    draw_hline_utf8(detail_y, content.x, content.w, "\xE2\x94\x80", dim_attr);
    const metrics_service_t *svc = selected_service(st);
    if (!svc) {
        draw_text_screen(detail_y + 1, content.x + 1, content.w - 2,
                         i18n_get("services.detail_none"), dim_attr);
        return;
    }
    char head[256];
    char pid_s[24];
    if (svc->pid != 0) snprintf(pid_s, sizeof(pid_s), "%u", svc->pid);
    else snprintf(pid_s, sizeof(pid_s), "--");
    char cpu_s[32];
    if (isfinite(svc->cpu_pct)) snprintf(cpu_s, sizeof(cpu_s), "%.1f%%", svc->cpu_pct);
    else snprintf(cpu_s, sizeof(cpu_s), "--");
    char mem_s[32];
    format_bytes(svc->memory_bytes, mem_s, sizeof(mem_s));
    snprintf(head, sizeof(head), "%s  PID %s  Tasks %u  %%CPU %s  %s",
             i18n_get("services.detail_title"), pid_s, svc->tasks, cpu_s,
             mem_s);
    draw_text_screen(detail_y + 1, content.x + 1, content.w - 2, head,
                     cp_attr(st, UI_COLOR_GREEN, A_BOLD));
    int lines_left = detail_h - 2;
    if (lines_left < 1) return;
    char path[4096];
    path[0] = '\0';
    if (collectors_ctx_service_path(st->collectors, svc->path_hash, path,
                                    sizeof(path)) != 0 ||
        path[0] == '\0') {
        snprintf(path, sizeof(path), "--");
    }
    int used = draw_wrapped_lines(detail_y + 2, content.x + 1, content.w - 2,
                                  lines_left, svc->name,
                                  cp_attr(st, UI_COLOR_WHITE, 0));
    if (used < lines_left && used < detail_h - 2) {
        char cg[4200];
        snprintf(cg, sizeof(cg), "cgroup: %s", path);
        draw_wrapped_lines(detail_y + 2 + used, content.x + 1, content.w - 2,
                           lines_left - used, cg,
                           cp_attr(st, UI_COLOR_GRAY, A_DIM));
    }
}

/* ---------------- header, frame, status, footer ---------------- */

static void draw_header(ui_state_t *st) {
    if (LINES < 1 || COLS <= 0) return;
    char host[256];
    if (gethostname(host, sizeof(host) - 1) != 0) {
        snprintf(host, sizeof(host), "localhost");
    } else {
        host[sizeof(host) - 1] = '\0';
    }
    char clock[64];
    ui_format_clock(st->display_wall_now, clock, sizeof(clock));
    char left[512];
    snprintf(left, sizeof(left), "\xE2\x97\x87 mtrtool %s  %s  %s",
             MTRTOOL_VERSION, host, clock);
    char right[64];
    snprintf(right, sizeof(right), "[%d/%d]", st->page + 1, UI_PAGE_COUNT);
    int rw = (int)utf8_display_width(right);
    if (rw > COLS) {
        draw_text_screen(0, 0, COLS, right, cp_attr(st, UI_COLOR_GREEN, A_BOLD));
        return;
    }
    int left_max = COLS - rw - 1;
    if (left_max > 0) {
        draw_text_screen(0, 0, left_max, left, cp_attr(st, UI_COLOR_GREEN, A_BOLD));
    }
    draw_text_screen(0, COLS - rw, rw, right, cp_attr(st, UI_COLOR_GREEN, A_BOLD));
}

static void draw_frame(ui_state_t *st) {
    if (LINES < 8 || COLS < 10) return;
    int top = UI_FRAME_TOP_ROW;
    int bottom = LINES - 1 - UI_FOOTER_ROWS - UI_STATUS_ROWS;
    int border_attr = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    draw_box(st, top, 0, bottom - top + 1, COLS, border_attr);
    /* Title embedded in top border */
    char title[256];
    char bucket[16];
    snprintf(bucket, sizeof(bucket), "%ds", ui_range_bucket(st->range_idx));
    snprintf(title, sizeof(title), " %d/%d %s  \xE2\x80\xA2  %s (%s) ",
             st->page + 1, UI_PAGE_COUNT, i18n_get(ui_page_title_key(st->page)),
             ui_range_name(st->range_idx), bucket);
    int tw = (int)utf8_display_width(title);
    if (tw < COLS - 2) {
        draw_text_screen(top, 2, tw, title, cp_attr(st, UI_COLOR_GREEN, A_BOLD));
    }
}

static rect_t content_rect(void) {
    rect_t r;
    r.x = 1;
    r.y = UI_FRAME_TOP_ROW + 1;
    r.w = COLS - 2;
    r.h = (LINES - 1 - UI_FOOTER_ROWS - UI_STATUS_ROWS) -
          (UI_FRAME_TOP_ROW + 1);
    if (r.w < 1) r.w = 1;
    if (r.h < 1) r.h = 1;
    return r;
}

static void build_history_notice(const ui_state_t *st, char *out,
                                 size_t outsz) {
    out[0] = '\0';
    const char *key = NULL;
    if (st->page == UI_PAGE_DISKIO && st->disk_sel >= 0) {
        key = ui_history_disk_notice_key(&st->hist);
    }
    if (!key) {
        key = ui_history_notice_key(&st->hist, st->display_wall_now);
    }
    if (!key) return;
    if (strcmp(key, "history.insufficient") == 0) {
        const char *fmt = i18n_get(key);
        const char *mark = strstr(fmt, "%s");
        if (mark) {
            size_t pre = (size_t)(mark - fmt);
            snprintf(out, outsz, "%.*s%s%s", (int)pre, fmt,
                     ui_range_name(st->range_idx), mark + 2);
        } else {
            snprintf(out, outsz, "%s", fmt);
        }
    } else {
        snprintf(out, outsz, "%s", i18n_get(key));
    }
}

static void draw_status(ui_state_t *st) {
    if (LINES < 3 || COLS <= 0) return;
    int row1 = LINES - 3;
    int row2 = LINES - 2;
    char notice[256];
    if (page_uses_history_notice(st->page)) {
        build_history_notice(st, notice, sizeof(notice));
    } else {
        notice[0] = '\0';
    }
    char msg[256] = "";
    if (st->status_msg[0] &&
        st->display_now - st->status_msg_time < STATUS_MSG_SECONDS) {
        snprintf(msg, sizeof(msg), "%s", st->status_msg);
    }
    char line1[320];
    int attr1 = cp_attr(st, UI_COLOR_WHITE, 0);
    if (msg[0]) {
        snprintf(line1, sizeof(line1), "%s", msg);
        attr1 = cp_attr(st, UI_COLOR_GREEN, A_BOLD);
    } else if (notice[0]) {
        snprintf(line1, sizeof(line1), "%s", notice);
        attr1 = cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
    } else if (st->page == UI_PAGE_DISKS) {
        int count = (int)st->snap.disk_usage_count;
        int cols = content_rect().w >= 110 ? 3 : (content_rect().w >= 60 ? 2 : 1);
        int card_h = content_rect().h >= 22 ? 8 : 6;
        int visible_rows = content_rect().h / card_h;
        if (visible_rows < 1) visible_rows = 1;
        int total_rows = count > 0 ? (count + cols - 1) / cols : 0;
        int max_scroll = total_rows > visible_rows ? total_rows - visible_rows : 0;
        int refresh_s = st->cfg.disk_usage_seconds > 0
                            ? st->cfg.disk_usage_seconds
                            : 5;
        snprintf(line1, sizeof(line1), "%s: %d  %s: %ds  %s %d/%d",
                 i18n_get("status.mounts"), count,
                 i18n_get("status.refresh"), refresh_s,
                 i18n_get("status.scroll"), st->mount_scroll, max_scroll);
        attr1 = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    } else if (st->page == UI_PAGE_SERVICES) {
        snprintf(line1, sizeof(line1), "%s", i18n_get("sort.keys"));
        attr1 = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    } else if (st->page == UI_PAGE_DISKIO) {
        snprintf(line1, sizeof(line1), "%s", i18n_get("diskio.switch_hint"));
        attr1 = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    } else {
        snprintf(line1, sizeof(line1), "%s", i18n_get("help.key.range"));
        attr1 = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    }
    draw_text_screen(row1, 0, COLS, line1, attr1);

    const char *lang_key =
        (i18n_get_lang() == I18N_LANG_EN) ? "lang.en" : "lang.zh";
    const char *state_key = st->paused ? "status.paused" : "status.running";
    char line2[512];
    int len = snprintf(line2, sizeof(line2), "%s: %s  %s: %s  %s: %s",
                       i18n_get("status.range"),
                       ui_range_name(st->range_idx), i18n_get("status.lang"),
                       i18n_get(lang_key), i18n_get("status.state"),
                       i18n_get(state_key));
    if (st->page == UI_PAGE_DISKIO && len > 0 && (size_t)len < sizeof(line2)) {
        const char *disk_s = i18n_get("diskio.aggregate");
        char dbuf[64];
        int sel = st->disk_sel;
        if (sel >= 0 && (size_t)sel < st->snap.disk_io_count) {
            disk_s = st->snap.disks[sel].name;
        }
        snprintf(dbuf, sizeof(dbuf), "%s", disk_s);
        snprintf(line2 + len, sizeof(line2) - (size_t)len, "  %s: %s",
                 i18n_get("status.disk"), dbuf);
    } else if (st->page == UI_PAGE_SERVICES && len > 0 &&
               (size_t)len < sizeof(line2)) {
        char col_label[96];
        snprintf(col_label, sizeof(col_label), "%s%s",
                 i18n_get(ui_sort_title_key((ui_sort_column_t)st->sort_col)),
                 ui_sort_arrow(st->sort_desc));
        snprintf(line2 + len, sizeof(line2) - (size_t)len, "  %s: %s [%d/%zu]",
                 i18n_get("status.sort"), col_label, st->selected,
                 st->snap.service_count);
    } else if (st->page == UI_PAGE_DISKS && len > 0 &&
               (size_t)len < sizeof(line2)) {
        snprintf(line2 + len, sizeof(line2) - (size_t)len, "  %s: %d",
                 i18n_get("status.mounts"), (int)st->snap.disk_usage_count);
    }
    int attr2 = st->paused ? cp_attr(st, UI_COLOR_YELLOW, A_BOLD)
                           : cp_attr(st, UI_COLOR_WHITE, 0);
    draw_text_screen(row2, 0, COLS, line2, attr2);
}

static void draw_footer(ui_state_t *st) {
    if (LINES < 1 || COLS <= 0) return;
    draw_text_screen(LINES - 1, 0, COLS, i18n_get("keys.hint"),
                     cp_attr(st, UI_COLOR_GRAY, A_DIM));
}

static void draw_main_ui(ui_state_t *st) {
    erase();
    if (LINES <= 0 || COLS <= 0) return;
    if (COLS < 50 || LINES < 12) {
        draw_text_screen(LINES / 2, 0, COLS, i18n_get("screen.too_small"),
                         cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
        return;
    }
    draw_header(st);
    draw_frame(st);
    rect_t content = content_rect();
    switch (st->page) {
    case UI_PAGE_SYSTEM:
        draw_page_system(st, content);
        break;
    case UI_PAGE_NETWORK:
        draw_page_network(st, content);
        break;
    case UI_PAGE_DISKS:
        draw_page_disks(st, content);
        break;
    case UI_PAGE_DISKIO:
        draw_page_diskio(st, content);
        break;
    case UI_PAGE_SERVICES:
        draw_page_services(st, content);
        break;
    default:
        break;
    }
    draw_status(st);
    draw_footer(st);
}

/* ---------------- splash and help ---------------- */

static void draw_logo_row(ui_state_t *st, int row, int col, int mask_row,
                          const char *mask_override, int width_limit) {
    const logo_t *logo = logo_get();
    const char *line = logo->lines[mask_row];
    const char *mask = mask_override ? mask_override : logo->mask[mask_row];
    int col_used = 0;
    const char *p = line;
    size_t mi = 0;
    size_t mlen = mask ? strlen(mask) : 0;
    int main_attr = cp_attr(st, UI_COLOR_GREEN, A_BOLD);
    int shadow_attr = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    while (*p && col_used < width_limit) {
        const char *start = p;
        int cls = LOGO_CELL_NONE;
        if (mi < mlen) {
            cls = mask[mi] == 'M' ? LOGO_CELL_MAIN
                  : mask[mi] == 'S' ? LOGO_CELL_SHADOW
                                    : LOGO_CELL_NONE;
        }
        /* consume one UTF-8 character */
        unsigned char c = (unsigned char)*p;
        size_t clen = 1;
        if (c >= 0xF0) clen = 4;
        else if (c >= 0xE0) clen = 3;
        else if (c >= 0xC0) clen = 2;
        size_t k = 0;
        while (k < clen && p[k] != '\0') k++;
        p += k;
        mi++;
        /* group consecutive same-class chars into one draw call */
        int first_col = col_used;
        int count = 1;
        while (*p && col_used + count < width_limit) {
            int ncls = LOGO_CELL_NONE;
            if (mi < mlen) {
                ncls = mask[mi] == 'M' ? LOGO_CELL_MAIN
                       : mask[mi] == 'S' ? LOGO_CELL_SHADOW
                                         : LOGO_CELL_NONE;
            }
            if (ncls != cls) break;
            unsigned char nc = (unsigned char)*p;
            size_t nlen = 1;
            if (nc >= 0xF0) nlen = 4;
            else if (nc >= 0xE0) nlen = 3;
            else if (nc >= 0xC0) nlen = 2;
            size_t nk = 0;
            while (nk < nlen && p[nk] != '\0') nk++;
            p += nk;
            mi++;
            count++;
        }
        const char *end = p;
        size_t bytes = (size_t)(end - start);
        int attr = (int)A_NORMAL;
        if (cls == LOGO_CELL_MAIN) attr = main_attr;
        else if (cls == LOGO_CELL_SHADOW) attr = shadow_attr;
        if (cls == LOGO_CELL_NONE) {
            draw_spaces_screen(row, col + first_col, count, A_NORMAL);
        } else {
            attrset(attr);
            mvaddnstr(row, col + first_col, start, (int)bytes);
            attrset(A_NORMAL);
        }
        col_used += count;
    }
}

static void draw_splash(ui_state_t *st) {
    erase();
    if (LINES <= 0 || COLS <= 0) return;
    const logo_t *logo = logo_get();
    int logo_rows = logo->rows;
    int content_h = logo_rows + 2;
    int top = (LINES - content_h) / 2;
    if (top < 0) top = 0;
    if (COLS >= logo->width + 2 && LINES >= content_h + 2) {
        int left = (COLS - logo->width) / 2;
        for (int r = 0; r < logo_rows; r++) {
            draw_logo_row(st, top + r, left, r, NULL, logo->width);
        }
        int ver_row = top + logo_rows + 1;
        char ver[96];
        snprintf(ver, sizeof(ver), "\xE2\x97\x87 mtrtool %s", MTRTOOL_VERSION);
        int vw = (int)utf8_display_width(ver);
        int vc = (COLS - vw) / 2;
        if (vc < 0) vc = 0;
        draw_text_screen(ver_row, vc, COLS - vc, ver,
                         cp_attr(st, UI_COLOR_WHITE, 0));
    } else {
        int row = LINES / 2;
        int title_w = (int)utf8_display_width("mtrtool");
        int tc = (COLS - title_w) / 2;
        if (tc < 0) tc = 0;
        draw_text_screen(row, tc, COLS - tc, "mtrtool",
                         cp_attr(st, UI_COLOR_GREEN, A_BOLD));
    }
}

typedef enum {
    HELP_STYLE_NORMAL = 0,
    HELP_STYLE_TITLE,
    HELP_STYLE_DIM,
    HELP_STYLE_WARN,
    HELP_STYLE_LOGO
} help_style_t;

typedef struct {
    char text[HELP_LINE_MAX];
    help_style_t style;
    int logo_row; /* >=0 for logo lines */
} help_line_t;

static void help_add_line(help_line_t *lines, int *count, const char *text,
                          help_style_t style, int logo_row) {
    if (*count >= HELP_MAX_LINES) return;
    help_line_t *ln = &lines[*count];
    snprintf(ln->text, sizeof(ln->text), "%s", text ? text : "");
    ln->style = style;
    ln->logo_row = logo_row;
    (*count)++;
}

static void help_add_wrapped(help_line_t *lines, int *count, const char *text,
                             help_style_t style, int width) {
    if (!text || text[0] == '\0') {
        help_add_line(lines, count, "", style, -1);
        return;
    }
    const char *p = text;
    while (*p != '\0') {
        while (*p == ' ' && p != text) p++;
        if (*p == '\0') break;
        int cols = 0;
        size_t take = wrap_next_bytes(p, width > 0 ? width : 1, &cols);
        if (take == 0) break;
        char chunk[HELP_LINE_MAX];
        if (take >= sizeof(chunk)) take = sizeof(chunk) - 1;
        memcpy(chunk, p, take);
        chunk[take] = '\0';
        help_add_line(lines, count, chunk, style, -1);
        p += take;
    }
    if (*count >= HELP_MAX_LINES) return;
}

static void draw_help(ui_state_t *st) {
    st->help_max_scroll = 0;
    int box_w = COLS - 2;
    if (box_w > 78) box_w = 78;
    if (box_w < 10) box_w = COLS;
    if (box_w < 4) return;
    int text_w = box_w - 4;
    if (text_w < 1) return;
    help_line_t *lines =
        (help_line_t *)calloc(HELP_MAX_LINES, sizeof(help_line_t));
    if (!lines) return;
    int n = 0;
    const logo_t *logo = logo_get();
    if (text_w >= logo->width) {
        for (int r = 0; r < logo->rows; r++) {
            help_add_line(lines, &n, logo->lines[r], HELP_STYLE_LOGO, r);
        }
    } else {
        help_add_line(lines, &n, "mtrtool", HELP_STYLE_TITLE, -1);
    }
    help_add_line(lines, &n, "", HELP_STYLE_NORMAL, -1);
    help_add_line(lines, &n, i18n_get("help.title"), HELP_STYLE_TITLE, -1);
    help_add_wrapped(lines, &n, i18n_get("help.about"), HELP_STYLE_NORMAL,
                     text_w);
    char host[256];
    if (gethostname(host, sizeof(host) - 1) != 0) {
        snprintf(host, sizeof(host), "localhost");
    } else {
        host[sizeof(host) - 1] = '\0';
    }
    char buf[512];
    snprintf(buf, sizeof(buf), i18n_get("help.system_fmt"), host,
             MTRTOOL_VERSION,
             i18n_get(i18n_get_lang() == I18N_LANG_EN ? "lang.en" : "lang.zh"));
    help_add_wrapped(lines, &n, buf, HELP_STYLE_NORMAL, text_w);
    const char *term = getenv("TERM");
    snprintf(buf, sizeof(buf), i18n_get("help.term_fmt"), COLS, LINES,
             term ? term : "");
    help_add_wrapped(lines, &n, buf, HELP_STYLE_NORMAL, text_w);
    snprintf(buf, sizeof(buf), i18n_get("help.history"),
             st->cfg.storage_dir[0] ? st->cfg.storage_dir : "(unset)");
    help_add_wrapped(lines, &n, buf, HELP_STYLE_NORMAL, text_w);
    char notice[256];
    build_history_notice(st, notice, sizeof(notice));
    if (notice[0]) {
        help_add_wrapped(lines, &n, notice, HELP_STYLE_WARN, text_w);
    }
    help_add_line(lines, &n, "", HELP_STYLE_NORMAL, -1);
    help_add_wrapped(lines, &n, i18n_get("help.pages.title"), HELP_STYLE_TITLE,
                     text_w);
    help_add_wrapped(lines, &n, i18n_get("help.pages.list"), HELP_STYLE_NORMAL,
                     text_w);
    help_add_line(lines, &n, "", HELP_STYLE_NORMAL, -1);
    help_add_wrapped(lines, &n, i18n_get("help.keys.title"), HELP_STYLE_TITLE,
                     text_w);
    static const char *const k_help_keys[] = {
        "help.key.page", "help.key.range",   "help.key.scroll",
        "help.key.lang", "help.key.pause",   "help.key.reset",
        "help.key.refresh", "help.key.disk", "help.service_sort",
        "help.key.help", "help.key.quit"
    };
    for (size_t i = 0; i < sizeof(k_help_keys) / sizeof(k_help_keys[0]); i++) {
        help_add_wrapped(lines, &n, i18n_get(k_help_keys[i]), HELP_STYLE_NORMAL,
                         text_w);
    }
    help_add_line(lines, &n, "", HELP_STYLE_NORMAL, -1);
    help_add_wrapped(lines, &n, i18n_get("help.windows"), HELP_STYLE_NORMAL,
                     text_w);
    help_add_wrapped(lines, &n, i18n_get("help.legend"), HELP_STYLE_NORMAL,
                     text_w);
    help_add_wrapped(lines, &n, i18n_get("help.disk.note.v04b"),
                     HELP_STYLE_NORMAL, text_w);
    help_add_wrapped(lines, &n, i18n_get("help.gpu.note"), HELP_STYLE_DIM,
                     text_w);
    format_i18n_1("help.net.public_list", st->cfg.public_interfaces, buf,
                  sizeof(buf));
    help_add_wrapped(lines, &n, buf, HELP_STYLE_DIM, text_w);
    format_i18n_1("help.net.internal_list", st->cfg.internal_interfaces, buf,
                  sizeof(buf));
    help_add_wrapped(lines, &n, buf, HELP_STYLE_DIM, text_w);
    help_add_wrapped(lines, &n, i18n_get("help.net.note"), HELP_STYLE_DIM,
                     text_w);
    help_add_wrapped(lines, &n, i18n_get("help.disk.note"), HELP_STYLE_DIM,
                     text_w);
    help_add_wrapped(lines, &n, i18n_get("help.source"), HELP_STYLE_DIM,
                     text_w);

    int box_h = n + 3;
    if (box_h > LINES - 1) box_h = LINES - 1;
    if (box_h < 4) box_h = 4;
    int top = (LINES - box_h) / 2;
    if (top < 0) top = 0;
    int left = (COLS - box_w) / 2;
    if (left < 0) left = 0;
    int blank_attr = cp_attr(st, UI_COLOR_WHITE, 0);
    for (int r = 0; r < box_h; r++) {
        draw_spaces_screen(top + r, left, box_w, blank_attr);
    }
    int border_attr = cp_attr(st, UI_COLOR_GRAY, A_DIM);
    draw_box(st, top, left, box_h, box_w, border_attr);
    int content_h = box_h - 3;
    if (content_h < 1) content_h = 1;
    int max_scroll = n > content_h ? n - content_h : 0;
    st->help_max_scroll = max_scroll;
    if (st->help_scroll < 0) st->help_scroll = 0;
    if (st->help_scroll > max_scroll) st->help_scroll = max_scroll;
    int drawn = 0;
    for (int i = st->help_scroll; i < n && drawn < content_h; i++) {
        const help_line_t *ln = &lines[i];
        int row = top + 1 + drawn;
        int col = left + 2;
        if (ln->style == HELP_STYLE_LOGO && ln->logo_row >= 0 &&
            ln->logo_row < logo->rows) {
            draw_logo_row(st, row, col, ln->logo_row, NULL, text_w);
        } else {
            int attr = blank_attr;
            if (ln->style == HELP_STYLE_TITLE) {
                attr = cp_attr(st, UI_COLOR_GREEN, A_BOLD);
            } else if (ln->style == HELP_STYLE_DIM) {
                attr = cp_attr(st, UI_COLOR_GRAY, A_DIM);
            } else if (ln->style == HELP_STYLE_WARN) {
                attr = cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
            }
            draw_text_screen(row, col, text_w, ln->text, attr);
        }
        drawn++;
    }
    int hint_row = top + box_h - 2;
    int hint_w = text_w;
    if (max_scroll > 0 && hint_w > 14) hint_w -= 12;
    draw_text_screen(hint_row, left + 2, hint_w, i18n_get("help.close"),
                     cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
    if (max_scroll > 0) {
        int last = st->help_scroll + content_h;
        if (last > n) last = n;
        char ind[48];
        snprintf(ind, sizeof(ind), "%d-%d/%d", st->help_scroll + 1, last, n);
        draw_right_screen(hint_row, left + box_w - 1, 11, ind,
                          cp_attr(st, UI_COLOR_GRAY, A_DIM));
    }
    free(lines);
}

/* ---------------- initialization and event loop ---------------- */

static void init_colors(ui_state_t *st) {
    st->colors = 0;
    st->true_gray = 0;
    if (!has_colors()) return;
    if (start_color() != OK) return;
    if (COLORS < 8) return;
    short bg = -1;
    if (use_default_colors() != OK) bg = COLOR_BLACK;
    short gray = (COLORS >= 256) ? 244 : COLOR_WHITE;
    if (COLORS >= 256) st->true_gray = 1;
    if (init_pair(UI_COLOR_WHITE, COLOR_WHITE, bg) != OK ||
        init_pair(UI_COLOR_GREEN, COLOR_GREEN, bg) != OK ||
        init_pair(UI_COLOR_GRAY, gray, bg) != OK ||
        init_pair(UI_COLOR_YELLOW, COLOR_YELLOW, bg) != OK ||
        init_pair(UI_COLOR_RED, COLOR_RED, bg) != OK ||
        init_pair(UI_COLOR_CYAN, COLOR_CYAN, bg) != OK) {
        st->colors = 0;
        st->true_gray = 0;
        return;
    }
    st->colors = 1;
}

static void free_ui_state(ui_state_t *st) {
    if (!st) return;
    if (st->collectors) collectors_ctx_destroy(st->collectors);
    metrics_store_free(&st->store);
    ui_history_free(&st->hist);
    ui_series_free(&st->scratch);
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

static void set_status_msg(ui_state_t *st, const char *key) {
    snprintf(st->status_msg, sizeof(st->status_msg), "%s", i18n_get(key));
    st->status_msg_time = st->display_now;
}

static int64_t ui_wall_now(double mono_now, double start_mono) {
    int64_t base = 0;
    if (util_test_now_env(&base)) {
        double delta = mono_now - start_mono;
        if (delta < 0.0) delta = 0.0;
        return base + (int64_t)floor(delta);
    }
    time_t t = time(NULL);
    return (int64_t)t;
}

static void reload_history(ui_state_t *st) {
    if (!st) return;
    ui_history_load(&st->hist, &st->cfg, st->range_idx, st->display_wall_now);
    st->need_disk_history = 1;
    if (st->page == UI_PAGE_DISKIO && st->disk_sel >= 0 &&
        (size_t)st->disk_sel < st->snap.disk_io_count) {
        ui_history_load_disk(&st->hist, &st->cfg,
                             st->snap.disks[st->disk_sel].name);
        st->need_disk_history = 0;
    }
}

static void reload_disk_history(ui_state_t *st) {
    if (!st) return;
    if (st->disk_sel >= 0 && (size_t)st->disk_sel < st->snap.disk_io_count) {
        ui_history_load_disk(&st->hist, &st->cfg,
                             st->snap.disks[st->disk_sel].name);
    } else {
        ui_history_load_disk(&st->hist, &st->cfg, NULL);
    }
    st->need_disk_history = 0;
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
    ui_history_init(&st->hist);
    ui_series_init(&st->scratch);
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
    metrics_snapshot_init(&st->snap);
    st->page = UI_PAGE_SYSTEM;
    st->range_idx = ui_range_from_config(cfg->ui_default_range);
    st->sort_col = METRICS_SVC_SORT_CPU;
    st->sort_desc = 1;
    st->disk_sel = -1;
    st->show_splash = 1;
    st->splash_start = collectors_monotonic_now();
    st->start_mono = st->splash_start;
    st->display_now = st->start_mono;
    st->display_wall_now = ui_wall_now(st->start_mono, st->start_mono);
    st->next_history_reload = 0.0;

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
    int64_t last_drawn_wall = -1;
    int last_page = -1;
    int last_range = -1;
    int last_paused = -1;

    while (!g_ui_stop) {
        double now = collectors_monotonic_now();
        int64_t wall_now = ui_wall_now(now, st->start_mono);
        if (!st->paused) {
            st->display_now = now;
            st->display_wall_now = wall_now;
            if (!st->have_samples || now >= next_sample - 1e-6) {
                metrics_snapshot_t snap;
                if (collectors_ctx_collect_at(st->collectors, now, &snap,
                                              errbuf, sizeof(errbuf)) ==
                    MTRTOOL_OK) {
                    int changed = (snap.updated != 0) || !st->have_samples;
                    st->snap = snap;
                    if (changed) {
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
            if (st->show_splash && now - st->splash_start >= SPLASH_SECONDS) {
                st->show_splash = 0;
                st->next_history_reload = 0.0;
                clearok(stdscr, TRUE);
                dirty = 1;
            }
            if (!st->show_splash && page_uses_history_notice(st->page) &&
                (now >= st->next_history_reload || st->next_history_reload <= 0.0)) {
                reload_history(st);
                st->next_history_reload = now + HISTORY_REFRESH_SECONDS;
                dirty = 1;
            } else if (!st->show_splash && st->need_disk_history &&
                       st->page == UI_PAGE_DISKIO) {
                reload_disk_history(st);
                dirty = 1;
            }
        } else {
            (void)collectors_ctx_poll_async(st->collectors);
        }
        if (g_ui_stop) break;

        if (st->display_wall_now != last_drawn_wall || st->page != last_page ||
            st->range_idx != last_range || st->paused != last_paused) {
            dirty = 1;
        }
        if (dirty) {
            if (st->show_splash) {
                draw_splash(st);
            } else {
                draw_main_ui(st);
                if (st->show_help) draw_help(st);
            }
            refresh();
            dirty = 0;
            last_drawn_wall = st->display_wall_now;
            last_page = st->page;
            last_range = st->range_idx;
            last_paused = st->paused;
        }

        int wait_ms = 200;
        if (!st->paused) {
            double now2 = collectors_monotonic_now();
            double rem = next_sample - now2;
            if (rem <= 0.0) {
                wait_ms = 1;
            } else {
                double ms = rem * 1000.0;
                if (ms > 200.0) ms = 200.0;
                wait_ms = (int)ceil(ms);
                if (wait_ms < 1) wait_ms = 1;
            }
            if (st->show_splash) {
                double srem = SPLASH_SECONDS - (now2 - st->splash_start);
                if (srem <= 0.0) wait_ms = 1;
                else {
                    int sms = (int)ceil(srem * 1000.0);
                    if (sms < wait_ms) wait_ms = sms > 0 ? sms : 1;
                }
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
        if (st->show_splash) {
            st->show_splash = 0;
            st->next_history_reload = 0.0;
            clearok(stdscr, TRUE);
            dirty = 1;
            continue;
        }
        if (st->show_help) {
            int old_scroll = st->help_scroll;
            int lang_changed = 0;
            int handled = 1;
            if (ch == KEY_UP || ch == 'k') {
                if (st->help_scroll > 0) st->help_scroll--;
            } else if (ch == KEY_DOWN || ch == 'j') {
                if (st->help_scroll < st->help_max_scroll) {
                    st->help_scroll++;
                }
            } else if (ch == KEY_PPAGE) {
                int ns = st->help_scroll > 10 ? st->help_scroll - 10 : 0;
                if (ns > st->help_max_scroll) ns = st->help_max_scroll;
                st->help_scroll = ns;
            } else if (ch == KEY_NPAGE) {
                int ns = st->help_scroll + 10;
                if (ns > st->help_max_scroll) ns = st->help_max_scroll;
                st->help_scroll = ns;
            } else if (ch == 'l' || ch == 'L') {
                i18n_set_lang(i18n_get_lang() == I18N_LANG_EN ? I18N_LANG_ZH
                                                              : I18N_LANG_EN);
                lang_changed = 1;
            } else {
                handled = 0;
            }
            if (handled) {
                if (st->help_scroll != old_scroll || lang_changed) {
                    clearok(stdscr, TRUE);
                    dirty = 1;
                }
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
        case '2':
        case '3':
        case '4':
        case '5':
            st->page = ch - '1';
            if (st->page < 0) st->page = 0;
            if (st->page >= UI_PAGE_COUNT) st->page = UI_PAGE_COUNT - 1;
            st->next_history_reload = 0.0;
            dirty = 1;
            break;
        case KEY_LEFT:
            st->range_idx = ui_range_cycle(st->range_idx, -1);
            st->next_history_reload = 0.0;
            st->status_msg[0] = '\0';
            dirty = 1;
            break;
        case KEY_RIGHT:
            st->range_idx = ui_range_cycle(st->range_idx, 1);
            st->next_history_reload = 0.0;
            st->status_msg[0] = '\0';
            dirty = 1;
            break;
        case 'l':
        case 'L':
            i18n_set_lang(i18n_get_lang() == I18N_LANG_EN ? I18N_LANG_ZH
                                                          : I18N_LANG_EN);
            dirty = 1;
            break;
        case 'p':
            st->paused = !st->paused;
            st->status_msg[0] = '\0';
            if (!st->paused) {
                next_sample = 0.0;
                st->next_history_reload = 0.0;
            }
            dirty = 1;
            break;
        case 'r':
            metrics_store_clear(&st->store);
            collectors_ctx_reset(st->collectors);
            metrics_snapshot_init(&st->snap);
            st->have_samples = 0;
            st->selected = 0;
            st->svc_scroll = 0;
            next_sample = 0.0;
            set_status_msg(st, "msg.reset_live");
            dirty = 1;
            break;
        case 'f':
            if (st->paused) {
                set_status_msg(st, "msg.paused_refresh");
            } else {
                collectors_ctx_request_disk_usage_refresh(st->collectors);
                next_sample = 0.0;
                set_status_msg(st, "msg.refresh_mounts");
            }
            dirty = 1;
            break;
        case 'd':
            if (st->page == UI_PAGE_DISKIO) {
                int count = (int)st->snap.disk_io_count;
                if (st->disk_sel >= count - 1) st->disk_sel = -1;
                else st->disk_sel++;
                if (st->disk_sel < -1) st->disk_sel = -1;
                st->need_disk_history = 1;
                st->next_history_reload = 0.0;
                dirty = 1;
            }
            break;
        case '?':
            st->show_help = 1;
            st->help_scroll = 0;
            st->help_max_scroll = 0;
            clearok(stdscr, TRUE);
            dirty = 1;
            break;
        case KEY_UP:
            if (st->page == UI_PAGE_SERVICES) {
                if (st->selected > 0) st->selected--;
            } else if (st->page == UI_PAGE_DISKS) {
                if (st->mount_scroll > 0) st->mount_scroll--;
            }
            dirty = 1;
            break;
        case KEY_DOWN:
            if (st->page == UI_PAGE_SERVICES) {
                if (st->selected + 1 < (int)st->snap.service_count) {
                    st->selected++;
                }
            } else if (st->page == UI_PAGE_DISKS) {
                st->mount_scroll++;
            }
            dirty = 1;
            break;
        case 'q':
        case 'Q':
            g_ui_stop = 1;
            break;
        default:
            if (st->page == UI_PAGE_SERVICES) {
                ui_sort_column_t col;
                int def_desc = 1;
                if (ui_sort_key_to_column(ch, &col, &def_desc)) {
                    st->sort_desc = ui_sort_key_toggle(
                        (ui_sort_column_t)st->sort_col, st->sort_desc, col,
                        def_desc);
                    st->sort_col = col;
                    st->selected = 0;
                    st->svc_scroll = 0;
                    dirty = 1;
                }
            }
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
