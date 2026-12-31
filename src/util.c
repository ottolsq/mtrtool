#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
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

/* ---------------- wall-clock / local-date helpers ---------------- */

int util_test_now_env(int64_t *out) {
    const char *v = util_test_env("MTRTOOL_TEST_NOW_EPOCH");
    if (!v || v[0] == '\0') return 0;
    errno = 0;
    char *end = NULL;
    long long parsed = strtoll(v, &end, 10);
    if (errno != 0 || end == v || *end != '\0' || parsed < 0) return 0;
    if (out) *out = (int64_t)parsed;
    return 1;
}

int64_t util_now_epoch(void) {
    int64_t injected = 0;
    if (util_test_now_env(&injected)) return injected;
    time_t t = time(NULL);
    return (int64_t)t;
}

void util_format_local_date(int64_t epoch, char out[9]) {
    if (!out) return;
    out[0] = '\0';
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return;
    if (tmv.tm_year < 0 || tmv.tm_year > 9999 - 1900) {
        snprintf(out, 9, "00000000");
        return;
    }
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%04d%02d%02d", tmv.tm_year + 1900,
             tmv.tm_mon + 1, tmv.tm_mday);
    memcpy(out, tmp, 9);
}

void util_format_local_datetime(int64_t epoch, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return;
    snprintf(out, outsz, "%04d-%02d-%02d %02d:%02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
             tmv.tm_min, tmv.tm_sec);
}

void util_format_local_iso8601(int64_t epoch, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return;
    long off = tmv.tm_gmtoff;
    char sign = off < 0 ? '-' : '+';
    long aoff = off < 0 ? -off : off;
    long oh = aoff / 3600;
    long om = (aoff % 3600) / 60;
    snprintf(out, outsz, "%04d-%02d-%02dT%02d:%02d:%02d%c%02ld:%02ld",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
             tmv.tm_min, tmv.tm_sec, sign, oh, om);
}

int util_local_hms(int64_t epoch, int *hour, int *minute, int *second) {
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return -1;
    if (hour) *hour = tmv.tm_hour;
    if (minute) *minute = tmv.tm_min;
    if (second) *second = tmv.tm_sec;
    return 0;
}

int64_t util_days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void util_civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned dd = doy - (153 * mp + 2) / 5 + 1;
    const unsigned mm = mp < 10 ? mp + 3 : mp - 9;
    if (y) *y = (int)(yy + (mm <= 2));
    if (m) *m = (int)mm;
    if (d) *d = (int)dd;
}

static int parse_date8(const char *s, int *y, int *m, int *d) {
    if (!s || strlen(s) != 8) return -1;
    for (int i = 0; i < 8; i++) {
        if (!isdigit((unsigned char)s[i])) return -1;
    }
    int yy = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 +
             (s[3] - '0');
    int mm = (s[4] - '0') * 10 + (s[5] - '0');
    int dd = (s[6] - '0') * 10 + (s[7] - '0');
    if (yy < 1970 || yy > 9999 || mm < 1 || mm > 12 || dd < 1 || dd > 31) {
        return -1;
    }
    /* Round-trip through the civil algorithm to reject impossible dates. */
    int64_t days = util_days_from_civil(yy, (unsigned)mm, (unsigned)dd);
    int ry = 0, rm = 0, rd = 0;
    util_civil_from_days(days, &ry, &rm, &rd);
    if (ry != yy || rm != mm || rd != dd) return -1;
    if (y) *y = yy;
    if (m) *m = mm;
    if (d) *d = dd;
    return 0;
}

int util_date_valid(const char *date8) {
    return parse_date8(date8, NULL, NULL, NULL) == 0;
}

int util_date_add_days(const char *date8, int delta_days, char out[9]) {
    int y = 0, m = 0, d = 0;
    if (parse_date8(date8, &y, &m, &d) != 0) return -1;
    int64_t days = util_days_from_civil(y, (unsigned)m, (unsigned)d);
    days += (int64_t)delta_days;
    int ry = 0, rm = 0, rd = 0;
    util_civil_from_days(days, &ry, &rm, &rd);
    if (ry < 1970 || ry > 9999) return -1;
    if (out) {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%04d%02d%02d", ry, rm, rd);
        memcpy(out, tmp, 9);
    }
    return 0;
}

int util_date_diff_days(const char *later8, const char *earlier8) {
    int ly = 0, lm = 0, ld = 0, ey = 0, em = 0, ed = 0;
    if (parse_date8(later8, &ly, &lm, &ld) != 0) return INT_MIN;
    if (parse_date8(earlier8, &ey, &em, &ed) != 0) return INT_MIN;
    int64_t ldays = util_days_from_civil(ly, (unsigned)lm, (unsigned)ld);
    int64_t edays = util_days_from_civil(ey, (unsigned)em, (unsigned)ed);
    int64_t diff = ldays - edays;
    if (diff > INT_MAX) return INT_MAX;
    if (diff < INT_MIN + 1) return INT_MIN + 1;
    return (int)diff;
}

int64_t util_epoch_from_local(int y, int m, int d, int hh, int mm, int ss) {
    if (y < 1970 || y > 9999 || m < 1 || m > 12 || d < 1 || d > 31 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) {
        return -1;
    }
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = hh;
    tmv.tm_min = mm;
    tmv.tm_sec = ss;
    tmv.tm_isdst = -1;
    time_t t = mktime(&tmv);
    if (t == (time_t)-1) return -1;
    /* Reject times that mktime normalized (e.g. Feb 30 -> Mar 2). */
    if (tmv.tm_year != y - 1900 || tmv.tm_mon != m - 1 ||
        tmv.tm_mday != d || tmv.tm_hour != hh || tmv.tm_min != mm ||
        tmv.tm_sec != ss) {
        return -1;
    }
    return (int64_t)t;
}

static int parse_fixed_digits(const char *p, int count, int *out) {
    int value = 0;
    for (int i = 0; i < count; i++) {
        if (!isdigit((unsigned char)p[i])) return -1;
        value = value * 10 + (p[i] - '0');
    }
    *out = value;
    return 0;
}

int util_parse_epoch_or_iso(const char *s, int64_t *out_epoch) {
    if (!s || s[0] == '\0' || !out_epoch) return -1;
    int all_digits = 1;
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) {
            all_digits = 0;
            break;
        }
    }
    if (all_digits) {
        errno = 0;
        char *end = NULL;
        unsigned long long v = strtoull(s, &end, 10);
        if (errno != 0 || end == s || *end != '\0' || v > (unsigned long long)INT64_MAX) {
            return -1;
        }
        *out_epoch = (int64_t)v;
        return 0;
    }
    if (strlen(s) != 19) return -1;
    if (s[4] != '-' || s[7] != '-' ||
        (s[10] != ' ' && s[10] != 'T') || s[13] != ':' || s[16] != ':') {
        return -1;
    }
    int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0;
    if (parse_fixed_digits(s, 4, &y) != 0 ||
        parse_fixed_digits(s + 5, 2, &mo) != 0 ||
        parse_fixed_digits(s + 8, 2, &d) != 0 ||
        parse_fixed_digits(s + 11, 2, &hh) != 0 ||
        parse_fixed_digits(s + 14, 2, &mi) != 0 ||
        parse_fixed_digits(s + 17, 2, &ss) != 0) {
        return -1;
    }
    int64_t epoch = util_epoch_from_local(y, mo, d, hh, mi, ss);
    if (epoch < 0) return -1;
    *out_epoch = epoch;
    return 0;
}

static locale_t c_numeric_locale(void) {
    static locale_t cached = (locale_t)0;
    static int initialized = 0;
    if (!initialized) {
        initialized = 1;
        cached = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    }
    return cached;
}

int util_format_double_c(char *out, size_t outsz, const char *fmt, double v) {
    if (!out || outsz == 0 || !fmt) return -1;
    out[0] = '\0';
    locale_t c_loc = c_numeric_locale();
    locale_t old = (locale_t)0;
    if (c_loc) old = uselocale(c_loc);
    int n = snprintf(out, outsz, fmt, v);
    if (c_loc && old) (void)uselocale(old);
    if (c_loc) {
        /* Defensive: if the C locale somehow still emitted a comma decimal
           separator, normalize the first separator to '.' for machine
           readability. */
        for (char *p = out; *p; p++) {
            if (*p == ',') {
                *p = '.';
                break;
            }
        }
    }
    return n;
}

double util_parse_double_c(const char *s, char **endptr) {
    locale_t c_loc = c_numeric_locale();
    locale_t old = (locale_t)0;
    if (c_loc) old = uselocale(c_loc);
    errno = 0;
    double v = strtod(s, endptr);
    int saved_errno = errno;
    if (c_loc && old) (void)uselocale(old);
    errno = saved_errno;
    return v;
}

/* ---------------- display sanitization / process helpers ---------------- */

static int util_cp_replace_with_space(uint32_t cp) {
    return cp == '\t' || cp == '\n' || cp == '\r';
}

static int util_cp_needs_replace(uint32_t cp) {
    if (cp < 0x20 || cp == 0x7f) return 1;
    if (cp >= 0x80 && cp <= 0x9f) return 1; /* C1 controls */
    if (cp >= 0x202a && cp <= 0x202e) return 1; /* bidi embeddings/override */
    if (cp >= 0x2066 && cp <= 0x2069) return 1; /* bidi isolates */
    if (cp == 0x200e || cp == 0x200f || cp == 0x061c) return 1;
    if (cp == 0x2028 || cp == 0x2029) return 1; /* line/paragraph sep */
    return 0;
}

size_t util_sanitize_display(const char *src, char *out, size_t outsz) {
    if (!out || outsz == 0) return 0;
    out[0] = '\0';
    if (!src) return 0;
    static const char k_replacement[] = "\xEF\xBF\xBD"; /* U+FFFD */
    const unsigned char *p = (const unsigned char *)src;
    size_t remaining = strlen(src);
    size_t written = 0;
    while (remaining > 0 && *p != '\0') {
        uint32_t cp = 0;
        size_t used = 0;
        int ok = decode_utf8(p, remaining, &cp, &used);
        if (!ok) {
            /* Invalid UTF-8 byte: visible replacement character. */
            size_t need = sizeof(k_replacement) - 1;
            if (written + need + 1 > outsz) break;
            memcpy(out + written, k_replacement, need);
            written += need;
            p++;
            remaining--;
            continue;
        }
        if (util_cp_needs_replace(cp)) {
            char repl = util_cp_replace_with_space(cp) ? ' ' : '?';
            if (written + 2 > outsz) break;
            out[written++] = repl;
        } else {
            if (written + used + 1 > outsz) break;
            memcpy(out + written, p, used);
            written += used;
        }
        p += used;
        remaining -= used;
    }
    out[written] = '\0';
    return written;
}

const char *util_test_env(const char *name) {
#ifdef MTRTOOL_TEST_HOOKS
    return name ? getenv(name) : NULL;
#else
    (void)name;
    return NULL;
#endif
}

int util_child_arm_parent_death(pid_t parent_pid) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (parent_pid > 0 && getppid() != parent_pid) return -1;
    return 0;
}

void util_close_fds_from(int first) {
    if (first < 0) first = 0;
#ifdef SYS_close_range
    if (syscall(SYS_close_range, (unsigned int)first, ~0u, 0u) == 0) {
        return;
    }
#endif
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
    for (int fd = first; fd < (int)max_fd; fd++) close(fd);
}

int util_read_line_bounded(FILE *fp, char *buf, size_t bufsz,
                           size_t max_bytes, size_t *len, int *too_long,
                           int *had_newline) {
    if (len) *len = 0;
    if (too_long) *too_long = 0;
    if (had_newline) *had_newline = 0;
    if (!fp || !buf || bufsz == 0) return -1;
    if (max_bytes > bufsz - 1) max_bytes = bufsz - 1;
    size_t n = 0;
    int over = 0;
    int saw_nl = 0;
    int c;
    while ((c = getc_unlocked(fp)) != EOF) {
        if (n < max_bytes) buf[n++] = (char)c;
        else over = 1;
        if (c == '\n') {
            saw_nl = 1;
            break;
        }
    }
    int read_error = ferror(fp);
    buf[n] = '\0';
    if (len) *len = n;
    if (too_long) *too_long = over;
    if (had_newline) *had_newline = saw_nl;
    if (read_error) return -1;
    return (n > 0 || over) ? 1 : 0;
}

int util_read_line_clean(FILE *fp, char *buf, size_t bufsz,
                         size_t max_bytes, size_t *len) {
    size_t n = 0;
    int too_long = 0, had_nl = 0;
    if (len) *len = 0;
    int r = util_read_line_bounded(fp, buf, bufsz, max_bytes, &n, &too_long,
                                   &had_nl);
    (void)had_nl;
    if (r <= 0) return r;
    if (too_long || memchr(buf, '\0', n) != NULL) return 2;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = '\0';
    }
    if (len) *len = n;
    return n == 0 ? 2 : 1;
}

int util_set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl < 0) return -1;
    if (fl & FD_CLOEXEC) return 0;
    return fcntl(fd, F_SETFD, fl | FD_CLOEXEC) == 0 ? 0 : -1;
}
