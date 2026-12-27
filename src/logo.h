#ifndef MTRTOOL_LOGO_H
#define MTRTOOL_LOGO_H

#include <stddef.h>

#include "i18n.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ANSI Shadow style "mtrtool" logo (static, no runtime figlet dependency).
 * The logo has two visual layers:
 *   - main mass (U+2588 FULL BLOCK) rendered in the accent green;
 *   - box-drawing edges (U+2557/U+2554/U+255A/U+255D/U+2551/U+2550) rendered
 *     as the dark-gray shadow/highlight.
 * All glyphs are single-width characters so columns align in UTF-8 terminals.
 */

#define LOGO_ROWS 6
#define LOGO_WIDTH 69
#define LOGO_MAX_LINE 128

#define LOGO_CELL_NONE 0
#define LOGO_CELL_MAIN 1
#define LOGO_CELL_SHADOW 2

typedef struct {
    int rows;
    int width;
    const char *const *lines;
    const char *const *mask; /* one char per display cell: M/S/' ' */
} logo_t;

/* Return the static logo definition (never NULL). */
const logo_t *logo_get(void);

/* Plain-text rendering: rows separated by '\n' with no trailing newline.
 * Returns the number of bytes written (excluding NUL), or 0 on error. */
size_t logo_render_plain(char *out, size_t outsz);

/* Localized one-line tagline shown below the splash/help logo. */
const char *logo_tagline(i18n_lang_t lang);

/* Count main/shadow/space cells in the logo mask for tests and layout. */
void logo_count_cells(const logo_t *logo, int *main_cells, int *shadow_cells,
                      int *space_cells);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_LOGO_H */
