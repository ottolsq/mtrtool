#ifndef MTRTOOL_UI_INTERNAL_H
#define MTRTOOL_UI_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "charts.h"
#include "collectors.h"
#include "i18n.h"
#include "metrics.h"
#include "ui.h"
#include "ui_data.h"
#include "ui_model.h"
#include "util.h"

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

int ui_draw_cp_attr(const ui_state_t *st, int pair, int extra);
void ui_draw_text_screen(int row, int col, int max_w, const char *text, int attr);
void ui_draw_spaces_screen(int row, int col, int width, int attr);
void ui_draw_right_screen(int row, int right_exclusive, int max_w,
                          const char *text, int attr);
void ui_draw_box(ui_state_t *st, int top, int left, int height, int width,
                 int attr);
size_t ui_draw_wrap_next_bytes(const char *s, int width, int *cols_out);
void ui_draw_format_i18n_1(const char *key, const char *arg, char *out,
                           size_t outsz);
void ui_draw_ensure_chart_text(ui_state_t *st, int cols, int lines);
void ui_draw_page_system(ui_state_t *st, rect_t content);
void ui_draw_page_network(ui_state_t *st, rect_t content);
void ui_draw_page_diskio(ui_state_t *st, rect_t content);
void ui_draw_page_disks(ui_state_t *st, rect_t content);
void ui_draw_page_services(ui_state_t *st, rect_t content);

#endif /* MTRTOOL_UI_INTERNAL_H */
