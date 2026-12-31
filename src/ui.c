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

static int ui_same_double(double a, double b) {
    return (isnan(a) && isnan(b)) || a == b;
}

/*
 * ncursesw TUI (v0.4b / version 0.5.11).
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

static volatile sig_atomic_t g_ui_stop = 0;

static void handle_ui_signal(int sig) {
    (void)sig;
    g_ui_stop = 1;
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
        ui_draw_text_screen(0, 0, COLS, right, ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD));
        return;
    }
    int left_max = COLS - rw - 1;
    if (left_max > 0) {
        ui_draw_text_screen(0, 0, left_max, left, ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD));
    }
    ui_draw_text_screen(0, COLS - rw, rw, right, ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD));
}

static void draw_frame(ui_state_t *st) {
    if (LINES < 8 || COLS < 10) return;
    int top = UI_FRAME_TOP_ROW;
    int bottom = LINES - 1 - UI_FOOTER_ROWS - UI_STATUS_ROWS;
    int border_attr = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    ui_draw_box(st, top, 0, bottom - top + 1, COLS, border_attr);
    /* Title embedded in top border */
    char title[256];
    char bucket[16];
    snprintf(bucket, sizeof(bucket), "%ds", ui_range_bucket(st->range_idx));
    snprintf(title, sizeof(title), " %d/%d %s  \xE2\x80\xA2  %s (%s) ",
             st->page + 1, UI_PAGE_COUNT, i18n_get(ui_page_title_key(st->page)),
             ui_range_name(st->range_idx), bucket);
    int tw = (int)utf8_display_width(title);
    if (tw < COLS - 2) {
        ui_draw_text_screen(top, 2, tw, title, ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD));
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
    int attr1 = ui_draw_cp_attr(st, UI_COLOR_WHITE, 0);
    if (msg[0]) {
        snprintf(line1, sizeof(line1), "%s", msg);
        attr1 = ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD);
    } else if (notice[0]) {
        snprintf(line1, sizeof(line1), "%s", notice);
        attr1 = ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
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
        attr1 = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    } else if (st->page == UI_PAGE_SERVICES) {
        snprintf(line1, sizeof(line1), "%s", i18n_get("sort.keys"));
        attr1 = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    } else if (st->page == UI_PAGE_DISKIO) {
        snprintf(line1, sizeof(line1), "%s", i18n_get("diskio.switch_hint"));
        attr1 = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    } else {
        snprintf(line1, sizeof(line1), "%s", i18n_get("help.key.range"));
        attr1 = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    }
    ui_draw_text_screen(row1, 0, COLS, line1, attr1);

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
    int attr2 = st->paused ? ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD)
                           : ui_draw_cp_attr(st, UI_COLOR_WHITE, 0);
    ui_draw_text_screen(row2, 0, COLS, line2, attr2);
}

static void draw_footer(ui_state_t *st) {
    if (LINES < 1 || COLS <= 0) return;
    ui_draw_text_screen(LINES - 1, 0, COLS, i18n_get("keys.hint"),
                     ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
}

static void draw_main_ui(ui_state_t *st) {
    erase();
    if (LINES <= 0 || COLS <= 0) return;
    if (COLS < 50 || LINES < 12) {
        ui_draw_text_screen(LINES / 2, 0, COLS, i18n_get("screen.too_small"),
                         ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
        return;
    }
    draw_header(st);
    draw_frame(st);
    rect_t content = content_rect();
    switch (st->page) {
    case UI_PAGE_SYSTEM:
        ui_draw_page_system(st, content);
        break;
    case UI_PAGE_NETWORK:
        ui_draw_page_network(st, content);
        break;
    case UI_PAGE_DISKS:
        ui_draw_page_disks(st, content);
        break;
    case UI_PAGE_DISKIO:
        ui_draw_page_diskio(st, content);
        break;
    case UI_PAGE_SERVICES:
        ui_draw_page_services(st, content);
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
    int main_attr = ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD);
    int shadow_attr = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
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
            ui_draw_spaces_screen(row, col + first_col, count, A_NORMAL);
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
        ui_draw_text_screen(ver_row, vc, COLS - vc, ver,
                         ui_draw_cp_attr(st, UI_COLOR_WHITE, 0));
    } else {
        int row = LINES / 2;
        int title_w = (int)utf8_display_width("mtrtool");
        int tc = (COLS - title_w) / 2;
        if (tc < 0) tc = 0;
        ui_draw_text_screen(row, tc, COLS - tc, "mtrtool",
                         ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD));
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
        size_t take = ui_draw_wrap_next_bytes(p, width > 0 ? width : 1, &cols);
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
    ui_draw_format_i18n_1("help.net.public_list", st->cfg.public_interfaces, buf,
                  sizeof(buf));
    help_add_wrapped(lines, &n, buf, HELP_STYLE_DIM, text_w);
    ui_draw_format_i18n_1("help.net.internal_list", st->cfg.internal_interfaces, buf,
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
    int blank_attr = ui_draw_cp_attr(st, UI_COLOR_WHITE, 0);
    for (int r = 0; r < box_h; r++) {
        ui_draw_spaces_screen(top + r, left, box_w, blank_attr);
    }
    int border_attr = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
    ui_draw_box(st, top, left, box_h, box_w, border_attr);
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
                attr = ui_draw_cp_attr(st, UI_COLOR_GREEN, A_BOLD);
            } else if (ln->style == HELP_STYLE_DIM) {
                attr = ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM);
            } else if (ln->style == HELP_STYLE_WARN) {
                attr = ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD);
            }
            ui_draw_text_screen(row, col, text_w, ln->text, attr);
        }
        drawn++;
    }
    int hint_row = top + box_h - 2;
    int hint_w = text_w;
    if (max_scroll > 0 && hint_w > 14) hint_w -= 12;
    ui_draw_text_screen(hint_row, left + 2, hint_w, i18n_get("help.close"),
                     ui_draw_cp_attr(st, UI_COLOR_YELLOW, A_BOLD));
    if (max_scroll > 0) {
        int last = st->help_scroll + content_h;
        if (last > n) last = n;
        char ind[48];
        snprintf(ind, sizeof(ind), "%d-%d/%d", st->help_scroll + 1, last, n);
        ui_draw_right_screen(hint_row, left + box_w - 1, 11, ind,
                          ui_draw_cp_attr(st, UI_COLOR_GRAY, A_DIM));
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
    ui_draw_ensure_chart_text(st, COLS, LINES);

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
                int changed = 0;
                int had_samples = st->have_samples;
                int prev_gpu_present = st->snap.gpu_present;
                double prev_gpu_util = st->snap.gpu_util_pct;
                double prev_gpu_mem_used = st->snap.gpu_mem_used_mb;
                double prev_gpu_mem_total = st->snap.gpu_mem_total_mb;
                double prev_gpu_temp = st->snap.gpu_temp_c;
                if (collectors_ctx_collect_at_changed(
                        st->collectors, now, &st->snap, &changed, errbuf,
                        sizeof(errbuf)) == MTRTOOL_OK) {
                    if (changed || !had_samples) {
                        st->have_samples = 1;
                        if (changed) {
                            metrics_store_push(&st->store, &st->snap);
                        }
                        /* A completed GPU observation always produces a new
                           ring sample, but identical visible values do not
                           require a redraw by themselves. */
                        int only_gpu =
                            (st->snap.updated & ~METRICS_UPDATE_GPU) == 0;
                        int same =
                            st->snap.gpu_present == prev_gpu_present &&
                            ui_same_double(st->snap.gpu_util_pct,
                                           prev_gpu_util) &&
                            ui_same_double(st->snap.gpu_mem_used_mb,
                                           prev_gpu_mem_used) &&
                            ui_same_double(st->snap.gpu_mem_total_mb,
                                           prev_gpu_mem_total) &&
                            ui_same_double(st->snap.gpu_temp_c, prev_gpu_temp);
                        if (!only_gpu || !same || !had_samples) {
                            dirty = 1;
                        }
                    }
                }
                next_sample = collectors_ctx_next_due(st->collectors);
                if (!isfinite(next_sample) || next_sample <= now) {
                    next_sample = now + 0.05;
                }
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
            ui_draw_ensure_chart_text(st, COLS, LINES);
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
