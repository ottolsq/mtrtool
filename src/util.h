#ifndef MTRTOOL_UTIL_H
#define MTRTOOL_UTIL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * UTF-8 display width and value formatting helpers.
 *
 * Call setlocale(LC_ALL, "") before computing display widths; wcwidth() is
 * locale-dependent (CJK characters are width 2 in UTF-8 locales).
 */

/* Display width in terminal cells. Invalid bytes count as width 1. */
size_t utf8_display_width(const char *s);

/* Display width of the first n bytes of s (does not read past s + n). */
size_t utf8_display_width_n(const char *s, size_t n);

/*
 * Copy at most max_cols terminal cells of src into out (UTF-8 boundaries are
 * preserved; the result is always NUL-terminated when outsz > 0). Returns the
 * number of bytes written excluding the NUL terminator.
 */
size_t utf8_truncate_to_width(const char *src, size_t max_cols,
                              char *out, size_t outsz);

/* Format a byte count using B / KB / MB / GB / TB (1024-based). */
void format_bytes(double bytes, char *out, size_t outsz);

/* Format a byte rate (bytes/second) using B/s / KB/s / MB/s / ... */
void format_rate(double bytes_per_second, char *out, size_t outsz);

/* Format a millisecond value as "12.50 ms". Non-finite values render "--". */
void format_ms(double ms, char *out, size_t outsz);

/*
 * Locale helpers for the TUI. util_locale_is_utf8() reports whether the
 * current LC_CTYPE codeset is UTF-8. util_locale_ensure_utf8() tries the
 * environment and then common UTF-8 locales (C.UTF-8, C.utf8, en_US.UTF-8,
 * en_US.utf8); returns 0 when a UTF-8 LC_CTYPE is active, -1 otherwise.
 * The candidates variant allows tests to exercise the rejection path.
 */
int util_locale_is_utf8(void);
int util_locale_ensure_utf8(void);
int util_locale_ensure_utf8_candidates(const char *const *candidates,
                                       size_t count);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UTIL_H */
