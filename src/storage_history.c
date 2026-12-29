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

int storage_append_host(const char *storage_dir,
                        const storage_host_record_t *rec) {
    if (!rec || rec->epoch < 0) return STORAGE_ERR_INVALID;
    char rel[128];
    if (storage_build_history_relname(STORAGE_KIND_HOST, NULL, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_HOST_RECORD_SIZE];
    storage_host_encode(rec, buf);
    return storage_append_record(storage_dir, rel, STORAGE_MAGIC_HOST,
                         STORAGE_HOST_RECORD_SIZE, buf);
}

int storage_append_disk(const char *storage_dir, const char *device,
                        const storage_disk_record_t *rec) {
    if (!rec || rec->epoch < 0 || !storage_valid_device_name(device)) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (storage_build_history_relname(STORAGE_KIND_DISK, device, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_DISK_RECORD_SIZE];
    storage_disk_encode(rec, buf);
    return storage_append_record(storage_dir, rel, STORAGE_MAGIC_DISK,
                         STORAGE_DISK_RECORD_SIZE, buf);
}

int storage_append_mount(const char *storage_dir, const char *hash_hex,
                         const storage_mount_record_t *rec) {
    char norm[STORAGE_HASH_HEX_SIZE];
    if (!rec || rec->epoch < 0 || storage_normalize_hash_hex(hash_hex, norm) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (storage_build_history_relname(STORAGE_KIND_MOUNT, norm, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_MOUNT_RECORD_SIZE];
    storage_mount_encode(rec, buf);
    return storage_append_record(storage_dir, rel, STORAGE_MAGIC_MOUNT,
                         STORAGE_MOUNT_RECORD_SIZE, buf);
}

int storage_append_service(const char *storage_dir, const char *hash_hex,
                           const storage_service_record_t *rec) {
    char norm[STORAGE_HASH_HEX_SIZE];
    if (!rec || rec->epoch < 0 || storage_normalize_hash_hex(hash_hex, norm) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (storage_build_history_relname(STORAGE_KIND_SERVICE, norm, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_SERVICE_RECORD_SIZE];
    storage_service_encode(rec, buf);
    return storage_append_record(storage_dir, rel, STORAGE_MAGIC_SERVICE,
                         STORAGE_SERVICE_RECORD_SIZE, buf);
}

/* ---------------- file validation / streaming reads ---------------- */

int storage_validate_file(const char *path, const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          size_t *out_file_size) {
    if (!path || !expected_magic) return STORAGE_ERR_INVALID;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return STORAGE_ERR_IO;
    struct stat st;
    if (storage_validate_regular_fd(fd) != 0 || fstat(fd, &st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if (out_file_size) *out_file_size = (size_t)st.st_size;
    if (st.st_size < STORAGE_HEADER_SIZE) {
        close(fd);
        return STORAGE_ERR_CORRUPT;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
    close(fd);
    if (r != (ssize_t)sizeof(hdr)) return STORAGE_ERR_IO;
    return storage_header_decode(hdr, expected_magic, expected_record_size,
                                 out_version, out_record_size, NULL);
}

void storage_read_stats_reset(storage_read_stats_t *stats) {
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
}

typedef int (*raw_record_cb_t)(const uint8_t *rec, void *user);

static int read_file_stream_at(int dirfd, const char *filename,
                               const char *magic, uint32_t rec_size,
                               int64_t start, int64_t end,
                               raw_record_cb_t cb, void *user,
                               storage_read_stats_t *stats) {
    int fd = storage_open_regular_at(dirfd, filename, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        /* Symlink/FIFO/non-regular entry: reject without blocking. */
        return STORAGE_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if ((size_t)st.st_size < STORAGE_HEADER_SIZE) {
        if (stats) stats->files_corrupt++;
        close(fd);
        return STORAGE_OK;
    }
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    int vrc = storage_header_decode(hdr, magic, rec_size, NULL, NULL, NULL);
    if (vrc != STORAGE_OK) {
        if (stats) stats->files_corrupt++;
        fclose(fp);
        return STORAGE_OK;
    }
    if (stats) stats->files_opened++;
    size_t remaining = (size_t)st.st_size - STORAGE_HEADER_SIZE;
    size_t count = remaining / rec_size;
    size_t tail = remaining % rec_size;
    if (stats) stats->trailing_partial_bytes += tail;
    uint8_t buf[STORAGE_HOST_RECORD_SIZE];
    for (size_t i = 0; i < count; i++) {
        size_t got = fread(buf, 1, rec_size, fp);
        if (got != rec_size) break; /* concurrent truncation/short file */
        if (stats) stats->records_read++;
        int64_t epoch = storage_get_i64_le(buf);
        if (epoch < start || epoch > end) continue;
        if (stats) stats->records_in_range++;
        int crc = cb ? cb(buf, user) : 0;
        if (crc != 0) {
            fclose(fp);
            return crc;
        }
    }
    if (ferror(fp)) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    fclose(fp);
    return STORAGE_OK;
}

static int validate_series_args(storage_kind_t kind, const char *series,
                                int64_t start, int64_t end) {
    if (kind != STORAGE_KIND_HOST && !series) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_DISK && !storage_valid_device_name(series)) {
        return STORAGE_ERR_INVALID;
    }
    if (kind == STORAGE_KIND_MOUNT || kind == STORAGE_KIND_SERVICE) {
        if (!storage_is_hash_hex(series)) return STORAGE_ERR_INVALID;
    }
    if (start < 0 || end < 0 || start > end) return STORAGE_ERR_INVALID;
    return STORAGE_OK;
}

static int read_series_range_at(int rootfd, storage_kind_t kind,
                                const char *series, int64_t start,
                                int64_t end, raw_record_cb_t cb, void *user,
                                storage_read_stats_t *stats) {
    int vrc = validate_series_args(kind, series, start, end);
    if (vrc != STORAGE_OK) return vrc;
    if (rootfd < 0) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    const char *use_series = series;
    if (kind == STORAGE_KIND_MOUNT || kind == STORAGE_KIND_SERVICE) {
        if (storage_normalize_hash_hex(series, norm) != 0) return STORAGE_ERR_INVALID;
        use_series = norm;
    }
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) {
        return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    char start_date[STORAGE_DATE_LEN], end_date[STORAGE_DATE_LEN];
    int64_t days = storage_date_range_for(start, end, start_date, end_date);
    if (days <= 0) {
        close(hfd);
        return STORAGE_ERR_INVALID;
    }
    const char *magic = storage_kind_magic(kind);
    uint32_t rec_size = storage_record_size(kind);
    char date[STORAGE_DATE_LEN];
    memcpy(date, start_date, sizeof(date));
    for (int64_t i = 0; i < days; i++) {
        char filename[256];
        switch (kind) {
        case STORAGE_KIND_HOST:
            snprintf(filename, sizeof(filename), "host-%s.bin", date);
            break;
        case STORAGE_KIND_DISK:
            snprintf(filename, sizeof(filename), "disk-%s-%s.bin",
                     use_series, date);
            break;
        case STORAGE_KIND_MOUNT:
            snprintf(filename, sizeof(filename), "mount-%s-%s.bin",
                     use_series, date);
            break;
        case STORAGE_KIND_SERVICE:
            snprintf(filename, sizeof(filename), "svc-%s-%s.bin",
                     use_series, date);
            break;
        }
        int rc = read_file_stream_at(hfd, filename, magic, rec_size, start,
                                     end, cb, user, stats);
        if (rc != STORAGE_OK) {
            close(hfd);
            return rc;
        }
        if (i + 1 < days) {
            char next[STORAGE_DATE_LEN];
            if (util_date_add_days(date, 1, next) != 0) {
                close(hfd);
                return STORAGE_ERR_INVALID;
            }
            memcpy(date, next, sizeof(date));
        }
    }
    close(hfd);
    return STORAGE_OK;
}

static int read_series_range(const char *storage_dir, storage_kind_t kind,
                             const char *series, int64_t start, int64_t end,
                             raw_record_cb_t cb, void *user,
                             storage_read_stats_t *stats) {
    int vrc = validate_series_args(kind, series, start, end);
    if (vrc != STORAGE_OK) return vrc;
    if (!storage_dir || storage_dir[0] == '\0') return STORAGE_ERR_INVALID;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = read_series_range_at(rootfd, kind, series, start, end, cb, user,
                                  stats);
    close(rootfd);
    return rc;
}

typedef struct {
    void *cb;
    void *user;
} decode_cb_ctx_t;

static int decode_host_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_host_record_t rec;
    if (storage_host_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_host_cb_t cb = (storage_host_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

static int decode_disk_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_disk_record_t rec;
    if (storage_disk_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_disk_cb_t cb = (storage_disk_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

static int decode_mount_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_mount_record_t rec;
    if (storage_mount_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_mount_cb_t cb = (storage_mount_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

static int decode_service_trampoline(const uint8_t *raw, void *user) {
    decode_cb_ctx_t *ctx = (decode_cb_ctx_t *)user;
    storage_service_record_t rec;
    if (storage_service_decode(raw, &rec) != STORAGE_OK) return 0;
    storage_service_cb_t cb = (storage_service_cb_t)ctx->cb;
    return cb ? cb(&rec, ctx->user) : 0;
}

int storage_read_host_range(const char *storage_dir, int64_t start,
                            int64_t end, storage_host_cb_t cb, void *user,
                            storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_HOST, NULL, start, end,
                             decode_host_trampoline, &ctx, stats);
}

int storage_read_disk_range(const char *storage_dir, const char *device,
                            int64_t start, int64_t end,
                            storage_disk_cb_t cb, void *user,
                            storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_DISK, device, start, end,
                             decode_disk_trampoline, &ctx, stats);
}

int storage_read_mount_range(const char *storage_dir, const char *hash_hex,
                             int64_t start, int64_t end,
                             storage_mount_cb_t cb, void *user,
                             storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_MOUNT, hash_hex, start,
                             end, decode_mount_trampoline, &ctx, stats);
}

int storage_read_service_range(const char *storage_dir,
                               const char *hash_hex, int64_t start,
                               int64_t end, storage_service_cb_t cb,
                               void *user, storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range(storage_dir, STORAGE_KIND_SERVICE, hash_hex,
                             start, end, decode_service_trampoline, &ctx,
                             stats);
}

int storage_read_host_range_at(int rootfd, int64_t start, int64_t end,
                               storage_host_cb_t cb, void *user,
                               storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_HOST, NULL, start, end,
                                decode_host_trampoline, &ctx, stats);
}

static int host_info_from_stat(const uint8_t *hdr, int have_header,
                               const struct stat *st,
                               storage_host_file_info_t *info) {
    memset(info, 0, sizeof(*info));
    if (!st) return STORAGE_OK;
    info->exists = 1;
    info->dev = (uint64_t)st->st_dev;
    info->ino = (uint64_t)st->st_ino;
    info->size = st->st_size > 0 ? (uint64_t)st->st_size : 0;
    info->mtime_sec = (int64_t)st->st_mtim.tv_sec;
    info->mtime_nsec = (int64_t)st->st_mtim.tv_nsec;
    if (info->size < STORAGE_HEADER_SIZE || !have_header ||
        storage_header_decode(hdr, STORAGE_MAGIC_HOST,
                              STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) !=
            STORAGE_OK) {
        info->corrupt = 1;
        info->valid_end = 0;
        info->record_count = 0;
        return STORAGE_OK;
    }
    uint64_t count =
        (info->size - STORAGE_HEADER_SIZE) / STORAGE_HOST_RECORD_SIZE;
    info->record_count = count;
    info->valid_end = STORAGE_HEADER_SIZE +
                      count * (uint64_t)STORAGE_HOST_RECORD_SIZE;
    return STORAGE_OK;
}

int storage_host_file_info_at(int rootfd, const char *date,
                              storage_host_file_info_t *info) {
    if (rootfd < 0 || !date || !info || !util_date_valid(date)) {
        return STORAGE_ERR_INVALID;
    }
    memset(info, 0, sizeof(*info));
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    char filename[64];
    snprintf(filename, sizeof(filename), "host-%s.bin", date);
    int fd = storage_open_regular_at(hfd, filename, O_RDONLY);
    int saved = errno;
    close(hfd);
    if (fd < 0) return saved == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    int have_header = 0;
    if ((uint64_t)st.st_size >= STORAGE_HEADER_SIZE) {
        ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
        if (r == (ssize_t)sizeof(hdr)) have_header = 1;
    }
    close(fd);
    return host_info_from_stat(hdr, have_header, &st, info);
}

int storage_read_host_from_at(int rootfd, const char *date, uint64_t offset,
                              int64_t start, int64_t end,
                              storage_host_cb_t cb, void *user,
                              storage_read_stats_t *stats,
                              uint64_t *next_offset,
                              storage_host_file_info_t *info_out,
                              int *out_future) {
    if (rootfd < 0 || !date || !util_date_valid(date) || start < 0 ||
        end < 0 || start > end || offset < STORAGE_HEADER_SIZE ||
        (offset - STORAGE_HEADER_SIZE) % STORAGE_HOST_RECORD_SIZE != 0) {
        return STORAGE_ERR_INVALID;
    }
    if (out_future) *out_future = 0;
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) {
        if (errno == ENOENT) {
            if (info_out) memset(info_out, 0, sizeof(*info_out));
            if (next_offset) *next_offset = offset;
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        return STORAGE_ERR_IO;
    }
    char filename[64];
    snprintf(filename, sizeof(filename), "host-%s.bin", date);
    int fd = storage_open_regular_at(hfd, filename, O_RDONLY);
    int saved = errno;
    close(hfd);
    if (fd < 0) {
        if (saved == ENOENT) {
            if (info_out) memset(info_out, 0, sizeof(*info_out));
            if (next_offset) *next_offset = offset;
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        return STORAGE_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    int have_header = 0;
    if ((uint64_t)st.st_size >= STORAGE_HEADER_SIZE) {
        ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
        if (r == (ssize_t)sizeof(hdr)) have_header = 1;
    }
    storage_host_file_info_t info;
    host_info_from_stat(hdr, have_header, &st, &info);
    if (info_out) *info_out = info;
    if (next_offset) *next_offset = offset;
    if (info.corrupt) {
        if (stats) stats->files_corrupt++;
        close(fd);
        return STORAGE_OK;
    }
    if (stats) stats->files_opened++;
    if (offset > info.valid_end) {
        close(fd);
        return STORAGE_ERR_INVALID;
    }
    if (offset == info.valid_end) {
        close(fd);
        return STORAGE_OK;
    }
    uint64_t pos = offset;
    uint8_t buf[64 * STORAGE_HOST_RECORD_SIZE];
    while (pos < info.valid_end) {
        size_t chunk = sizeof(buf);
        uint64_t remain = info.valid_end - pos;
        if ((uint64_t)chunk > remain) chunk = (size_t)remain;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        size_t got = 0;
        while (got < chunk) {
            size_t want = chunk - got;
            if (want > sizeof(buf) - got) want = sizeof(buf) - got;
            ssize_t r = pread(fd, buf + got, want,
                              (off_t)(pos + got));
            if (r > 0) {
                got += (size_t)r;
                continue;
            }
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        if (got < (size_t)STORAGE_HOST_RECORD_SIZE) break;
        size_t nrec = got / STORAGE_HOST_RECORD_SIZE;
        for (size_t i = 0; i < nrec; i++) {
            const uint8_t *raw = buf + i * STORAGE_HOST_RECORD_SIZE;
            if (stats) stats->records_read++;
            int64_t epoch = storage_get_i64_le(raw);
            pos += STORAGE_HOST_RECORD_SIZE;
            if (next_offset) *next_offset = pos;
            if (epoch < start || epoch > end) {
                if (epoch > end && out_future) *out_future = 1;
                continue;
            }
            if (stats) stats->records_in_range++;
            storage_host_record_t rec;
            if (storage_host_decode(raw, &rec) != STORAGE_OK) continue;
            int crc = cb ? cb(&rec, user) : 0;
            if (crc != 0) {
                close(fd);
                return crc;
            }
        }
        if (got < chunk) break;
    }
    close(fd);
    return STORAGE_OK;
}

int storage_read_disk_range_at(int rootfd, const char *device, int64_t start,
                               int64_t end, storage_disk_cb_t cb, void *user,
                               storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_DISK, device, start, end,
                                decode_disk_trampoline, &ctx, stats);
}

int storage_read_mount_range_at(int rootfd, const char *hash_hex,
                                int64_t start, int64_t end,
                                storage_mount_cb_t cb, void *user,
                                storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_MOUNT, hash_hex, start,
                                end, decode_mount_trampoline, &ctx, stats);
}

int storage_read_service_range_at(int rootfd, const char *hash_hex,
                                  int64_t start, int64_t end,
                                  storage_service_cb_t cb, void *user,
                                  storage_read_stats_t *stats) {
    if (!cb) return STORAGE_ERR_INVALID;
    decode_cb_ctx_t ctx;
    ctx.cb = (void *)cb;
    ctx.user = user;
    return read_series_range_at(rootfd, STORAGE_KIND_SERVICE, hash_hex, start,
                                end, decode_service_trampoline, &ctx, stats);
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} strlist_t;

static void strlist_free(strlist_t *list) {
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int strlist_add(strlist_t *list, const char *s) {
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 16;
        char **nitems = realloc(list->items, ncap * sizeof(char *));
        if (!nitems) return STORAGE_ERR_NOMEM;
        list->items = nitems;
        list->cap = ncap;
    }
    char *copy = strdup(s);
    if (!copy) return STORAGE_ERR_NOMEM;
    list->items[list->count++] = copy;
    return STORAGE_OK;
}

static int strlist_contains(const strlist_t *list, const char *s) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i], s) == 0) return 1;
    }
    return 0;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *const *pa = (const char *const *)a;
    const char *const *pb = (const char *const *)b;
    return strcmp(*pa, *pb);
}

int storage_list_dates(const char *storage_dir, storage_kind_t kind,
                       const char *name, storage_date_cb_t cb, void *user) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    char prefix[256];
    if (storage_build_series_prefix(kind, name, prefix, sizeof(prefix)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int hfd = open_storage_subdir_at(rootfd, "history");
    int he = errno;
    close(rootfd);
    if (hfd < 0) {
        return he == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    }
    int dupfd = dup(hfd);
    DIR *dir = dupfd >= 0 ? fdopendir(dupfd) : NULL;
    close(hfd);
    if (!dir) {
        if (dupfd >= 0) close(dupfd);
        return STORAGE_ERR_IO;
    }
    strlist_t dates;
    memset(&dates, 0, sizeof(dates));
    size_t plen = strlen(prefix);
    struct dirent *ent;
    int rc = STORAGE_OK;
    int read_err = 0;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) read_err = 1;
            break;
        }
        const char *fn = ent->d_name;
        if (strncmp(fn, prefix, plen) != 0) continue;
        char date[STORAGE_DATE_LEN];
        if (!storage_parse_history_date(fn, date)) continue;
        if (strlen(fn) != plen + 8 + 4) continue;
        if (!util_date_valid(date)) continue;
        if (strlist_contains(&dates, date)) continue;
        rc = strlist_add(&dates, date);
        if (rc != STORAGE_OK) break;
    }
    closedir(dir);
    if (read_err) rc = STORAGE_ERR_IO;
    if (rc != STORAGE_OK) {
        strlist_free(&dates);
        return rc;
    }
    if (dates.count > 1) {
        qsort(dates.items, dates.count, sizeof(char *), cmp_str_ptr);
    }
    for (size_t i = 0; i < dates.count; i++) {
        int crc = cb(dates.items[i], user);
        if (crc != 0) {
            strlist_free(&dates);
            return crc;
        }
    }
    strlist_free(&dates);
    return STORAGE_OK;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
    size_t *slots; /* stores index+1, 0 = empty */
    size_t slot_cap;
} unique_strlist_t;

static void unique_strlist_free(unique_strlist_t *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    free(list->slots);
    memset(list, 0, sizeof(*list));
}

/* Grow/open-addressing table sized by actual distinct names (not files). */
static int unique_strlist_rehash(unique_strlist_t *list, size_t ncap) {
    size_t *slots = calloc(ncap, sizeof(*slots));
    if (!slots) return -1;
    for (size_t i = 0; i < list->count; i++) {
        size_t slot = (size_t)storage_hash_fnv1a64(list->items[i]) &
                      (ncap - 1);
        while (slots[slot]) slot = (slot + 1) & (ncap - 1);
        slots[slot] = i + 1;
    }
    free(list->slots);
    list->slots = slots;
    list->slot_cap = ncap;
    return 0;
}

static int unique_strlist_add(unique_strlist_t *list, const char *name) {
    if (list->slot_cap == 0 ||
        (list->count + 1) * 10 >= list->slot_cap * 7) {
        size_t ncap = list->slot_cap ? list->slot_cap * 2 : 64;
        while (ncap < (list->count + 1) * 2) ncap *= 2;
        if (unique_strlist_rehash(list, ncap) != 0) return -1;
    }
    size_t slot = (size_t)storage_hash_fnv1a64(name) &
                  (list->slot_cap - 1);
    while (list->slots[slot]) {
        if (strcmp(list->items[list->slots[slot] - 1], name) == 0) {
            return 0;
        }
        slot = (slot + 1) & (list->slot_cap - 1);
    }
    if (list->count == list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 16;
        char **nitems = realloc(list->items, ncap * sizeof(char *));
        if (!nitems) return -1;
        list->items = nitems;
        list->cap = ncap;
    }
    char *copy = strdup(name);
    if (!copy) return -1;
    list->items[list->count] = copy;
    list->slots[slot] = list->count + 1;
    list->count++;
    return 0;
}

static int list_series_at(int rootfd, storage_kind_t kind,
                          storage_series_cb_t cb, void *user) {
    if (rootfd < 0) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_HOST) return STORAGE_OK;
    int hfd = open_storage_subdir_at(rootfd, "history");
    if (hfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int dupfd = dup(hfd);
    DIR *dir = dupfd >= 0 ? fdopendir(dupfd) : NULL;
    close(hfd);
    if (!dir) {
        if (dupfd >= 0) close(dupfd);
        return STORAGE_ERR_IO;
    }
    const char *prefix = storage_kind_filename_prefix(kind);
    size_t plen = strlen(prefix);
    unique_strlist_t names;
    memset(&names, 0, sizeof(names));
    struct dirent *ent;
    int rc = STORAGE_OK;
    int read_err = 0;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) read_err = 1;
            break;
        }
        const char *fn = ent->d_name;
        if (strncmp(fn, prefix, plen) != 0) continue;
        size_t flen = strlen(fn);
        if (flen <= plen + 13 || !storage_has_suffix(fn, ".bin")) continue;
        size_t nlen = flen - plen - 13;
        if (nlen == 0 || nlen >= 256) continue;
        if (fn[plen + nlen] != '-') continue;
        char name[256];
        memcpy(name, fn + plen, nlen);
        name[nlen] = '\0';
        char date[STORAGE_DATE_LEN];
        memcpy(date, fn + flen - 12, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) continue;
        if (kind == STORAGE_KIND_DISK) {
            if (!storage_valid_device_name(name)) continue;
        } else if (!storage_is_hash_hex(name)) {
            continue;
        }
        if (unique_strlist_add(&names, name) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
    }
    closedir(dir);
    if (read_err) rc = STORAGE_ERR_IO;
    if (rc != STORAGE_OK) {
        unique_strlist_free(&names);
        return rc;
    }
    if (names.count > 1) {
        qsort(names.items, names.count, sizeof(char *), cmp_str_ptr);
    }
    for (size_t i = 0; i < names.count; i++) {
        int crc = cb(names.items[i], user);
        if (crc != 0) {
            unique_strlist_free(&names);
            return crc;
        }
    }
    unique_strlist_free(&names);
    return STORAGE_OK;
}

int storage_list_series_at(int rootfd, storage_kind_t kind,
                           storage_series_cb_t cb, void *user) {
    if (!cb || rootfd < 0) return STORAGE_ERR_INVALID;
    return list_series_at(rootfd, kind, cb, user);
}

int storage_list_series(const char *storage_dir, storage_kind_t kind,
                        storage_series_cb_t cb, void *user) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_HOST) return STORAGE_OK;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    int rc = list_series_at(rootfd, kind, cb, user);
    close(rootfd);
    return rc;
}
