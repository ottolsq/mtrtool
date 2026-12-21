#include "util.h"

#include <ctype.h>
#include <langinfo.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "common.h"

const char *mtrtool_status_str(mtrtool_status_t status) {
    switch (status) {
    case MTRTOOL_OK:
        return "ok";
    case MTRTOOL_ERR_INVALID_ARG:
        return "invalid argument";
    case MTRTOOL_ERR_IO:
        return "I/O error";
    case MTRTOOL_ERR_PARSE:
        return "parse error";
    case MTRTOOL_ERR_NOMEM:
        return "out of memory";
    case MTRTOOL_ERR_NO_TTY:
        return "interactive terminal required";
    case MTRTOOL_ERR_LOCALE:
        return "UTF-8 locale required";
    case MTRTOOL_ERR_TERM:
        return "terminal type unavailable";
    case MTRTOOL_ERR_BUFFER:
        return "output buffer too small";
    case MTRTOOL_ERR_BUSY:
        return "resource busy";
    }
    return "unknown error";
}

/*
 * Decode one UTF-8 code point, rejecting overlong encodings, surrogates and
 * values above U+10FFFF. Returns 1 and sets cp and used on success, 0 on error.
 */
static int decode_utf8(const unsigned char *s, size_t len,
                       uint32_t *cp, size_t *used) {
    if (len == 0) return 0;
    unsigned char b0 = s[0];
    if (b0 < 0x80) {
        *cp = b0;
        *used = 1;
        return 1;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (len < 2 || (s[1] & 0xC0) != 0x80) return 0;
        *cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *used = 2;
        return 1;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (len < 3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if (b0 == 0xE0 && s[1] < 0xA0) return 0;
        if (b0 == 0xED && s[1] >= 0xA0) return 0;
        *cp = ((uint32_t)(b0 & 0x0F) << 12) |
              ((uint32_t)(s[1] & 0x3F) << 6) |
              (uint32_t)(s[2] & 0x3F);
        *used = 3;
        return 1;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (len < 4 || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            return 0;
        }
        if (b0 == 0xF0 && s[1] < 0x90) return 0;
        if (b0 == 0xF4 && s[1] >= 0x90) return 0;
        *cp = ((uint32_t)(b0 & 0x07) << 18) |
              ((uint32_t)(s[1] & 0x3F) << 12) |
              ((uint32_t)(s[2] & 0x3F) << 6) |
              (uint32_t)(s[3] & 0x3F);
        *used = 4;
        return 1;
    }
    return 0;
}

size_t utf8_display_width_n(const char *s, size_t n) {
    if (!s || n == 0) return 0;
    const unsigned char *p = (const unsigned char *)s;
    size_t remaining = n;
    size_t width = 0;
    while (remaining > 0 && p[0] != '\0') {
        uint32_t cp = 0;
        size_t used = 0;
        if (decode_utf8(p, remaining, &cp, &used)) {
            int w = wcwidth((wchar_t)cp);
            if (w > 0) {
                width += (size_t)w;
            } else if (w < 0) {
                /* Unprintable/control code point: count as one cell. */
                width += 1;
            }
            /* w == 0: combining/zero-width character. */
            p += used;
            remaining -= used;
        } else {
            /* Invalid byte: replacement cell, advance one byte safely. */
            width += 1;
            p += 1;
            remaining -= 1;
        }
    }
    return width;
}

size_t utf8_display_width(const char *s) {
    if (!s) return 0;
    return utf8_display_width_n(s, strlen(s));
}

size_t utf8_truncate_to_width(const char *src, size_t max_cols,
                              char *out, size_t outsz) {
    if (!out || outsz == 0) return 0;
    out[0] = '\0';
    if (!src) return 0;
    const unsigned char *p = (const unsigned char *)src;
    size_t remaining = strlen(src);
    size_t width = 0;
    size_t written = 0;
    while (remaining > 0 && p[0] != '\0') {
        uint32_t cp = 0;
        size_t used = 0;
        size_t char_width = 1;
        if (decode_utf8(p, remaining, &cp, &used)) {
            int w = wcwidth((wchar_t)cp);
            if (w > 0) {
                char_width = (size_t)w;
            } else if (w < 0) {
                char_width = 1;
            } else {
                char_width = 0;
            }
        } else {
            used = 1;
            char_width = 1;
        }
        if (width + char_width > max_cols) break;
        if (written + used + 1 > outsz) break;
        memcpy(out + written, p, used);
        written += used;
        width += char_width;
        p += used;
        remaining -= used;
    }
    out[written] = '\0';
    return written;
}

static void format_scaled(double value, char *out, size_t outsz,
                          const char *suffix) {
    if (!out || outsz == 0) return;
    if (!isfinite(value)) {
        snprintf(out, outsz, "--");
        return;
    }
    static const char *const k_units[] = {"B", "KB", "MB", "GB", "TB"};
    const size_t unit_count = sizeof(k_units) / sizeof(k_units[0]);
    int negative = value < 0.0;
    double v = negative ? -value : value;
    size_t unit = 0;
    while (v >= 1024.0 && unit + 1 < unit_count) {
        v /= 1024.0;
        unit++;
    }
    if (unit == 0) {
        snprintf(out, outsz, "%s%.0f %s%s", negative ? "-" : "", v,
                 k_units[unit], suffix);
    } else {
        snprintf(out, outsz, "%s%.1f %s%s", negative ? "-" : "", v,
                 k_units[unit], suffix);
    }
}

void format_bytes(double bytes, char *out, size_t outsz) {
    format_scaled(bytes, out, outsz, "");
}

void format_rate(double bytes_per_second, char *out, size_t outsz) {
    format_scaled(bytes_per_second, out, outsz, "/s");
}

void format_ms(double ms, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    if (!isfinite(ms)) {
        snprintf(out, outsz, "--");
        return;
    }
    snprintf(out, outsz, "%.2f ms", ms);
}

static int codeset_is_utf8(const char *codeset) {
    if (!codeset) return 0;
    char compact[16];
    size_t n = 0;
    for (const char *p = codeset; *p && n + 1 < sizeof(compact); p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '-' || c == '_' || c == ' ') continue;
        compact[n++] = (char)tolower(c);
    }
    compact[n] = '\0';
    return strcmp(compact, "utf8") == 0;
}

int util_locale_is_utf8(void) {
    return codeset_is_utf8(nl_langinfo(CODESET));
}

int util_locale_ensure_utf8_candidates(const char *const *candidates,
                                       size_t count) {
    if (!util_locale_is_utf8()) {
        (void)setlocale(LC_CTYPE, "");
    }
    if (util_locale_is_utf8()) return 0;
    if (!candidates) return -1;
    for (size_t i = 0; i < count; i++) {
        if (!candidates[i] || candidates[i][0] == '\0') continue;
        if (setlocale(LC_CTYPE, candidates[i]) != NULL &&
            util_locale_is_utf8()) {
            return 0;
        }
    }
    return util_locale_is_utf8() ? 0 : -1;
}

int util_locale_ensure_utf8(void) {
    static const char *const k_candidates[] = {
        "C.UTF-8", "C.utf8", "en_US.UTF-8", "en_US.utf8"
    };
    return util_locale_ensure_utf8_candidates(
        k_candidates, sizeof(k_candidates) / sizeof(k_candidates[0]));
}
