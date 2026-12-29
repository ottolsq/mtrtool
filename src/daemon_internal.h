#ifndef MTRTOOL_DAEMON_INTERNAL_H
#define MTRTOOL_DAEMON_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "collectors.h"
#include "config.h"
#include "daemon.h"
#include "i18n.h"
#include "metrics.h"
#include "storage.h"

typedef struct {
    int warned;
    double last_mono;
} throttle_t;

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    double last_ts;
} daemon_mount_ts_t;

typedef struct {
    char name[32];
    double last_ts;
} daemon_disk_ts_t;

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    double last_ts;
    uint64_t seen_tick;
    int used;
} daemon_svc_ts_slot_t;

typedef struct {
    daemon_svc_ts_slot_t *slots;
    size_t cap;
    size_t count;
} daemon_svc_ts_map_t;

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char *path;
    char *name;
    uint64_t seen_tick;
    int used;
} svc_meta_cache_slot_t;

typedef struct {
    svc_meta_cache_slot_t *slots;
    size_t cap;
    size_t count;
    uint64_t tick;
} svc_meta_cache_t;

/* Bounded compact service-meta batch: store hash + short heap strings for
 * only the entries still pending in the current batch (never N x 4 KiB path
 * structs), flushing in atomic upsert chunks when either limit is reached. */
#define SVC_META_BATCH_MAX_ITEMS 256
#define SVC_META_BATCH_MAX_BYTES (256u * 1024u)

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char *path;
    char *name;
    size_t bytes;
} svc_meta_pending_t;

typedef struct {
    svc_meta_pending_t *items;
    size_t count;
    size_t cap;
    size_t bytes;
    size_t total_batches;
    size_t max_batch_items;
    size_t max_batch_bytes;
} svc_meta_batch_t;

typedef struct {
    double last_host_sample_mono;
    double last_services_sample_mono;
    daemon_mount_ts_t mount_ts[64];
    size_t mount_ts_count;
    daemon_disk_ts_t disk_ts[256];
    size_t disk_ts_count;
    daemon_svc_ts_map_t svc_ts;
    svc_meta_cache_t meta_cache;
    svc_meta_batch_t meta_batch;
    int last_history_ok;
    double last_healthy_mono;
} history_state_t;

typedef struct {
    int attempted;
    int host_ok;
} history_write_result_t;

void daemon_stderr_fmt(i18n_lang_t lang, const char *key, ...);
void daemon_copy_str_n(char *dst, size_t dstsz, const char *src);

int daemon_event_sync(const config_t *cfg, i18n_lang_t lang, int64_t ts,
                      const char *type, const char *level,
                      const char *message_key,
                      const storage_event_extra_t *extra);
void daemon_event_queue_init(i18n_lang_t lang);
int daemon_event(const config_t *cfg, i18n_lang_t lang, int64_t ts,
                 const char *type, const char *level, const char *message_key,
                 const storage_event_extra_t *extra);
void daemon_event_queue_poll(const config_t *cfg, i18n_lang_t lang);
int daemon_event_queue_busy(void);
void daemon_event_queue_shutdown(const config_t *cfg, i18n_lang_t lang,
                                 int timeout_ms);
void daemon_storage_error(const config_t *cfg, i18n_lang_t lang, int64_t wall,
                          double mono, throttle_t *th, const char *what,
                          int code);
void daemon_note_healthy_tick(const config_t *cfg, i18n_lang_t lang,
                              int64_t wall, double mono, int raw_interval,
                              history_state_t *hist);
history_write_result_t daemon_write_history(
    const config_t *cfg, collectors_ctx_t *ctx,
    const metrics_snapshot_t *snap, int64_t wall_now, double mono_now,
    i18n_lang_t lang, history_state_t *hist,
    storage_mount_meta_t *mount_meta, size_t mount_meta_cap, throttle_t *th);
void daemon_event_on_stop(const config_t *cfg, i18n_lang_t lang, int64_t ts,
                          const char *type, const char *level,
                          const char *message_key,
                          const storage_event_extra_t *extra);
void daemon_run_cleanup(const config_t *cfg, i18n_lang_t lang, int64_t wall,
                        double mono, throttle_t *th, int synchronous_event);
void daemon_history_svc_meta_batch_free(svc_meta_batch_t *b);
void daemon_history_svc_meta_clear(svc_meta_cache_t *c);
void daemon_history_svc_ts_map_free(daemon_svc_ts_map_t *m);

#endif /* MTRTOOL_DAEMON_INTERNAL_H */
