#include "ui_model.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "util.h"

const char *ui_page_title_key(int page) {
    switch (page) {
    case UI_PAGE_SYSTEM:
        return "page.system";
    case UI_PAGE_NETWORK:
        return "page.network";
    case UI_PAGE_DISKS:
        return "page.disks";
    case UI_PAGE_DISKIO:
        return "page.diskio";
    case UI_PAGE_SERVICES:
        return "page.services";
    default:
        return "page.system";
    }
}

/* ---------------- history ranges ---------------- */

int ui_range_from_config(config_range_t range) {
    switch (range) {
    case CONFIG_RANGE_1H:
        return 0;
    case CONFIG_RANGE_24H:
        return 1;
    case CONFIG_RANGE_7D:
        return 2;
    default:
        return 0;
    }
}

int ui_range_cycle(int idx, int dir) {
    if (idx < 0 || idx > 2) idx = 0;
    int next = idx + (dir < 0 ? -1 : 1);
    if (next < 0) next = 2;
    if (next > 2) next = 0;
    return next;
}

int ui_range_seconds(int idx) {
    switch (idx) {
    case 0:
        return 3600;
    case 1:
        return 86400;
    case 2:
        return 604800;
    default:
        return 3600;
    }
}

int ui_range_bucket(int idx) {
    switch (idx) {
    case 0:
        return 10;
    case 1:
        return 60;
    case 2:
        return 300;
    default:
        return 10;
    }
}

const char *ui_range_name(int idx) {
    switch (idx) {
    case 0:
        return "1h";
    case 1:
        return "24h";
    case 2:
        return "7d";
    default:
        return "1h";
    }
}

/* ---------------- axes, units and ticks ---------------- */

const char *ui_unit_suffix(ui_unit_t unit) {
    switch (unit) {
    case UI_UNIT_PCT:
        return "%";
    case UI_UNIT_MB:
        return "MB";
    case UI_UNIT_MBPS:
        return "Mbps";
    case UI_UNIT_KBPS:
        return "KB/s";
    case UI_UNIT_MS:
        return "ms";
    case UI_UNIT_C:
        return "\xC2\xB0\x43";
    case UI_UNIT_PLAIN:
    default:
        return "";
    }
}

static int near_integer(double v) {
    return fabs(v - round(v)) < 0.05;
}

void ui_axis_format_value(ui_unit_t unit, double value, char *out,
                          size_t outsz) {
    if (!out || outsz == 0) return;
    if (!isfinite(value)) {
        snprintf(out, outsz, "--");
        return;
    }
    if (value == 0.0) {
        switch (unit) {
        case UI_UNIT_PCT:
            snprintf(out, outsz, "0%%");
            break;
        case UI_UNIT_MS:
            snprintf(out, outsz, "0ms");
            break;
        case UI_UNIT_C:
            snprintf(out, outsz, "0\xC2\xB0\x43");
            break;
        default:
            snprintf(out, outsz, "0");
            break;
        }
        return;
    }
    switch (unit) {
    case UI_UNIT_PCT:
        if (near_integer(value)) snprintf(out, outsz, "%.0f%%", value);
        else snprintf(out, outsz, "%.1f%%", value);
        break;
    case UI_UNIT_MB: {
        if (fabs(value) >= 1000.0) {
            double g = value / 1024.0;
            if (near_integer(g)) snprintf(out, outsz, "%.0fG", g);
            else snprintf(out, outsz, "%.1fG", g);
        } else if (near_integer(value)) {
            snprintf(out, outsz, "%.0fM", value);
        } else {
            snprintf(out, outsz, "%.1fM", value);
        }
        break;
    }
    case UI_UNIT_MBPS:
        if (fabs(value) >= 1000.0) {
            double g = value / 1000.0;
            if (near_integer(g)) snprintf(out, outsz, "%.0fG", g);
            else snprintf(out, outsz, "%.1fG", g);
        } else if (fabs(value) < 1.0) {
            snprintf(out, outsz, "%.2fM", value);
        } else if (fabs(value) >= 10.0) {
            snprintf(out, outsz, "%.0fM", value);
        } else {
            snprintf(out, outsz, "%.1fM", value);
        }
        break;
    case UI_UNIT_KBPS:
        if (fabs(value) >= 1024.0) {
            double m = value / 1024.0;
            if (near_integer(m)) snprintf(out, outsz, "%.0fM", m);
            else snprintf(out, outsz, "%.1fM", m);
        } else if (fabs(value) < 1.0) {
            snprintf(out, outsz, "%.2fK", value);
        } else if (fabs(value) >= 10.0) {
            snprintf(out, outsz, "%.0fK", value);
        } else {
            snprintf(out, outsz, "%.1fK", value);
        }
        break;
    case UI_UNIT_MS:
        if (value >= 100.0) snprintf(out, outsz, "%.0fms", value);
        else if (value >= 10.0) snprintf(out, outsz, "%.1fms", value);
        else snprintf(out, outsz, "%.2fms", value);
        break;
    case UI_UNIT_C:
        if (near_integer(value)) snprintf(out, outsz, "%.0f\xC2\xB0\x43", value);
        else snprintf(out, outsz, "%.1f\xC2\xB0\x43", value);
        break;
    case UI_UNIT_PLAIN:
    default:
        if (near_integer(value)) snprintf(out, outsz, "%.0f", value);
        else snprintf(out, outsz, "%.1f", value);
        break;
    }
}

void ui_format_summary_value(ui_unit_t unit, double value, char *out,
                             size_t outsz) {
    if (!out || outsz == 0) return;
    if (!isfinite(value)) {
        snprintf(out, outsz, "--");
        return;
    }
    switch (unit) {
    case UI_UNIT_PCT:
        snprintf(out, outsz, "%.1f%%", value);
        break;
    case UI_UNIT_MB:
        if (fabs(value) >= 1024.0) snprintf(out, outsz, "%.2fG", value / 1024.0);
        else snprintf(out, outsz, "%.1fM", value);
        break;
    case UI_UNIT_MBPS:
        snprintf(out, outsz, "%.2fM", value);
        break;
    case UI_UNIT_KBPS:
        if (fabs(value) >= 1024.0) snprintf(out, outsz, "%.2fM", value / 1024.0);
        else snprintf(out, outsz, "%.1fK", value);
        break;
    case UI_UNIT_MS:
        if (value >= 100.0) snprintf(out, outsz, "%.1fms", value);
        else snprintf(out, outsz, "%.2fms", value);
        break;
    case UI_UNIT_C:
        snprintf(out, outsz, "%.1f\xC2\xB0\x43", value);
        break;
    case UI_UNIT_PLAIN:
    default:
        snprintf(out, outsz, "%.2f", value);
        break;
    }
}

double ui_nice_step(double raw) {
    if (!isfinite(raw) || raw <= 0.0) return 1.0;
    double exp10 = floor(log10(raw));
    double pow10 = pow(10.0, exp10);
    double frac = raw / pow10;
    double nice;
    if (frac <= 1.0000001) nice = 1.0;
    else if (frac <= 2.0) nice = 2.0;
    else if (frac <= 2.5) nice = 2.5;
    else if (frac <= 5.0) nice = 5.0;
    else nice = 10.0;
    return nice * pow10;
}

double ui_nice_ceil(double value) {
    if (!isfinite(value) || value <= 0.0) return 0.0;
    double step = ui_nice_step(value);
    if (step <= 0.0) step = 1.0;
    double n = ceil(value / step - 1e-12);
    if (n < 1.0) n = 1.0;
    return n * step;
}

static void axis_add_tick(ui_axis_t *axis, double v) {
    if (axis->tick_count >= UI_MAX_AXIS_TICKS) return;
    ui_axis_tick_t *t = &axis->ticks[axis->tick_count];
    t->value = v;
    ui_axis_format_value(axis->unit, v, t->label, sizeof(t->label));
    axis->tick_count++;
}

int ui_axis_build(int fixed, double fixed_max, double data_max,
                  double extra_max, ui_unit_t unit, int max_ticks,
                  ui_axis_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->unit = unit;
    out->min = 0.0;
    if (max_ticks < 2) max_ticks = 2;
    if (max_ticks > UI_MAX_AXIS_TICKS) max_ticks = UI_MAX_AXIS_TICKS;
    int fixed_ok = fixed && isfinite(fixed_max) && fixed_max > 0.0;
    double top = 1.0;
    double step = 1.0;
    if (fixed_ok) {
        top = fixed_max;
        step = ui_nice_step(top / (double)(max_ticks - 1));
        if (step <= 0.0 || !isfinite(step)) step = top;
        /* Avoid emitting more than max_ticks labels when the nice step is
         * much smaller than requested (defensive rounding guard). */
        for (int guard = 0; guard < 8; guard++) {
            double q = top / step;
            if (q <= (double)(max_ticks - 1) + 1e-9) break;
            step = ui_nice_step(step * 1.25);
        }
    } else {
        double peak = 0.0;
        if (isfinite(data_max) && data_max > peak) peak = data_max;
        if (isfinite(extra_max) && extra_max > peak) peak = extra_max;
        double raw = peak * 1.1;
        if (!(raw > 0.0) || !isfinite(raw)) raw = 1.0;
        step = ui_nice_step(raw / (double)(max_ticks - 1));
        if (step <= 0.0 || !isfinite(step)) step = raw;
        double n = ceil(raw / step - 1e-12);
        if (!isfinite(n) || n < 1.0) n = 1.0;
        for (int guard = 0; guard < 8; guard++) {
            if (n <= (double)(max_ticks - 1) && n * step >= peak - 1e-12) {
                break;
            }
            step = ui_nice_step(step * 1.25);
            if (!isfinite(step) || step <= 0.0) step = raw;
            n = ceil(raw / step - 1e-12);
            if (!isfinite(n)) n = 1.0;
            if (n > (double)(max_ticks - 1)) n = (double)(max_ticks - 1);
            if (n < 1.0) n = 1.0;
        }
        top = n * step;
        if (top < peak) top = peak;
    }
    if (!(top > 0.0) || !isfinite(top)) {
        top = 1.0;
        step = 1.0;
    }
    if (!(step > 0.0) || !isfinite(step)) step = top;
    out->max = top;
    out->tick_count = 0;
    axis_add_tick(out, 0.0);
    double eps = step * 1e-6;
    if (fixed_ok) {
        for (double v = step; v < top - eps; v += step) {
            axis_add_tick(out, v);
            if (out->tick_count >= UI_MAX_AXIS_TICKS - 1) break;
        }
        if (top > eps) axis_add_tick(out, top);
    } else {
        double n = round(top / step);
        if (!isfinite(n) || n < 1.0) n = 1.0;
        /* Bound before converting to int: extreme finite data can make
         * top/step exceed INT_MAX or overflow to infinity. */
        if (n > (double)UI_MAX_AXIS_TICKS) n = (double)UI_MAX_AXIS_TICKS;
        int tick_n = (int)n;
        for (int i = 1; i <= tick_n; i++) {
            double v = (double)i * step;
            if (i == tick_n) v = top;
            axis_add_tick(out, v);
            if (out->tick_count >= UI_MAX_AXIS_TICKS) break;
        }
    }
    if (out->tick_count < 2) {
        out->tick_count = 0;
        axis_add_tick(out, 0.0);
        axis_add_tick(out, top);
    }
    return 0;
}

/* ---------------- X (time) axis ---------------- */

void ui_time_axis_label(int range_idx, int64_t epoch, char *out,
                        size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) {
        snprintf(out, outsz, "--");
        return;
    }
    if (range_idx == 2) {
        strftime(out, outsz, "%m-%d", &tmv);
    } else {
        strftime(out, outsz, "%H:%M", &tmv);
    }
    if (out[0] == '\0') snprintf(out, outsz, "--");
}

void ui_format_clock(int64_t epoch, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) {
        snprintf(out, outsz, "--");
        return;
    }
    strftime(out, outsz, "%Y-%m-%d %H:%M:%S", &tmv);
}

int ui_time_ticks_build(int range_idx, int64_t start, int64_t end,
                        int max_labels, ui_time_tick_t *out, int out_cap) {
    if (!out || out_cap < 1) return 0;
    if (end < start) {
        int64_t tmp = start;
        start = end;
        end = tmp;
    }
    if (max_labels < 2) max_labels = 2;
    if (max_labels > 5) max_labels = 5;
    int count = max_labels;
    if (count > out_cap) count = out_cap;
    if (count <= 0) return 0;
    for (int i = 0; i < count; i++) {
        int64_t ep;
        if (count == 1) {
            ep = start;
        } else {
            long double span = (long double)end - (long double)start;
            long double frac = (long double)i / (long double)(count - 1);
            long double pos = (long double)start + span * frac;
            if (!isfinite(pos) || pos <= (long double)INT64_MIN) {
                ep = INT64_MIN;
            } else if (pos >= (long double)INT64_MAX) {
                ep = INT64_MAX;
            } else {
                ep = (int64_t)llround(pos);
            }
        }
        out[i].epoch = ep;
        ui_time_axis_label(range_idx, ep, out[i].label,
                           sizeof(out[i].label));
    }
    return count;
}

/* ---------------- donut + truncation ---------------- */

ui_donut_class_t ui_donut_classify(double use_pct, int stale, int have_data) {
    if (stale) return UI_DONUT_STALE;
    if (!have_data || !isfinite(use_pct)) return UI_DONUT_UNKNOWN;
    if (use_pct > 90.0) return UI_DONUT_CRIT;
    if (use_pct > 85.0) return UI_DONUT_WARN;
    return UI_DONUT_OK;
}

size_t ui_truncate_ellipsis(const char *src, int max_cols, char *out,
                            size_t outsz) {
    if (!out || outsz == 0) return 0;
    out[0] = '\0';
    if (!src || max_cols <= 0) return 0;
    if ((int)utf8_display_width(src) <= max_cols) {
        size_t n = strlen(src);
        if (n >= outsz) n = outsz - 1;
        memcpy(out, src, n);
        out[n] = '\0';
        return n;
    }
    static const char k_ellipsis[] = "\xE2\x80\xA6";
    if (max_cols == 1) {
        utf8_truncate_to_width(k_ellipsis, 1, out, outsz);
        return strlen(out);
    }
    char tmp[1024];
    utf8_truncate_to_width(src, (size_t)(max_cols - 1), tmp, sizeof(tmp));
    size_t tlen = strlen(tmp);
    size_t elen = strlen(k_ellipsis);
    size_t o = 0;
    if (tlen + elen + 1 <= outsz) {
        memcpy(out, tmp, tlen);
        memcpy(out + tlen, k_ellipsis, elen);
        o = tlen + elen;
        out[o] = '\0';
        return o;
    }
    /* Output buffer too small: integer truncate safely. */
    snprintf(out, outsz, "%s", tmp);
    return strlen(out);
}

/* ---------------- Services sort keys ---------------- */

const char *ui_sort_title_key(ui_sort_column_t col) {
    switch (col) {
    case UI_SORT_PID:
        return "table.pid";
    case UI_SORT_NAME:
        return "table.service";
    case UI_SORT_TASKS:
        return "table.tasks";
    case UI_SORT_CPU:
        return "table.cpu";
    case UI_SORT_MEMORY:
        return "table.memory";
    case UI_SORT_INPUT:
        return "table.input";
    case UI_SORT_OUTPUT:
        return "table.output";
    default:
        return "table.service";
    }
}

const char *ui_sort_arrow(int descending) {
    return descending ? " \xE2\x96\xBC" : " \xE2\x96\xB2";
}

int ui_sort_key_to_column(int ch, ui_sort_column_t *out_col,
                          int *default_desc) {
    if (!out_col) return 0;
    int desc = 1;
    ui_sort_column_t col;
    switch (ch) {
    case 'P':
        col = UI_SORT_PID;
        desc = 0;
        break;
    case 'n':
    case 'N':
        col = UI_SORT_NAME;
        desc = 0;
        break;
    case 't':
    case 'T':
        col = UI_SORT_TASKS;
        break;
    case 'c':
    case 'C':
        col = UI_SORT_CPU;
        break;
    case 'm':
    case 'M':
        col = UI_SORT_MEMORY;
        break;
    case 'i':
    case 'I':
        col = UI_SORT_INPUT;
        break;
    case 'o':
    case 'O':
        col = UI_SORT_OUTPUT;
        break;
    default:
        return 0;
    }
    *out_col = col;
    if (default_desc) *default_desc = desc;
    return 1;
}

int ui_sort_key_toggle(ui_sort_column_t cur_col, int cur_desc,
                       ui_sort_column_t new_col, int default_desc) {
    if (cur_col == new_col) return cur_desc ? 0 : 1;
    return default_desc ? 1 : 0;
}
