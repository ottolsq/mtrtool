#ifndef MTRTOOL_UTIL_H
#define MTRTOOL_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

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

/* ---------------- wall-clock / local-date helpers (v0.4a) ---------------- */

/*
 * Test-only wall-clock injection: when MTRTOOL_TEST_NOW_EPOCH is set to a
 * non-negative integer epoch, util_test_now_env() returns 1 and writes it to
 * *out. Never set this variable in production; documented in README.
 */
int util_test_now_env(int64_t *out);

/* Current wall-clock epoch seconds (injected value when test env is set). */
int64_t util_now_epoch(void);

/* Local date as "YYYYMMDD" (9 bytes incl. NUL) for the epoch. */
void util_format_local_date(int64_t epoch, char out[9]);

/* Local "YYYY-MM-DD HH:MM:SS" and ISO-8601 with numeric UTC offset. */
void util_format_local_datetime(int64_t epoch, char *out, size_t outsz);
void util_format_local_iso8601(int64_t epoch, char *out, size_t outsz);

/* Local hour/minute/second for the epoch. Returns 0 on success. */
int util_local_hms(int64_t epoch, int *hour, int *minute, int *second);

/* Validate a "YYYYMMDD" local date (9 chars, valid calendar date). */
int util_date_valid(const char *date8);

/* Civil-date helpers (days since 1970-01-01, timezone-free). */
int64_t util_days_from_civil(int y, unsigned m, unsigned d);
void util_civil_from_days(int64_t z, int *y, int *m, int *d);

/* Add delta days to "YYYYMMDD"; returns 0 on success, -1 on invalid input. */
int util_date_add_days(const char *date8, int delta_days, char out[9]);

/*
 * Whole-day difference later - earlier between two "YYYYMMDD" local dates.
 * Returns 0 when equal; negative when later is before earlier (INT_MIN on
 * invalid input).
 */
int util_date_diff_days(const char *later8, const char *earlier8);

/*
 * Parse an integer epoch (non-negative decimal) or a local
 * "YYYY-MM-DD HH:MM:SS" / "YYYY-MM-DDTHH:MM:SS" timestamp. Returns 0 and sets
 * *out_epoch on success, -1 on invalid input.
 */
int util_parse_epoch_or_iso(const char *s, int64_t *out_epoch);

/*
 * Format one double with C numeric-locale rules (decimal point '.'), using
 * printf-style fmt containing exactly one floating conversion. Independent
 * of the process's current LC_NUMERIC; intended for machine-readable output
 * (JSONL, CSV, state/meta numbers). Returns the snprintf result.
 */
int util_format_double_c(char *out, size_t outsz, const char *fmt, double v);

/*
 * Parse a floating-point number using C numeric-locale rules (decimal point
 * '.'), independent of the process's current LC_NUMERIC. Behaves like
 * strtod() and stores the end pointer in *endptr when non-NULL.
 */
double util_parse_double_c(const char *s, char **endptr);

/* Convert a local civil time to epoch seconds via mktime(); returns -1 on
 * invalid fields. */
int64_t util_epoch_from_local(int y, int m, int d, int hh, int mm, int ss);

/*
 * Sanitize text derived from external/system names (mount paths, service and
 * device names, fstype, hostnames) for display and text outputs (TUI, report,
 * Feishu text, events, CSV). C0/C1 control characters (including ESC, newline,
 * tab, CR), DEL, Unicode bidi control characters (U+202A..U+202E,
 * U+2066..U+2069, U+200E/U+200F/U+061C), line/paragraph separators and invalid
 * UTF-8 cannot pass through raw: tab/newline/CR become spaces, other controls
 * and bidi marks become '?', invalid UTF-8 bytes become U+FFFD, and valid
 * printable UTF-8 (including wide CJK characters) is copied unchanged.
 * Always NUL-terminates when outsz > 0. Returns bytes written excluding NUL.
 * Never use the sanitized copy as an identity (storage/hash/path matching
 * must keep the original bytes).
 */
size_t util_sanitize_display(const char *src, char *out, size_t outsz);

/*
 * Return the environment value for a test-only hook variable, or NULL when
 * the binary was built without -DMTRTOOL_TEST_HOOKS (production builds ignore
 * MTRTOOL_TEST_*, MTRTOOL_CURL_PATH, MTRTOOL_NVIDIA_SMI_PATH,
 * MTRTOOL_MOUNT_PROBE_HELPER and all collector path overrides).
 */
const char *util_test_env(const char *name);

/*
 * Child-process helpers for fork/exec users:
 *  - util_child_arm_parent_death(parent_pid): set PR_SET_PDEATHSIG=SIGKILL and
 *    return 0 when getppid() still equals parent_pid (handles the race where
 *    the parent died before prctl); returns -1 otherwise.
 *  - util_close_fds_from(first): close every fd >= first (close_range when
 *    available, otherwise a bounded loop up to min(_SC_OPEN_MAX, 65536)).
 */
int util_child_arm_parent_death(pid_t parent_pid);
void util_close_fds_from(int first);

/*
 * Bounded line reader for config/JSONL/state/TSV files. Reads one line from
 * fp into buf (bufsz bytes), storing at most max_bytes bytes and draining the
 * remainder of an overlong line without retaining it in memory. Embedded NUL
 * bytes are preserved in buf and counted in *len. Returns 1 when a line (or
 * an unterminated final line) was read, 0 at clean EOF with no bytes, or -1
 * on a read error. *too_long is set when the physical line exceeded
 * max_bytes (bytes are still drained), and *had_newline when the line ended
 * with '\n'. buf is always NUL-terminated at buf[*len] (clamped to bufsz - 1).
 */
int util_read_line_bounded(FILE *fp, char *buf, size_t bufsz,
                           size_t max_bytes, size_t *len, int *too_long,
                           int *had_newline);

/*
 * Convenience wrapper for state/TSV readers: returns 1 with a non-empty,
 * valid line (trailing CR/LF trimmed) in buf and *len, 2 when the line must
 * skipped (overlong, embedded NUL or blank), 0 at clean EOF, or -1 on error.
 */
int util_read_line_clean(FILE *fp, char *buf, size_t bufsz,
                         size_t max_bytes, size_t *len);

/* Set FD_CLOEXEC on fd; returns 0 on success, -1 on fcntl error. */
int util_set_cloexec(int fd);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_UTIL_H */
