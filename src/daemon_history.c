#include "daemon.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "alerts.h"
#include "collectors.h"
#include "feishu.h"
#include "i18n.h"
#include "metrics.h"
#include "report.h"
#include "storage.h"
#include "util.h"
#include "daemon_internal.h"

/* ---------------- event / throttle helpers ---------------- */

int daemon_event_sync(const config_t *cfg, i18n_lang_t lang, int64_t ts,
                             const char *type, const char *level,
                             const char *message_key,
                             const storage_event_extra_t *extra) {
    if (!cfg->storage_enabled) return STORAGE_OK;
    return storage_event_append(cfg->storage_dir, ts, type, level,
                                i18n_get_for(lang, message_key), extra);
}

/* Bounded in-memory queue for runtime events. The sampling thread never
 * performs a blocking event-log flock/fsync: a short-lived drain child owns
 * the append and may block on the lock while the parent keeps sampling. */
#define DAEMON_EVENT_QUEUE_CAP 64
#define DAEMON_EVENT_MSG_MAX 256
#define DAEMON_EVENT_REASON_MAX 256
#define DAEMON_EVENT_RULE_MAX 64

typedef struct {
    int64_t ts;
    char type[32];
    char level[16];
    char message[DAEMON_EVENT_MSG_MAX];
    storage_event_extra_t extra;
    char rule[DAEMON_EVENT_RULE_MAX];
    char alert_level[16];
    char report_date[16];
    char reason[DAEMON_EVENT_REASON_MAX];
} daemon_event_item_t;

typedef struct {
    daemon_event_item_t items[DAEMON_EVENT_QUEUE_CAP];
    size_t head;
    size_t count;
    pid_t worker_pid;
    size_t inflight_count;
    unsigned long dropped_total;
    unsigned long dropped_reported;
    time_t last_drop_warn;
    int initialized;
    i18n_lang_t lang;
} daemon_event_queue_t;

static daemon_event_queue_t g_event_queue;

void daemon_event_queue_init(i18n_lang_t lang) {
    memset(&g_event_queue, 0, sizeof(g_event_queue));
    g_event_queue.initialized = 1;
    g_event_queue.lang = lang;
}

static void daemon_event_report_drops(i18n_lang_t lang, int force) {
    if (g_event_queue.dropped_total <= g_event_queue.dropped_reported) return;
    time_t now = time(NULL);
    if (!force && g_event_queue.last_drop_warn != 0 &&
        now - g_event_queue.last_drop_warn < 60) {
        return;
    }
    unsigned long delta =
        g_event_queue.dropped_total - g_event_queue.dropped_reported;
    g_event_queue.dropped_reported = g_event_queue.dropped_total;
    g_event_queue.last_drop_warn = now;
    daemon_stderr_fmt(lang, "daemon.warn.events_dropped", delta);
}

static void daemon_event_item_copy(daemon_event_item_t *it,
                                   i18n_lang_t lang, int64_t ts,
                                   const char *type, const char *level,
                                   const char *message_key,
                                   const storage_event_extra_t *extra) {
    memset(it, 0, sizeof(*it));
    it->ts = ts;
    daemon_copy_str_n(it->type, sizeof(it->type), type ? type : "event");
    daemon_copy_str_n(it->level, sizeof(it->level), level ? level : "info");
    daemon_copy_str_n(it->message, sizeof(it->message),
               i18n_get_for(lang, message_key));
    if (extra) {
        it->extra = *extra;
        it->extra.rule = NULL;
        it->extra.alert_level = NULL;
        it->extra.report_date = NULL;
        it->extra.reason = NULL;
        if (extra->rule) {
            daemon_copy_str_n(it->rule, sizeof(it->rule), extra->rule);
            it->extra.rule = it->rule;
        }
        if (extra->alert_level) {
            daemon_copy_str_n(it->alert_level, sizeof(it->alert_level),
                       extra->alert_level);
            it->extra.alert_level = it->alert_level;
        }
        if (extra->report_date) {
            daemon_copy_str_n(it->report_date, sizeof(it->report_date),
                       extra->report_date);
            it->extra.report_date = it->report_date;
        }
        if (extra->reason) {
            daemon_copy_str_n(it->reason, sizeof(it->reason), extra->reason);
            it->extra.reason = it->reason;
        }
    }
}

int daemon_event(const config_t *cfg, i18n_lang_t lang, int64_t ts,
                        const char *type, const char *level,
                        const char *message_key,
                        const storage_event_extra_t *extra) {
    if (!cfg || !cfg->storage_enabled) return STORAGE_OK;
    if (!g_event_queue.initialized) daemon_event_queue_init(lang);
    if (g_event_queue.count >= DAEMON_EVENT_QUEUE_CAP) {
        /* Drop the oldest pending runtime event to keep memory bounded and
           preserve the most recent events; record the drop. */
        g_event_queue.head =
            (g_event_queue.head + 1) % DAEMON_EVENT_QUEUE_CAP;
        g_event_queue.count--;
        g_event_queue.dropped_total++;
        daemon_event_report_drops(lang, 0);
    }
    size_t slot =
        (g_event_queue.head + g_event_queue.count) % DAEMON_EVENT_QUEUE_CAP;
    daemon_event_item_copy(&g_event_queue.items[slot], lang, ts, type, level,
                           message_key, extra);
    g_event_queue.count++;
    return STORAGE_OK;
}

static void daemon_event_drain_child(const config_t *cfg, pid_t parent_pid,
                                     size_t start, size_t n) {
#ifdef PR_SET_PDEATHSIG
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
    if (getppid() != parent_pid) _exit(1);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    close(0);
    close(1);
    close(2);
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0)
#endif
    {
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
        for (int fd = 3; fd < (int)max_fd; fd++) close(fd);
    }
    int failed = 0;
    for (size_t i = 0; i < n; i++) {
        const daemon_event_item_t *it =
            &g_event_queue.items[(start + i) % DAEMON_EVENT_QUEUE_CAP];
        if (storage_event_append(cfg->storage_dir, it->ts, it->type,
                                 it->level, it->message, &it->extra) !=
            STORAGE_OK) {
            failed = 1;
            break;
        }
    }
    _exit(failed ? 1 : 0);
}

void daemon_event_queue_poll(const config_t *cfg, i18n_lang_t lang) {
    if (!cfg || !g_event_queue.initialized) return;
    if (g_event_queue.worker_pid > 0) {
        int st = 0;
        pid_t r = waitpid(g_event_queue.worker_pid, &st, WNOHANG);
        if (r == g_event_queue.worker_pid || (r < 0 && errno == ECHILD)) {
            int ok = (r == g_event_queue.worker_pid && WIFEXITED(st) &&
                      WEXITSTATUS(st) == 0);
            if (!ok) {
                g_event_queue.dropped_total +=
                    g_event_queue.inflight_count;
                daemon_event_report_drops(lang, 0);
            }
            g_event_queue.worker_pid = 0;
            g_event_queue.inflight_count = 0;
        }
    }
    if (g_event_queue.worker_pid <= 0 && g_event_queue.count > 0) {
        size_t n = g_event_queue.count;
        size_t start = g_event_queue.head;
        pid_t parent_pid = getpid();
        pid_t pid = fork();
        if (pid < 0) {
            return; /* keep bounded queue; retried next loop */
        }
        if (pid == 0) {
            daemon_event_drain_child(cfg, parent_pid, start, n);
            _exit(1);
        }
        g_event_queue.worker_pid = pid;
        g_event_queue.inflight_count = n;
        g_event_queue.head = (start + n) % DAEMON_EVENT_QUEUE_CAP;
        g_event_queue.count = 0;
    }
}

int daemon_event_queue_busy(void) {
    return g_event_queue.initialized &&
           (g_event_queue.worker_pid > 0 || g_event_queue.count > 0);
}

void daemon_event_queue_shutdown(const config_t *cfg,
                                        i18n_lang_t lang, int timeout_ms) {
    if (!cfg || !g_event_queue.initialized) return;
    int waited = 0;
    while (waited < timeout_ms) {
        daemon_event_queue_poll(cfg, lang);
        if (g_event_queue.worker_pid <= 0 && g_event_queue.count == 0) break;
        usleep(5000);
        waited += 5;
    }
    if (g_event_queue.worker_pid > 0) {
        int st = 0;
        kill(g_event_queue.worker_pid, SIGKILL);
        pid_t r;
        do {
            r = waitpid(g_event_queue.worker_pid, &st, 0);
        } while (r < 0 && errno == EINTR);
        g_event_queue.worker_pid = 0;
        g_event_queue.dropped_total += g_event_queue.inflight_count;
        g_event_queue.inflight_count = 0;
    }
    if (g_event_queue.count > 0) {
        g_event_queue.dropped_total += g_event_queue.count;
        g_event_queue.head = 0;
        g_event_queue.count = 0;
    }
    daemon_event_report_drops(lang, 1);
    g_event_queue.initialized = 0;
}


void daemon_storage_error(const config_t *cfg, i18n_lang_t lang,
                                 int64_t wall, double mono, throttle_t *th,
                                 const char *what, int code) {
    if (th->warned && mono - th->last_mono < 60.0) return;
    th->warned = 1;
    th->last_mono = mono;
    char detail[256];
    snprintf(detail, sizeof(detail), "%s: %s", what, storage_strerror(code));
    daemon_stderr_fmt(lang, "daemon.storage_error_line", detail);
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.has_reason = 1;
    extra.reason = detail;
    daemon_event(cfg, lang, wall, "storage_error", "error",
                 "event.storage_error", &extra);
}

/* ---------------- history writing ---------------- */


void daemon_note_healthy_tick(const config_t *cfg, i18n_lang_t lang,
                                     int64_t wall, double mono,
                                     int raw_interval,
                                     history_state_t *hist) {
    double gap = 0.0;
    if (daemon_gap_tick_advance(&hist->last_healthy_mono, mono, raw_interval,
                                &gap)) {
        storage_event_extra_t extra;
        memset(&extra, 0, sizeof(extra));
        extra.has_gap_seconds = 1;
        extra.gap_seconds = gap;
        daemon_event(cfg, lang, wall, "sampling_gap", "warn",
                     "event.sampling_gap", &extra);
    }
}

static double *mount_ts_slot(history_state_t *hist, const char *hash) {
    for (size_t i = 0; i < hist->mount_ts_count; i++) {
        if (strcmp(hist->mount_ts[i].hash, hash) == 0) {
            return &hist->mount_ts[i].last_ts;
        }
    }
    if (hist->mount_ts_count < 64) {
        daemon_mount_ts_t *e = &hist->mount_ts[hist->mount_ts_count++];
        daemon_copy_str_n(e->hash, sizeof(e->hash), hash);
        e->last_ts = 0.0;
        return &e->last_ts;
    }
    size_t worst = 0;
    for (size_t i = 1; i < hist->mount_ts_count; i++) {
        if (hist->mount_ts[i].last_ts < hist->mount_ts[worst].last_ts) {
            worst = i;
        }
    }
    daemon_copy_str_n(hist->mount_ts[worst].hash,
               sizeof(hist->mount_ts[worst].hash), hash);
    hist->mount_ts[worst].last_ts = 0.0;
    return &hist->mount_ts[worst].last_ts;
}

static double *disk_ts_slot(history_state_t *hist, const char *name) {
    for (size_t i = 0; i < hist->disk_ts_count; i++) {
        if (strcmp(hist->disk_ts[i].name, name) == 0) {
            return &hist->disk_ts[i].last_ts;
        }
    }
    if (hist->disk_ts_count < 256) {
        daemon_disk_ts_t *e = &hist->disk_ts[hist->disk_ts_count++];
        daemon_copy_str_n(e->name, sizeof(e->name), name);
        e->last_ts = 0.0;
        return &e->last_ts;
    }
    size_t worst = 0;
    for (size_t i = 1; i < hist->disk_ts_count; i++) {
        if (hist->disk_ts[i].last_ts < hist->disk_ts[worst].last_ts) {
            worst = i;
        }
    }
    daemon_copy_str_n(hist->disk_ts[worst].name,
               sizeof(hist->disk_ts[worst].name), name);
    hist->disk_ts[worst].last_ts = 0.0;
    return &hist->disk_ts[worst].last_ts;
}

static int svc_ts_rehash(daemon_svc_ts_map_t *m, size_t ncap) {
    daemon_svc_ts_slot_t *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return -1;
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->slots[i].used) continue;
        size_t slot = storage_hash_fnv1a64(m->slots[i].hash) & (ncap - 1);
        while (ns[slot].used) slot = (slot + 1) & (ncap - 1);
        ns[slot] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap = ncap;
    return 0;
}

static double *svc_ts_slot(daemon_svc_ts_map_t *m, const char *hash,
                           uint64_t tick) {
    if (m->cap == 0) {
        if (svc_ts_rehash(m, 16) != 0) return NULL;
    }
    if ((m->count + 1) * 10 >= m->cap * 7) {
        if (svc_ts_rehash(m, m->cap * 2) != 0) return NULL;
    }
    size_t slot = storage_hash_fnv1a64(hash) & (m->cap - 1);
    while (m->slots[slot].used) {
        if (strcmp(m->slots[slot].hash, hash) == 0) {
            m->slots[slot].seen_tick = tick;
            return &m->slots[slot].last_ts;
        }
        slot = (slot + 1) & (m->cap - 1);
    }
    m->slots[slot].used = 1;
    daemon_copy_str_n(m->slots[slot].hash, sizeof(m->slots[slot].hash), hash);
    m->slots[slot].last_ts = 0.0;
    m->slots[slot].seen_tick = tick;
    m->count++;
    return &m->slots[slot].last_ts;
}

static int svc_ts_contains(const daemon_svc_ts_map_t *m, const char *hash) {
    if (m->cap == 0) return 0;
    size_t slot = storage_hash_fnv1a64(hash) & (m->cap - 1);
    while (m->slots[slot].used) {
        if (strcmp(m->slots[slot].hash, hash) == 0) return 1;
        slot = (slot + 1) & (m->cap - 1);
    }
    return 0;
}


static void svc_ts_prune(daemon_svc_ts_map_t *m, uint64_t tick) {
    size_t keep = 0;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].used && m->slots[i].seen_tick == tick) keep++;
    }
    if (keep == 0) {
        daemon_history_svc_ts_map_free(m);
        return;
    }
    size_t ncap = 16;
    while (ncap < (keep + 2) * 2) ncap *= 2;
    daemon_svc_ts_slot_t *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return; /* keep old table; prune next tick */
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->slots[i].used || m->slots[i].seen_tick != tick) continue;
        size_t slot = storage_hash_fnv1a64(m->slots[i].hash) & (ncap - 1);
        while (ns[slot].used) slot = (slot + 1) & (ncap - 1);
        ns[slot] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap = ncap;
    m->count = keep;
}

void daemon_history_svc_ts_map_free(daemon_svc_ts_map_t *m) {
    free(m->slots);
    memset(m, 0, sizeof(*m));
}

static svc_meta_cache_slot_t *svc_meta_find(svc_meta_cache_t *c,
                                            const char *hash) {
    if (c->cap == 0) return NULL;
    size_t slot = storage_hash_fnv1a64(hash) & (c->cap - 1);
    for (;;) {
        if (!c->slots[slot].used) return NULL;
        if (strcmp(c->slots[slot].hash, hash) == 0) return &c->slots[slot];
        slot = (slot + 1) & (c->cap - 1);
    }
}

static int svc_meta_rehash(svc_meta_cache_t *c, size_t ncap) {
    svc_meta_cache_slot_t *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return -1;
    for (size_t i = 0; i < c->cap; i++) {
        if (!c->slots[i].used) continue;
        size_t slot = storage_hash_fnv1a64(c->slots[i].hash) & (ncap - 1);
        while (ns[slot].used) slot = (slot + 1) & (ncap - 1);
        ns[slot] = c->slots[i];
    }
    free(c->slots);
    c->slots = ns;
    c->cap = ncap;
    return 0;
}

static int svc_meta_set(svc_meta_cache_t *c, const char *hash,
                        const char *path, const char *name, uint64_t tick) {
    if (c->cap == 0) {
        if (svc_meta_rehash(c, 32) != 0) return -1;
    }
    if ((c->count + 1) * 10 >= c->cap * 7) {
        if (svc_meta_rehash(c, c->cap * 2) != 0) return -1;
    }
    size_t slot = storage_hash_fnv1a64(hash) & (c->cap - 1);
    while (c->slots[slot].used) {
        if (strcmp(c->slots[slot].hash, hash) == 0) break;
        slot = (slot + 1) & (c->cap - 1);
    }
    svc_meta_cache_slot_t *e = &c->slots[slot];
    char *p = strdup(path ? path : "");
    char *nm = strdup(name ? name : "");
    if (!p || !nm) {
        free(p);
        free(nm);
        return -1;
    }
    free(e->path);
    free(e->name);
    if (!e->used) {
        e->used = 1;
        daemon_copy_str_n(e->hash, sizeof(e->hash), hash);
        c->count++;
    }
    e->path = p;
    e->name = nm;
    e->seen_tick = tick;
    return 0;
}

static void svc_meta_prune(svc_meta_cache_t *c, uint64_t tick) {
    size_t keep = 0;
    for (size_t i = 0; i < c->cap; i++) {
        if (c->slots[i].used && c->slots[i].seen_tick == tick) keep++;
    }
    if (keep == c->count) return; /* nothing removed; probe chains intact */
    if (keep == 0) {
        for (size_t i = 0; i < c->cap; i++) {
            if (!c->slots[i].used) continue;
            free(c->slots[i].path);
            free(c->slots[i].name);
        }
        free(c->slots);
        c->slots = NULL;
        c->cap = 0;
        c->count = 0;
        return;
    }
    size_t ncap = 32;
    while (ncap < (keep + 2) * 2) ncap *= 2;
    svc_meta_cache_slot_t *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return;
    for (size_t i = 0; i < c->cap; i++) {
        svc_meta_cache_slot_t *old = &c->slots[i];
        if (!old->used) continue;
        if (old->seen_tick != tick) {
            free(old->path);
            free(old->name);
            continue;
        }
        size_t slot = storage_hash_fnv1a64(old->hash) & (ncap - 1);
        while (ns[slot].used) slot = (slot + 1) & (ncap - 1);
        ns[slot] = *old;
    }
    free(c->slots);
    c->slots = ns;
    c->cap = ncap;
    c->count = keep;
}

void daemon_history_svc_meta_clear(svc_meta_cache_t *c) {
    for (size_t i = 0; i < c->cap; i++) {
        if (!c->slots[i].used) continue;
        free(c->slots[i].path);
        free(c->slots[i].name);
    }
    free(c->slots);
    memset(c, 0, sizeof(*c));
}

static void svc_meta_batch_reset(svc_meta_batch_t *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) {
        free(b->items[i].path);
        free(b->items[i].name);
    }
    b->count = 0;
    b->bytes = 0;
}

void daemon_history_svc_meta_batch_free(svc_meta_batch_t *b) {
    if (!b) return;
    svc_meta_batch_reset(b);
    free(b->items);
    memset(b, 0, sizeof(*b));
}

typedef struct {
    const config_t *cfg;
    history_state_t *hist;
    int64_t wall_now;
    double mono_now;
    i18n_lang_t lang;
    throttle_t *th;
    svc_meta_batch_t *batch;
    int meta_failed;
    int meta_error;
    uint64_t meta_tick;
    int svc_failures;
} service_persist_ctx_t;

static int persist_service_meta_flush(service_persist_ctx_t *pc) {
    svc_meta_batch_t *b = pc->batch;
    if (!b || b->count == 0) return STORAGE_OK;
    storage_service_meta_view_t views[SVC_META_BATCH_MAX_ITEMS];
    size_t n = b->count;
    if (n > SVC_META_BATCH_MAX_ITEMS) n = SVC_META_BATCH_MAX_ITEMS;
    for (size_t i = 0; i < n; i++) {
        views[i].hash = b->items[i].hash;
        views[i].path = b->items[i].path ? b->items[i].path : "";
        views[i].name = b->items[i].name ? b->items[i].name : "";
    }
    if (n > b->max_batch_items) b->max_batch_items = n;
    if (b->bytes > b->max_batch_bytes) b->max_batch_bytes = b->bytes;
    int rc = storage_meta_upsert_services_view(pc->cfg->storage_dir, views,
                                               n);
    if (rc == STORAGE_OK) {
        b->total_batches++;
        for (size_t i = 0; i < n; i++) {
            /* Cache is an optimization; next tick retries if this fails. */
            (void)svc_meta_set(&pc->hist->meta_cache, b->items[i].hash,
                               b->items[i].path, b->items[i].name,
                               pc->meta_tick);
        }
    } else {
        pc->meta_failed = 1;
        if (!pc->meta_error) pc->meta_error = rc;
    }
    svc_meta_batch_reset(b);
    return rc;
}

static int persist_service_cb(const collectors_service_sample_t *sample,
                              const char *path, void *user) {
    service_persist_ctx_t *pc = (service_persist_ctx_t *)user;
    const metrics_service_t *s = &sample->svc;
    const char *safe_path = path ? path : "";
    char hash[STORAGE_HASH_HEX_SIZE];
    snprintf(hash, sizeof(hash), "%016llx",
             (unsigned long long)s->path_hash);

    /* Incremental meta cache: only submit new/changed identities; mark all
       currently active entries seen so disappeared ones can be pruned. */
    svc_meta_cache_slot_t *cs = svc_meta_find(&pc->hist->meta_cache, hash);
    int meta_changed = 1;
    if (cs) {
        cs->seen_tick = pc->meta_tick;
        if (cs->path && cs->name && strcmp(cs->path, safe_path) == 0 &&
            strcmp(cs->name, s->name) == 0) {
            meta_changed = 0;
        }
    }
    if (meta_changed && !pc->meta_failed && pc->batch) {
        svc_meta_batch_t *b = pc->batch;
        size_t plen = strlen(safe_path);
        size_t nlen = strlen(s->name);
        size_t entry_bytes =
            sizeof(svc_meta_pending_t) + plen + 1 + nlen + 1;
        if (b->count > 0 &&
            (b->count >= SVC_META_BATCH_MAX_ITEMS ||
             b->bytes + entry_bytes > SVC_META_BATCH_MAX_BYTES)) {
            (void)persist_service_meta_flush(pc);
        }
        if (!pc->meta_failed) {
            if (b->count == b->cap) {
                size_t ncap = b->cap ? b->cap * 2 : 64;
                if (ncap > SVC_META_BATCH_MAX_ITEMS) {
                    ncap = SVC_META_BATCH_MAX_ITEMS;
                }
                svc_meta_pending_t *ni =
                    realloc(b->items, ncap * sizeof(*ni));
                if (!ni) {
                    pc->meta_failed = 1;
                    if (!pc->meta_error) pc->meta_error = STORAGE_ERR_NOMEM;
                } else {
                    b->items = ni;
                    b->cap = ncap;
                }
            }
        }
        if (!pc->meta_failed) {
            char *p = strdup(safe_path);
            char *nm = strdup(s->name);
            if (!p || !nm) {
                free(p);
                free(nm);
                pc->meta_failed = 1;
                if (!pc->meta_error) pc->meta_error = STORAGE_ERR_NOMEM;
            } else {
                svc_meta_pending_t *it = &b->items[b->count++];
                memcpy(it->hash, hash, sizeof(it->hash));
                it->path = p;
                it->name = nm;
                it->bytes = entry_bytes;
                b->bytes += entry_bytes;
            }
        }
    }

    double st = sample->sample_time > 0.0 ? sample->sample_time : pc->mono_now;
    double *svc_last =
        svc_ts_slot(&pc->hist->svc_ts, hash, pc->meta_tick);
    if (svc_last && st <= *svc_last) return 0; /* same snapshot already done */
    int64_t epoch = sample->wall_epoch > 0 ? sample->wall_epoch : pc->wall_now;
    storage_service_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.epoch = epoch;
    rec.tasks = s->tasks;
    rec.cpu_pct = s->cpu_pct;
    rec.memory_bytes = s->memory_bytes;
    rec.input_bps = s->input_bps;
    rec.output_bps = s->output_bps;
    int rc = storage_append_service(pc->cfg->storage_dir, hash, &rec);
    if (rc == STORAGE_OK) {
        if (svc_last) *svc_last = st;
    } else {
        pc->svc_failures++;
        daemon_storage_error(pc->cfg, pc->lang, pc->wall_now, pc->mono_now,
                             pc->th, "service record", rc);
    }
    return 0;
}

typedef struct {
    const config_t *cfg;
    history_state_t *hist;
    int64_t wall_now;
    double mono_now;
    i18n_lang_t lang;
    throttle_t *th;
} disk_persist_ctx_t;

static int persist_disk_cb(const collectors_disk_sample_t *sample,
                           void *user) {
    disk_persist_ctx_t *dc = (disk_persist_ctx_t *)user;
    const metrics_disk_io_t *d = &sample->disk;
    double st = sample->sample_time > 0.0 ? sample->sample_time : dc->mono_now;
    double *dts = disk_ts_slot(dc->hist, d->name);
    if (dts && st <= *dts) return 0;
    int64_t epoch = sample->wall_epoch > 0 ? sample->wall_epoch
                                            : dc->wall_now;
    storage_disk_record_t drec;
    memset(&drec, 0, sizeof(drec));
    drec.epoch = epoch;
    drec.read_kbps = d->read_kbps;
    drec.write_kbps = d->write_kbps;
    drec.await_ms = d->await_ms;
    drec.svctm_ms = d->svctm_ms;
    drec.busy_pct = d->busy_pct;
    int rc = storage_append_disk(dc->cfg->storage_dir, d->name, &drec);
    if (rc == STORAGE_OK) {
        if (dts) *dts = st;
    } else {
        daemon_storage_error(dc->cfg, dc->lang, dc->wall_now, dc->mono_now,
                             dc->th, "disk record", rc);
    }
    return 0;
}

static void daemon_test_dump_cache(history_state_t *hist) {
    const char *path = util_test_env("MTRTOOL_TEST_DAEMON_CACHE_STATS");
    if (!path || path[0] == '\0') return;
    const char *lookup = util_test_env("MTRTOOL_TEST_DAEMON_CACHE_LOOKUP");
    int mfound = 0, tfound = 0;
    if (lookup && lookup[0] != '\0') {
        mfound = svc_meta_find(&hist->meta_cache, lookup) ? 1 : 0;
        tfound = svc_ts_contains(&hist->svc_ts, lookup);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    FILE *fp = fdopen(fd, "a");
    if (!fp) {
        close(fd);
        return;
    }
    fprintf(fp,
            "meta_count=%zu meta_cap=%zu ts_count=%zu ts_cap=%zu "
            "lookup_meta=%d lookup_ts=%d\n",
            hist->meta_cache.count, hist->meta_cache.cap,
            hist->svc_ts.count, hist->svc_ts.cap, mfound, tfound);
    fclose(fp);
}

static void daemon_test_dump_meta_batch(history_state_t *hist) {
    const char *path = util_test_env("MTRTOOL_TEST_DAEMON_META_STATS");
    if (!path || path[0] == '\0') return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    FILE *fp = fdopen(fd, "a");
    if (!fp) {
        close(fd);
        return;
    }
    fprintf(fp,
            "meta_batches=%zu max_batch_items=%zu max_batch_bytes=%zu "
            "pending_items=%zu pending_bytes=%zu\n",
            hist->meta_batch.total_batches, hist->meta_batch.max_batch_items,
            hist->meta_batch.max_batch_bytes, hist->meta_batch.count,
            hist->meta_batch.bytes);
    fclose(fp);
}

history_write_result_t daemon_write_history(
    const config_t *cfg, collectors_ctx_t *ctx,
    const metrics_snapshot_t *snap, int64_t wall_now, double mono_now,
    i18n_lang_t lang, history_state_t *hist,
    storage_mount_meta_t *mount_meta, size_t mount_meta_cap, throttle_t *th) {
    history_write_result_t result;
    memset(&result, 0, sizeof(result));
    int rc = STORAGE_OK;

    /* Host and disk samples share the fast collector's real publication wall
       epoch. Host remains retryable until appended; each disk independently
       tracks its last successful snapshot timestamp so a host failure never
       causes duplicate disk rows on the next retry tick. */
    if (snap->fast_timestamp > 0.0) {
        int64_t epoch = snap->fast_wall_epoch > 0 ? snap->fast_wall_epoch
                                                   : wall_now;
        if (snap->fast_timestamp > hist->last_host_sample_mono) {
            result.attempted = 1;
            storage_host_record_t host;
            memset(&host, 0, sizeof(host));
            host.epoch = epoch;
            host.cpu_pct = snap->cpu_util_pct;
            host.mem_used_mb = snap->mem_used_mb;
            host.mem_total_mb = snap->mem_total_mb;
            host.mem_util_pct = snap->mem_util_pct;
            host.swap_used_mb = snap->swap_used_mb;
            host.swap_total_mb = snap->swap_total_mb;
            host.swap_util_pct = snap->swap_util_pct;
            host.net_public_tx_mbps = snap->net_public_tx_mbps;
            host.net_internal_tx_mbps = snap->net_internal_tx_mbps;
            host.disk_read_kbps = snap->disk_read_kbps;
            host.disk_write_kbps = snap->disk_write_kbps;
            host.io_await_ms = snap->io_await_ms;
            host.io_svctm_ms = snap->io_svctm_ms;
            host.io_busy_pct = snap->io_busy_pct;
            host.load1 = snap->load1;
            host.load5 = snap->load5;
            host.load15 = snap->load15;
            rc = storage_append_host(cfg->storage_dir, &host);
            if (rc == STORAGE_OK) {
                result.host_ok = 1;
                hist->last_host_sample_mono = snap->fast_timestamp;
            } else {
                daemon_storage_error(cfg, lang, wall_now, mono_now, th,
                                     "host record", rc);
            }
        }
    }
    if (snap->fast_timestamp > 0.0) {
        /* Persist every active physical disk through the collector iterator
           (not capped by the TUI snapshot's 16-disk display limit). */
        disk_persist_ctx_t dc;
        memset(&dc, 0, sizeof(dc));
        dc.cfg = cfg;
        dc.hist = hist;
        dc.wall_now = wall_now;
        dc.mono_now = mono_now;
        dc.lang = lang;
        dc.th = th;
        (void)collectors_ctx_for_each_disk(ctx, persist_disk_cb, &dc);
    }

    /* Mounts: persist each new observation once using its own real
       completion wall epoch; only successful appends advance that series. */
    size_t mount_meta_count = 0;
    for (size_t i = 0; i < snap->disk_usage_count &&
                       i < METRICS_MAX_MOUNTS;
         i++) {
        const metrics_disk_usage_t *m = &snap->disk_usages[i];
        if (m->mount_key[0] == '\0' || m->timestamp <= 0.0) continue;
        char hash[STORAGE_HASH_HEX_SIZE];
        storage_hash_hex(m->mount_key, hash);
        double *last_ts = mount_ts_slot(hist, hash);
        if (m->timestamp <= *last_ts) continue;
        int64_t epoch = m->wall_epoch > 0 ? m->wall_epoch : wall_now;
        storage_mount_record_t mrec;
        memset(&mrec, 0, sizeof(mrec));
        mrec.epoch = epoch;
        int stale = m->stale ? 1 : 0;
        if (stale) {
            mrec.used_bytes = NAN;
            mrec.total_bytes = NAN;
            mrec.avail_bytes = NAN;
            mrec.use_pct = NAN;
            mrec.flags = STORAGE_MOUNT_FLAG_STALE;
        } else {
            mrec.used_bytes = m->used_bytes;
            mrec.total_bytes = m->total_bytes;
            mrec.avail_bytes = m->avail_bytes;
            mrec.use_pct = m->use_pct;
            mrec.flags = 0;
        }
        rc = storage_append_mount(cfg->storage_dir, hash, &mrec);
        if (rc != STORAGE_OK) {
            daemon_storage_error(cfg, lang, wall_now, mono_now, th,
                                 "mount record", rc);
        } else {
            *last_ts = m->timestamp;
            if (mount_meta && mount_meta_count < mount_meta_cap) {
                storage_mount_meta_t *mm = &mount_meta[mount_meta_count++];
                memset(mm, 0, sizeof(*mm));
                snprintf(mm->hash, sizeof(mm->hash), "%s", hash);
                daemon_copy_str_n(mm->key, sizeof(mm->key), m->mount_key);
                daemon_copy_str_n(mm->mount, sizeof(mm->mount), m->mount);
                daemon_copy_str_n(mm->device, sizeof(mm->device), m->device);
                daemon_copy_str_n(mm->fstype, sizeof(mm->fstype), m->fstype);
            }
        }
    }
    if (mount_meta && mount_meta_count > 0) {
        rc = storage_meta_upsert_mounts(cfg->storage_dir, mount_meta,
                                        mount_meta_count);
        if (rc != STORAGE_OK) {
            daemon_storage_error(cfg, lang, wall_now, mono_now, th,
                                 "mounts meta", rc);
        }
    }

    /* Services: persist every active service tracked by the collector (not
       capped by the TUI top-K snapshot union), per-service deduplicated and
       with incremental meta submissions. */
    if (snap->services_timestamp > 0.0 &&
        snap->services_timestamp > hist->last_services_sample_mono) {
        service_persist_ctx_t pc;
        memset(&pc, 0, sizeof(pc));
        pc.cfg = cfg;
        pc.hist = hist;
        pc.wall_now = wall_now;
        pc.mono_now = mono_now;
        pc.lang = lang;
        pc.th = th;
        pc.batch = &hist->meta_batch;
        pc.meta_tick = ++hist->meta_cache.tick;
        if (hist->meta_batch.count > 0) svc_meta_batch_reset(&hist->meta_batch);
        (void)collectors_ctx_for_each_service(ctx, persist_service_cb, &pc);
        if (!pc.meta_failed) (void)persist_service_meta_flush(&pc);
        if (pc.meta_failed || pc.meta_error) {
            svc_meta_batch_reset(&hist->meta_batch);
        }
        svc_ts_prune(&hist->svc_ts, pc.meta_tick);
        int meta_ok = 1;
        if (pc.meta_failed || pc.meta_error) {
            meta_ok = 0;
            daemon_storage_error(cfg, lang, wall_now, mono_now, th,
                                 "services meta",
                                 pc.meta_error ? pc.meta_error
                                               : STORAGE_ERR_NOMEM);
        }
        if (meta_ok) {
            svc_meta_prune(&hist->meta_cache, pc.meta_tick);
        }
        if (pc.svc_failures == 0 && meta_ok) {
            hist->last_services_sample_mono = snap->services_timestamp;
        }
        daemon_test_dump_cache(hist);
        daemon_test_dump_meta_batch(hist);
    }
    return result;
}

/* Write a shutdown event without letting an occupied/slow event log block
 * SIGTERM exit: run the append in a short-lived child and wait boundedly. */
void daemon_event_on_stop(const config_t *cfg, i18n_lang_t lang,
                                 int64_t ts, const char *type,
                                 const char *level,
                                 const char *message_key,
                                 const storage_event_extra_t *extra) {
    if (!cfg || !cfg->storage_enabled) return;
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
#ifdef PR_SET_PDEATHSIG
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#endif
        if (getppid() != parent_pid) _exit(1);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        close(0);
        close(1);
        close(2);
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
        for (int fd = 3; fd < (int)max_fd; fd++) close(fd);
        daemon_event_sync(cfg, lang, ts, type, level, message_key, extra);
        _exit(0);
    }
    int st = 0;
    for (int i = 0; i < 20; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return;
        if (r < 0 && errno == ECHILD) return;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    for (int i = 0; i < 20; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) break;
        usleep(1000);
    }
}

void daemon_run_cleanup(const config_t *cfg, i18n_lang_t lang,
                               int64_t wall, double mono, throttle_t *th,
                               int synchronous_event) {
    storage_cleanup_result_t res;
    memset(&res, 0, sizeof(res));
    int rc = storage_cleanup(cfg->storage_dir, cfg->raw_retention_days,
                             cfg->event_retention_days,
                             cfg->report_retention_days, wall, &res);
    if (rc != STORAGE_OK) {
        daemon_storage_error(cfg, lang, wall, mono, th, "retention cleanup",
                             rc);
        return;
    }
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.has_counts = 1;
    extra.history_removed = res.history_removed;
    extra.events_removed = res.events_removed;
    extra.reports_removed = res.reports_removed;
    extra.meta_removed = res.mount_meta_removed + res.service_meta_removed;
    if (synchronous_event) {
        (void)daemon_event_sync(cfg, lang, wall, "cleanup", "info",
                                "event.cleanup", &extra);
    } else {
        daemon_event(cfg, lang, wall, "cleanup", "info", "event.cleanup",
                     &extra);
    }
}
