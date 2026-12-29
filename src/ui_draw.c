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
#include "ui_internal.h"

/* ---------------- attribute helpers ---------------- */

int ui_draw_cp_attr(const ui_state_t *st, int pair, int extra) {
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

void ui_draw_text_screen(int row, int col, int max_w, const char *text,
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

void ui_draw_spaces_screen(int row, int col, int width, int attr) {
    if (row < 0 || row >= LINES || col < 0 || col >= COLS || width <= 0) return;
    if (width > COLS - col) width = COLS - col;
    if (width <= 0) return;
    attrset(attr);
    mvhline(row, col, ' ', width);
    attrset(A_NORMAL);
}

void ui_draw_right_screen(int row, int right_exclusive, int max_w,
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
    ui_draw_text_screen(row, col, w, tmp, attr);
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
void ui_draw_box(ui_state_t *st, int top, int left, int height, int width,
                     int attr) {
    (void)st;
    if (height < 2 || width < 2) return;
    draw_hline_utf8(top, left, width, "\xE2\x94\x80", attr);
    draw_hline_utf8(top + height - 1, left, width, "\xE2\x94\x80", attr);
    ui_draw_text_screen(top, left, 1, "\xE2\x95\xAD", attr);
    ui_draw_text_screen(top, left + width - 1, 1, "\xE2\x95\xAE", attr);
    ui_draw_text_screen(top + height - 1, left, 1, "\xE2\x95\xB0", attr);
    ui_draw_text_screen(top + height - 1, left + width - 1, 1, "\xE2\x95\xAF", attr);
    for (int r = 1; r < height - 1; r++) {
        ui_draw_text_screen(top + r, left, 1, "\xE2\x94\x82", attr);
        ui_draw_text_screen(top + r, left + width - 1, 1, "\xE2\x94\x82", attr);
    }
}

size_t ui_draw_wrap_next_bytes(const char *s, int width, int *cols_out) {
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
        size_t take = ui_draw_wrap_next_bytes(p, width, &cols);
        if (take == 0) break;
        char chunk[1024];
        if (take >= sizeof(chunk)) take = sizeof(chunk) - 1;
        memcpy(chunk, p, take);
        chunk[take] = '\0';
        if (used == max_lines - 1 && p[take] != '\0') {
            /* Last line and more text remains: fit ellipsis. */
            char cut[1024];
            ui_truncate_ellipsis(chunk, width, cut, sizeof(cut));
            ui_draw_text_screen(row + used, col, width, cut, attr);
            used++;
            return used;
        }
        ui_draw_text_screen(row + used, col, width, chunk, attr);
        used++;
        p += take;
    }
    return used;
}

void ui_draw_format_i18n_1(const char *key, const char *arg, char *out,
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

void ui_draw_ensure_chart_text(ui_state_t *st, int cols, int lines) {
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
        return ui_draw_cp_attr(st, UI_COLOR_RED, A_BOLD);
    case 1:
        return ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
    case 4:
    case 3:
        return ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    case 0:
    default:
        return ui_draw_cp_attr(st, UI_COLOR_GREEN, 0);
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
    int rule_attr = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    draw_hline_utf8(r.y, r.x, r.w, "\xE2\x94\x80", rule_attr);
    int cx = r.x + 1;
    int max_col = r.x + r.w - 1;
    /* one leading space after the rule */
    if (cx < max_col) {
        ui_draw_text_screen(r.y, cx, 1, " ", A_NORMAL);
        cx++;
    }
    if (left && left[0] && cx < max_col) {
        int avail = max_col - cx;
        char tmp[256];
        utf8_truncate_to_width(left, (size_t)avail, tmp, sizeof(tmp));
        int lw = (int)utf8_display_width(tmp);
        ui_draw_text_screen(r.y, cx, lw, tmp, ui_draw_cp_attr(st, left_pair, A_BOLD));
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
            ui_draw_text_screen(r.y, cx, 1, " ", A_NORMAL);
            cx++;
            char tmp[128];
            utf8_truncate_to_width(value, (size_t)room, tmp, sizeof(tmp));
            int vw = (int)utf8_display_width(tmp);
            ui_draw_text_screen(r.y, cx, vw, tmp,
                             ui_draw_cp_attr(st, value_pair, A_BOLD));
            cx += vw;
        }
    }
    if (right_w > 0) {
        int nx = r.x + r.w - 1 - right_w - 1;
        if (nx > cx) {
            ui_draw_text_screen(r.y, nx - 1, 1, " ", A_NORMAL);
            ui_draw_text_screen(r.y, nx, right_w, right_note,
                             ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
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
    ui_draw_text_screen(r.y + 1, r.x + 1, r.w - 2, summary,
                     ui_draw_cp_attr(st, UI_COLOR_WHITE, 0));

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
            ui_draw_text_screen(chart_y + row_off, r.x + axis_w - lw, lw,
                             axis.ticks[i].label,
                             ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
        }
    }

    ui_draw_ensure_chart_text(st, plot_w, chart_h);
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
        ui_draw_text_screen(xaxis_y, col, lw, ticks[i].label,
                         ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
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
        ui_draw_text_screen(r.y + 1 + i, r.x + 1, r.w - 2, lines[i],
                         ui_draw_cp_attr(st, UI_COLOR_WHITE, 0));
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
    ui_draw_format_i18n_1("help.net.public_list", st->cfg.public_interfaces,
                  lines[n], 192);
    n++;
    ui_draw_format_i18n_1("help.net.internal_list", st->cfg.internal_interfaces,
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

void ui_draw_page_system(ui_state_t *st, rect_t content) {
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
    ui_draw_text_screen(row, col, r.w, msg, ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
    const char *note = i18n_get("help.gpu.note");
    draw_wrapped_lines(row + 1, r.x + 1, r.w - 2,
                       r.y + r.h - 1 - (row + 1), note,
                       ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
}

void ui_draw_page_network(ui_state_t *st, rect_t content) {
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

void ui_draw_page_diskio(ui_state_t *st, rect_t content) {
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
            ui_draw_format_i18n_1("diskio.disks_fmt", disk_list, dlist, sizeof(dlist));
            snprintf(lines[n++], 192, "%s", dlist);
        }
        snprintf(lines[n++], 192, "%s", i18n_get("diskio.switch_hint"));
        for (int i = 0; i < n && i < cell.h - 2; i++) {
            ui_draw_text_screen(cell.y + 1 + i, cell.x + 1, cell.w - 2, lines[i],
                             i == 0 ? ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD)
                                    : ui_draw_cp_attr(st, UI_COLOR_WHITE, 0));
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
    ui_draw_ensure_chart_text(st, donut_w, donut_h);
    double frac = have ? u->use_pct / 100.0 : NAN;
    if (st->chart_text &&
        st->chart_text_cap >= braille_canvas_render_size(donut_w, donut_h) &&
        braille_donut_render(frac, donut_w, donut_h, st->chart_text,
                             st->chart_text_cap) == 0) {
        size_t len = strlen(st->chart_text);
        size_t row_len = (size_t)donut_w * 3u;
        int attr = pair == UI_COLOR_RED
                       ? ui_draw_cp_attr(st, UI_COLOR_RED, A_BOLD)
                       : pair == UI_COLOR_YELLOW
                             ? ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD)
                             : pair == UI_COLOR_GRAY
                                   ? ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM)
                                   : ui_draw_cp_attr(st, UI_COLOR_GREEN, 0);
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
        ui_draw_text_screen(ly + line_idx, lx, lw, mount_label,
                         ui_draw_cp_attr(st, pair, A_BOLD));
        line_idx++;
    }
    if (line_idx < max_lines) {
        ui_draw_text_screen(ly + line_idx, lx, lw, usage_line,
                         ui_draw_cp_attr(st, UI_COLOR_WHITE, 0));
        line_idx++;
    }
    if (line_idx < max_lines) {
        char pct_line[96];
        if (stale || !isfinite(u->use_pct)) {
            snprintf(pct_line, sizeof(pct_line), "%s", cur_s);
        } else {
            snprintf(pct_line, sizeof(pct_line), "%.1f%%", u->use_pct);
        }
        ui_draw_text_screen(ly + line_idx, lx, lw, pct_line, ui_draw_cp_attr(st, pair, A_BOLD));
        line_idx++;
    }
    if (line_idx < max_lines) {
        char dev_line[192];
        snprintf(dev_line, sizeof(dev_line), "%s", u->device);
        ui_draw_text_screen(ly + line_idx, lx, lw, dev_line,
                         ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
        line_idx++;
    }
    if (card.h >= 2) {
        draw_hline_utf8(card.y + card.h - 1, card.x, card.w,
                        "\xE2\x94\x80", ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
    }
}

void ui_draw_page_disks(ui_state_t *st, rect_t content) {
    const metrics_snapshot_t *s = &st->snap;
    int count = (int)s->disk_usage_count;
    if (count == 0) {
        ui_draw_text_screen(content.y + 1, content.x + 1, content.w,
                         i18n_get("mount.empty"),
                         ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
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

void ui_draw_page_services(ui_state_t *st, rect_t content) {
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
    int header_attr = ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD);
    int dim_attr = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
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
            ui_draw_right_screen(hdr_y, cols[i].x + cols[i].w, cols[i].w, label,
                              attr);
        } else {
            ui_draw_text_screen(hdr_y, cols[i].x, cols[i].w, label, attr);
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
        ui_draw_text_screen(body_y, content.x, content.w,
                         i18n_get("services.empty"),
                         ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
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
                               ? ui_draw_cp_attr(st, UI_COLOR_GREEN, A_REVERSE | A_BOLD)
                               : ui_draw_cp_attr(st, UI_COLOR_WHITE, 0);
            if (is_sel) {
                ui_draw_spaces_screen(y, content.x, content.w, row_attr);
            }
            const metrics_service_t *svc = &st->snap.services[idx];
            char buf[128];
            if (svc->pid != 0) snprintf(buf, sizeof(buf), "%u", svc->pid);
            else snprintf(buf, sizeof(buf), "--");
            ui_draw_right_screen(y, x_pid + w_pid, w_pid, buf, row_attr);
            char name_t[256];
            ui_truncate_ellipsis(svc->name, w_service, name_t, sizeof(name_t));
            ui_draw_text_screen(y, x_service, w_service, name_t, row_attr);
            snprintf(buf, sizeof(buf), "%u", svc->tasks);
            ui_draw_right_screen(y, x_tasks + w_tasks, w_tasks, buf, row_attr);
            if (isfinite(svc->cpu_pct)) {
                snprintf(buf, sizeof(buf), "%.1f%%", svc->cpu_pct);
            } else {
                snprintf(buf, sizeof(buf), "--");
            }
            ui_draw_right_screen(y, x_cpu + w_cpu, w_cpu, buf, row_attr);
            format_bytes(svc->memory_bytes, buf, sizeof(buf));
            ui_draw_right_screen(y, x_mem + w_mem, w_mem, buf, row_attr);
            format_rate(svc->input_bps, buf, sizeof(buf));
            ui_draw_right_screen(y, x_in + w_in, w_in, buf, row_attr);
            format_rate(svc->output_bps, buf, sizeof(buf));
            ui_draw_right_screen(y, end_out, w_out > 0 ? w_out : 0, buf,
                              row_attr);
        }
    }

    /* Detail area at the bottom of the content rectangle. */
    int detail_y = content.y + table_h;
    draw_hline_utf8(detail_y, content.x, content.w, "\xE2\x94\x80", dim_attr);
    const metrics_service_t *svc = selected_service(st);
    if (!svc) {
        ui_draw_text_screen(detail_y + 1, content.x + 1, content.w - 2,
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
    ui_draw_text_screen(detail_y + 1, content.x + 1, content.w - 2, head,
                     ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD));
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
                                  ui_draw_cp_attr(st, UI_COLOR_WHITE, 0));
    if (used < lines_left && used < detail_h - 2) {
        char cg[4200];
        snprintf(cg, sizeof(cg), "cgroup: %s", path);
        draw_wrapped_lines(detail_y + 2 + used, content.x + 1, content.w - 2,
                           lines_left - used, cg,
                           ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
    }
}
