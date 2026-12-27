#include "charts.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char k_braille_bits[4][2] = {
    {0x01, 0x08},
    {0x02, 0x10},
    {0x04, 0x20},
    {0x40, 0x80}
};

int braille_canvas_init(braille_canvas_t *canvas, int width_chars, int height_chars) {
    if (!canvas) return -1;
    memset(canvas, 0, sizeof(*canvas));
    if (width_chars < 1 || height_chars < 1 ||
        width_chars > BRAILLE_CANVAS_MAX_WIDTH ||
        height_chars > BRAILLE_CANVAS_MAX_HEIGHT) {
        return -1;
    }
    size_t count = (size_t)width_chars * (size_t)height_chars;
    unsigned char *cells = (unsigned char *)calloc(count, sizeof(unsigned char));
    if (!cells) return -1;
    canvas->width_chars = width_chars;
    canvas->height_chars = height_chars;
    canvas->pixel_width = width_chars * 2;
    canvas->pixel_height = height_chars * 4;
    canvas->cells = cells;
    return 0;
}

void braille_canvas_free(braille_canvas_t *canvas) {
    if (!canvas) return;
    free(canvas->cells);
    memset(canvas, 0, sizeof(*canvas));
}

void braille_canvas_clear(braille_canvas_t *canvas) {
    if (!canvas || !canvas->cells) return;
    memset(canvas->cells, 0, (size_t)canvas->width_chars * (size_t)canvas->height_chars);
}

void braille_canvas_set(braille_canvas_t *canvas, int px, int py, int on) {
    if (!canvas || !canvas->cells) return;
    if (px < 0 || py < 0 || px >= canvas->pixel_width || py >= canvas->pixel_height) {
        return;
    }
    int cell_x = px / 2;
    int cell_y = py / 4;
    int col = px % 2;
    int row = py % 4;
    unsigned char bit = k_braille_bits[row][col];
    size_t index = (size_t)cell_y * (size_t)canvas->width_chars + (size_t)cell_x;
    if (on) {
        canvas->cells[index] |= bit;
    } else {
        canvas->cells[index] &= (unsigned char)~bit;
    }
}

static int clamp_int(int value, int lo, int hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

void braille_canvas_line(braille_canvas_t *canvas, int x0, int y0, int x1, int y1) {
    if (!canvas || !canvas->cells) return;
    x0 = clamp_int(x0, 0, canvas->pixel_width - 1);
    x1 = clamp_int(x1, 0, canvas->pixel_width - 1);
    y0 = clamp_int(y0, 0, canvas->pixel_height - 1);
    y1 = clamp_int(y1, 0, canvas->pixel_height - 1);

    int dx = abs(x1 - x0);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        braille_canvas_set(canvas, x0, y0, 1);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

size_t braille_canvas_render_size(int width_chars, int height_chars) {
    if (width_chars < 1 || height_chars < 1 ||
        width_chars > BRAILLE_CANVAS_MAX_WIDTH ||
        height_chars > BRAILLE_CANVAS_MAX_HEIGHT) {
        return 0;
    }
    /* Each row: width*3 bytes + newline (last row uses that byte for NUL). */
    return (size_t)width_chars * 3u * (size_t)height_chars + (size_t)height_chars;
}

static void encode_braille(unsigned char mask, char *out) {
    unsigned int cp = 0x2800u + (unsigned int)mask;
    out[0] = (char)(0xE0u | (cp >> 12));
    out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = (char)(0x80u | (cp & 0x3Fu));
}

int braille_canvas_render(const braille_canvas_t *canvas, char *out, size_t outsz) {
    if (!canvas || !canvas->cells || !out) return -1;
    size_t required = braille_canvas_render_size(canvas->width_chars, canvas->height_chars);
    if (required == 0 || outsz < required) return -1;
    size_t pos = 0;
    for (int row = 0; row < canvas->height_chars; row++) {
        for (int col = 0; col < canvas->width_chars; col++) {
            unsigned char mask = canvas->cells[(size_t)row * (size_t)canvas->width_chars +
                                               (size_t)col];
            encode_braille(mask, out + pos);
            pos += 3;
        }
        if (row + 1 < canvas->height_chars) {
            out[pos++] = '\n';
        }
    }
    out[pos] = '\0';
    return 0;
}

size_t braille_chart_render_size(int width_chars, int height_chars) {
    return braille_canvas_render_size(width_chars, height_chars);
}

int braille_chart_render(const double *values, size_t n,
                         int width_chars, int height_chars,
                         char *out, size_t outsz) {
    if (!out || width_chars < 1 || height_chars < 1 ||
        width_chars > BRAILLE_CANVAS_MAX_WIDTH ||
        height_chars > BRAILLE_CANVAS_MAX_HEIGHT) {
        return -1;
    }
    if (!values && n > 0) return -1;
    size_t required = braille_chart_render_size(width_chars, height_chars);
    if (required == 0 || outsz < required) return -1;

    braille_canvas_t canvas;
    if (braille_canvas_init(&canvas, width_chars, height_chars) != 0) return -1;

    if (n > 0 && values) {
        double min_v = 0.0;
        double max_v = 0.0;
        int have_finite = 0;
        for (size_t i = 0; i < n; i++) {
            double v = values[i];
            if (!isfinite(v)) continue;
            if (!have_finite) {
                min_v = v;
                max_v = v;
                have_finite = 1;
            } else {
                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;
            }
        }

        if (have_finite) {
            int flat = (max_v == min_v);
            int pixel_w = canvas.pixel_width;
            int pixel_h = canvas.pixel_height;
            int prev_valid = 0;
            int prev_x = 0;
            int prev_y = 0;
            for (size_t i = 0; i < n; i++) {
                double v = values[i];
                if (!isfinite(v)) {
                    prev_valid = 0;
                    continue;
                }
                int x;
                if (n <= 1) {
                    x = 0;
                } else {
                    double fx = (double)i * (double)(pixel_w - 1) / (double)(n - 1);
                    long lx = lround(fx);
                    if (lx < 0) lx = 0;
                    if (lx > pixel_w - 1) lx = pixel_w - 1;
                    x = (int)lx;
                }
                int y;
                if (flat) {
                    y = (pixel_h - 1) / 2;
                } else {
                    double t = (max_v - v) / (max_v - min_v);
                    long ly = lround(t * (double)(pixel_h - 1));
                    if (ly < 0) ly = 0;
                    if (ly > pixel_h - 1) ly = pixel_h - 1;
                    y = (int)ly;
                }
                if (prev_valid) {
                    braille_canvas_line(&canvas, prev_x, prev_y, x, y);
                } else {
                    braille_canvas_set(&canvas, x, y, 1);
                }
                prev_x = x;
                prev_y = y;
                prev_valid = 1;
            }
        }
    }

    int rc = braille_canvas_render(&canvas, out, outsz);
    braille_canvas_free(&canvas);
    return rc;
}

static void flags_set_cell(unsigned char *flags, int width, int px, int py,
                           unsigned char bits) {
    if (!flags) return;
    int cx = px / 2;
    int cy = py / 4;
    if (cx < 0 || cy < 0 || cx >= width) return;
    flags[(size_t)cy * (size_t)width + (size_t)cx] |= bits;
}

static void canvas_line_tracked(braille_canvas_t *canvas, int x0, int y0,
                                int x1, int y1, unsigned char *flags,
                                unsigned char bits) {
    if (!canvas || !canvas->cells) return;
    x0 = clamp_int(x0, 0, canvas->pixel_width - 1);
    x1 = clamp_int(x1, 0, canvas->pixel_width - 1);
    y0 = clamp_int(y0, 0, canvas->pixel_height - 1);
    y1 = clamp_int(y1, 0, canvas->pixel_height - 1);
    int dx = abs(x1 - x0);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        braille_canvas_set(canvas, x0, y0, 1);
        flags_set_cell(flags, canvas->width_chars, x0, y0, bits);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void draw_dashed_threshold(braille_canvas_t *canvas, int y,
                                  unsigned char line_bit,
                                  unsigned char *flags) {
    if (!canvas || !canvas->cells) return;
    if (y < 0) y = 0;
    if (y >= canvas->pixel_height) y = canvas->pixel_height - 1;
    for (int x = 0; x < canvas->pixel_width; x++) {
        if ((x % 4) == 3) continue;
        braille_canvas_set(canvas, x, y, 1);
        flags_set_cell(flags, canvas->width_chars, x, y, line_bit);
    }
}

static unsigned char breach_bits_for(double v, int has_warn, double warn,
                                     int has_crit, double crit) {
    if (has_crit && isfinite(crit) && v >= crit) return BRAILLE_CELL_BREACH_CRIT;
    if (has_warn && isfinite(warn) && v >= warn) return BRAILLE_CELL_BREACH_WARN;
    return 0;
}

static int map_value_to_y(double v, double scale_min, double scale_max,
                          int flat, int pixel_h) {
    if (flat) return (pixel_h - 1) / 2;
    double ratio = (scale_max - v) / (scale_max - scale_min);
    long ly = lround(ratio * (double)(pixel_h - 1));
    if (ly < 0) ly = 0;
    if (ly > pixel_h - 1) ly = pixel_h - 1;
    return (int)ly;
}

static void draw_segment_split(braille_canvas_t *canvas, int x0, int y0,
                               double v0, int x1, int y1, double v1,
                               int use_warn, double warn, int use_crit,
                               double crit, double scale_min, double scale_max,
                               int flat, unsigned char *flags) {
    double cuts[4];
    int ncuts = 0;
    cuts[ncuts++] = 0.0;
    if (!flat && isfinite(v0) && isfinite(v1) && v0 != v1) {
        double thresholds[2];
        int nth = 0;
        if (use_warn) thresholds[nth++] = warn;
        if (use_crit) thresholds[nth++] = crit;
        for (int i = 0; i < nth; i++) {
            double t = thresholds[i];
            double lo = v0 < v1 ? v0 : v1;
            double hi = v0 < v1 ? v1 : v0;
            if (t > lo && t < hi) {
                double u = (t - v0) / (v1 - v0);
                if (u > 0.0 && u < 1.0) cuts[ncuts++] = u;
            }
        }
        /* sort interior cuts (at most two thresholds) */
        for (int i = 1; i < ncuts; i++) {
            double key = cuts[i];
            int j = i - 1;
            while (j >= 0 && cuts[j] > key) {
                cuts[j + 1] = cuts[j];
                j--;
            }
            cuts[j + 1] = key;
        }
    }
    cuts[ncuts++] = 1.0;
    for (int i = 0; i + 1 < ncuts; i++) {
        double ua = cuts[i];
        double ub = cuts[i + 1];
        if (ub - ua < 1e-12) continue;
        double va = v0 + (v1 - v0) * ua;
        double vb = v0 + (v1 - v0) * ub;
        double mid = (va + vb) * 0.5;
        unsigned char b = breach_bits_for(mid, use_warn, warn, use_crit, crit);
        int xa = (int)lround((double)x0 + ((double)x1 - (double)x0) * ua);
        int xb = (int)lround((double)x0 + ((double)x1 - (double)x0) * ub);
        int ya = flat ? y0 : map_value_to_y(va, scale_min, scale_max, flat,
                                            canvas ? canvas->pixel_height : 1);
        int yb = flat ? y1 : map_value_to_y(vb, scale_min, scale_max, flat,
                                            canvas ? canvas->pixel_height : 1);
        canvas_line_tracked(canvas, xa, ya, xb, yb, flags,
                            (unsigned char)(BRAILLE_CELL_DATA | b));
    }
}

static int render_timed_impl(const double *timestamps, const double *values,
                             size_t n, double start_time, double end_time,
                             double max_gap, int has_warn, double warn,
                             int has_crit, double crit, int width_chars,
                             int height_chars, char *out, size_t outsz,
                             unsigned char *cell_flags) {
    if (!out || width_chars < 1 || height_chars < 1 ||
        width_chars > BRAILLE_CANVAS_MAX_WIDTH ||
        height_chars > BRAILLE_CANVAS_MAX_HEIGHT) {
        return -1;
    }
    if (n > 0 && (!timestamps || !values)) return -1;
    if (!isfinite(start_time) || !isfinite(end_time) ||
        end_time <= start_time || !isfinite(max_gap) || max_gap < 0.0) {
        return -1;
    }
    size_t required = braille_canvas_render_size(width_chars, height_chars);
    if (required == 0 || outsz < required) return -1;

    braille_canvas_t canvas;
    if (braille_canvas_init(&canvas, width_chars, height_chars) != 0) return -1;
    if (cell_flags) {
        memset(cell_flags, 0,
               (size_t)width_chars * (size_t)height_chars);
    }
    int use_warn = has_warn && isfinite(warn);
    int use_crit = has_crit && isfinite(crit);

    if (n > 0) {
        double data_min = 0.0, data_max = 0.0;
        int have_finite = 0;
        for (size_t i = 0; i < n; i++) {
            double t = timestamps[i];
            double v = values[i];
            if (!isfinite(t) || t < start_time || t > end_time ||
                !isfinite(v)) {
                continue;
            }
            if (!have_finite) {
                data_min = data_max = v;
                have_finite = 1;
            } else {
                if (v < data_min) data_min = v;
                if (v > data_max) data_max = v;
            }
        }
        if (have_finite) {
            double scale_min = data_min;
            double scale_max = data_max;
            if (use_warn) {
                if (warn < scale_min) scale_min = warn;
                if (warn > scale_max) scale_max = warn;
            }
            if (use_crit) {
                if (crit < scale_min) scale_min = crit;
                if (crit > scale_max) scale_max = crit;
            }
            int flat = !(scale_max > scale_min);
            int pixel_w = canvas.pixel_width;
            int pixel_h = canvas.pixel_height;
            if (use_warn) {
                int wy = (pixel_h - 1) / 2;
                if (!flat) {
                    double ratio = (scale_max - warn) / (scale_max - scale_min);
                    long ly = lround(ratio * (double)(pixel_h - 1));
                    if (ly < 0) ly = 0;
                    if (ly > pixel_h - 1) ly = pixel_h - 1;
                    wy = (int)ly;
                }
                draw_dashed_threshold(&canvas, wy, BRAILLE_CELL_WARN_LINE,
                                      cell_flags);
            }
            if (use_crit) {
                int cy = (pixel_h - 1) / 2;
                if (!flat) {
                    double ratio = (scale_max - crit) / (scale_max - scale_min);
                    long ly = lround(ratio * (double)(pixel_h - 1));
                    if (ly < 0) ly = 0;
                    if (ly > pixel_h - 1) ly = pixel_h - 1;
                    cy = (int)ly;
                }
                draw_dashed_threshold(&canvas, cy, BRAILLE_CELL_CRIT_LINE,
                                      cell_flags);
            }

            int prev_valid = 0;
            int prev_x = 0, prev_y = 0;
            double prev_t = 0.0;
            double prev_v = 0.0;
            for (size_t i = 0; i < n; i++) {
                double t = timestamps[i];
                double v = values[i];
                if (!isfinite(t) || t < start_time || t > end_time ||
                    !isfinite(v)) {
                    prev_valid = 0;
                    continue;
                }
                double frac = (t - start_time) / (end_time - start_time);
                if (frac < 0.0) frac = 0.0;
                if (frac > 1.0) frac = 1.0;
                long lx = lround(frac * (double)(pixel_w - 1));
                if (lx < 0) lx = 0;
                if (lx > pixel_w - 1) lx = pixel_w - 1;
                int x = (int)lx;
                int y = map_value_to_y(v, scale_min, scale_max, flat, pixel_h);
                unsigned char breach = breach_bits_for(v, use_warn, warn,
                                                       use_crit, crit);
                int connect = 0;
                if (prev_valid) {
                    double gap = t - prev_t;
                    if (gap >= 0.0 && (max_gap <= 0.0 || gap <= max_gap)) {
                        connect = 1;
                    }
                }
                if (connect) {
                    draw_segment_split(&canvas, prev_x, prev_y, prev_v, x, y,
                                       v, use_warn, warn, use_crit, crit,
                                       scale_min, scale_max, flat, cell_flags);
                }
                braille_canvas_set(&canvas, x, y, 1);
                flags_set_cell(cell_flags, width_chars, x, y,
                               (unsigned char)(BRAILLE_CELL_DATA | breach));
                prev_x = x;
                prev_y = y;
                prev_t = t;
                prev_v = v;
                prev_valid = 1;
            }
        }
    }

    int rc = braille_canvas_render(&canvas, out, outsz);
    braille_canvas_free(&canvas);
    return rc;
}

int braille_chart_render_timed(const double *timestamps, const double *values,
                               size_t n, double start_time, double end_time,
                               double max_gap, int width_chars,
                               int height_chars, char *out, size_t outsz) {
    return render_timed_impl(timestamps, values, n, start_time, end_time,
                             max_gap, 0, 0.0, 0, 0.0, width_chars, height_chars,
                             out, outsz, NULL);
}

int braille_chart_render_timed_thresholds(const double *timestamps,
                                          const double *values, size_t n,
                                          double start_time, double end_time,
                                          double max_gap, int has_warn,
                                          double warn, int has_crit, double crit,
                                          int width_chars, int height_chars,
                                          char *out, size_t outsz,
                                          unsigned char *cell_flags) {
    return render_timed_impl(timestamps, values, n, start_time, end_time,
                             max_gap, has_warn, warn, has_crit, crit,
                             width_chars, height_chars, out, outsz, cell_flags);
}

int braille_chart_render_scaled(const double *timestamps, const double *values,
                                size_t n, double start_time, double end_time,
                                double max_gap, double y_min, double y_max,
                                int has_warn, double warn, int has_crit,
                                double crit, int width_chars, int height_chars,
                                char *out, size_t outsz,
                                unsigned char *cell_flags) {
    if (!out || width_chars < 1 || height_chars < 1 ||
        width_chars > BRAILLE_CANVAS_MAX_WIDTH ||
        height_chars > BRAILLE_CANVAS_MAX_HEIGHT) {
        return -1;
    }
    if (n > 0 && (!timestamps || !values)) return -1;
    if (!isfinite(start_time) || !isfinite(end_time) ||
        end_time <= start_time || !isfinite(max_gap) || max_gap < 0.0 ||
        !isfinite(y_min) || !isfinite(y_max) || !(y_max > y_min)) {
        return -1;
    }
    size_t required = braille_canvas_render_size(width_chars, height_chars);
    if (required == 0 || outsz < required) return -1;

    braille_canvas_t canvas;
    if (braille_canvas_init(&canvas, width_chars, height_chars) != 0) return -1;
    if (cell_flags) {
        memset(cell_flags, 0, (size_t)width_chars * (size_t)height_chars);
    }
    int use_warn = has_warn && isfinite(warn) && warn >= y_min && warn <= y_max;
    int use_crit = has_crit && isfinite(crit) && crit >= y_min && crit <= y_max;
    int pixel_w = canvas.pixel_width;
    int pixel_h = canvas.pixel_height;

    if (use_warn) {
        int wy = map_value_to_y(warn, y_min, y_max, 0, pixel_h);
        draw_dashed_threshold(&canvas, wy, BRAILLE_CELL_WARN_LINE, cell_flags);
    }
    if (use_crit) {
        int cy = map_value_to_y(crit, y_min, y_max, 0, pixel_h);
        draw_dashed_threshold(&canvas, cy, BRAILLE_CELL_CRIT_LINE, cell_flags);
    }

    if (n > 0) {
        int prev_valid = 0;
        int prev_x = 0, prev_y = 0;
        double prev_t = 0.0, prev_v = 0.0;
        for (size_t i = 0; i < n; i++) {
            double t = timestamps[i];
            double v = values[i];
            if (!isfinite(t) || t < start_time || t > end_time ||
                !isfinite(v)) {
                prev_valid = 0;
                continue;
            }
            double frac = (t - start_time) / (end_time - start_time);
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            long lx = lround(frac * (double)(pixel_w - 1));
            if (lx < 0) lx = 0;
            if (lx > pixel_w - 1) lx = pixel_w - 1;
            int x = (int)lx;
            double vc = v;
            if (vc < y_min) vc = y_min;
            if (vc > y_max) vc = y_max;
            int y = map_value_to_y(vc, y_min, y_max, 0, pixel_h);
            unsigned char breach =
                breach_bits_for(v, use_warn, warn, use_crit, crit);
            int connect = 0;
            if (prev_valid) {
                double gap = t - prev_t;
                if (gap >= 0.0 && (max_gap <= 0.0 || gap <= max_gap)) {
                    connect = 1;
                }
            }
            if (connect) {
                draw_segment_split(&canvas, prev_x, prev_y, prev_v, x, y, v,
                                   use_warn, warn, use_crit, crit, y_min,
                                   y_max, 0, cell_flags);
            }
            braille_canvas_set(&canvas, x, y, 1);
            flags_set_cell(cell_flags, width_chars, x, y,
                           (unsigned char)(BRAILLE_CELL_DATA | breach));
            prev_x = x;
            prev_y = y;
            prev_t = t;
            prev_v = v;
            prev_valid = 1;
        }
    }

    int rc = braille_canvas_render(&canvas, out, outsz);
    braille_canvas_free(&canvas);
    return rc;
}

int braille_donut_render(double fraction, int width_chars, int height_chars,
                         char *out, size_t outsz) {
    if (!out || width_chars < 1 || height_chars < 1 ||
        width_chars > BRAILLE_CANVAS_MAX_WIDTH ||
        height_chars > BRAILLE_CANVAS_MAX_HEIGHT) {
        return -1;
    }
    size_t required = braille_canvas_render_size(width_chars, height_chars);
    if (required == 0 || outsz < required) return -1;
    braille_canvas_t canvas;
    if (braille_canvas_init(&canvas, width_chars, height_chars) != 0) return -1;

    if (isfinite(fraction)) {
        if (fraction < 0.0) fraction = 0.0;
        if (fraction > 1.0) fraction = 1.0;
        const double pi = 3.14159265358979323846;
        int pixel_w = canvas.pixel_width;
        int pixel_h = canvas.pixel_height;
        double cx = ((double)pixel_w - 1.0) * 0.5;
        double cy = ((double)pixel_h - 1.0) * 0.5;
        double outer = (cx < cy ? cx : cy) - 0.25;
        if (outer < 0.75) outer = 0.75;
        double inner = outer * 0.56;
        if (outer - inner < 1.0) inner = outer - 1.0;
        if (inner < 0.0) inner = 0.0;
        for (int py = 0; py < pixel_h; py++) {
            for (int px = 0; px < pixel_w; px++) {
                double dx = (double)px - cx;
                double dy = (double)py - cy;
                double dist = sqrt(dx * dx + dy * dy);
                if (dist > outer || dist < inner) continue;
                double ang = atan2(dx, -dy);
                if (ang < 0.0) ang += 2.0 * pi;
                double pos = ang / (2.0 * pi);
                int used = (fraction >= 1.0) || (pos < fraction);
                if (used) {
                    braille_canvas_set(&canvas, px, py, 1);
                } else if (dist >= outer - 1.05) {
                    braille_canvas_set(&canvas, px, py, 1);
                }
            }
        }
    }
    int rc = braille_canvas_render(&canvas, out, outsz);
    braille_canvas_free(&canvas);
    return rc;
}
