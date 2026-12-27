#include "logo.h"

#include <string.h>

/* ANSI Shadow style "MTRTOOL" (brand logotype for mtrtool). The mask marks
 * U+2588 full-block cells as main (M) and box-drawing edge cells as shadow
 * (S); spaces are background. Every row is exactly LOGO_WIDTH display cells. */
static const char *const k_logo_lines[LOGO_ROWS] = {
    "███╗   ███╗ ████████╗ ██████╗  ████████╗  ██████╗   ██████╗  ██╗     ",
    "████╗ ████║ ╚══██╔══╝ ██╔══██╗ ╚══██╔══╝ ██╔═══██╗ ██╔═══██╗ ██║     ",
    "██╔████╔██║    ██║    ██████╔╝    ██║    ██║   ██║ ██║   ██║ ██║     ",
    "██║╚██╔╝██║    ██║    ██╔══██╗    ██║    ██║   ██║ ██║   ██║ ██║     ",
    "██║ ╚═╝ ██║    ██║    ██║  ██║    ██║    ╚██████╔╝ ╚██████╔╝ ███████╗",
    "╚═╝     ╚═╝    ╚═╝    ╚═╝  ╚═╝    ╚═╝     ╚═════╝   ╚═════╝  ╚══════╝"
};

static const char *const k_logo_mask[LOGO_ROWS] = {
    "MMMS   MMMS MMMMMMMMS MMMMMMS  MMMMMMMMS  MMMMMMS   MMMMMMS  MMS     ",
    "MMMMS MMMMS SSSMMSSSS MMSSSMMS SSSMMSSSS MMSSSSMMS MMSSSSMMS MMS     ",
    "MMSMMMMSMMS    MMS    MMMMMMSS    MMS    MMS   MMS MMS   MMS MMS     ",
    "MMSSMMSSMMS    MMS    MMSSSMMS    MMS    MMS   MMS MMS   MMS MMS     ",
    "MMS SSS MMS    MMS    MMS  MMS    MMS    SMMMMMMSS SMMMMMMSS MMMMMMMS",
    "SSS     SSS    SSS    SSS  SSS    SSS     SSSSSSS   SSSSSSS  SSSSSSSS"
};

const logo_t *logo_get(void) {
    static const logo_t k_logo = {
        LOGO_ROWS, LOGO_WIDTH, k_logo_lines, k_logo_mask
    };
    return &k_logo;
}

size_t logo_render_plain(char *out, size_t outsz) {
    if (!out || outsz == 0) return 0;
    out[0] = '\0';
    size_t pos = 0;
    for (int r = 0; r < LOGO_ROWS; r++) {
        const char *line = k_logo_lines[r];
        size_t len = strlen(line);
        size_t need = len + (r + 1 < LOGO_ROWS ? 1u : 0u);
        if (pos + need + 1 > outsz) {
            out[0] = '\0';
            return 0;
        }
        memcpy(out + pos, line, len);
        pos += len;
        if (r + 1 < LOGO_ROWS) out[pos++] = '\n';
    }
    out[pos] = '\0';
    return pos;
}

const char *logo_tagline(i18n_lang_t lang) {
    if (lang == I18N_LANG_EN) {
        return "Lightweight host monitor \xC2\xB7 history \xC2\xB7 daily health report";
    }
    return "\xE8\xBD\xBB\xE9\x87\x8F\xE5\x8D\x95\xE6\x9C\xBA\xE7\xBB\x88\xE7\xAB\xAF\xE7\x9B\x91\xE6\x8E\xA7"
           " \xC2\xB7 \xE5\x8E\x86\xE5\x8F\xB2\xE5\x9B\x9E\xE7\x9C\x8B \xC2\xB7 \xE6\xAF\x8F\xE6\x97\xA5\xE4\xBD\x93\xE6\xA3\x80";
}

void logo_count_cells(const logo_t *logo, int *main_cells, int *shadow_cells,
                      int *space_cells) {
    int m = 0, s = 0, sp = 0;
    if (logo) {
        for (int r = 0; r < logo->rows; r++) {
            const char *mask = logo->mask[r];
            for (const char *p = mask; p && *p; p++) {
                if (*p == 'M') m++;
                else if (*p == 'S') s++;
                else sp++;
            }
        }
    }
    if (main_cells) *main_cells = m;
    if (shadow_cells) *shadow_cells = s;
    if (space_cells) *space_cells = sp;
}
