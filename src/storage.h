#ifndef MTRTOOL_STORAGE_H
#define MTRTOOL_STORAGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mtrtool v0.4a fixed-size binary history storage + event log + meta + state.
 *
 * Architecture reference: docs/architecture-v0.4.md sections 3 and 5.
 *
 * Directory layout under [storage] dir (directories 0700, files 0600):
 *   lock                          flock(LOCK_EX|LOCK_NB) single-instance lock
 *   state                         key=value text state (report dates/retries)
 *   history/host-YYYYMMDD.bin     host core metrics (one record per raw tick)
 *   history/disk-<dev>-YYYYMMDD.bin
 *   history/mount-<hash>-YYYYMMDD.bin
 *   history/svc-<hash>-YYYYMMDD.bin
 *   meta/mounts.tsv               hash \t mount_key \t mount \t device \t fstype
 *   meta/services.tsv             hash \t cgroup_path \t display_name
 *   events/events-YYYYMMDD.log    JSONL event log (one valid JSON per line)
 *   reports/report-YYYYMMDD-HHMM.txt
 *
 * File format (little-endian, explicit serialization; no C struct padding):
 *   Header (20 bytes): magic[8] | u32 version=1 | u32 record_size | u32 reserved
 *   Record 0..N: fixed-size little-endian records; each record starts with
 *   int64 epoch seconds (local date for file selection is computed from it).
 *
 * Record sizes and layouts:
 *   host (144 B): epoch i64, then 17 IEEE-754 doubles in this order:
 *     cpu_pct, mem_used_mb, mem_total_mb, mem_util_pct, swap_used_mb,
 *     swap_total_mb, swap_util_pct, net_public_tx_mbps, net_internal_tx_mbps,
 *     disk_read_kbps, disk_write_kbps, io_await_ms, io_svctm_ms, io_busy_pct,
 *     load1, load5, load15
 *   disk (48 B): epoch i64, then doubles: read_kbps, write_kbps, await_ms,
 *     svctm_ms, busy_pct
 *   mount (44 B): epoch i64, then doubles: used_bytes, total_bytes,
 *     avail_bytes, use_pct, then u32 flags (bit 0 = stale)
 *   service (44 B): epoch i64, then u32 tasks, then doubles: cpu_pct,
 *     memory_bytes, input_bps, output_bps
 *
 * Unavailable numeric values are encoded as IEEE-754 NaN and decoded as NAN;
 * callers must use isfinite().
 *
 * Writes append with O_APPEND (one write() per record, no per-record fsync);
 * the file header is written when a date file is first created. Reads ignore a
 * trailing incomplete record and skip files whose header magic/version/
 * record_size does not match (counted in stats->files_corrupt).
 */

#define STORAGE_PATH_MAX 4096
#define STORAGE_MAGIC_LEN 8
#define STORAGE_HEADER_SIZE 20
#define STORAGE_VERSION 1u
#define STORAGE_HASH_HEX_SIZE 17
#define STORAGE_MOUNT_KEY_MAX 4096
#define STORAGE_MOUNT_LABEL_MAX 128
#define STORAGE_DEVICE_MAX 64
#define STORAGE_FSTYPE_MAX 32
#define STORAGE_SERVICE_PATH_MAX 4096
#define STORAGE_SERVICE_NAME_MAX 128
#define STORAGE_DATE_LEN 9

/*
 * Resource limits for line-oriented text inputs (meta TSV, event JSONL, state
 * key=value). A physical line longer than the limit is rejected/skipped as a
 * whole (never silently truncated into a valid-looking prefix); readers use a
 * stack-bounded streaming line buffer that drains overlong lines without
 * retaining them, then the line is not parsed.
 */
#define STORAGE_LINE_MAX 32768
#define STORAGE_STATE_LINE_MAX 16384

/*
 * Bounded wait for history/event writer flock() acquisition (milliseconds).
 * On timeout or signal interruption the append is skipped and returns
 * STORAGE_ERR_LOCKED without modifying the existing file, so sampling and
 * shutdown are never blocked by an externally held lock.
 */
#define STORAGE_APPEND_LOCK_WAIT_MS 200

#define STORAGE_HOST_RECORD_SIZE 144
#define STORAGE_DISK_RECORD_SIZE 48
#define STORAGE_MOUNT_RECORD_SIZE 44
#define STORAGE_SERVICE_RECORD_SIZE 44

#define STORAGE_MAGIC_HOST "MTRHOST1"
#define STORAGE_MAGIC_DISK "MTRDISK1"
#define STORAGE_MAGIC_MOUNT "MTRMNT01"
#define STORAGE_MAGIC_SERVICE "MTRSVC01"

#define STORAGE_MOUNT_FLAG_STALE 1u

typedef enum {
    STORAGE_OK = 0,
    STORAGE_ERR_INVALID = -101,
    STORAGE_ERR_IO = -102,
    STORAGE_ERR_MAGIC = -103,
    STORAGE_ERR_VERSION = -104,
    STORAGE_ERR_RECORD_SIZE = -105,
    STORAGE_ERR_LOCKED = -106,
    STORAGE_ERR_NOMEM = -107,
    STORAGE_ERR_NO_DATA = -108,
    STORAGE_ERR_CORRUPT = -109
} storage_status_t;

typedef enum {
    STORAGE_KIND_HOST = 0,
    STORAGE_KIND_DISK,
    STORAGE_KIND_MOUNT,
    STORAGE_KIND_SERVICE
} storage_kind_t;

/* Human-readable English description of a storage status code. */
const char *storage_strerror(int code);
const char *storage_kind_magic(storage_kind_t kind);
uint32_t storage_record_size(storage_kind_t kind);
const char *storage_kind_filename_prefix(storage_kind_t kind);

/* ---------------- records and explicit little-endian codec ---------------- */

typedef struct {
    int64_t epoch;
    double cpu_pct;
    double mem_used_mb;
    double mem_total_mb;
    double mem_util_pct;
    double swap_used_mb;
    double swap_total_mb;
    double swap_util_pct;
    double net_public_tx_mbps;
    double net_internal_tx_mbps;
    double disk_read_kbps;
    double disk_write_kbps;
    double io_await_ms;
    double io_svctm_ms;
    double io_busy_pct;
    double load1;
    double load5;
    double load15;
} storage_host_record_t;

typedef struct {
    int64_t epoch;
    double read_kbps;
    double write_kbps;
    double await_ms;
    double svctm_ms;
    double busy_pct;
} storage_disk_record_t;

typedef struct {
    int64_t epoch;
    double used_bytes;
    double total_bytes;
    double avail_bytes;
    double use_pct;
    uint32_t flags;
} storage_mount_record_t;

typedef struct {
    int64_t epoch;
    uint32_t tasks;
    double cpu_pct;
    double memory_bytes;
    double input_bps;
    double output_bps;
} storage_service_record_t;

void storage_host_encode(const storage_host_record_t *rec,
                         uint8_t out[STORAGE_HOST_RECORD_SIZE]);
int storage_host_decode(const uint8_t in[STORAGE_HOST_RECORD_SIZE],
                        storage_host_record_t *out);
void storage_disk_encode(const storage_disk_record_t *rec,
                         uint8_t out[STORAGE_DISK_RECORD_SIZE]);
int storage_disk_decode(const uint8_t in[STORAGE_DISK_RECORD_SIZE],
                        storage_disk_record_t *out);
void storage_mount_encode(const storage_mount_record_t *rec,
                          uint8_t out[STORAGE_MOUNT_RECORD_SIZE]);
int storage_mount_decode(const uint8_t in[STORAGE_MOUNT_RECORD_SIZE],
                         storage_mount_record_t *out);
void storage_service_encode(const storage_service_record_t *rec,
                            uint8_t out[STORAGE_SERVICE_RECORD_SIZE]);
int storage_service_decode(const uint8_t in[STORAGE_SERVICE_RECORD_SIZE],
                           storage_service_record_t *out);

void storage_header_encode(const char magic[STORAGE_MAGIC_LEN],
                           uint32_t record_size, uint32_t reserved,
                           uint8_t out[STORAGE_HEADER_SIZE]);

/*
 * Decode and validate a file header. Checks magic first, then version==1,
 * then record_size. Returns STORAGE_OK, STORAGE_ERR_MAGIC,
 * STORAGE_ERR_VERSION or STORAGE_ERR_RECORD_SIZE.
 */
int storage_header_decode(const uint8_t in[STORAGE_HEADER_SIZE],
                          const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          uint32_t *out_reserved);

/* ---------------- hashing (FNV-1a 64-bit) ---------------- */

/*
 * Stable hash used for mount/service file names and meta keys:
 * FNV-1a 64-bit (offset basis 14695981039346656037, prime 1099511628211),
 * represented as 16 lowercase hexadecimal characters. For services the input
 * is the cgroup v2 path relative to the cgroup root (e.g. "system.slice/x.service");
 * for mounts it is the full unescaped mount_key identity string.
 */
uint64_t storage_hash_fnv1a64(const char *data);
void storage_hash_hex(const char *data, char out[STORAGE_HASH_HEX_SIZE]);
int storage_is_hash_hex(const char *s);

/* ---------------- directories / append ---------------- */

/*
 * Create storage dir and history/, meta/, events/, reports/ as needed (0700)
 * and verify the dir is writable/executable. On failure returns STORAGE_ERR_IO
 * and fills errbuf (English detail) when provided.
 */
int storage_ensure_dirs(const char *storage_dir, char *errbuf,
                        size_t errbuf_sz);

/* Open the storage root after validating every path component (no symlink
 * components) and checking the protected root dev/ino identity established
 * when the daemon/report lock was acquired. Returns -1 with errno on error. */
int storage_open_root(const char *storage_dir);
/* Return 1 when the validated path storage_dir still resolves to the same
 * directory identity (dev/ino) as the held rootfd, 0 when the path was
 * replaced/removed or is no longer safe. Used by export to fail safely when
 * the storage root changes under a held handle. */
int storage_root_identity_matches(const char *storage_dir, int rootfd);

/*
 * Active-root helpers for a lock holder in this process (the parent process
 * of a report attempt owns report.lock and its pinned validated root dirfd
 * for the whole attempt; children inherit a dup directly, never via
 * SCM_RIGHTS handoff):
 *  - storage_active_root_dup_fd() duplicates this process's pinned root dirfd
 *    for storage_dir (or fails with ESTALE when no registration exists).
 *  - storage_active_root_release() drops one reference to a registration
 *    previously created for the normalized path.
 */
int storage_active_root_dup_fd(const char *storage_dir);
void storage_active_root_release(const char *norm_path);

/*
 * Append one record to the local-date history file selected by rec->epoch.
 * Device names must be non-empty and contain only [A-Za-z0-9._-] (max 63
 * chars); hash_hex must be 16 lowercase hex characters. Returns STORAGE_OK or
 * a negative storage status.
 */
int storage_append_host(const char *storage_dir,
                        const storage_host_record_t *rec);
int storage_append_disk(const char *storage_dir, const char *device,
                        const storage_disk_record_t *rec);
int storage_append_mount(const char *storage_dir, const char *hash_hex,
                         const storage_mount_record_t *rec);
int storage_append_service(const char *storage_dir, const char *hash_hex,
                           const storage_service_record_t *rec);

/*
 * Validate an existing history file header. Fills optional outputs. Returns
 * STORAGE_OK, STORAGE_ERR_IO (cannot open), STORAGE_ERR_CORRUPT (too short),
 * STORAGE_ERR_MAGIC, STORAGE_ERR_VERSION or STORAGE_ERR_RECORD_SIZE.
 */
int storage_validate_file(const char *path, const char *expected_magic,
                          uint32_t expected_record_size,
                          uint32_t *out_version, uint32_t *out_record_size,
                          size_t *out_file_size);

/* ---------------- streaming range reads ---------------- */

typedef struct {
    size_t files_opened;
    size_t files_missing;
    size_t files_unreadable;
    size_t files_corrupt;
    size_t records_read;
    size_t records_in_range;
    size_t trailing_partial_bytes;
    size_t lines_rejected;
} storage_read_stats_t;

void storage_read_stats_reset(storage_read_stats_t *stats);

typedef int (*storage_host_cb_t)(const storage_host_record_t *rec, void *user);
typedef int (*storage_disk_cb_t)(const storage_disk_record_t *rec, void *user);
typedef int (*storage_mount_cb_t)(const storage_mount_record_t *rec,
                                  void *user);
typedef int (*storage_service_cb_t)(const storage_service_record_t *rec,
                                    void *user);

/*
 * Stream records with start <= epoch <= end across the local-date files that
 * intersect [start,end] (no files outside the range are opened). Missing files
 * are counted and skipped; corrupt files are counted in files_corrupt and
 * skipped; a trailing incomplete record is ignored. A callback returning
 * non-zero stops the read and that value is returned. Returns STORAGE_OK when
 * the scan completes (even with zero records), or a negative status on I/O or
 * invalid arguments.
 */
int storage_read_host_range(const char *storage_dir, int64_t start,
                            int64_t end, storage_host_cb_t cb, void *user,
                            storage_read_stats_t *stats);
int storage_read_disk_range(const char *storage_dir, const char *device,
                            int64_t start, int64_t end,
                            storage_disk_cb_t cb, void *user,
                            storage_read_stats_t *stats);
int storage_read_mount_range(const char *storage_dir, const char *hash_hex,
                             int64_t start, int64_t end,
                             storage_mount_cb_t cb, void *user,
                             storage_read_stats_t *stats);
int storage_read_service_range(const char *storage_dir,
                               const char *hash_hex, int64_t start,
                               int64_t end, storage_service_cb_t cb,
                               void *user, storage_read_stats_t *stats);
/* dirfd variants used by export: every lookup stays on the same validated
 * storage-root dirfd (alias check + history/meta reads) so replacing the
 * storage path cannot redirect the read to a different tree. */
int storage_read_host_range_at(int rootfd, int64_t start, int64_t end,
                               storage_host_cb_t cb, void *user,
                               storage_read_stats_t *stats);

/*
 * Host-file metadata/offset helpers for incremental UI history caching.
 * storage_host_file_info_at inspects host-<date>.bin relative to the held
 * storage root dirfd: file identity (dev/ino), size, mtime, header validity,
 * complete-record count and the byte offset just past the last complete
 * record (valid_end; a trailing partial record is ignored). Missing files
 * yield STORAGE_OK with exists=0.
 *
 * storage_read_host_from_at reads complete host records starting at byte
 * offset (must be STORAGE_HEADER_SIZE + N*STORAGE_HOST_RECORD_SIZE) through
 * the file's current complete-record end, filtering start <= epoch <= end.
 * next_offset receives the offset after the records actually read and
 * info_out the identity/valid_end observed for the opened fd. When out_future
 * is non-NULL it is set to 1 if any scanned complete record had epoch > end
 * (used by the UI cache to detect already-stored future records).
 */
typedef struct {
    int exists;
    int corrupt;
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint64_t valid_end;
    uint64_t record_count;
} storage_host_file_info_t;

int storage_host_file_info_at(int rootfd, const char *date,
                              storage_host_file_info_t *info);
int storage_read_host_from_at(int rootfd, const char *date, uint64_t offset,
                              int64_t start, int64_t end,
                              storage_host_cb_t cb, void *user,
                              storage_read_stats_t *stats,
                              uint64_t *next_offset,
                              storage_host_file_info_t *info_out,
                              int *out_future);
int storage_read_disk_range_at(int rootfd, const char *device, int64_t start,
                               int64_t end, storage_disk_cb_t cb, void *user,
                               storage_read_stats_t *stats);
int storage_read_mount_range_at(int rootfd, const char *hash_hex,
                                int64_t start, int64_t end,
                                storage_mount_cb_t cb, void *user,
                                storage_read_stats_t *stats);
int storage_read_service_range_at(int rootfd, const char *hash_hex,
                                  int64_t start, int64_t end,
                                  storage_service_cb_t cb, void *user,
                                  storage_read_stats_t *stats);

/* ---------------- date / series listing ---------------- */

typedef int (*storage_date_cb_t)(const char *date_yyyymmdd, void *user);
typedef int (*storage_series_cb_t)(const char *name, void *user);

/* List existing date files (sorted ascending) for one series. name is the
 * device for disk, the hash for mount/service, and ignored for host. */
int storage_list_dates(const char *storage_dir, storage_kind_t kind,
                       const char *name, storage_date_cb_t cb, void *user);
/* List unique series names (sorted ascending; devices or hashes). */
int storage_list_series(const char *storage_dir, storage_kind_t kind,
                        storage_series_cb_t cb, void *user);
int storage_list_series_at(int rootfd, storage_kind_t kind,
                           storage_series_cb_t cb, void *user);

/* ---------------- meta maps ---------------- */

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char key[STORAGE_MOUNT_KEY_MAX];
    char mount[STORAGE_MOUNT_LABEL_MAX];
    char device[STORAGE_DEVICE_MAX];
    char fstype[STORAGE_FSTYPE_MAX];
} storage_mount_meta_t;

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char path[STORAGE_SERVICE_PATH_MAX];
    char name[STORAGE_SERVICE_NAME_MAX];
} storage_service_meta_t;

typedef struct {
    const char *hash;
    const char *path;
    const char *name;
} storage_service_meta_view_t;

/*
 * Insert/update entries by hash (deduplicated; latest observed fields win).
 * Meta files are TSV with backslash escaping for \\, \t, \n and \r; rewrites
 * are atomic (temp file + rename, 0600).
 */
int storage_meta_upsert_mounts(const char *storage_dir,
                               const storage_mount_meta_t *items, size_t count);
int storage_meta_upsert_services(const char *storage_dir,
                                 const storage_service_meta_t *items,
                                 size_t count);
/* Compact-view variant of storage_meta_upsert_services(): reads fields
 * through pointers instead of requiring a caller array of full
 * storage_service_meta_t structs (each embeds a 4 KiB path), so large
 * service batches can be upserted with bounded memory. Same dedupe/update
 * and atomic rewrite semantics. */
int storage_meta_upsert_services_view(const char *storage_dir,
                                      const storage_service_meta_view_t *items,
                                      size_t count);
/* Returns 1 when found, 0 when absent, negative on error. */
int storage_meta_lookup_mount(const char *storage_dir, const char *hash,
                              storage_mount_meta_t *out);
int storage_meta_lookup_service(const char *storage_dir, const char *hash,
                                storage_service_meta_t *out);
int storage_meta_lookup_mount_at(int rootfd, const char *hash,
                                 storage_mount_meta_t *out);
int storage_meta_lookup_service_at(int rootfd, const char *hash,
                                   storage_service_meta_t *out);

/*
 * Compact single-load metadata index used by export to avoid re-reading the
 * TSV files for every series (worst case O(series * metadata rows)). Load
 * parses the held rootfd's meta file once; lookup preserves the existing
 * first-valid-row-wins semantics and returns 1 found, 0 absent, negative on
 * invalid arguments. Load returns STORAGE_OK (empty index when meta or file
 * is missing), STORAGE_ERR_INVALID/IO/NOMEM on failure.
 */
typedef struct storage_meta_index storage_meta_index_t;
int storage_meta_index_load_at(int rootfd, storage_kind_t kind,
                               storage_meta_index_t **out);
int storage_meta_index_lookup_mount(const storage_meta_index_t *idx,
                                    const char *hash,
                                    storage_mount_meta_t *out);
int storage_meta_index_lookup_service(const storage_meta_index_t *idx,
                                      const char *hash,
                                      storage_service_meta_t *out);
void storage_meta_index_free(storage_meta_index_t *idx);

/* ---------------- event log ---------------- */

typedef struct {
    const char *rule;        /* optional alert rule name */
    const char *alert_level; /* optional "warn"/"crit"/"ok" */
    int has_value;
    double value;
    int has_threshold;
    double threshold;
    int has_duration;
    double duration_seconds;
    int has_gap_seconds;
    double gap_seconds;
    int has_delta_seconds;
    double delta_seconds;
    int has_reason;
    const char *reason;
    int has_report_date;
    const char *report_date; /* "YYYY-MM-DD" report date for report_sent */
    int has_counts;
    size_t history_removed;
    size_t events_removed;
    size_t reports_removed;
    size_t meta_removed;
} storage_event_extra_t;

/*
 * Append one JSONL event to events/events-YYYYMMDD.log (local date of ts) and
 * fsync it. Every line is valid JSON:
 *   {"ts":<epoch>,"time":"<local ISO-8601>","type":"...","level":"...",
 *    "message":"...", ...optional fields}
 * ts is an integer epoch; time is local ISO-8601 with numeric UTC offset.
 * level must be "info", "warn" or "error" (invalid defaults to "info").
 */
int storage_event_append(const char *storage_dir, int64_t ts, const char *type,
                         const char *level, const char *message,
                         const storage_event_extra_t *extra);

typedef int (*storage_event_line_cb_t)(const char *line, void *user);
/* Stream raw lines from event files whose local dates intersect [start,end]. */
int storage_read_event_lines(const char *storage_dir, int64_t start,
                             int64_t end, storage_event_line_cb_t cb,
                             void *user, storage_read_stats_t *stats);
/* Same as storage_read_event_lines() but relative to a validated pinned root
 * dirfd instead of re-resolving storage_dir. */
int storage_read_event_lines_at(int rootfd, const char *storage_dir,
                                int64_t start, int64_t end,
                                storage_event_line_cb_t cb, void *user,
                                storage_read_stats_t *stats);

/* ---------------- state file ---------------- */

typedef struct {
    char last_report_date[16];     /* YYYY-MM-DD last sent/handled date */
    char pending_report_date[16];  /* YYYY-MM-DD date awaiting retry */
    int report_fail_count;
    int64_t report_last_attempt_epoch;
} storage_state_t;

void storage_state_init(storage_state_t *st);
int storage_state_load(const char *storage_dir, storage_state_t *st);
/* Same as storage_state_load() but relative to an already validated/pinned
 * storage root dirfd (never re-resolves the storage path). */
int storage_state_load_at(int rootfd, storage_state_t *st);
int storage_state_save(const char *storage_dir, const storage_state_t *st);
/* Same as storage_state_save() but relative to an already validated/pinned
 * storage root dirfd (never re-resolves the storage path). */
int storage_state_save_at(int rootfd, const storage_state_t *st);

/* ---------------- single-instance lock ---------------- */

typedef struct {
    int fd;
    char path[STORAGE_PATH_MAX];
    char root_path[STORAGE_PATH_MAX]; /* normalized active-root key */
} storage_lock_t;

void storage_lock_init(storage_lock_t *lock);
/* Duplicate the validated root dirfd pinned by lock's active-root
 * registration (owned by the current process). */
int storage_lock_dup_root_fd(const storage_lock_t *lock);
/* Acquires flock(LOCK_EX|LOCK_NB) on <dir>/lock. Returns STORAGE_OK,
 * STORAGE_ERR_LOCKED when another process holds it, or STORAGE_ERR_IO. */
int storage_lock_acquire(const char *storage_dir, storage_lock_t *lock);
void storage_lock_release(storage_lock_t *lock);

/*
 * Serialize report generation/sending/state updates across the daemon and
 * manual `mtrtool report --send` via a separate <dir>/report.lock (the daemon
 * keeps <dir>/lock exclusively for its lifetime, so reports need their own
 * lock). wait_ms == 0 tries once (LOCKED returned when busy); wait_ms > 0
 * retries up to wait_ms milliseconds; wait_ms < 0 blocks until acquired.
 * Uses the same storage_lock_t type and must be released with
 * storage_lock_release().
 */
int storage_report_lock_acquire(const char *storage_dir, int wait_ms,
                                storage_lock_t *lock);

/* ---------------- retention cleanup ---------------- */

typedef struct {
    size_t history_removed;
    size_t events_removed;
    size_t reports_removed;
    size_t mount_meta_removed;
    size_t service_meta_removed;
    size_t errors;
} storage_cleanup_result_t;

/*
 * Retention is computed by local calendar date using now_epoch's local date:
 * a file dated D is deleted when (today - D) > retention_days days and kept
 * when (today - D) <= retention_days. Future-dated files are kept. Meta
 * entries whose hash is not referenced by any remaining history file are
 * removed. Returns STORAGE_OK (per-file unlink failures are counted in
 * result->errors) or a negative status on invalid arguments.
 */
int storage_cleanup(const char *storage_dir, int raw_retention_days,
                    int event_retention_days, int report_retention_days,
                    int64_t now_epoch, storage_cleanup_result_t *result);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_STORAGE_H */
