#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "util.h"
#include "storage_internal.h"

/* ---------------- event log ---------------- */

static int valid_event_level(const char *level) {
    return level && (strcmp(level, "info") == 0 || strcmp(level, "warn") == 0 ||
                     strcmp(level, "error") == 0);
}

int storage_event_append(const char *storage_dir, int64_t ts, const char *type,
                         const char *level, const char *message,
                         const storage_event_extra_t *extra) {
    if (!storage_dir || !type || type[0] == '\0' || ts < 0) {
        return STORAGE_ERR_INVALID;
    }
#ifdef MTRTOOL_TEST_HOOKS
    if (util_test_env("MTRTOOL_TEST_EVENT_APPEND_FAIL")) {
        return STORAGE_ERR_IO;
    }
#endif
    const char *use_level = valid_event_level(level) ? level : "info";
    char iso[64];
    util_format_local_iso8601(ts, iso, sizeof(iso));
    storage_dbuf_t b;
    storage_dbuf_init(&b);
    storage_dbuf_appendf(&b, "{\"ts\":%lld,\"time\":\"", (long long)ts);
    storage_dbuf_json_escape(&b, iso);
    storage_dbuf_puts(&b, "\",\"type\":\"");
    storage_dbuf_json_escape_display(&b, type);
    storage_dbuf_puts(&b, "\",\"level\":\"");
    storage_dbuf_json_escape_display(&b, use_level);
    storage_dbuf_puts(&b, "\",\"message\":\"");
    storage_dbuf_json_escape_display(&b, message ? message : "");
    storage_dbuf_putc(&b, '"');
    if (extra) {
        if (extra->rule) {
            storage_dbuf_puts(&b, ",\"rule\":\"");
            storage_dbuf_json_escape_display(&b, extra->rule);
            storage_dbuf_putc(&b, '"');
        }
        if (extra->alert_level) {
            storage_dbuf_puts(&b, ",\"alert_level\":\"");
            storage_dbuf_json_escape_display(&b, extra->alert_level);
            storage_dbuf_putc(&b, '"');
        }
        if (extra->has_value) {
            if (isfinite(extra->value)) {
                storage_dbuf_puts(&b, ",\"value\":");
                storage_dbuf_append_double_c(&b, "%.6g", extra->value);
            } else {
                storage_dbuf_puts(&b, ",\"value\":null");
            }
        }
        if (extra->has_threshold) {
            if (isfinite(extra->threshold)) {
                storage_dbuf_puts(&b, ",\"threshold\":");
                storage_dbuf_append_double_c(&b, "%.6g", extra->threshold);
            } else {
                storage_dbuf_puts(&b, ",\"threshold\":null");
            }
        }
        if (extra->has_duration) {
            if (isfinite(extra->duration_seconds)) {
                storage_dbuf_puts(&b, ",\"duration_seconds\":");
                storage_dbuf_append_double_c(&b, "%.3f", extra->duration_seconds);
            } else {
                storage_dbuf_puts(&b, ",\"duration_seconds\":null");
            }
        }
        if (extra->has_gap_seconds && isfinite(extra->gap_seconds)) {
            storage_dbuf_puts(&b, ",\"gap_seconds\":");
            storage_dbuf_append_double_c(&b, "%.3f", extra->gap_seconds);
        }
        if (extra->has_delta_seconds && isfinite(extra->delta_seconds)) {
            storage_dbuf_puts(&b, ",\"delta_seconds\":");
            storage_dbuf_append_double_c(&b, "%.3f", extra->delta_seconds);
        }
        if (extra->has_reason) {
            storage_dbuf_puts(&b, ",\"reason\":\"");
            storage_dbuf_json_escape_display(&b, extra->reason ? extra->reason : "");
            storage_dbuf_putc(&b, '"');
        }
        if (extra->has_report_date) {
            storage_dbuf_puts(&b, ",\"report_date\":\"");
            storage_dbuf_json_escape_display(&b,
                                     extra->report_date ? extra->report_date
                                                        : "");
            storage_dbuf_putc(&b, '"');
        }
        if (extra->has_counts) {
            storage_dbuf_appendf(&b,
                         ",\"history_removed\":%zu,\"events_removed\":%zu,"
                         "\"reports_removed\":%zu,\"meta_removed\":%zu",
                         extra->history_removed, extra->events_removed,
                         extra->reports_removed, extra->meta_removed);
        }
    }
    storage_dbuf_puts(&b, "}\n");
    if (b.oom) {
        storage_dbuf_free(&b);
        return STORAGE_ERR_NOMEM;
    }
    char date[STORAGE_DATE_LEN];
    util_format_local_date(ts, date);
    char filename[128];
    snprintf(filename, sizeof(filename), "events-%s.log", date);
    int efd = storage_open_subdir_checked(storage_dir, "events", 1);
    if (efd < 0) {
        storage_dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    storage_append_test_dir_barrier();
    int fd = storage_open_regular_at(efd, filename, O_RDWR | O_CREAT);
    if (fd < 0) {
        close(efd);
        storage_dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    /* Keep the validated events dirfd only through openat; the opened regular
       file fd is then used for flock, tail repair and append. */
    close(efd);
    int lock_rc = 0;
    int lock_errno = 0;
    if (util_test_env("MTRTOOL_TEST_EVENT_FLOCK_FAIL")) {
        errno = EIO;
        lock_rc = -1;
        lock_errno = EIO;
    } else {
        lock_rc = storage_flock_ex_bounded(fd, STORAGE_APPEND_LOCK_WAIT_MS);
        lock_errno = errno;
    }
    if (lock_rc != 0) {
        /* Never inspect/repair/append the event log without holding the
           writer lock. */
        close(fd);
        storage_dbuf_free(&b);
        return (lock_errno == ETIMEDOUT || lock_errno == EINTR)
                   ? STORAGE_ERR_LOCKED
                   : STORAGE_ERR_IO;
    }
    struct stat est;
    if (fstat(fd, &est) != 0 || !S_ISREG(est.st_mode)) {
        close(fd);
        storage_dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    /* Serialized append: if a prior interrupted/disk-full write left a
       partial line without a trailing newline, truncate back to the last
       complete line boundary so the new event starts a valid JSONL line. */
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) {
        rc = STORAGE_ERR_IO;
    } else if (end > 0) {
        char last = '\n';
        if (lseek(fd, end - 1, SEEK_SET) < 0 ||
            read(fd, &last, 1) != 1) {
            rc = STORAGE_ERR_IO;
        } else if (last != '\n') {
            off_t keep = 0;
            int found = 0;
            char chunk[4096];
            off_t pos = end;
            while (pos > 0 && !found) {
                size_t want = pos > (off_t)sizeof(chunk)
                                  ? sizeof(chunk)
                                  : (size_t)pos;
                pos -= (off_t)want;
                if (lseek(fd, pos, SEEK_SET) < 0 ||
                    read(fd, chunk, want) != (ssize_t)want) {
                    rc = STORAGE_ERR_IO;
                    break;
                }
                for (ssize_t i = (ssize_t)want - 1; i >= 0; i--) {
                    if (chunk[i] == '\n') {
                        keep = pos + i + 1;
                        found = 1;
                        break;
                    }
                }
            }
            if (rc == STORAGE_OK && ftruncate(fd, keep) != 0) {
                rc = STORAGE_ERR_IO;
            }
        }
    }
    if (rc == STORAGE_OK && lseek(fd, 0, SEEK_END) < 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc == STORAGE_OK &&
        storage_write_all_fd(fd, (const uint8_t *)b.buf, b.len) != 0) {
        rc = STORAGE_ERR_IO;
    }
#ifdef MTRTOOL_TEST_HOOKS
    if (rc == STORAGE_OK) {
        long ms = 0;
        const char *dms = util_test_env("MTRTOOL_TEST_EVENT_FSYNC_DELAY_MS");
        if (dms && *dms) {
            ms = strtol(dms, NULL, 10);
        } else {
            const char *f =
                util_test_env("MTRTOOL_TEST_EVENT_FSYNC_DELAY_FILE");
            if (f && *f) {
                int dfd = open(f, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
                if (dfd >= 0) {
                    char dbuf[32];
                    ssize_t dn = read(dfd, dbuf, sizeof(dbuf) - 1);
                    close(dfd);
                    if (dn > 0) {
                        dbuf[dn] = '\0';
                        ms = strtol(dbuf, NULL, 10);
                    }
                }
            }
        }
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
#endif
    if (rc == STORAGE_OK && fsync(fd) != 0) {
        rc = STORAGE_ERR_IO;
    }
    (void)flock(fd, LOCK_UN);
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    storage_dbuf_free(&b);
    return rc;
}

/* Strict validation that a complete event line is one JSON object (leading
 * and trailing JSON whitespace allowed, any other trailing bytes rejected).
 * Strings must be valid UTF-8 with valid JSON escapes/surrogate pairs; raw
 * control bytes are rejected; nesting depth is bounded. */
static void event_json_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    *pp = p;
}

static int event_json_utf8_advance(const unsigned char *s, size_t *adv) {
    unsigned char c = s[0];
    if (c < 0x80) {
        *adv = 1;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        if (s[1] < 0x80 || s[1] > 0xBF) return 0;
        *adv = 2;
        return 1;
    }
    if (c == 0xE0) {
        if (s[1] < 0xA0 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
        if (s[1] < 0x80 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xED) {
        if (s[1] < 0x80 || s[1] > 0x9F || s[2] < 0x80 || s[2] > 0xBF) {
            return 0;
        }
        *adv = 3;
        return 1;
    }
    if (c == 0xF0) {
        if (s[1] < 0x90 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF ||
            s[3] < 0x80 || s[3] > 0xBF) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c >= 0xF1 && c <= 0xF3) {
        if (s[1] < 0x80 || s[1] > 0xBF || s[2] < 0x80 || s[2] > 0xBF ||
            s[3] < 0x80 || s[3] > 0xBF) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    if (c == 0xF4) {
        if (s[1] < 0x80 || s[1] > 0x8F || s[2] < 0x80 || s[2] > 0xBF ||
            s[3] < 0x80 || s[3] > 0xBF) {
            return 0;
        }
        *adv = 4;
        return 1;
    }
    return 0;
}

static int event_json_hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        unsigned d;
        if (c >= '0' && c <= '9') {
            d = (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (unsigned)(c - 'A' + 10);
        } else {
            return 0;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 1;
}

static int event_json_parse_string(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    for (;;) {
        unsigned char c = (unsigned char)*p;
        if (c == '\0' || c < 0x20) return 0;
        if (c == '"') {
            *pp = p + 1;
            return 1;
        }
        if (c == '\\') {
            p++;
            char esc = *p;
            if (!esc) return 0;
            if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' ||
                esc == 'f' || esc == 'n' || esc == 'r' || esc == 't') {
                p++;
                continue;
            }
            if (esc != 'u') return 0;
            unsigned cp = 0;
            if (!event_json_hex4(p + 1, &cp)) return 0;
            p += 5;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (p[0] != '\\' || p[1] != 'u') return 0;
                unsigned lo = 0;
                if (!event_json_hex4(p + 2, &lo) || lo < 0xDC00 ||
                    lo > 0xDFFF) {
                    return 0;
                }
                p += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                return 0;
            }
            continue;
        }
        if (c >= 0x80) {
            size_t adv = 0;
            if (!event_json_utf8_advance((const unsigned char *)p, &adv)) {
                return 0;
            }
            p += adv;
            continue;
        }
        p++;
    }
}

static int event_json_parse_number(const char **pp) {
    const char *p = *pp;
    if (*p == '-') p++;
    if (*p == '0') {
        p++;
        if (*p >= '0' && *p <= '9') return 0;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return 0;
    }
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    *pp = p;
    return 1;
}

static int event_json_skip_value(const char **pp, int depth) {
    if (depth > 32) return 0;
    event_json_skip_ws(pp);
    const char *p = *pp;
    if (*p == '"') return event_json_parse_string(pp);
    if (*p == '{') {
        p++;
        *pp = p;
        event_json_skip_ws(pp);
        if (**pp == '}') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            event_json_skip_ws(pp);
            if (!event_json_parse_string(pp)) return 0;
            event_json_skip_ws(pp);
            if (**pp != ':') return 0;
            (*pp)++;
            if (!event_json_skip_value(pp, depth + 1)) return 0;
            event_json_skip_ws(pp);
            if (**pp == ',') {
                (*pp)++;
                continue;
            }
            if (**pp == '}') {
                (*pp)++;
                return 1;
            }
            return 0;
        }
    }
    if (*p == '[') {
        p++;
        *pp = p;
        event_json_skip_ws(pp);
        if (**pp == ']') {
            (*pp)++;
            return 1;
        }
        for (;;) {
            if (!event_json_skip_value(pp, depth + 1)) return 0;
            event_json_skip_ws(pp);
            if (**pp == ',') {
                (*pp)++;
                continue;
            }
            if (**pp == ']') {
                (*pp)++;
                return 1;
            }
            return 0;
        }
    }
    if (strncmp(p, "true", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (strncmp(p, "false", 5) == 0) {
        *pp = p + 5;
        return 1;
    }
    if (strncmp(p, "null", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        return event_json_parse_number(pp);
    }
    return 0;
}

static int event_json_object_valid(const char *line) {
    const char *p = line;
    event_json_skip_ws(&p);
    if (*p != '{') return 0;
    if (!event_json_skip_value(&p, 0)) return 0;
    event_json_skip_ws(&p);
    return *p == '\0';
}

static int storage_read_event_lines_root(int rootfd_in,
                                         const char *storage_dir,
                                         int64_t start, int64_t end,
                                         storage_event_line_cb_t cb,
                                         void *user,
                                         storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    int efd = -1;
    if (rootfd_in >= 0) {
        efd = openat(rootfd_in, "events",
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (efd < 0) {
            return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
        }
    } else {
        if (!storage_dir) return STORAGE_ERR_INVALID;
        efd = storage_open_subdir_checked(storage_dir, "events", 0);
        if (efd < 0) {
            return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
        }
    }
    char start_date[STORAGE_DATE_LEN], end_date[STORAGE_DATE_LEN];
    int64_t days = storage_date_range_for(start, end, start_date, end_date);
    if (days <= 0) {
        close(efd);
        return STORAGE_ERR_INVALID;
    }
    char date[STORAGE_DATE_LEN];
    memcpy(date, start_date, sizeof(date));
    int scan_incomplete = 0;
    for (int64_t i = 0; i < days; i++) {
        char filename[128];
        snprintf(filename, sizeof(filename), "events-%s.log", date);
        int fd = storage_open_regular_at(efd, filename, O_RDONLY);
        if (fd < 0) {
            if (errno == ENOENT) {
                if (stats) stats->files_missing++;
            } else {
                /* Keep scanning later dates: an unreadable old log must not
                   hide newer delivery evidence. */
                scan_incomplete = 1;
                if (stats) stats->files_unreadable++;
            }
        } else {
            FILE *fp = fdopen(fd, "rb");
            if (!fp) {
                close(fd);
                scan_incomplete = 1;
                if (stats) stats->files_unreadable++;
            } else {
                if (stats) stats->files_opened++;
                char line[STORAGE_LINE_MAX + 1];
                for (;;) {
                    size_t nread = 0;
                    int too_long = 0, had_nl = 0;
                    int rr = util_read_line_bounded(
                        fp, line, sizeof(line), STORAGE_LINE_MAX, &nread,
                        &too_long, &had_nl);
                    if (rr <= 0) break;
                    /* A trailing fragment without a newline is an
                       interrupted write, not a complete event record. */
                    if (!had_nl) break;
                    /* Reject overlong event lines as a whole (never parse a
                       truncated prefix) and skip embedded-NUL lines. */
                    if (too_long || nread > STORAGE_LINE_MAX) {
                        if (stats) stats->lines_rejected++;
                        continue;
                    }
                    /* Validate the full bounded line buffer before passing a C
                       string to callbacks: embedded NUL bytes could truncate
                       a binary/corrupt line into an apparently valid JSON
                       prefix (e.g. object + NUL + garbage). */
                    if (memchr(line, '\0', nread) != NULL) {
                        if (stats) stats->lines_rejected++;
                        continue;
                    }
                    while (nread > 0 &&
                           (line[nread - 1] == '\n' ||
                            line[nread - 1] == '\r')) {
                        line[--nread] = '\0';
                    }
                    if (nread == 0) continue;
                    /* Count only lines that are one complete valid JSON
                       object (trailing whitespace allowed); malformed lines
                       with garbage suffixes must not pollute event counts. */
                    if (!event_json_object_valid(line)) {
                        if (stats) stats->lines_rejected++;
                        continue;
                    }
                    if (stats) stats->records_read++;
                    int crc = cb(line, user);
                    if (crc != 0) {
                        fclose(fp);
                        close(efd);
                        return crc;
                    }
                }
                if (ferror(fp)) {
                    scan_incomplete = 1;
                    if (stats) stats->files_unreadable++;
                }
                fclose(fp);
            }
        }
        if (i + 1 < days) {
            char next[STORAGE_DATE_LEN];
            if (util_date_add_days(date, 1, next) != 0) {
                close(efd);
                return STORAGE_ERR_INVALID;
            }
            memcpy(date, next, sizeof(date));
        }
    }
    close(efd);
    return scan_incomplete ? STORAGE_ERR_IO : STORAGE_OK;
}

int storage_read_event_lines_at(int rootfd, const char *storage_dir,
                                int64_t start, int64_t end,
                                storage_event_line_cb_t cb, void *user,
                                storage_read_stats_t *stats) {
    if (rootfd < 0) return STORAGE_ERR_INVALID;
    return storage_read_event_lines_root(rootfd, storage_dir, start, end, cb,
                                         user, stats);
}

int storage_read_event_lines(const char *storage_dir, int64_t start,
                             int64_t end, storage_event_line_cb_t cb,
                             void *user, storage_read_stats_t *stats) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    return storage_read_event_lines_root(-1, storage_dir, start, end, cb,
                                         user, stats);
}

/* ---------------- state file ---------------- */

void storage_state_init(storage_state_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

/* State dates are persisted as YYYY-MM-DD; invalid/corrupt values must be
 * ignored (treated as unsent) so receipt/event reconciliation can recover. */
static int state_dash_date_valid(const char *s) {
    if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') return 0;
    char d8[9];
    d8[0] = s[0]; d8[1] = s[1]; d8[2] = s[2]; d8[3] = s[3];
    d8[4] = s[5]; d8[5] = s[6]; d8[6] = s[8]; d8[7] = s[9];
    d8[8] = '\0';
    return util_date_valid(d8);
}

static int storage_state_load_fd(int rootfd, storage_state_t *st) {
    if (rootfd < 0 || !st) return STORAGE_ERR_INVALID;
    storage_state_init(st);
    int fd = storage_open_regular_at(rootfd, "state", O_RDONLY);
    int saved = errno;
    if (fd < 0) return saved == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    /* Test-only slow-state injection (and optional barrier marker). */
    {
        const char *dms = util_test_env("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        const char *bdir = util_test_env("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        long ms = dms && *dms ? strtol(dms, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 30000) ms = 30000;
        if (bdir && *bdir) {
            char ready[STORAGE_PATH_MAX];
            int rn = snprintf(ready, sizeof(ready), "%s/started", bdir);
            if (rn > 0 && (size_t)rn < sizeof(ready)) {
                int bfd = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                               0600);
                if (bfd >= 0) close(bfd);
            }
        }
        if (ms > 0) usleep((useconds_t)ms * 1000u);
    }
    char line[STORAGE_STATE_LINE_MAX + 1];
    int rc = STORAGE_OK;
    for (;;) {
        size_t nread = 0;
        int rr = util_read_line_clean(fp, line, sizeof(line),
                                      STORAGE_STATE_LINE_MAX, &nread);
        if (rr <= 0) break;
        if (rr == 2) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if (strcmp(key, "last_report_date") == 0) {
            if (val[0] == '\0' || state_dash_date_valid(val)) {
                storage_copy_field(st->last_report_date,
                           sizeof(st->last_report_date), val);
            }
        } else if (strcmp(key, "pending_report_date") == 0) {
            if (val[0] == '\0' || state_dash_date_valid(val)) {
                storage_copy_field(st->pending_report_date,
                           sizeof(st->pending_report_date), val);
            }
        } else if (strcmp(key, "report_fail_count") == 0) {
            errno = 0;
            char *end = NULL;
            long v = strtol(val, &end, 10);
            if (errno == 0 && end != val && *end == '\0' && v >= 0 &&
                v <= 1000000) {
                st->report_fail_count = (int)v;
            }
        } else if (strcmp(key, "report_last_attempt_epoch") == 0) {
            errno = 0;
            char *end = NULL;
            long long v = strtoll(val, &end, 10);
            if (errno == 0 && end != val && *end == '\0' && v >= 0) {
                st->report_last_attempt_epoch = (int64_t)v;
            }
        }
    }
    if (ferror(fp)) rc = STORAGE_ERR_IO;
    fclose(fp);
    return rc;
}

int storage_state_load(const char *storage_dir, storage_state_t *st) {
    if (!storage_dir || !st) return STORAGE_ERR_INVALID;
    storage_state_init(st);
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = storage_state_load_fd(rootfd, st);
    close(rootfd);
    return rc;
}

int storage_state_load_at(int rootfd, storage_state_t *st) {
    return storage_state_load_fd(rootfd, st);
}

static int storage_state_save_fd(int rootfd, const storage_state_t *st) {
    if (rootfd < 0 || !st) return STORAGE_ERR_INVALID;
    storage_dbuf_t b;
    storage_dbuf_init(&b);
    storage_dbuf_appendf(&b, "last_report_date=%s\n", st->last_report_date);
    storage_dbuf_appendf(&b, "pending_report_date=%s\n", st->pending_report_date);
    storage_dbuf_appendf(&b, "report_fail_count=%d\n", st->report_fail_count);
    storage_dbuf_appendf(&b, "report_last_attempt_epoch=%lld\n",
                 (long long)st->report_last_attempt_epoch);
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = storage_write_atomic_text_at(rootfd, "state", b.buf ? b.buf : "", b.len);
    }
    storage_dbuf_free(&b);
    return rc;
}

int storage_state_save_at(int rootfd, const storage_state_t *st) {
    return storage_state_save_fd(rootfd, st);
}

int storage_state_save(const char *storage_dir, const storage_state_t *st) {
    if (!storage_dir || !st) return STORAGE_ERR_INVALID;
    char errbuf[256];
    if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) != STORAGE_OK) {
        return STORAGE_ERR_IO;
    }
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return STORAGE_ERR_IO;
    int rc = storage_state_save_fd(rootfd, st);
    close(rootfd);
    return rc;
}
