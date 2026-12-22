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

/*
 * mtrtool v0.4a storage implementation.
 * Architecture reference: docs/architecture-v0.4.md sections 3, 5 and 6.
 */

_Static_assert(STORAGE_HEADER_SIZE == 20, "header layout");
_Static_assert(STORAGE_HOST_RECORD_SIZE == 8 + 17 * 8, "host record layout");
_Static_assert(STORAGE_DISK_RECORD_SIZE == 8 + 5 * 8, "disk record layout");
_Static_assert(STORAGE_MOUNT_RECORD_SIZE == 8 + 4 * 8 + 4,
               "mount record layout");
_Static_assert(STORAGE_SERVICE_RECORD_SIZE == 8 + 4 + 4 * 8,
               "service record layout");

const char *storage_strerror(int code) {
    switch (code) {
    case STORAGE_OK:
        return "ok";
    case STORAGE_ERR_INVALID:
        return "invalid argument";
    case STORAGE_ERR_IO:
        return "I/O error";
    case STORAGE_ERR_MAGIC:
        return "bad file magic";
    case STORAGE_ERR_VERSION:
        return "unsupported file version";
    case STORAGE_ERR_RECORD_SIZE:
        return "record size mismatch";
    case STORAGE_ERR_LOCKED:
        return "storage is locked by another instance";
    case STORAGE_ERR_NOMEM:
        return "out of memory";
    case STORAGE_ERR_NO_DATA:
        return "no data";
    case STORAGE_ERR_CORRUPT:
        return "corrupt storage file";
    }
    return "unknown storage error";
}

const char *storage_kind_magic(storage_kind_t kind) {
    switch (kind) {
    case STORAGE_KIND_HOST:
        return STORAGE_MAGIC_HOST;
    case STORAGE_KIND_DISK:
        return STORAGE_MAGIC_DISK;
    case STORAGE_KIND_MOUNT:
        return STORAGE_MAGIC_MOUNT;
    case STORAGE_KIND_SERVICE:
        return STORAGE_MAGIC_SERVICE;
    }
    return "";
}

uint32_t storage_record_size(storage_kind_t kind) {
    switch (kind) {
    case STORAGE_KIND_HOST:
        return STORAGE_HOST_RECORD_SIZE;
    case STORAGE_KIND_DISK:
        return STORAGE_DISK_RECORD_SIZE;
    case STORAGE_KIND_MOUNT:
        return STORAGE_MOUNT_RECORD_SIZE;
    case STORAGE_KIND_SERVICE:
        return STORAGE_SERVICE_RECORD_SIZE;
    }
    return 0;
}

const char *storage_kind_filename_prefix(storage_kind_t kind) {
    switch (kind) {
    case STORAGE_KIND_HOST:
        return "host-";
    case STORAGE_KIND_DISK:
        return "disk-";
    case STORAGE_KIND_MOUNT:
        return "mount-";
    case STORAGE_KIND_SERVICE:
        return "svc-";
    }
    return "";
}

/* ---------------- little-endian encoding helpers ---------------- */

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
    }
}

static uint64_t get_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (8 * i);
    }
    return v;
}

static void put_i64_le(uint8_t *p, int64_t v) {
    put_u64_le(p, (uint64_t)v);
}

static int64_t get_i64_le(const uint8_t *p) {
    return (int64_t)get_u64_le(p);
}

static void put_double_le(uint8_t *p, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    put_u64_le(p, bits);
}

static double get_double_le(const uint8_t *p) {
    uint64_t bits = get_u64_le(p);
    double v = 0.0;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* ---------------- record codecs ---------------- */

void storage_host_encode(const storage_host_record_t *rec,
                         uint8_t out[STORAGE_HOST_RECORD_SIZE]) {
    const double *fields[17] = {
        &rec->cpu_pct,           &rec->mem_used_mb,
        &rec->mem_total_mb,      &rec->mem_util_pct,
        &rec->swap_used_mb,      &rec->swap_total_mb,
        &rec->swap_util_pct,     &rec->net_public_tx_mbps,
        &rec->net_internal_tx_mbps, &rec->disk_read_kbps,
        &rec->disk_write_kbps,   &rec->io_await_ms,
        &rec->io_svctm_ms,       &rec->io_busy_pct,
        &rec->load1,             &rec->load5,
        &rec->load15
    };
    put_i64_le(out, rec ? rec->epoch : 0);
    for (size_t i = 0; i < 17; i++) {
        put_double_le(out + 8 + i * 8, rec ? *fields[i] : NAN);
    }
}

int storage_host_decode(const uint8_t in[STORAGE_HOST_RECORD_SIZE],
                        storage_host_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    out->epoch = get_i64_le(in);
    double *fields[17] = {
        &out->cpu_pct,           &out->mem_used_mb,
        &out->mem_total_mb,      &out->mem_util_pct,
        &out->swap_used_mb,      &out->swap_total_mb,
        &out->swap_util_pct,     &out->net_public_tx_mbps,
        &out->net_internal_tx_mbps, &out->disk_read_kbps,
        &out->disk_write_kbps,   &out->io_await_ms,
        &out->io_svctm_ms,       &out->io_busy_pct,
        &out->load1,             &out->load5,
        &out->load15
    };
    for (size_t i = 0; i < 17; i++) {
        *fields[i] = get_double_le(in + 8 + i * 8);
    }
    return STORAGE_OK;
}

void storage_disk_encode(const storage_disk_record_t *rec,
                         uint8_t out[STORAGE_DISK_RECORD_SIZE]) {
    put_i64_le(out, rec ? rec->epoch : 0);
    put_double_le(out + 8, rec ? rec->read_kbps : NAN);
    put_double_le(out + 16, rec ? rec->write_kbps : NAN);
    put_double_le(out + 24, rec ? rec->await_ms : NAN);
    put_double_le(out + 32, rec ? rec->svctm_ms : NAN);
    put_double_le(out + 40, rec ? rec->busy_pct : NAN);
}

int storage_disk_decode(const uint8_t in[STORAGE_DISK_RECORD_SIZE],
                        storage_disk_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    out->epoch = get_i64_le(in);
    out->read_kbps = get_double_le(in + 8);
    out->write_kbps = get_double_le(in + 16);
    out->await_ms = get_double_le(in + 24);
    out->svctm_ms = get_double_le(in + 32);
    out->busy_pct = get_double_le(in + 40);
    return STORAGE_OK;
}

void storage_mount_encode(const storage_mount_record_t *rec,
                          uint8_t out[STORAGE_MOUNT_RECORD_SIZE]) {
    put_i64_le(out, rec ? rec->epoch : 0);
    put_double_le(out + 8, rec ? rec->used_bytes : NAN);
    put_double_le(out + 16, rec ? rec->total_bytes : NAN);
    put_double_le(out + 24, rec ? rec->avail_bytes : NAN);
    put_double_le(out + 32, rec ? rec->use_pct : NAN);
    put_u32_le(out + 40, rec ? rec->flags : 0u);
}

int storage_mount_decode(const uint8_t in[STORAGE_MOUNT_RECORD_SIZE],
                         storage_mount_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    out->epoch = get_i64_le(in);
    out->used_bytes = get_double_le(in + 8);
    out->total_bytes = get_double_le(in + 16);
    out->avail_bytes = get_double_le(in + 24);
    out->use_pct = get_double_le(in + 32);
    out->flags = get_u32_le(in + 40);
    return STORAGE_OK;
}

void storage_service_encode(const storage_service_record_t *rec,
                            uint8_t out[STORAGE_SERVICE_RECORD_SIZE]) {
    put_i64_le(out, rec ? rec->epoch : 0);
    put_u32_le(out + 8, rec ? rec->tasks : 0u);
    put_double_le(out + 12, rec ? rec->cpu_pct : NAN);
    put_double_le(out + 20, rec ? rec->memory_bytes : NAN);
    put_double_le(out + 28, rec ? rec->input_bps : NAN);
    put_double_le(out + 36, rec ? rec->output_bps : NAN);
}

int storage_service_decode(const uint8_t in[STORAGE_SERVICE_RECORD_SIZE],
                           storage_service_record_t *out) {
    if (!in || !out) return STORAGE_ERR_INVALID;
    out->epoch = get_i64_le(in);
    out->tasks = get_u32_le(in + 8);
    out->cpu_pct = get_double_le(in + 12);
    out->memory_bytes = get_double_le(in + 20);
    out->input_bps = get_double_le(in + 28);
    out->output_bps = get_double_le(in + 36);
    return STORAGE_OK;
}

void storage_header_encode(const char magic[STORAGE_MAGIC_LEN],
                           uint32_t record_size, uint32_t reserved,
                           uint8_t out[STORAGE_HEADER_SIZE]) {
    memset(out, 0, STORAGE_HEADER_SIZE);
    if (magic) memcpy(out, magic, STORAGE_MAGIC_LEN);
    put_u32_le(out + 8, STORAGE_VERSION);
    put_u32_le(out + 12, record_size);
    put_u32_le(out + 16, reserved);
}

int storage_header_decode(const uint8_t in[STORAGE_HEADER_SIZE],
                          const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          uint32_t *out_reserved) {
    if (!in) return STORAGE_ERR_INVALID;
    if (expected_magic &&
        memcmp(in, expected_magic, STORAGE_MAGIC_LEN) != 0) {
        return STORAGE_ERR_MAGIC;
    }
    uint32_t version = get_u32_le(in + 8);
    uint32_t rec_size = get_u32_le(in + 12);
    uint32_t reserved = get_u32_le(in + 16);
    if (out_version) *out_version = version;
    if (out_record_size) *out_record_size = rec_size;
    if (out_reserved) *out_reserved = reserved;
    if (version != STORAGE_VERSION) return STORAGE_ERR_VERSION;
    if (expected_record_size != 0 &&
        rec_size != expected_record_size) {
        return STORAGE_ERR_RECORD_SIZE;
    }
    return STORAGE_OK;
}

/* ---------------- hashing ---------------- */

uint64_t storage_hash_fnv1a64(const char *data) {
    uint64_t h = 14695981039346656037ULL;
    if (!data) return h;
    for (const unsigned char *p = (const unsigned char *)data; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

void storage_hash_hex(const char *data, char out[STORAGE_HASH_HEX_SIZE]) {
    if (!out) return;
    uint64_t h = storage_hash_fnv1a64(data ? data : "");
    snprintf(out, STORAGE_HASH_HEX_SIZE, "%016llx", (unsigned long long)h);
}

int storage_is_hash_hex(const char *s) {
    if (!s || strlen(s) != 16) return 0;
    for (int i = 0; i < 16; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static int normalize_hash_hex(const char *s, char out[STORAGE_HASH_HEX_SIZE]) {
    if (!storage_is_hash_hex(s)) return -1;
    for (int i = 0; i < 16; i++) {
        out[i] = (char)tolower((unsigned char)s[i]);
    }
    out[16] = '\0';
    return 0;
}

static int valid_device_name(const char *dev) {
    if (!dev || dev[0] == '\0') return 0;
    size_t len = strlen(dev);
    if (len >= STORAGE_DEVICE_MAX) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)dev[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* ---------------- paths / directories ---------------- */

static int path_join(char *out, size_t outsz, const char *dir,
                     const char *suffix) {
    if (!out || outsz == 0 || !dir || !suffix) return -1;
    int n = snprintf(out, outsz, "%s/%s", dir, suffix);
    if (n < 0 || (size_t)n >= outsz) return -1;
    return 0;
}

static int mkdir_p(const char *path, mode_t mode, char *errbuf,
                   size_t errbuf_sz) {
    if (!path || path[0] == '\0') {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "empty path");
        return -1;
    }
    size_t len = strlen(path);
    if (len >= STORAGE_PATH_MAX) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "path too long");
        }
        return -1;
    }
    char tmp[STORAGE_PATH_MAX];
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz, "%s: cannot create directory: %s",
                         tmp, strerror(errno));
            }
            return -1;
        }
        struct stat st;
        if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz, "%s: exists but is not a directory",
                         tmp);
            }
            return -1;
        }
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%s: cannot create directory: %s", tmp,
                     strerror(errno));
        }
        return -1;
    }
    struct stat st;
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%s: exists but is not a directory",
                     tmp);
        }
        return -1;
    }
    if (access(tmp, W_OK | X_OK) != 0) {
        if (errbuf && errbuf_sz) {
            snprintf(errbuf, errbuf_sz, "%s: directory is not writable: %s",
                     tmp, strerror(errno));
        }
        return -1;
    }
    return 0;
}

int storage_ensure_dirs(const char *storage_dir, char *errbuf,
                        size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    if (!storage_dir || storage_dir[0] == '\0') {
        if (errbuf && errbuf_sz) snprintf(errbuf, errbuf_sz, "empty storage dir");
        return STORAGE_ERR_INVALID;
    }
    static const char *const k_subdirs[] = {"history", "meta", "events",
                                            "reports"};
    if (mkdir_p(storage_dir, 0700, errbuf, errbuf_sz) != 0) {
        return STORAGE_ERR_IO;
    }
    for (size_t i = 0; i < sizeof(k_subdirs) / sizeof(k_subdirs[0]); i++) {
        char sub[STORAGE_PATH_MAX];
        if (path_join(sub, sizeof(sub), storage_dir, k_subdirs[i]) != 0) {
            if (errbuf && errbuf_sz) {
                snprintf(errbuf, errbuf_sz, "path too long");
            }
            return STORAGE_ERR_IO;
        }
        if (mkdir_p(sub, 0700, errbuf, errbuf_sz) != 0) {
            return STORAGE_ERR_IO;
        }
    }
    return STORAGE_OK;
}

/* ---------------- append ---------------- */

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int append_record(const char *storage_dir, const char *relname,
                         const char *magic, uint32_t record_size,
                         const uint8_t *recbuf) {
    if (!storage_dir || !relname || !magic || !recbuf) {
        return STORAGE_ERR_INVALID;
    }
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), storage_dir, relname) != 0) {
        return STORAGE_ERR_INVALID;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0 && errno == ENOENT) {
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            return STORAGE_ERR_IO;
        }
        fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    }
    if (fd < 0) return STORAGE_ERR_IO;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if (st.st_size < 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    off_t size = st.st_size;
    if (size > 0) {
        if (size < STORAGE_HEADER_SIZE) {
            close(fd);
            return STORAGE_ERR_CORRUPT;
        }
        uint8_t hdr[STORAGE_HEADER_SIZE];
        ssize_t r = pread(fd, hdr, sizeof(hdr), 0);
        if (r != (ssize_t)sizeof(hdr)) {
            close(fd);
            return STORAGE_ERR_IO;
        }
        int vrc = storage_header_decode(hdr, magic, record_size, NULL, NULL,
                                        NULL);
        if (vrc != STORAGE_OK) {
            close(fd);
            return vrc;
        }
    } else {
        uint8_t hdr[STORAGE_HEADER_SIZE];
        storage_header_encode(magic, record_size, 0, hdr);
        if (write_all_fd(fd, hdr, sizeof(hdr)) != 0) {
            close(fd);
            return STORAGE_ERR_IO;
        }
    }
    if (write_all_fd(fd, recbuf, record_size) != 0) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    if (close(fd) != 0) return STORAGE_ERR_IO;
    return STORAGE_OK;
}

static int build_history_relname(storage_kind_t kind, const char *series,
                                 int64_t epoch, char *out, size_t outsz) {
    if (!out || outsz == 0) return -1;
    char date[STORAGE_DATE_LEN];
    util_format_local_date(epoch, date);
    if (!util_date_valid(date)) return -1;
    int n = 0;
    switch (kind) {
    case STORAGE_KIND_HOST:
        n = snprintf(out, outsz, "history/host-%s.bin", date);
        break;
    case STORAGE_KIND_DISK:
        n = snprintf(out, outsz, "history/disk-%s-%s.bin", series, date);
        break;
    case STORAGE_KIND_MOUNT:
        n = snprintf(out, outsz, "history/mount-%s-%s.bin", series, date);
        break;
    case STORAGE_KIND_SERVICE:
        n = snprintf(out, outsz, "history/svc-%s-%s.bin", series, date);
        break;
    }
    if (n < 0 || (size_t)n >= outsz) return -1;
    return 0;
}

int storage_append_host(const char *storage_dir,
                        const storage_host_record_t *rec) {
    if (!rec || rec->epoch < 0) return STORAGE_ERR_INVALID;
    char rel[128];
    if (build_history_relname(STORAGE_KIND_HOST, NULL, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_HOST_RECORD_SIZE];
    storage_host_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_HOST,
                         STORAGE_HOST_RECORD_SIZE, buf);
}

int storage_append_disk(const char *storage_dir, const char *device,
                        const storage_disk_record_t *rec) {
    if (!rec || rec->epoch < 0 || !valid_device_name(device)) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (build_history_relname(STORAGE_KIND_DISK, device, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_DISK_RECORD_SIZE];
    storage_disk_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_DISK,
                         STORAGE_DISK_RECORD_SIZE, buf);
}

int storage_append_mount(const char *storage_dir, const char *hash_hex,
                         const storage_mount_record_t *rec) {
    char norm[STORAGE_HASH_HEX_SIZE];
    if (!rec || rec->epoch < 0 || normalize_hash_hex(hash_hex, norm) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (build_history_relname(STORAGE_KIND_MOUNT, norm, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_MOUNT_RECORD_SIZE];
    storage_mount_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_MOUNT,
                         STORAGE_MOUNT_RECORD_SIZE, buf);
}

int storage_append_service(const char *storage_dir, const char *hash_hex,
                           const storage_service_record_t *rec) {
    char norm[STORAGE_HASH_HEX_SIZE];
    if (!rec || rec->epoch < 0 || normalize_hash_hex(hash_hex, norm) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char rel[256];
    if (build_history_relname(STORAGE_KIND_SERVICE, norm, rec->epoch, rel,
                              sizeof(rel)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    uint8_t buf[STORAGE_SERVICE_RECORD_SIZE];
    storage_service_encode(rec, buf);
    return append_record(storage_dir, rel, STORAGE_MAGIC_SERVICE,
                         STORAGE_SERVICE_RECORD_SIZE, buf);
}

/* ---------------- file validation / streaming reads ---------------- */

int storage_validate_file(const char *path, const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          size_t *out_file_size) {
    if (!path || !expected_magic) return STORAGE_ERR_INVALID;
    FILE *fp = fopen(path, "rb");
    if (!fp) return STORAGE_ERR_IO;
    struct stat st;
    if (fstat(fileno(fp), &st) != 0) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    if (st.st_size < 0) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    if (out_file_size) *out_file_size = (size_t)st.st_size;
    if (st.st_size < STORAGE_HEADER_SIZE) {
        fclose(fp);
        return STORAGE_ERR_CORRUPT;
    }
    uint8_t hdr[STORAGE_HEADER_SIZE];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    fclose(fp);
    return storage_header_decode(hdr, expected_magic, expected_record_size,
                                 out_version, out_record_size, NULL);
}

void storage_read_stats_reset(storage_read_stats_t *stats) {
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
}

typedef int (*raw_record_cb_t)(const uint8_t *rec, void *user);

static int read_file_stream(const char *path, const char *magic,
                            uint32_t rec_size, int64_t start, int64_t end,
                            raw_record_cb_t cb, void *user,
                            storage_read_stats_t *stats) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno == ENOENT) {
            if (stats) stats->files_missing++;
            return STORAGE_OK;
        }
        return STORAGE_ERR_IO;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size < 0) {
        fclose(fp);
        return STORAGE_ERR_IO;
    }
    if ((size_t)st.st_size < STORAGE_HEADER_SIZE) {
        if (stats) stats->files_corrupt++;
        fclose(fp);
        return STORAGE_OK;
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
        int64_t epoch = get_i64_le(buf);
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

/*
 * Build the local-date range for [start,end]. Fills start_date/end_date and
 * returns the number of days to iterate (>=1), or -1 when invalid/too long.
 */
static int64_t date_range_for(const char *storage_dir, int64_t start,
                              int64_t end, char start_date[STORAGE_DATE_LEN],
                              char end_date[STORAGE_DATE_LEN]) {
    if (!storage_dir || storage_dir[0] == '\0' || start < 0 || end < 0 ||
        start > end) {
        return -1;
    }
    util_format_local_date(start, start_date);
    util_format_local_date(end, end_date);
    if (!util_date_valid(start_date) || !util_date_valid(end_date)) return -1;
    int diff = util_date_diff_days(end_date, start_date);
    if (diff < 0 || diff > 36600) return -1;
    return (int64_t)diff + 1;
}

static int read_series_range(const char *storage_dir, storage_kind_t kind,
                             const char *series, int64_t start, int64_t end,
                             raw_record_cb_t cb, void *user,
                             storage_read_stats_t *stats) {
    if (!storage_dir || (kind != STORAGE_KIND_HOST && !series)) {
        return STORAGE_ERR_INVALID;
    }
    if (kind == STORAGE_KIND_DISK && !valid_device_name(series)) {
        return STORAGE_ERR_INVALID;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    const char *use_series = series;
    if (kind == STORAGE_KIND_MOUNT || kind == STORAGE_KIND_SERVICE) {
        if (normalize_hash_hex(series, norm) != 0) return STORAGE_ERR_INVALID;
        use_series = norm;
    }
    char start_date[STORAGE_DATE_LEN], end_date[STORAGE_DATE_LEN];
    int64_t days = date_range_for(storage_dir, start, end, start_date,
                                  end_date);
    if (days <= 0) return STORAGE_ERR_INVALID;
    const char *magic = storage_kind_magic(kind);
    uint32_t rec_size = storage_record_size(kind);
    char date[STORAGE_DATE_LEN];
    memcpy(date, start_date, sizeof(date));
    for (int64_t i = 0; i < days; i++) {
        char path[STORAGE_PATH_MAX];
        char filename[256];
        switch (kind) {
        case STORAGE_KIND_HOST:
            snprintf(filename, sizeof(filename), "history/host-%s.bin", date);
            break;
        case STORAGE_KIND_DISK:
            snprintf(filename, sizeof(filename), "history/disk-%s-%s.bin",
                     use_series, date);
            break;
        case STORAGE_KIND_MOUNT:
            snprintf(filename, sizeof(filename), "history/mount-%s-%s.bin",
                     use_series, date);
            break;
        case STORAGE_KIND_SERVICE:
            snprintf(filename, sizeof(filename), "history/svc-%s-%s.bin",
                     use_series, date);
            break;
        }
        if (path_join(path, sizeof(path), storage_dir, filename) != 0) {
            return STORAGE_ERR_INVALID;
        }
        int rc = read_file_stream(path, magic, rec_size, start, end, cb, user,
                                  stats);
        if (rc != STORAGE_OK) return rc;
        if (i + 1 < days) {
            char next[STORAGE_DATE_LEN];
            if (util_date_add_days(date, 1, next) != 0) {
                return STORAGE_ERR_INVALID;
            }
            memcpy(date, next, sizeof(date));
        }
    }
    return STORAGE_OK;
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

/* ---------------- date / series listing ---------------- */

static int has_suffix(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    return sl >= xl && strcmp(s + sl - xl, suffix) == 0;
}

static int parse_history_date(const char *name, char out_date[STORAGE_DATE_LEN]) {
    size_t len = strlen(name);
    if (len < 12 || !has_suffix(name, ".bin")) return 0;
    char date[STORAGE_DATE_LEN];
    memcpy(date, name + len - 12, 8);
    date[8] = '\0';
    if (!util_date_valid(date)) return 0;
    if (out_date) memcpy(out_date, date, STORAGE_DATE_LEN);
    return 1;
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

static int build_series_prefix(storage_kind_t kind, const char *name,
                               char *out, size_t outsz) {
    if (kind == STORAGE_KIND_HOST) {
        snprintf(out, outsz, "host-");
        return 0;
    }
    if (!name) return -1;
    if (kind == STORAGE_KIND_DISK) {
        if (!valid_device_name(name)) return -1;
        snprintf(out, outsz, "disk-%s-", name);
        return 0;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(name, norm) != 0) return -1;
    if (kind == STORAGE_KIND_MOUNT) {
        snprintf(out, outsz, "mount-%s-", norm);
        return 0;
    }
    snprintf(out, outsz, "svc-%s-", norm);
    return 0;
}

int storage_list_dates(const char *storage_dir, storage_kind_t kind,
                       const char *name, storage_date_cb_t cb, void *user) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    char prefix[256];
    if (build_series_prefix(kind, name, prefix, sizeof(prefix)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char dirpath[STORAGE_PATH_MAX];
    if (path_join(dirpath, sizeof(dirpath), storage_dir, "history") != 0) {
        return STORAGE_ERR_INVALID;
    }
    DIR *dir = opendir(dirpath);
    if (!dir) {
        if (errno == ENOENT) return STORAGE_OK;
        return STORAGE_ERR_IO;
    }
    strlist_t dates;
    memset(&dates, 0, sizeof(dates));
    size_t plen = strlen(prefix);
    struct dirent *ent;
    int rc = STORAGE_OK;
    while ((ent = readdir(dir)) != NULL) {
        const char *fn = ent->d_name;
        if (strncmp(fn, prefix, plen) != 0) continue;
        char date[STORAGE_DATE_LEN];
        if (!parse_history_date(fn, date)) continue;
        if (strlen(fn) != plen + 8 + 4) continue;
        if (!util_date_valid(date)) continue;
        if (strlist_contains(&dates, date)) continue;
        rc = strlist_add(&dates, date);
        if (rc != STORAGE_OK) break;
    }
    closedir(dir);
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

int storage_list_series(const char *storage_dir, storage_kind_t kind,
                        storage_series_cb_t cb, void *user) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    if (kind == STORAGE_KIND_HOST) return STORAGE_OK;
    char dirpath[STORAGE_PATH_MAX];
    if (path_join(dirpath, sizeof(dirpath), storage_dir, "history") != 0) {
        return STORAGE_ERR_INVALID;
    }
    DIR *dir = opendir(dirpath);
    if (!dir) {
        if (errno == ENOENT) return STORAGE_OK;
        return STORAGE_ERR_IO;
    }
    const char *prefix = storage_kind_filename_prefix(kind);
    size_t plen = strlen(prefix);
    strlist_t names;
    memset(&names, 0, sizeof(names));
    struct dirent *ent;
    int rc = STORAGE_OK;
    while ((ent = readdir(dir)) != NULL) {
        const char *fn = ent->d_name;
        if (strncmp(fn, prefix, plen) != 0) continue;
        size_t flen = strlen(fn);
        if (flen <= plen + 13 || !has_suffix(fn, ".bin")) continue;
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
            if (!valid_device_name(name)) continue;
        } else if (!storage_is_hash_hex(name)) {
            continue;
        }
        if (strlist_contains(&names, name)) continue;
        rc = strlist_add(&names, name);
        if (rc != STORAGE_OK) break;
    }
    closedir(dir);
    if (rc != STORAGE_OK) {
        strlist_free(&names);
        return rc;
    }
    if (names.count > 1) {
        qsort(names.items, names.count, sizeof(char *), cmp_str_ptr);
    }
    for (size_t i = 0; i < names.count; i++) {
        int crc = cb(names.items[i], user);
        if (crc != 0) {
            strlist_free(&names);
            return crc;
        }
    }
    strlist_free(&names);
    return STORAGE_OK;
}

/* ---------------- dynamic string buffer ---------------- */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int oom;
} dbuf_t;

static void dbuf_init(dbuf_t *b) {
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static void dbuf_free(dbuf_t *b) {
    free(b->buf);
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

static int dbuf_reserve(dbuf_t *b, size_t extra) {
    if (b->oom) return -1;
    if (b->len + extra + 1 <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 128;
    while (ncap < b->len + extra + 1) ncap *= 2;
    char *nbuf = realloc(b->buf, ncap);
    if (!nbuf) {
        b->oom = 1;
        return -1;
    }
    b->buf = nbuf;
    b->cap = ncap;
    return 0;
}

static void dbuf_append_n(dbuf_t *b, const char *s, size_t n) {
    if (dbuf_reserve(b, n) != 0) return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void dbuf_puts(dbuf_t *b, const char *s) {
    if (!s) return;
    dbuf_append_n(b, s, strlen(s));
}

static void dbuf_putc(dbuf_t *b, char c) {
    dbuf_append_n(b, &c, 1);
}

static void dbuf_appendf(dbuf_t *b, const char *fmt, ...) {
    if (b->oom) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    if (dbuf_reserve(b, (size_t)need) == 0) {
        vsnprintf(b->buf + b->len, (size_t)need + 1, fmt, ap2);
        b->len += (size_t)need;
    }
    va_end(ap2);
}

static void dbuf_json_escape(dbuf_t *b, const char *s) {
    if (!s) return;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"':
            dbuf_puts(b, "\\\"");
            break;
        case '\\':
            dbuf_puts(b, "\\\\");
            break;
        case '\b':
            dbuf_puts(b, "\\b");
            break;
        case '\f':
            dbuf_puts(b, "\\f");
            break;
        case '\n':
            dbuf_puts(b, "\\n");
            break;
        case '\r':
            dbuf_puts(b, "\\r");
            break;
        case '\t':
            dbuf_puts(b, "\\t");
            break;
        default:
            if (c < 0x20 || c == 0x7f) {
                dbuf_appendf(b, "\\u%04x", (unsigned)c);
            } else {
                dbuf_putc(b, (char)c);
            }
            break;
        }
    }
}

/* ---------------- meta TSV ---------------- */

static void tsv_escape_into(dbuf_t *b, const char *s) {
    if (!s) return;
    for (const char *p = s; *p; p++) {
        switch (*p) {
        case '\\':
            dbuf_puts(b, "\\\\");
            break;
        case '\t':
            dbuf_puts(b, "\\t");
            break;
        case '\n':
            dbuf_puts(b, "\\n");
            break;
        case '\r':
            dbuf_puts(b, "\\r");
            break;
        default:
            dbuf_putc(b, *p);
            break;
        }
    }
}

static void tsv_unescape_into(const char *src, size_t len, char *out,
                              size_t outsz) {
    if (!out || outsz == 0) return;
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < outsz; i++) {
        char c = src[i];
        if (c == '\\' && i + 1 < len) {
            char e = src[++i];
            if (e == 't') {
                out[o++] = '\t';
            } else if (e == 'n') {
                out[o++] = '\n';
            } else if (e == 'r') {
                out[o++] = '\r';
            } else if (e == '\\') {
                out[o++] = '\\';
            } else {
                out[o++] = e;
            }
        } else {
            out[o++] = c;
        }
    }
    out[o] = '\0';
}

typedef struct {
    char **cols;
    size_t count;
    size_t cap;
} tsv_fields_t;

static void tsv_fields_free(tsv_fields_t *f) {
    for (size_t i = 0; i < f->count; i++) free(f->cols[i]);
    free(f->cols);
    memset(f, 0, sizeof(*f));
}

static int tsv_fields_push(tsv_fields_t *f, const char *s, size_t len) {
    if (f->count == f->cap) {
        size_t ncap = f->cap ? f->cap * 2 : 8;
        char **n = realloc(f->cols, ncap * sizeof(char *));
        if (!n) return -1;
        f->cols = n;
        f->cap = ncap;
    }
    char *copy = malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, s, len);
    copy[len] = '\0';
    f->cols[f->count++] = copy;
    return 0;
}

static int parse_tsv_line(const char *line, tsv_fields_t *out) {
    memset(out, 0, sizeof(*out));
    const char *p = line;
    for (;;) {
        const char *tab = strchr(p, '\t');
        size_t len = tab ? (size_t)(tab - p) : strlen(p);
        if (tsv_fields_push(out, p, len) != 0) {
            tsv_fields_free(out);
            return -1;
        }
        if (!tab) break;
        p = tab + 1;
    }
    return 0;
}

static int load_tsv(const char *path, tsv_fields_t **out_rows, size_t *out_count) {
    *out_rows = NULL;
    *out_count = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno == ENOENT) return STORAGE_OK;
        return STORAGE_ERR_IO;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    tsv_fields_t *rows = NULL;
    size_t count = 0, rcap = 0;
    int rc = STORAGE_OK;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        if (nread == 0) continue;
        tsv_fields_t fields;
        if (parse_tsv_line(line, &fields) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
        if (count == rcap) {
            size_t ncap = rcap ? rcap * 2 : 16;
            tsv_fields_t *nr = realloc(rows, ncap * sizeof(tsv_fields_t));
            if (!nr) {
                tsv_fields_free(&fields);
                rc = STORAGE_ERR_NOMEM;
                break;
            }
            rows = nr;
            rcap = ncap;
        }
        rows[count++] = fields;
    }
    if (ferror(fp) && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    free(line);
    fclose(fp);
    if (rc != STORAGE_OK) {
        for (size_t i = 0; i < count; i++) tsv_fields_free(&rows[i]);
        free(rows);
        return rc;
    }
    *out_rows = rows;
    *out_count = count;
    return STORAGE_OK;
}

static void free_tsv_rows(tsv_fields_t *rows, size_t count) {
    for (size_t i = 0; i < count; i++) tsv_fields_free(&rows[i]);
    free(rows);
}

static int write_atomic_text(const char *path, const char *content,
                             size_t len) {
    char tmp[STORAGE_PATH_MAX + 64];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) return STORAGE_ERR_INVALID;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return STORAGE_ERR_IO;
    int rc = STORAGE_OK;
    if (write_all_fd(fd, (const uint8_t *)content, len) != 0) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK && fsync(fd) != 0) rc = STORAGE_ERR_IO;
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc != STORAGE_OK) {
        unlink(tmp);
        return rc;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return STORAGE_ERR_IO;
    }
    return STORAGE_OK;
}

static int meta_paths(const char *storage_dir, char *mounts, size_t msz,
                      char *services, size_t ssz) {
    if (path_join(mounts, msz, storage_dir, "meta/mounts.tsv") != 0) {
        return -1;
    }
    if (path_join(services, ssz, storage_dir, "meta/services.tsv") != 0) {
        return -1;
    }
    return 0;
}

static void copy_field(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int parse_mount_row(const tsv_fields_t *f, storage_mount_meta_t *m) {
    if (f->count < 5) return -1;
    char hash[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(f->cols[0], hash) != 0) return -1;
    memset(m, 0, sizeof(*m));
    copy_field(m->hash, sizeof(m->hash), hash);
    tsv_unescape_into(f->cols[1], strlen(f->cols[1]), m->key, sizeof(m->key));
    tsv_unescape_into(f->cols[2], strlen(f->cols[2]), m->mount,
                      sizeof(m->mount));
    tsv_unescape_into(f->cols[3], strlen(f->cols[3]), m->device,
                      sizeof(m->device));
    tsv_unescape_into(f->cols[4], strlen(f->cols[4]), m->fstype,
                      sizeof(m->fstype));
    return 0;
}

static int parse_service_row(const tsv_fields_t *f, storage_service_meta_t *s) {
    if (f->count < 3) return -1;
    char hash[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(f->cols[0], hash) != 0) return -1;
    memset(s, 0, sizeof(*s));
    copy_field(s->hash, sizeof(s->hash), hash);
    tsv_unescape_into(f->cols[1], strlen(f->cols[1]), s->path,
                      sizeof(s->path));
    tsv_unescape_into(f->cols[2], strlen(f->cols[2]), s->name, sizeof(s->name));
    return 0;
}

static int rewrite_mounts_file(const char *path,
                               const storage_mount_meta_t *entries,
                               size_t count) {
    dbuf_t b;
    dbuf_init(&b);
    for (size_t i = 0; i < count; i++) {
        tsv_escape_into(&b, entries[i].hash);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].key);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].mount);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].device);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].fstype);
        dbuf_putc(&b, '\n');
    }
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = write_atomic_text(path, b.buf ? b.buf : "", b.len);
    }
    dbuf_free(&b);
    return rc;
}

static int rewrite_services_file(const char *path,
                                 const storage_service_meta_t *entries,
                                 size_t count) {
    dbuf_t b;
    dbuf_init(&b);
    for (size_t i = 0; i < count; i++) {
        tsv_escape_into(&b, entries[i].hash);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].path);
        dbuf_putc(&b, '\t');
        tsv_escape_into(&b, entries[i].name);
        dbuf_putc(&b, '\n');
    }
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = write_atomic_text(path, b.buf ? b.buf : "", b.len);
    }
    dbuf_free(&b);
    return rc;
}

int storage_meta_upsert_mounts(const char *storage_dir,
                               const storage_mount_meta_t *items, size_t count) {
    if (!storage_dir || (count > 0 && !items)) return STORAGE_ERR_INVALID;
    char mounts_path[STORAGE_PATH_MAX], services_path[STORAGE_PATH_MAX];
    if (meta_paths(storage_dir, mounts_path, sizeof(mounts_path),
                   services_path, sizeof(services_path)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char errbuf[256];
    if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) != STORAGE_OK) {
        return STORAGE_ERR_IO;
    }
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv(mounts_path, &rows, &row_count);
    if (rc != STORAGE_OK) return rc;
    storage_mount_meta_t *entries = malloc((row_count + count + 1) *
                                           sizeof(storage_mount_meta_t));
    if (!entries) {
        free_tsv_rows(rows, row_count);
        return STORAGE_ERR_NOMEM;
    }
    size_t n = 0;
    for (size_t i = 0; i < row_count; i++) {
        storage_mount_meta_t m;
        if (parse_mount_row(&rows[i], &m) != 0) continue;
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, m.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            entries[found] = m;
        } else {
            entries[n++] = m;
        }
    }
    free_tsv_rows(rows, row_count);
    int changed = 0;
    for (size_t i = 0; i < count; i++) {
        if (!storage_is_hash_hex(items[i].hash)) {
            rc = STORAGE_ERR_INVALID;
            break;
        }
        storage_mount_meta_t normalized = items[i];
        for (int k = 0; k < 16; k++) {
            normalized.hash[k] =
                (char)tolower((unsigned char)normalized.hash[k]);
        }
        normalized.hash[16] = '\0';
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, normalized.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            if (memcmp(&entries[found], &normalized, sizeof(normalized)) != 0) {
                entries[found] = normalized;
                changed = 1;
            }
        } else {
            entries[n++] = normalized;
            changed = 1;
        }
    }
    if (rc == STORAGE_OK && changed) {
        rc = rewrite_mounts_file(mounts_path, entries, n);
    }
    free(entries);
    return rc;
}

int storage_meta_upsert_services(const char *storage_dir,
                                 const storage_service_meta_t *items,
                                 size_t count) {
    if (!storage_dir || (count > 0 && !items)) return STORAGE_ERR_INVALID;
    char mounts_path[STORAGE_PATH_MAX], services_path[STORAGE_PATH_MAX];
    if (meta_paths(storage_dir, mounts_path, sizeof(mounts_path),
                   services_path, sizeof(services_path)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    char errbuf[256];
    if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) != STORAGE_OK) {
        return STORAGE_ERR_IO;
    }
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv(services_path, &rows, &row_count);
    if (rc != STORAGE_OK) return rc;
    storage_service_meta_t *entries = malloc((row_count + count + 1) *
                                             sizeof(storage_service_meta_t));
    if (!entries) {
        free_tsv_rows(rows, row_count);
        return STORAGE_ERR_NOMEM;
    }
    size_t n = 0;
    for (size_t i = 0; i < row_count; i++) {
        storage_service_meta_t s;
        if (parse_service_row(&rows[i], &s) != 0) continue;
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, s.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            entries[found] = s;
        } else {
            entries[n++] = s;
        }
    }
    free_tsv_rows(rows, row_count);
    int changed = 0;
    for (size_t i = 0; i < count; i++) {
        if (!storage_is_hash_hex(items[i].hash)) {
            rc = STORAGE_ERR_INVALID;
            break;
        }
        storage_service_meta_t normalized = items[i];
        for (int k = 0; k < 16; k++) {
            normalized.hash[k] =
                (char)tolower((unsigned char)normalized.hash[k]);
        }
        normalized.hash[16] = '\0';
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, normalized.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            if (memcmp(&entries[found], &normalized, sizeof(normalized)) != 0) {
                entries[found] = normalized;
                changed = 1;
            }
        } else {
            entries[n++] = normalized;
            changed = 1;
        }
    }
    if (rc == STORAGE_OK && changed) {
        rc = rewrite_services_file(services_path, entries, n);
    }
    free(entries);
    return rc;
}

int storage_meta_lookup_mount(const char *storage_dir, const char *hash,
                              storage_mount_meta_t *out) {
    if (!storage_dir || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    char mounts_path[STORAGE_PATH_MAX], services_path[STORAGE_PATH_MAX];
    if (meta_paths(storage_dir, mounts_path, sizeof(mounts_path),
                   services_path, sizeof(services_path)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv(mounts_path, &rows, &row_count);
    if (rc != STORAGE_OK) return rc;
    int found = 0;
    for (size_t i = 0; i < row_count; i++) {
        storage_mount_meta_t m;
        if (parse_mount_row(&rows[i], &m) != 0) continue;
        if (strcmp(m.hash, norm) == 0) {
            if (out) *out = m;
            found = 1;
            break;
        }
    }
    free_tsv_rows(rows, row_count);
    return found;
}

int storage_meta_lookup_service(const char *storage_dir, const char *hash,
                                storage_service_meta_t *out) {
    if (!storage_dir || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    if (normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    char mounts_path[STORAGE_PATH_MAX], services_path[STORAGE_PATH_MAX];
    if (meta_paths(storage_dir, mounts_path, sizeof(mounts_path),
                   services_path, sizeof(services_path)) != 0) {
        return STORAGE_ERR_INVALID;
    }
    tsv_fields_t *rows = NULL;
    size_t row_count = 0;
    int rc = load_tsv(services_path, &rows, &row_count);
    if (rc != STORAGE_OK) return rc;
    int found = 0;
    for (size_t i = 0; i < row_count; i++) {
        storage_service_meta_t s;
        if (parse_service_row(&rows[i], &s) != 0) continue;
        if (strcmp(s.hash, norm) == 0) {
            if (out) *out = s;
            found = 1;
            break;
        }
    }
    free_tsv_rows(rows, row_count);
    return found;
}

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
    const char *use_level = valid_event_level(level) ? level : "info";
    char iso[64];
    util_format_local_iso8601(ts, iso, sizeof(iso));
    dbuf_t b;
    dbuf_init(&b);
    dbuf_appendf(&b, "{\"ts\":%lld,\"time\":\"", (long long)ts);
    dbuf_json_escape(&b, iso);
    dbuf_puts(&b, "\",\"type\":\"");
    dbuf_json_escape(&b, type);
    dbuf_puts(&b, "\",\"level\":\"");
    dbuf_json_escape(&b, use_level);
    dbuf_puts(&b, "\",\"message\":\"");
    dbuf_json_escape(&b, message ? message : "");
    dbuf_putc(&b, '"');
    if (extra) {
        if (extra->rule) {
            dbuf_puts(&b, ",\"rule\":\"");
            dbuf_json_escape(&b, extra->rule);
            dbuf_putc(&b, '"');
        }
        if (extra->alert_level) {
            dbuf_puts(&b, ",\"alert_level\":\"");
            dbuf_json_escape(&b, extra->alert_level);
            dbuf_putc(&b, '"');
        }
        if (extra->has_value) {
            if (isfinite(extra->value)) {
                dbuf_appendf(&b, ",\"value\":%.6g", extra->value);
            } else {
                dbuf_puts(&b, ",\"value\":null");
            }
        }
        if (extra->has_threshold) {
            if (isfinite(extra->threshold)) {
                dbuf_appendf(&b, ",\"threshold\":%.6g", extra->threshold);
            } else {
                dbuf_puts(&b, ",\"threshold\":null");
            }
        }
        if (extra->has_duration) {
            if (isfinite(extra->duration_seconds)) {
                dbuf_appendf(&b, ",\"duration_seconds\":%.3f",
                             extra->duration_seconds);
            } else {
                dbuf_puts(&b, ",\"duration_seconds\":null");
            }
        }
        if (extra->has_gap_seconds && isfinite(extra->gap_seconds)) {
            dbuf_appendf(&b, ",\"gap_seconds\":%.3f", extra->gap_seconds);
        }
        if (extra->has_delta_seconds && isfinite(extra->delta_seconds)) {
            dbuf_appendf(&b, ",\"delta_seconds\":%.3f", extra->delta_seconds);
        }
        if (extra->has_reason) {
            dbuf_puts(&b, ",\"reason\":\"");
            dbuf_json_escape(&b, extra->reason ? extra->reason : "");
            dbuf_putc(&b, '"');
        }
        if (extra->has_counts) {
            dbuf_appendf(&b,
                         ",\"history_removed\":%zu,\"events_removed\":%zu,"
                         "\"reports_removed\":%zu,\"meta_removed\":%zu",
                         extra->history_removed, extra->events_removed,
                         extra->reports_removed, extra->meta_removed);
        }
    }
    dbuf_puts(&b, "}\n");
    if (b.oom) {
        dbuf_free(&b);
        return STORAGE_ERR_NOMEM;
    }
    char date[STORAGE_DATE_LEN];
    util_format_local_date(ts, date);
    char rel[128];
    snprintf(rel, sizeof(rel), "events/events-%s.log", date);
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), storage_dir, rel) != 0) {
        dbuf_free(&b);
        return STORAGE_ERR_INVALID;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0 && errno == ENOENT) {
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            dbuf_free(&b);
            return STORAGE_ERR_IO;
        }
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    }
    if (fd < 0) {
        dbuf_free(&b);
        return STORAGE_ERR_IO;
    }
    int rc = STORAGE_OK;
    if (write_all_fd(fd, (const uint8_t *)b.buf, b.len) != 0) {
        rc = STORAGE_ERR_IO;
    } else if (fsync(fd) != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (close(fd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    dbuf_free(&b);
    return rc;
}

int storage_read_event_lines(const char *storage_dir, int64_t start,
                             int64_t end, storage_event_line_cb_t cb,
                             void *user, storage_read_stats_t *stats) {
    if (!storage_dir || !cb) return STORAGE_ERR_INVALID;
    char start_date[STORAGE_DATE_LEN], end_date[STORAGE_DATE_LEN];
    int64_t days = date_range_for(storage_dir, start, end, start_date,
                                  end_date);
    if (days <= 0) return STORAGE_ERR_INVALID;
    char date[STORAGE_DATE_LEN];
    memcpy(date, start_date, sizeof(date));
    for (int64_t i = 0; i < days; i++) {
        char rel[128];
        snprintf(rel, sizeof(rel), "events/events-%s.log", date);
        char path[STORAGE_PATH_MAX];
        if (path_join(path, sizeof(path), storage_dir, rel) != 0) {
            return STORAGE_ERR_INVALID;
        }
        FILE *fp = fopen(path, "rb");
        if (!fp) {
            if (errno == ENOENT) {
                if (stats) stats->files_missing++;
            } else {
                return STORAGE_ERR_IO;
            }
        } else {
            if (stats) stats->files_opened++;
            char *line = NULL;
            size_t cap = 0;
            ssize_t nread;
            while ((nread = getline(&line, &cap, fp)) != -1) {
                while (nread > 0 &&
                       (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
                    line[--nread] = '\0';
                }
                if (nread == 0) continue;
                if (stats) stats->records_read++;
                int crc = cb(line, user);
                if (crc != 0) {
                    free(line);
                    fclose(fp);
                    return crc;
                }
            }
            free(line);
            if (ferror(fp)) {
                fclose(fp);
                return STORAGE_ERR_IO;
            }
            fclose(fp);
        }
        if (i + 1 < days) {
            char next[STORAGE_DATE_LEN];
            if (util_date_add_days(date, 1, next) != 0) {
                return STORAGE_ERR_INVALID;
            }
            memcpy(date, next, sizeof(date));
        }
    }
    return STORAGE_OK;
}

/* ---------------- state file ---------------- */

void storage_state_init(storage_state_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

static void trim_eol(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

int storage_state_load(const char *storage_dir, storage_state_t *st) {
    if (!storage_dir || !st) return STORAGE_ERR_INVALID;
    storage_state_init(st);
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), storage_dir, "state") != 0) {
        return STORAGE_ERR_INVALID;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno == ENOENT) return STORAGE_OK;
        return STORAGE_ERR_IO;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int rc = STORAGE_OK;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        (void)nread;
        trim_eol(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if (strcmp(key, "last_report_date") == 0) {
            copy_field(st->last_report_date, sizeof(st->last_report_date), val);
        } else if (strcmp(key, "pending_report_date") == 0) {
            copy_field(st->pending_report_date,
                       sizeof(st->pending_report_date), val);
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
    free(line);
    fclose(fp);
    return rc;
}

int storage_state_save(const char *storage_dir, const storage_state_t *st) {
    if (!storage_dir || !st) return STORAGE_ERR_INVALID;
    char errbuf[256];
    if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) != STORAGE_OK) {
        return STORAGE_ERR_IO;
    }
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), storage_dir, "state") != 0) {
        return STORAGE_ERR_INVALID;
    }
    dbuf_t b;
    dbuf_init(&b);
    dbuf_appendf(&b, "last_report_date=%s\n", st->last_report_date);
    dbuf_appendf(&b, "pending_report_date=%s\n", st->pending_report_date);
    dbuf_appendf(&b, "report_fail_count=%d\n", st->report_fail_count);
    dbuf_appendf(&b, "report_last_attempt_epoch=%lld\n",
                 (long long)st->report_last_attempt_epoch);
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = write_atomic_text(path, b.buf ? b.buf : "", b.len);
    }
    dbuf_free(&b);
    return rc;
}

/* ---------------- single-instance lock ---------------- */

void storage_lock_init(storage_lock_t *lock) {
    if (!lock) return;
    lock->fd = -1;
    lock->path[0] = '\0';
}

int storage_lock_acquire(const char *storage_dir, storage_lock_t *lock) {
    if (!storage_dir || !lock) return STORAGE_ERR_INVALID;
    storage_lock_init(lock);
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), storage_dir, "lock") != 0) {
        return STORAGE_ERR_INVALID;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0 && errno == ENOENT) {
        char errbuf[256];
        if (storage_ensure_dirs(storage_dir, errbuf, sizeof(errbuf)) !=
            STORAGE_OK) {
            return STORAGE_ERR_IO;
        }
        fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    }
    if (fd < 0) return STORAGE_ERR_IO;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno;
        close(fd);
        if (saved == EWOULDBLOCK || saved == EAGAIN) {
            return STORAGE_ERR_LOCKED;
        }
        return STORAGE_ERR_IO;
    }
    if (ftruncate(fd, 0) == 0) {
        char pidbuf[32];
        int n = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)getpid());
        if (n > 0) (void)!write(fd, pidbuf, (size_t)n);
    }
    lock->fd = fd;
    copy_field(lock->path, sizeof(lock->path), path);
    return STORAGE_OK;
}

void storage_lock_release(storage_lock_t *lock) {
    if (!lock) return;
    if (lock->fd >= 0) {
        close(lock->fd);
        lock->fd = -1;
    }
    lock->path[0] = '\0';
}

/* ---------------- retention cleanup ---------------- */

static int file_date_age_gt(const char *file_date, const char *today,
                            int retention_days) {
    int diff = util_date_diff_days(today, file_date);
    if (diff == INT_MIN) return 0;
    return diff > retention_days;
}

static int unlink_if_old(const char *dirpath, const char *filename,
                         const char *today, int retention_days,
                         int kind, size_t *removed, size_t *errors) {
    const char *date_ptr = NULL;
    char date[STORAGE_DATE_LEN];
    size_t len = strlen(filename);
    if (kind == 0) { /* history: ...-YYYYMMDD.bin */
        if (!parse_history_date(filename, date)) return 0;
        date_ptr = date;
        (void)len;
    } else if (kind == 1) { /* events-YYYYMMDD.log */
        if (len != 19 || strncmp(filename, "events-", 7) != 0 ||
            strcmp(filename + 15, ".log") != 0) {
            return 0;
        }
        memcpy(date, filename + 7, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) return 0;
        date_ptr = date;
    } else { /* report-YYYYMMDD-HHMM.txt */
        if (len != 24 || strncmp(filename, "report-", 7) != 0 ||
            filename[15] != '-' || strcmp(filename + 20, ".txt") != 0) {
            return 0;
        }
        for (int i = 16; i < 20; i++) {
            if (!isdigit((unsigned char)filename[i])) return 0;
        }
        memcpy(date, filename + 7, 8);
        date[8] = '\0';
        if (!util_date_valid(date)) return 0;
        date_ptr = date;
    }
    if (!file_date_age_gt(date_ptr, today, retention_days)) return 0;
    char path[STORAGE_PATH_MAX];
    if (path_join(path, sizeof(path), dirpath, filename) != 0) {
        if (errors) (*errors)++;
        return 0;
    }
    if (unlink(path) == 0) {
        if (removed) (*removed)++;
    } else if (errno != ENOENT) {
        if (errors) (*errors)++;
    }
    return 1;
}

int storage_cleanup(const char *storage_dir, int raw_retention_days,
                    int event_retention_days, int report_retention_days,
                    int64_t now_epoch, storage_cleanup_result_t *result) {
    if (result) memset(result, 0, sizeof(*result));
    if (!storage_dir || raw_retention_days < 1 || event_retention_days < 1 ||
        report_retention_days < 1 || now_epoch < 0) {
        return STORAGE_ERR_INVALID;
    }
    char today[STORAGE_DATE_LEN];
    util_format_local_date(now_epoch, today);
    if (!util_date_valid(today)) return STORAGE_ERR_INVALID;
    size_t history_removed = 0, events_removed = 0, reports_removed = 0;
    size_t errors = 0;

    /* History files. */
    char history_dir[STORAGE_PATH_MAX];
    int history_ok = 0;
    if (path_join(history_dir, sizeof(history_dir), storage_dir, "history") ==
        0) {
        DIR *dir = opendir(history_dir);
        if (dir) {
            history_ok = 1;
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                unlink_if_old(history_dir, ent->d_name, today,
                              raw_retention_days, 0, &history_removed,
                              &errors);
            }
            closedir(dir);
        } else if (errno != ENOENT) {
            errors++;
        }
    }
    /* Event files. */
    char events_dir[STORAGE_PATH_MAX];
    if (path_join(events_dir, sizeof(events_dir), storage_dir, "events") == 0) {
        DIR *dir = opendir(events_dir);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                unlink_if_old(events_dir, ent->d_name, today,
                              event_retention_days, 1, &events_removed,
                              &errors);
            }
            closedir(dir);
        } else if (errno != ENOENT) {
            errors++;
        }
    }
    /* Report archive files. */
    char reports_dir[STORAGE_PATH_MAX];
    if (path_join(reports_dir, sizeof(reports_dir), storage_dir, "reports") ==
        0) {
        DIR *dir = opendir(reports_dir);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                unlink_if_old(reports_dir, ent->d_name, today,
                              report_retention_days, 2, &reports_removed,
                              &errors);
            }
            closedir(dir);
        } else if (errno != ENOENT) {
            errors++;
        }
    }

    /* Meta cleanup: keep only entries referenced by remaining history files. */
    size_t mount_removed = 0, service_removed = 0;
    if (history_ok) {
        strlist_t mount_refs, svc_refs;
        memset(&mount_refs, 0, sizeof(mount_refs));
        memset(&svc_refs, 0, sizeof(svc_refs));
        DIR *dir = opendir(history_dir);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                const char *fn = ent->d_name;
                char date[STORAGE_DATE_LEN];
                if (!parse_history_date(fn, date)) continue;
                size_t len = strlen(fn);
                if (strncmp(fn, "mount-", 6) == 0) {
                    if (len != 6 + 16 + 13 || fn[22] != '-') continue;
                    char hash[STORAGE_HASH_HEX_SIZE];
                    memcpy(hash, fn + 6, 16);
                    hash[16] = '\0';
                    if (storage_is_hash_hex(hash) &&
                        !strlist_contains(&mount_refs, hash)) {
                        if (strlist_add(&mount_refs, hash) ==
                            STORAGE_ERR_NOMEM) {
                            errors++;
                        }
                    }
                } else if (strncmp(fn, "svc-", 4) == 0) {
                    if (len != 4 + 16 + 13 || fn[20] != '-') continue;
                    char hash[STORAGE_HASH_HEX_SIZE];
                    memcpy(hash, fn + 4, 16);
                    hash[16] = '\0';
                    if (storage_is_hash_hex(hash) &&
                        !strlist_contains(&svc_refs, hash)) {
                        if (strlist_add(&svc_refs, hash) ==
                            STORAGE_ERR_NOMEM) {
                            errors++;
                        }
                    }
                }
            }
            closedir(dir);
        }
        /* Mounts meta. */
        char mounts_path[STORAGE_PATH_MAX], services_path[STORAGE_PATH_MAX];
        if (meta_paths(storage_dir, mounts_path, sizeof(mounts_path),
                       services_path, sizeof(services_path)) == 0) {
            tsv_fields_t *rows = NULL;
            size_t row_count = 0;
            if (load_tsv(mounts_path, &rows, &row_count) == STORAGE_OK) {
                storage_mount_meta_t *keep =
                    malloc((row_count + 1) * sizeof(storage_mount_meta_t));
                if (!keep) {
                    errors++;
                } else {
                    size_t n = 0;
                    for (size_t i = 0; i < row_count; i++) {
                        storage_mount_meta_t m;
                        if (parse_mount_row(&rows[i], &m) != 0) continue;
                        if (strlist_contains(&mount_refs, m.hash)) {
                            keep[n++] = m;
                        } else {
                            mount_removed++;
                        }
                    }
                    if (mount_removed > 0) {
                        if (rewrite_mounts_file(mounts_path, keep, n) !=
                            STORAGE_OK) {
                            errors++;
                            mount_removed = 0;
                        }
                    }
                    free(keep);
                }
                free_tsv_rows(rows, row_count);
            }
            rows = NULL;
            row_count = 0;
            if (load_tsv(services_path, &rows, &row_count) == STORAGE_OK) {
                storage_service_meta_t *keep =
                    malloc((row_count + 1) * sizeof(storage_service_meta_t));
                if (!keep) {
                    errors++;
                } else {
                    size_t n = 0;
                    for (size_t i = 0; i < row_count; i++) {
                        storage_service_meta_t s;
                        if (parse_service_row(&rows[i], &s) != 0) continue;
                        if (strlist_contains(&svc_refs, s.hash)) {
                            keep[n++] = s;
                        } else {
                            service_removed++;
                        }
                    }
                    if (service_removed > 0) {
                        if (rewrite_services_file(services_path, keep, n) !=
                            STORAGE_OK) {
                            errors++;
                            service_removed = 0;
                        }
                    }
                    free(keep);
                }
                free_tsv_rows(rows, row_count);
            }
        }
        strlist_free(&mount_refs);
        strlist_free(&svc_refs);
    }

    if (result) {
        result->history_removed = history_removed;
        result->events_removed = events_removed;
        result->reports_removed = reports_removed;
        result->mount_meta_removed = mount_removed;
        result->service_meta_removed = service_removed;
        result->errors = errors;
    }
    return STORAGE_OK;
}
