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

/*
 * mtrtool v0.4a persistent monitoring daemon.
 * Architecture reference: docs/architecture-v0.4.md section 5.
 */

static volatile sig_atomic_t g_daemon_stop = 0;

static void daemon_signal_handler(int sig) {
    (void)sig;
    g_daemon_stop = 1;
}

static i18n_lang_t cfg_lang(const config_t *cfg) {
    if (cfg && strcmp(cfg->language, "en") == 0) return I18N_LANG_EN;
    return I18N_LANG_ZH;
}

static void copy_str_n(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dstsz) n = dstsz - 1;
    if (n > 0 && src) memcpy(dst, src, n);
    dst[n] = '\0';
}

static void hostname_buf(char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    char tmp[256];
    if (gethostname(tmp, sizeof(tmp)) == 0 && tmp[0] != '\0') {
        tmp[sizeof(tmp) - 1] = '\0';
        copy_str_n(out, outsz, tmp);
    } else {
        copy_str_n(out, outsz, "unknown");
    }
}

static const char *localized_rule(i18n_lang_t lang, const char *raw) {
    static const char *const k_raw[] = {
        "cpu", "memory", "swap", "disk", "io_busy", "await"
    };
    static const char *const k_keys[] = {
        "alert.rule.cpu", "alert.rule.memory", "alert.rule.swap",
        "alert.rule.disk", "alert.rule.io_busy", "alert.rule.await"
    };
    if (raw) {
        for (size_t i = 0; i < sizeof(k_raw) / sizeof(k_raw[0]); i++) {
            if (strcmp(raw, k_raw[i]) == 0) return i18n_get_for(lang, k_keys[i]);
        }
        if (raw[0] != '\0') return raw;
    }
    return i18n_get_for(lang, "alert.msg.none");
}

static const char *level_label(i18n_lang_t lang, alert_level_t level) {
    switch (level) {
    case ALERT_LEVEL_OK:
        return i18n_get_for(lang, "alert.level.ok");
    case ALERT_LEVEL_WARN:
        return i18n_get_for(lang, "alert.level.warn");
    case ALERT_LEVEL_CRIT:
        return i18n_get_for(lang, "alert.level.crit");
    }
    return i18n_get_for(lang, "alert.msg.none");
}

static const char *alert_level_raw(alert_level_t level) {
    switch (level) {
    case ALERT_LEVEL_WARN:
        return "warn";
    case ALERT_LEVEL_CRIT:
        return "crit";
    case ALERT_LEVEL_OK:
    default:
        return "ok";
    }
}

static const char *event_key(alert_event_type_t type) {
    switch (type) {
    case ALERT_EVENT_PENDING:
        return "alert.event.pending";
    case ALERT_EVENT_FIRING:
        return "alert.event.firing";
    case ALERT_EVENT_ESCALATED:
        return "alert.event.escalated";
    case ALERT_EVENT_RECOVERED:
        return "alert.event.recovered";
    case ALERT_EVENT_NONE:
    default:
        return "alert.msg.none";
    }
}

/* varargs localized stderr line (format string comes from the i18n table). */
static void stderr_fmt(i18n_lang_t lang, const char *key, ...) {
    const char *fmt = i18n_get_for(lang, key);
    char buf[2048];
    va_list ap;
    va_start(ap, key);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
    fflush(stderr);
}

/* ---------------- event / throttle helpers ---------------- */

static int daemon_event_sync(const config_t *cfg, i18n_lang_t lang, int64_t ts,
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

static void daemon_event_queue_init(i18n_lang_t lang) {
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
    stderr_fmt(lang, "daemon.warn.events_dropped", delta);
}

static void daemon_event_item_copy(daemon_event_item_t *it,
                                   i18n_lang_t lang, int64_t ts,
                                   const char *type, const char *level,
                                   const char *message_key,
                                   const storage_event_extra_t *extra) {
    memset(it, 0, sizeof(*it));
    it->ts = ts;
    copy_str_n(it->type, sizeof(it->type), type ? type : "event");
    copy_str_n(it->level, sizeof(it->level), level ? level : "info");
    copy_str_n(it->message, sizeof(it->message),
               i18n_get_for(lang, message_key));
    if (extra) {
        it->extra = *extra;
        it->extra.rule = NULL;
        it->extra.alert_level = NULL;
        it->extra.report_date = NULL;
        it->extra.reason = NULL;
        if (extra->rule) {
            copy_str_n(it->rule, sizeof(it->rule), extra->rule);
            it->extra.rule = it->rule;
        }
        if (extra->alert_level) {
            copy_str_n(it->alert_level, sizeof(it->alert_level),
                       extra->alert_level);
            it->extra.alert_level = it->alert_level;
        }
        if (extra->report_date) {
            copy_str_n(it->report_date, sizeof(it->report_date),
                       extra->report_date);
            it->extra.report_date = it->report_date;
        }
        if (extra->reason) {
            copy_str_n(it->reason, sizeof(it->reason), extra->reason);
            it->extra.reason = it->reason;
        }
    }
}

static int daemon_event(const config_t *cfg, i18n_lang_t lang, int64_t ts,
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

static void daemon_event_queue_poll(const config_t *cfg, i18n_lang_t lang) {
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

static int daemon_event_queue_busy(void) {
    return g_event_queue.initialized &&
           (g_event_queue.worker_pid > 0 || g_event_queue.count > 0);
}

static void daemon_event_queue_shutdown(const config_t *cfg,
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

typedef struct {
    int warned;
    double last_mono;
} throttle_t;

static void daemon_storage_error(const config_t *cfg, i18n_lang_t lang,
                                 int64_t wall, double mono, throttle_t *th,
                                 const char *what, int code) {
    if (th->warned && mono - th->last_mono < 60.0) return;
    th->warned = 1;
    th->last_mono = mono;
    char detail[256];
    snprintf(detail, sizeof(detail), "%s: %s", what, storage_strerror(code));
    stderr_fmt(lang, "daemon.storage_error_line", detail);
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.has_reason = 1;
    extra.reason = detail;
    daemon_event(cfg, lang, wall, "storage_error", "error",
                 "event.storage_error", &extra);
}

/* ---------------- pure detection helpers ---------------- */

int daemon_clock_jump_delta(int64_t prev_wall, double prev_mono, int64_t wall,
                            double mono, double *out_delta) {
    double dwall = (double)(wall - prev_wall);
    double dmono = mono - prev_mono;
    double diff = dwall - dmono;
    if (fabs(diff) > 5.0) {
        if (out_delta) *out_delta = diff;
        return 1;
    }
    return 0;
}

int daemon_is_sampling_gap(double prev_mono, double mono,
                           int raw_interval_seconds, double *out_gap_seconds) {
    if (raw_interval_seconds <= 0) return 0;
    double gap = mono - prev_mono;
    if (gap > (double)raw_interval_seconds * 2.5) {
        if (out_gap_seconds) *out_gap_seconds = gap;
        return 1;
    }
    return 0;
}

int daemon_gap_tick_advance(double *last_healthy_mono, double mono,
                            int raw_interval_seconds,
                            double *out_gap_seconds) {
    if (!last_healthy_mono) return 0;
    int gap = daemon_is_sampling_gap(*last_healthy_mono, mono,
                                     raw_interval_seconds, out_gap_seconds);
    *last_healthy_mono = mono;
    return gap;
}

/* ---------------- alerts dispatch ---------------- */

typedef struct {
    int valid;
    feishu_alert_t alert;
} pending_alert_t;

typedef struct {
    const config_t *cfg;
    i18n_lang_t lang;
    char hostname[128];
    alert_rule_state_t states[CONFIG_RULE_COUNT];
    int inflight;
    char inflight_rule_raw[64];
    char inflight_rule_disp[64];
    char inflight_event[64];
    char inflight_level_disp[64];
    char inflight_level_raw[8];
    pending_alert_t pending;
} daemon_ctx_t;

static void alert_display_names(const daemon_ctx_t *dc,
                                const feishu_alert_t *alert, char *rule,
                                size_t rule_sz, char *event, size_t event_sz,
                                char *level, size_t level_sz) {
    copy_str_n(rule, rule_sz, localized_rule(dc->lang, alert->rule_name));
    copy_str_n(event, event_sz, alert->message);
    copy_str_n(level, level_sz, level_label(dc->lang, alert->level));
}

static void log_alert_send_failure(const daemon_ctx_t *dc, const char *rule,
                                   const char *event, const char *level,
                                   const char *reason) {
    stderr_fmt(dc->lang, "watch.event.failed", rule, event, level,
               reason ? reason : "");
}

static void log_alert_send_failure_event(const daemon_ctx_t *dc,
                                         int64_t wall, const char *rule_raw,
                                         const char *alert_level,
                                         const char *reason) {
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.rule = rule_raw;
    extra.alert_level = alert_level;
    extra.has_reason = 1;
    extra.reason = reason ? reason : "";
    daemon_event(dc->cfg, dc->lang, wall, "alert_send_failed", "error",
                 "event.alert_send_failed", &extra);
}

static void dispatch_alert(daemon_ctx_t *dc, const feishu_alert_t *alert,
                           int64_t wall) {
    if (feishu_has_async()) {
        dc->pending.alert = *alert;
        dc->pending.valid = 1;
        return;
    }
    char rule[64], event[64], level[64];
    alert_display_names(dc, alert, rule, sizeof(rule), event, sizeof(event),
                        level, sizeof(level));
    char err[256];
    err[0] = '\0';
    int rc = feishu_send_alert(dc->cfg, alert, err, sizeof(err));
    if (rc == MTRTOOL_OK) {
        copy_str_n(dc->inflight_rule_raw, sizeof(dc->inflight_rule_raw),
                   alert->rule_name);
        copy_str_n(dc->inflight_rule_disp, sizeof(dc->inflight_rule_disp),
                   rule);
        copy_str_n(dc->inflight_event, sizeof(dc->inflight_event), event);
        copy_str_n(dc->inflight_level_disp, sizeof(dc->inflight_level_disp),
                   level);
        copy_str_n(dc->inflight_level_raw, sizeof(dc->inflight_level_raw),
                   alert_level_raw(alert->level));
        dc->inflight = 1;
    } else if (rc == MTRTOOL_ERR_BUSY) {
        dc->pending.alert = *alert;
        dc->pending.valid = 1;
    } else {
        const char *reason =
            err[0] ? err : mtrtool_status_str((mtrtool_status_t)rc);
        log_alert_send_failure(dc, rule, event, level, reason);
        log_alert_send_failure_event(dc, wall, alert->rule_name,
                                     alert_level_raw(alert->level), reason);
    }
}

static void finish_async_send(daemon_ctx_t *dc, int64_t wall) {
    if (feishu_async_state() == FEISHU_ASYNC_SUCCESS) {
        stderr_fmt(dc->lang, "watch.event.sent", dc->inflight_rule_disp,
                   dc->inflight_event, dc->inflight_level_disp);
        storage_event_extra_t extra;
        memset(&extra, 0, sizeof(extra));
        extra.rule = dc->inflight_rule_raw;
        extra.alert_level = dc->inflight_level_raw;
        daemon_event(dc->cfg, dc->lang, wall, "alert_sent", "info",
                     "event.alert_sent", &extra);
    } else {
        const char *reason = feishu_async_message();
        log_alert_send_failure(dc, dc->inflight_rule_disp,
                               dc->inflight_event, dc->inflight_level_disp,
                               reason);
        log_alert_send_failure_event(dc, wall, dc->inflight_rule_raw,
                                     dc->inflight_level_raw, reason);
    }
    dc->inflight = 0;
    if (dc->pending.valid) {
        feishu_alert_t next = dc->pending.alert;
        dc->pending.valid = 0;
        dispatch_alert(dc, &next, wall);
    }
}

static void record_alert_event(daemon_ctx_t *dc, const alert_event_t *ev,
                               int64_t wall, const char *rule_raw) {
    const char *type = NULL;
    const char *msg_key = NULL;
    const char *log_level = "warn";
    switch (ev->type) {
    case ALERT_EVENT_FIRING:
        type = "alert_triggered";
        msg_key = "event.alert_triggered";
        log_level = "warn";
        break;
    case ALERT_EVENT_ESCALATED:
        type = "alert_escalated";
        msg_key = "event.alert_escalated";
        log_level = "warn";
        break;
    case ALERT_EVENT_RECOVERED:
        type = "alert_recovered";
        msg_key = "event.alert_recovered";
        log_level = "info";
        break;
    default:
        return;
    }
    storage_event_extra_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.rule = rule_raw;
    extra.alert_level = alert_level_raw(ev->level);
    extra.has_value = 1;
    extra.value = ev->value;
    extra.has_threshold = 1;
    extra.threshold = ev->threshold;
    extra.has_duration = 1;
    extra.duration_seconds = ev->duration_seconds;
    daemon_event(dc->cfg, dc->lang, wall, type, log_level, msg_key, &extra);
}

/* ---------------- history writing ---------------- */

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

static void daemon_note_healthy_tick(const config_t *cfg, i18n_lang_t lang,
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
        copy_str_n(e->hash, sizeof(e->hash), hash);
        e->last_ts = 0.0;
        return &e->last_ts;
    }
    size_t worst = 0;
    for (size_t i = 1; i < hist->mount_ts_count; i++) {
        if (hist->mount_ts[i].last_ts < hist->mount_ts[worst].last_ts) {
            worst = i;
        }
    }
    copy_str_n(hist->mount_ts[worst].hash,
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
        copy_str_n(e->name, sizeof(e->name), name);
        e->last_ts = 0.0;
        return &e->last_ts;
    }
    size_t worst = 0;
    for (size_t i = 1; i < hist->disk_ts_count; i++) {
        if (hist->disk_ts[i].last_ts < hist->disk_ts[worst].last_ts) {
            worst = i;
        }
    }
    copy_str_n(hist->disk_ts[worst].name,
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
    copy_str_n(m->slots[slot].hash, sizeof(m->slots[slot].hash), hash);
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

static void svc_ts_map_free(daemon_svc_ts_map_t *m);

static void svc_ts_prune(daemon_svc_ts_map_t *m, uint64_t tick) {
    size_t keep = 0;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].used && m->slots[i].seen_tick == tick) keep++;
    }
    if (keep == 0) {
        svc_ts_map_free(m);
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

static void svc_ts_map_free(daemon_svc_ts_map_t *m) {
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
        copy_str_n(e->hash, sizeof(e->hash), hash);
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

static void svc_meta_clear(svc_meta_cache_t *c) {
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

static void svc_meta_batch_free(svc_meta_batch_t *b) {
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

static history_write_result_t daemon_write_history(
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
                copy_str_n(mm->key, sizeof(mm->key), m->mount_key);
                copy_str_n(mm->mount, sizeof(mm->mount), m->mount);
                copy_str_n(mm->device, sizeof(mm->device), m->device);
                copy_str_n(mm->fstype, sizeof(mm->fstype), m->fstype);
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
static void daemon_event_on_stop(const config_t *cfg, i18n_lang_t lang,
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

static void daemon_run_cleanup(const config_t *cfg, i18n_lang_t lang,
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

/* ---------------- daemon main loop ---------------- */

int daemon_run(const config_t *cfg) {
    if (!cfg) return MTRTOOL_ERR_INVALID_ARG;
    i18n_lang_t lang = cfg_lang(cfg);
    int storage_enabled = cfg->storage_enabled ? 1 : 0;
    int enabled_rules = 0;
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        if (cfg->alerts_enabled && cfg->rules[i].enabled) enabled_rules++;
    }

    /* 1. Storage directory + single-instance lock. */
    storage_lock_t lock;
    storage_lock_init(&lock);
    char storage_err[256];
    storage_err[0] = '\0';
    if (storage_enabled) {
        if (storage_ensure_dirs(cfg->storage_dir, storage_err,
                                sizeof(storage_err)) != STORAGE_OK) {
            stderr_fmt(lang, "daemon.err.storage", storage_err);
            return MTRTOOL_ERR_IO;
        }
        int lrc = storage_lock_acquire(cfg->storage_dir, &lock);
        if (lrc == STORAGE_ERR_LOCKED) {
            stderr_fmt(lang, "daemon.err.locked", cfg->storage_dir);
            return MTRTOOL_ERR_BUSY;
        }
        if (lrc != STORAGE_OK) {
            stderr_fmt(lang, "daemon.err.lock", storage_strerror(lrc));
            return (int)lrc;
        }
    }

    /* 2. Collector ctx + alert rule states. */
    alert_rule_state_t states[CONFIG_RULE_COUNT];
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        int rc = alerts_init_rule(&states[i], i, &cfg->rules[i]);
        if (rc != MTRTOOL_OK) {
            stderr_fmt(lang, "daemon.err.init",
                       mtrtool_status_str((mtrtool_status_t)rc));
            if (storage_enabled) storage_lock_release(&lock);
            return rc;
        }
    }
    collectors_ctx_t *ctx = collectors_ctx_create(cfg);
    if (!ctx) {
        stderr_fmt(lang, "daemon.err.init",
                   i18n_get_for(lang, "watch.err.oom"));
        if (storage_enabled) storage_lock_release(&lock);
        return MTRTOOL_ERR_NOMEM;
    }

    daemon_ctx_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.cfg = cfg;
    dc.lang = lang;
    hostname_buf(dc.hostname, sizeof(dc.hostname));
    memcpy(dc.states, states, sizeof(states));

    /* 3. Signals: graceful stop on INT/TERM/HUP; ignore SIGPIPE. */
    g_daemon_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = daemon_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    struct sigaction old_int, old_term, old_hup, old_pipe;
    int have_int = sigaction(SIGINT, &sa, &old_int) == 0;
    int have_term = sigaction(SIGTERM, &sa, &old_term) == 0;
    int have_hup = sigaction(SIGHUP, &sa, &old_hup) == 0;
    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    int have_pipe = sigaction(SIGPIPE, &ign, &old_pipe) == 0;

    if (cfg->alerts_enabled) {
        if (cfg->feishu_webhook[0] == '\0') {
            stderr_fmt(lang, "daemon.warn.webhook_missing");
        } else if (!feishu_validate_webhook(cfg->feishu_webhook)) {
            stderr_fmt(lang, "daemon.warn.webhook_invalid");
        }
    }

    /* 4. Clock setup (test-only injection advances with the monotonic clock). */
    double mono_start = collectors_monotonic_now();
    int injected_clock = 0;
    int64_t injected_base = 0;
    if (util_test_now_env(&injected_base)) {
        injected_clock = 1;
    } else {
        injected_base = (int64_t)time(NULL);
    }
    int64_t start_wall =
        injected_clock
            ? injected_base + (int64_t)(collectors_monotonic_now() - mono_start)
            : (int64_t)time(NULL);
    collectors_ctx_set_wall_clock(ctx, injected_clock, injected_base,
                                  mono_start);

    /* 5. Event + startup cleanup (report state is re-read fresh under
       report.lock whenever a report is due). */
    daemon_event_queue_init(lang);
    throttle_t throttle;
    memset(&throttle, 0, sizeof(throttle));
    if (storage_enabled) {
        int evrc = daemon_event_sync(cfg, lang, start_wall, "daemon_start",
                                     "info", "event.daemon_start", NULL);
        if (evrc != STORAGE_OK) {
            stderr_fmt(lang, "daemon.err.event", storage_strerror(evrc));
            collectors_ctx_destroy(ctx);
            storage_lock_release(&lock);
            return MTRTOOL_ERR_IO;
        }
        daemon_run_cleanup(cfg, lang, start_wall, mono_start, &throttle, 1);
    }
    const char *storage_desc =
        storage_enabled ? cfg->storage_dir
                        : i18n_get_for(lang, "daemon.storage.disabled");
    stderr_fmt(lang, "daemon.started", dc.hostname, enabled_rules,
               storage_desc);

    /* Buffers reused each history tick. */
    storage_mount_meta_t *mount_meta =
        calloc(METRICS_MAX_MOUNTS, sizeof(storage_mount_meta_t));

    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);

    int raw_interval = cfg->raw_interval_seconds > 0
                           ? cfg->raw_interval_seconds
                           : 5;
    int daily_hour = 10, daily_min = 0;
    report_daily_time_hm(cfg, &daily_hour, &daily_min);
    history_state_t hist;
    memset(&hist, 0, sizeof(hist));
    hist.last_history_ok = 1;
    hist.last_healthy_mono = mono_start;
    report_async_t report_ctx;
    report_async_init(&report_ctx);
    char report_no_data_date[16];
    report_no_data_date[0] = '\0';
    int64_t report_no_data_until_wall = 0;
    double next_history = mono_start;
    double next_cleanup = mono_start + 3600.0;
    int processed_write = 0; /* first history write occurs on first loop */
    int have_clock_prev = 0;
    int64_t prev_wall = start_wall;
    double prev_mono = mono_start;
    char last_date[STORAGE_DATE_LEN];
    last_date[0] = '\0';
    char warned_no_storage_report[16];
    warned_no_storage_report[0] = '\0';

    while (!g_daemon_stop) {
        double mono = collectors_monotonic_now();
        int64_t wall = injected_clock
                           ? injected_base + (int64_t)(mono - mono_start)
                           : (int64_t)time(NULL);

        /* Async polling: report send and alert send share the single Feishu
           in-flight job, so only one owner polls it at a time. */
        if (collectors_ctx_has_async_work(ctx)) {
            (void)collectors_ctx_poll_async(ctx);
        }
        if (storage_enabled) {
            report_async_maintenance(cfg, lang, wall, &report_ctx);
            daemon_event_queue_poll(cfg, lang);
        }
        /* The single Feishu curl job belongs to whoever started it: while a
           report is only preparing, an alert curl may be in flight and must
           still be polled/finished here; once report send starts,
           report_async_poll owns polling it. */
        if (cfg->alerts_enabled && feishu_has_async() &&
            !report_async_sending(&report_ctx)) {
            if (feishu_poll_async()) {
                finish_async_send(&dc, wall);
            }
        }
        if (report_ctx.in_flight) {
            report_attempt_result_t rres;
            if (report_async_poll(cfg, lang, wall, &report_ctx, &rres)) {
                if (rres.state_corrupt) {
                    const char *sd =
                        rres.corrupt_entry[0]
                            ? rres.corrupt_entry
                            : (rres.pending_date[0] ? rres.pending_date
                                                    : rres.today_date);
                    stderr_fmt(lang, "daemon.report.state_corrupt", sd,
                               cfg->storage_dir, sd);
                } else if (rres.pending_unconfirmed) {
                    const char *pd = rres.pending_date[0]
                                         ? rres.pending_date
                                         : rres.today_date;
                    stderr_fmt(lang, "daemon.report.pending_unconfirmed", pd,
                               pd, cfg->storage_dir, pd);
                } else if (rres.already_sent) {
                    /* delivery proof reconciled; no log/send */
                } else if (rres.sent) {
                    if (rres.state_save_failed) {
                        stderr_fmt(lang, "daemon.report.state_failed",
                                   rres.error);
                    } else {
                        stderr_fmt(lang, "daemon.report.sent",
                                   rres.archive_path);
                    }
                } else if (rres.no_data) {
                    stderr_fmt(lang, "daemon.report.skipped");
                    copy_str_n(report_no_data_date,
                               sizeof(report_no_data_date),
                               rres.today_date);
                    report_no_data_until_wall =
                        wall + REPORT_RETRY_INTERVAL_SECONDS;
                } else if (!rres.attempted) {
                    if (rres.error_code != STORAGE_OK) {
                        daemon_storage_error(cfg, lang, wall, mono,
                                             &throttle, "report",
                                             rres.error_code);
                    }
                } else if (rres.state_save_failed) {
                    stderr_fmt(lang, "daemon.report.failed_state",
                               rres.error, rres.state_error);
                } else {
                    stderr_fmt(lang, "daemon.report.failed", rres.error);
                }
            }
        }
        if (cfg->alerts_enabled && !feishu_has_async() && dc.pending.valid) {
            feishu_alert_t next = dc.pending.alert;
            dc.pending.valid = 0;
            dispatch_alert(&dc, &next, wall);
        }

        /* Collector schedule + alert evaluation. */
        double due = collectors_ctx_next_due(ctx);
        if (due <= 0.0 || mono >= due - 1e-9) {
            char cerr[256];
            int crc = collectors_ctx_collect_at(ctx, mono, &snap, cerr,
                                                sizeof(cerr));
            if (crc == MTRTOOL_OK && cfg->alerts_enabled) {
                for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
                    if (!cfg->rules[i].enabled) continue;
                    double value = 0.0;
                    if (!alerts_rule_value(i, &snap, &value)) continue;
                    alert_event_t ev;
                    memset(&ev, 0, sizeof(ev));
                    int erc = alerts_evaluate(&cfg->rules[i], &dc.states[i],
                                              value, mono, &ev);
                    if (erc != 1) continue;
                    if (ev.type != ALERT_EVENT_FIRING &&
                        ev.type != ALERT_EVENT_ESCALATED &&
                        ev.type != ALERT_EVENT_RECOVERED) {
                        continue;
                    }
                    const char *raw_name = config_rule_name(i);
                    record_alert_event(&dc, &ev, wall,
                                       raw_name ? raw_name : "");
                    feishu_alert_t fa;
                    memset(&fa, 0, sizeof(fa));
                    copy_str_n(fa.hostname, sizeof(fa.hostname), dc.hostname);
                    copy_str_n(fa.rule_name, sizeof(fa.rule_name),
                               raw_name ? raw_name : "");
                    fa.level = ev.level;
                    fa.value = ev.value;
                    fa.threshold = ev.threshold;
                    fa.duration_seconds = ev.duration_seconds;
                    fa.timestamp = (double)wall;
                    snprintf(fa.message, sizeof(fa.message), "%s",
                             i18n_get_for(lang, event_key(ev.type)));
                    dispatch_alert(&dc, &fa, wall);
                }
            } else if (crc != MTRTOOL_OK) {
                /* Collector error: keep running; report through storage event. */
                daemon_storage_error(cfg, lang, wall, mono, &throttle,
                                     "collector", crc);
            }
        }

        /* History tick (monotonic schedule). */
        if (storage_enabled &&
            (!processed_write || mono >= next_history - 1e-9)) {
            history_write_result_t hres = daemon_write_history(
                cfg, ctx, &snap, wall, mono, lang, &hist, mount_meta,
                METRICS_MAX_MOUNTS, &throttle);
            if (hres.host_ok) {
                /* Detect stalls based on the interval since the last healthy
                   history write/tick, not merely since the last failed try. */
                daemon_note_healthy_tick(cfg, lang, wall, mono, raw_interval,
                                         &hist);
                hist.last_history_ok = 1;
            } else if (hres.attempted) {
                /* Host write failed: keep the previous healthy baseline so a
                   later successful write reports the full gap. */
                hist.last_history_ok = 0;
            } else if (hist.last_history_ok) {
                /* No new sample was due (raw_interval faster than the
                   sampling interval); still a healthy tick, but check the
                   loop stall before advancing the baseline so a pause that
                   ends before the next sample is due is still reported once. */
                daemon_note_healthy_tick(cfg, lang, wall, mono, raw_interval,
                                         &hist);
            }
            if (!processed_write) {
                processed_write = 1;
                next_history = mono + (double)raw_interval;
            } else {
                next_history += (double)raw_interval;
                if (next_history <= mono) {
                    next_history = mono + (double)raw_interval;
                }
            }
        }

        /* Hourly retention cleanup. */
        if (storage_enabled && mono >= next_cleanup) {
            daemon_run_cleanup(cfg, lang, wall, mono, &throttle, 0);
            /* Meta may have been pruned; resubmit active identities once. */
            svc_meta_clear(&hist.meta_cache);
            next_cleanup = mono + 3600.0;
        }

        /* Daily report scheduling. */
        if (cfg->report_enabled) {
            if (!storage_enabled) {
                char today8[STORAGE_DATE_LEN];
                util_format_local_date(wall, today8);
                char today_dash[16];
                snprintf(today_dash, sizeof(today_dash), "%.4s-%.2s-%.2s",
                         today8, today8 + 4, today8 + 6);
                int hh = 0, mm = 0;
                util_local_hms(wall, &hh, &mm, NULL);
                if (hh * 60 + mm >= daily_hour * 60 + daily_min &&
                    strcmp(warned_no_storage_report, today_dash) != 0) {
                    copy_str_n(warned_no_storage_report,
                               sizeof(warned_no_storage_report), today_dash);
                    stderr_fmt(lang, "daemon.warn.report_no_storage");
                }
            } else if (!report_ctx.in_flight && !feishu_has_async()) {
                char today8[STORAGE_DATE_LEN];
                util_format_local_date(wall, today8);
                char today_dash[16];
                snprintf(today_dash, sizeof(today_dash), "%.4s-%.2s-%.2s",
                         today8, today8 + 4, today8 + 6);
                int suppressed =
                    strcmp(report_no_data_date, today_dash) == 0 &&
                    wall < report_no_data_until_wall;
                if (!suppressed) {
                    report_attempt_result_t rres;
                    int rrc = report_async_begin(
                        cfg, lang, wall, daily_hour, daily_min,
                        REPORT_RETRY_INTERVAL_SECONDS,
                        REPORT_RETRY_MAX_ATTEMPTS, 0, &report_ctx, &rres);
                    if (rrc != STORAGE_OK) {
                        daemon_storage_error(cfg, lang, wall, mono,
                                             &throttle, "report", rrc);
                    } else if (rres.attempted) {
                        if (rres.no_data) {
                            stderr_fmt(lang, "daemon.report.skipped");
                            copy_str_n(report_no_data_date,
                                       sizeof(report_no_data_date),
                                       today_dash);
                            report_no_data_until_wall =
                                wall + REPORT_RETRY_INTERVAL_SECONDS;
                        } else if (rres.in_flight) {
                            /* completion handled by report_async_poll */
                        } else if (rres.state_save_failed) {
                            stderr_fmt(lang, "daemon.report.state_failed",
                                       rres.error);
                        } else if (rres.sent) {
                            stderr_fmt(lang, "daemon.report.sent",
                                       rres.archive_path);
                        } else {
                            stderr_fmt(lang, "daemon.report.failed",
                                       rres.error);
                        }
                    }
                }
            }
        }

        /* Clock jump detection (wall vs monotonic delta and date rollback). */
        if (storage_enabled) {
            double jump = 0.0;
            int jumped = 0;
            if (have_clock_prev &&
                daemon_clock_jump_delta(prev_wall, prev_mono, wall, mono,
                                        &jump)) {
                storage_event_extra_t extra;
                memset(&extra, 0, sizeof(extra));
                extra.has_delta_seconds = 1;
                extra.delta_seconds = jump;
                daemon_event(cfg, lang, wall, "clock_jump", "warn",
                             "event.clock_jump", &extra);
                jumped = 1;
            }
            char today8[STORAGE_DATE_LEN];
            util_format_local_date(wall, today8);
            if (!jumped && last_date[0] != '\0' &&
                util_date_valid(today8) &&
                strcmp(today8, last_date) < 0) {
                daemon_event(cfg, lang, wall, "clock_jump", "warn",
                             "event.clock_jump", NULL);
            }
            copy_str_n(last_date, sizeof(last_date), today8);
            prev_wall = wall;
            prev_mono = mono;
            have_clock_prev = 1;
        }

        if (g_daemon_stop) break;

        /* Wake at the earliest of collector due, history tick, report/cleanup
         * check, capped at 0.5 s so signals/report checks stay responsive. */
        double sleep_s = 0.5;
        if (storage_enabled) daemon_event_queue_poll(cfg, lang);
        if (feishu_has_async() || collectors_ctx_has_async_work(ctx) ||
            dc.pending.valid || report_ctx.in_flight ||
            report_ctx.bg_reconcile || report_ctx.save_pid > 0 ||
            daemon_event_queue_busy()) {
            sleep_s = 0.05;
        }
        double now2 = collectors_monotonic_now();
        double next = collectors_ctx_next_due(ctx);
        if (next > 0.0) {
            double d = next - now2;
            if (d > 0.0 && d < sleep_s) sleep_s = d;
        }
        if (storage_enabled && processed_write) {
            double d = next_history - now2;
            if (d > 0.0 && d < sleep_s) sleep_s = d;
        }
        if (sleep_s < 0.005) sleep_s = 0.005;
        struct timespec ts;
        ts.tv_sec = (time_t)sleep_s;
        ts.tv_nsec = (long)((sleep_s - (double)ts.tv_sec) * 1e9);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        nanosleep(&ts, NULL);
    }

    /* Graceful shutdown: cancel/reap children, write daemon_stop, release.
       Pass the current wall time so a completed-but-unpolled delivery is
       finalized under the actual completion date (even across midnight). */
    int64_t stop_wall = injected_clock
                            ? injected_base +
                                  (int64_t)(collectors_monotonic_now() -
                                            mono_start)
                            : (int64_t)time(NULL);
    int cancel_rc = report_async_cancel_at(cfg, lang, stop_wall, &report_ctx);
    if (cancel_rc != STORAGE_OK) {
        /* report_async_cancel_at printed the localized persistence-failure
           reason; exit 1 instead of silently losing proof/retry state. */
    }
    feishu_cancel_async();
    collectors_ctx_destroy(ctx);
    if (storage_enabled) {
        daemon_event_queue_shutdown(cfg, lang, 250);
        daemon_event_on_stop(cfg, lang, stop_wall, "daemon_stop", "info",
                             "event.daemon_stop", NULL);
    }
    stderr_fmt(lang, "daemon.stopped");
    svc_ts_map_free(&hist.svc_ts);
    svc_meta_clear(&hist.meta_cache);
    svc_meta_batch_free(&hist.meta_batch);
    free(mount_meta);
    if (storage_enabled) storage_lock_release(&lock);
    if (have_int) sigaction(SIGINT, &old_int, NULL);
    if (have_term) sigaction(SIGTERM, &old_term, NULL);
    if (have_hup) sigaction(SIGHUP, &old_hup, NULL);
    if (have_pipe) sigaction(SIGPIPE, &old_pipe, NULL);
    return cancel_rc == STORAGE_OK ? MTRTOOL_OK : MTRTOOL_ERR_IO;
}
