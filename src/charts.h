#ifndef MTRTOOL_CHARTS_H
#define MTRTOOL_CHARTS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Unicode Braille canvas and line chart renderer.
 *
 * Architecture reference: docs/architecture.md section 7.
 * Each character cell holds a 2x4 dot grid (Braille U+2800..U+28FF):
 *
 *   dot layout:      bits:
 *     1 4            0x01 0x08
 *     2 5            0x02 0x10
 *     3 6            0x04 0x20
 *     7 8            0x40 0x80
 */

typedef struct {
    int width_chars;
    int height_chars;
    int pixel_width;  /* width_chars * 2 */
    int pixel_height; /* height_chars * 4 */
    unsigned char *cells; /* width_chars * height_chars bit masks */
} braille_canvas_t;

#define BRAILLE_CANVAS_MAX_WIDTH 4096
#define BRAILLE_CANVAS_MAX_HEIGHT 1024

int braille_canvas_init(braille_canvas_t *canvas, int width_chars, int height_chars);
void braille_canvas_free(braille_canvas_t *canvas);
void braille_canvas_clear(braille_canvas_t *canvas);

/* Set/clear one sub-pixel; out-of-bounds coordinates are ignored. */
void braille_canvas_set(braille_canvas_t *canvas, int px, int py, int on);

/* Draw a Bresenham line between two sub-pixel coordinates. */
void braille_canvas_line(braille_canvas_t *canvas, int x0, int y0, int x1, int y1);

/* Byte size required for braille_canvas_render (includes trailing NUL). */
size_t braille_canvas_render_size(int width_chars, int height_chars);

/*
 * Encode the canvas as UTF-8: height_chars rows separated by '\n' with no
 * trailing newline; each row is width_chars Braille characters (U+2800 for a
 * blank cell). Returns 0 on success, -1 on invalid args or too-small buffer.
 */
int braille_canvas_render(const braille_canvas_t *canvas, char *out, size_t outsz);

/* Buffer size needed by braille_chart_render (includes trailing NUL). */
size_t braille_chart_render_size(int width_chars, int height_chars);

/*
 * Render a line chart of values[0..n-1] into out.
 *
 * - Y axis auto-scales to the finite min/max of the series; a single point or
 *   flat series is drawn as a horizontal line centered vertically.
 * - Non-finite values create gaps (no fabricated points); an empty or all-NaN
 *   series renders a blank width_chars x height_chars Braille grid.
 * - Output: height_chars rows separated by '\n' (no trailing newline), each
 *   row width_chars Braille characters.
 *
 * Returns 0 on success, -1 on invalid arguments or insufficient output buffer.
 */
int braille_chart_render(const double *values, size_t n,
                         int width_chars, int height_chars,
                         char *out, size_t outsz);

/*
 * Render a time-positioned line chart.
 *
 * Samples are placed at x = (timestamp - start_time) / (end_time - start_time)
 * across the full width, leaving unobserved intervals blank. Segments are
 * only connected when both samples are finite, in [start_time, end_time],
 * non-decreasing in time, and separated by at most max_gap seconds (pass 0
 * to disable gap breaking). Y auto-scales to the finite in-window values.
 * The output format is identical to braille_chart_render.
 */
int braille_chart_render_timed(const double *timestamps, const double *values,
                               size_t n, double start_time, double end_time,
                               double max_gap, int width_chars,
                               int height_chars, char *out, size_t outsz);

/* Per-cell classification flags returned by the threshold chart renderer. */
#define BRAILLE_CELL_DATA 0x01u
#define BRAILLE_CELL_BREACH_WARN 0x02u
#define BRAILLE_CELL_BREACH_CRIT 0x04u
#define BRAILLE_CELL_WARN_LINE 0x08u
#define BRAILLE_CELL_CRIT_LINE 0x10u

/*
 * Time-positioned chart with optional warn/crit threshold lines and breach
 * classification. When thresholds are provided, the Y scale expands to include
 * them and dashed horizontal lines are drawn; samples at/above a threshold set
 * per-cell breach flags. cell_flags (optional, width_chars*height_chars bytes)
 * receives BRAILLE_CELL_* bit flags for every cell so the caller can color
 * breached history red/yellow and threshold lines distinctly.
 */
int braille_chart_render_timed_thresholds(const double *timestamps,
                                          const double *values, size_t n,
                                          double start_time, double end_time,
                                          double max_gap, int has_warn,
                                          double warn, int has_crit, double crit,
                                          int width_chars, int height_chars,
                                          char *out, size_t outsz,
                                          unsigned char *cell_flags);

/*
 * Time-positioned chart on an explicit Y scale [y_min, y_max] (fixed resource
 * bounds such as 0-100% or 0-total, or an auto nice-scaled range computed by
 * the caller). Values outside the range are clamped to the plot edge for
 * drawing while breach classification still uses the real sample value.
 * Gaps are represented by non-finite samples (prev_valid resets); max_gap == 0
 * connects every pair of adjacent finite samples (callers insert explicit
 * NaN gap markers where a break is required). Threshold dashed lines are
 * drawn at their exact position when they fall inside [y_min, y_max] and
 * cell_flags (optional) classifies data breaches/reference lines exactly like
 * braille_chart_render_timed_thresholds.
 */
int braille_chart_render_scaled(const double *timestamps, const double *values,
                                size_t n, double start_time, double end_time,
                                double max_gap, double y_min, double y_max,
                                int has_warn, double warn, int has_crit,
                                double crit, int width_chars, int height_chars,
                                char *out, size_t outsz,
                                unsigned char *cell_flags);

/*
 * Render a Braille donut/ring chart: fraction in [0,1] is the filled (used)
 * share of the ring; the used arc is drawn as a thick ring and the remaining
 * free share as a thin outer band so 0% and 100% are visually distinct.
 * Non-finite fraction renders a blank width x height Braille grid. Output
 * format matches braille_canvas_render.
 */
int braille_donut_render(double fraction, int width_chars, int height_chars,
                         char *out, size_t outsz);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_CHARTS_H */
