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

int64_t storage_get_i64_le(const uint8_t *p) {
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
    out->epoch = storage_get_i64_le(in);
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
    out->epoch = storage_get_i64_le(in);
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
    out->epoch = storage_get_i64_le(in);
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
    out->epoch = storage_get_i64_le(in);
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

int storage_normalize_hash_hex(const char *s, char out[STORAGE_HASH_HEX_SIZE]) {
    if (!storage_is_hash_hex(s)) return -1;
    for (int i = 0; i < 16; i++) {
        out[i] = (char)tolower((unsigned char)s[i]);
    }
    out[16] = '\0';
    return 0;
}

int storage_valid_device_name(const char *dev) {
    if (!dev || dev[0] == '\0') return 0;
    size_t len = strlen(dev);
    if (len >= STORAGE_DEVICE_MAX) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)dev[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

int storage_build_history_relname(storage_kind_t kind, const char *series,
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

/*
 * Build the local-date range for [start,end]. Fills start_date/end_date and
 * returns the number of days to iterate (>=1), or -1 when invalid/too long.
 */
int64_t storage_date_range_for(int64_t start, int64_t end,
                              char start_date[STORAGE_DATE_LEN],
                              char end_date[STORAGE_DATE_LEN]) {
    if (start < 0 || end < 0 || start > end) return -1;
    util_format_local_date(start, start_date);
    util_format_local_date(end, end_date);
    if (!util_date_valid(start_date) || !util_date_valid(end_date)) return -1;
    int diff = util_date_diff_days(end_date, start_date);
    if (diff < 0 || diff > 36600) return -1;
    return (int64_t)diff + 1;
}

/* ---------------- date / series listing ---------------- */

int storage_has_suffix(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    return sl >= xl && strcmp(s + sl - xl, suffix) == 0;
}

int storage_parse_history_date(const char *name, char out_date[STORAGE_DATE_LEN]) {
    size_t len = strlen(name);
    if (len < 12 || !storage_has_suffix(name, ".bin")) return 0;
    char date[STORAGE_DATE_LEN];
    memcpy(date, name + len - 12, 8);
    date[8] = '\0';
    if (!util_date_valid(date)) return 0;
    if (out_date) memcpy(out_date, date, STORAGE_DATE_LEN);
    return 1;
}

int storage_build_series_prefix(storage_kind_t kind, const char *name,
                               char *out, size_t outsz) {
    if (kind == STORAGE_KIND_HOST) {
        snprintf(out, outsz, "host-");
        return 0;
    }
    if (!name) return -1;
    if (kind == STORAGE_KIND_DISK) {
        if (!storage_valid_device_name(name)) return -1;
        snprintf(out, outsz, "disk-%s-", name);
        return 0;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (storage_normalize_hash_hex(name, norm) != 0) return -1;
    if (kind == STORAGE_KIND_MOUNT) {
        snprintf(out, outsz, "mount-%s-", norm);
        return 0;
    }
    snprintf(out, outsz, "svc-%s-", norm);
    return 0;
}
