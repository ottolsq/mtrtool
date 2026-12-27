#include "metrics.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void metrics_snapshot_init(metrics_snapshot_t *snapshot) {
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->timestamp = 0.0;
    snapshot->updated = 0;
    snapshot->fast_timestamp = 0.0;
    snapshot->disk_usage_timestamp = 0.0;
    snapshot->services_timestamp = 0.0;
    snapshot->gpu_timestamp = 0.0;

    snapshot->cpu_util_pct = NAN;
    snapshot->mem_used_mb = NAN;
    snapshot->mem_total_mb = NAN;
    snapshot->mem_util_pct = NAN;
    snapshot->swap_used_mb = NAN;
    snapshot->swap_total_mb = NAN;
    snapshot->swap_util_pct = NAN;
    snapshot->load1 = NAN;
    snapshot->load5 = NAN;
    snapshot->load15 = NAN;

    snapshot->gpu_present = 0;
    snapshot->gpu_util_pct = NAN;
    snapshot->gpu_mem_used_mb = NAN;
    snapshot->gpu_mem_total_mb = NAN;
    snapshot->gpu_temp_c = NAN;

    snapshot->net_public_tx_mbps = NAN;
    snapshot->net_internal_tx_mbps = NAN;

    snapshot->disk_read_kbps = NAN;
    snapshot->disk_write_kbps = NAN;
    snapshot->io_await_ms = NAN;
    snapshot->io_svctm_ms = NAN;
    snapshot->io_busy_pct = NAN;

    snapshot->disk_io_count = 0;
    snapshot->disk_usage_count = 0;
    snapshot->service_count = 0;

    for (size_t i = 0; i < METRICS_MAX_DISKS; i++) {
        snapshot->disks[i].read_kbps = NAN;
        snapshot->disks[i].write_kbps = NAN;
        snapshot->disks[i].await_ms = NAN;
        snapshot->disks[i].svctm_ms = NAN;
        snapshot->disks[i].busy_pct = NAN;
    }
}

void metrics_snapshot_mark_all(metrics_snapshot_t *snapshot) {
    if (!snapshot) return;
    snapshot->updated = METRICS_UPDATE_FAST | METRICS_UPDATE_DISK_USAGE |
                        METRICS_UPDATE_SERVICES | METRICS_UPDATE_GPU;
    snapshot->fast_timestamp = snapshot->timestamp;
    snapshot->disk_usage_timestamp = snapshot->timestamp;
    snapshot->services_timestamp = snapshot->timestamp;
    snapshot->gpu_timestamp = snapshot->timestamp;
    for (size_t i = 0; i < snapshot->disk_usage_count; i++) {
        snapshot->disk_usages[i].updated = 1;
        snapshot->disk_usages[i].timestamp = snapshot->timestamp;
    }
}

int metric_ring_init(metric_ring_t *ring, size_t capacity) {
    if (!ring) return -1;
    memset(ring, 0, sizeof(*ring));
    if (capacity == 0 || capacity > SIZE_MAX / sizeof(double)) return -1;
    ring->values = (double *)calloc(capacity, sizeof(double));
    ring->timestamps = (double *)calloc(capacity, sizeof(double));
    if (!ring->values || !ring->timestamps) {
        free(ring->values);
        free(ring->timestamps);
        memset(ring, 0, sizeof(*ring));
        return -1;
    }
    ring->capacity = capacity;
    return 0;
}

void metric_ring_free(metric_ring_t *ring) {
    if (!ring) return;
    free(ring->values);
    free(ring->timestamps);
    memset(ring, 0, sizeof(*ring));
}

void metric_ring_clear(metric_ring_t *ring) {
    if (!ring || !ring->values || !ring->timestamps) return;
    ring->head = 0;
    ring->count = 0;
}

int metric_ring_push(metric_ring_t *ring, double value, double timestamp) {
    if (!ring || !ring->values || !ring->timestamps || ring->capacity == 0) {
        return -1;
    }
    ring->values[ring->head] = value;
    ring->timestamps[ring->head] = timestamp;
    ring->head = (ring->head + 1) % ring->capacity;
    if (ring->count < ring->capacity) ring->count++;
    return 0;
}

size_t metric_ring_count(const metric_ring_t *ring) {
    return (ring && ring->values) ? ring->count : 0;
}

int metric_ring_get(const metric_ring_t *ring, size_t index,
                    double *value, double *timestamp) {
    if (!ring || !ring->values || !ring->timestamps) return -1;
    if (index >= ring->count) return -1;
    size_t start = (ring->head + ring->capacity - ring->count) % ring->capacity;
    size_t slot = (start + index) % ring->capacity;
    if (value) *value = ring->values[slot];
    if (timestamp) *timestamp = ring->timestamps[slot];
    return 0;
}

size_t metric_ring_to_array(const metric_ring_t *ring, double *out, size_t max_n) {
    if (!ring || !ring->values || !out || max_n == 0) return 0;
    size_t n = ring->count;
    if (n > max_n) n = max_n;
    for (size_t i = 0; i < n; i++) {
        if (metric_ring_get(ring, i, &out[i], NULL) != 0) return i;
    }
    return n;
}

size_t metric_ring_window_timed(const metric_ring_t *ring, double now,
                                double window_seconds, double *out_values,
                                double *out_timestamps, size_t max_n) {
    if (!ring || !ring->values || !ring->timestamps ||
        (!out_values && !out_timestamps) || max_n == 0) {
        return 0;
    }
    if (!isfinite(now) || !isfinite(window_seconds) || window_seconds <= 0.0) {
        return 0;
    }
    size_t count = ring->count;
    if (count == 0) return 0;
    size_t start = (ring->head + ring->capacity - count) % ring->capacity;
    double cutoff = now - window_seconds;
    size_t first = count;
    for (size_t i = 0; i < count; i++) {
        size_t slot = (start + i) % ring->capacity;
        if (ring->timestamps[slot] >= cutoff) {
            first = i;
            break;
        }
    }
    if (first >= count) return 0;
    size_t available = count - first;
    if (available > max_n) {
        first += available - max_n;
        available = max_n;
    }
    for (size_t i = 0; i < available; i++) {
        size_t slot = (start + first + i) % ring->capacity;
        if (out_values) out_values[i] = ring->values[slot];
        if (out_timestamps) out_timestamps[i] = ring->timestamps[slot];
    }
    return available;
}

size_t metric_ring_window(const metric_ring_t *ring, double now,
                          double window_seconds, double *out, size_t max_n) {
    return metric_ring_window_timed(ring, now, window_seconds, out, NULL, max_n);
}

int counter_delta(counter_baseline_t *baseline, double value, double timestamp,
                  double *delta, double *dt) {
    if (!baseline) return 0;
    if (!isfinite(value) || !isfinite(timestamp)) {
        baseline->has_last = 0;
        return 0;
    }
    if (!baseline->has_last) {
        baseline->last_value = value;
        baseline->last_time = timestamp;
        baseline->has_last = 1;
        return 0;
    }
    double dv = value - baseline->last_value;
    double dtime = timestamp - baseline->last_time;
    if (dv < 0.0 || dtime <= 0.0) {
        /* Counter reset/rollback or invalid interval: drop sample, rebuild baseline. */
        baseline->last_value = value;
        baseline->last_time = timestamp;
        baseline->has_last = 1;
        return 0;
    }
    if (delta) *delta = dv;
    if (dt) *dt = dtime;
    baseline->last_value = value;
    baseline->last_time = timestamp;
    return 1;
}

int counter_rate(counter_baseline_t *baseline, double value, double timestamp,
                 double *rate) {
    double dv = 0.0;
    double dt = 0.0;
    if (!counter_delta(baseline, value, timestamp, &dv, &dt)) return 0;
    if (dt <= 0.0) return 0;
    if (rate) *rate = dv / dt;
    return 1;
}

/* ---------------- metrics store ---------------- */

static double positive_interval(double v) {
    return (isfinite(v) && v > 0.0) ? v : 1.0;
}

size_t metrics_store_capacity_for_history(double history_seconds,
                                          double fast_interval,
                                          double disk_usage_interval,
                                          double services_interval,
                                          double gpu_interval) {
    double min_iv = positive_interval(fast_interval);
    double iv = positive_interval(disk_usage_interval);
    if (iv < min_iv) min_iv = iv;
    iv = positive_interval(services_interval);
    if (iv < min_iv) min_iv = iv;
    iv = positive_interval(gpu_interval);
    if (iv < min_iv) min_iv = iv;
    double hist = (isfinite(history_seconds) && history_seconds > 0.0)
                      ? history_seconds
                      : 60.0;
    double need = ceil(hist / min_iv) + 2.0;
    if (need < 1.0) need = 1.0;
    if (need > 100000.0) need = 100000.0;
    return (size_t)need;
}

int metrics_store_init(metrics_store_t *store, size_t capacity) {
    if (!store || capacity == 0) return -1;
    memset(store, 0, sizeof(*store));
    store->capacity = capacity;

    for (int i = 0; i < METRICS_SERIES_COUNT; i++) {
        if (metric_ring_init(&store->series[i], capacity) != 0) goto fail;
    }
    for (int i = 0; i < METRICS_MAX_MOUNTS; i++) {
        if (metric_ring_init(&store->mount_use_pct[i], capacity) != 0) goto fail;
        if (metric_ring_init(&store->mount_used_bytes[i], capacity) != 0) goto fail;
    }
    for (int i = 0; i < METRICS_MAX_DISKS; i++) {
        for (int j = 0; j < METRICS_DISK_SERIES_COUNT; j++) {
            if (metric_ring_init(&store->disk_series[i][j], capacity) != 0) goto fail;
        }
    }
    return 0;

fail:
    metrics_store_free(store);
    return -1;
}

void metrics_store_free(metrics_store_t *store) {
    if (!store) return;
    for (int i = 0; i < METRICS_SERIES_COUNT; i++) {
        metric_ring_free(&store->series[i]);
    }
    for (int i = 0; i < METRICS_MAX_MOUNTS; i++) {
        metric_ring_free(&store->mount_use_pct[i]);
        metric_ring_free(&store->mount_used_bytes[i]);
    }
    for (int i = 0; i < METRICS_MAX_DISKS; i++) {
        for (int j = 0; j < METRICS_DISK_SERIES_COUNT; j++) {
            metric_ring_free(&store->disk_series[i][j]);
        }
    }
    memset(store, 0, sizeof(*store));
}

void metrics_store_clear(metrics_store_t *store) {
    if (!store) return;
    for (int i = 0; i < METRICS_SERIES_COUNT; i++) {
        metric_ring_clear(&store->series[i]);
    }
    for (int i = 0; i < METRICS_MAX_MOUNTS; i++) {
        metric_ring_clear(&store->mount_use_pct[i]);
        metric_ring_clear(&store->mount_used_bytes[i]);
        memset(store->mount_names[i], 0, sizeof(store->mount_names[i]));
    }
    for (int i = 0; i < METRICS_MAX_DISKS; i++) {
        for (int j = 0; j < METRICS_DISK_SERIES_COUNT; j++) {
            metric_ring_clear(&store->disk_series[i][j]);
        }
        memset(store->disk_names[i], 0, sizeof(store->disk_names[i]));
    }
}

static int find_mount_slot(const metrics_store_t *store, const char *mount) {
    for (int i = 0; i < METRICS_MAX_MOUNTS; i++) {
        if (store->mount_names[i][0] != '\0' &&
            strcmp(store->mount_names[i], mount) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_disk_slot(const metrics_store_t *store, const char *disk) {
    for (int i = 0; i < METRICS_MAX_DISKS; i++) {
        if (store->disk_names[i][0] != '\0' &&
            strcmp(store->disk_names[i], disk) == 0) {
            return i;
        }
    }
    return -1;
}

const metric_ring_t *metrics_store_series(const metrics_store_t *store,
                                          metrics_series_t id) {
    if (!store || id < 0 || id >= METRICS_SERIES_COUNT) return NULL;
    return &store->series[id];
}

const metric_ring_t *metrics_store_mount_series(const metrics_store_t *store,
                                                const char *mount,
                                                int used_bytes) {
    if (!store || !mount) return NULL;
    int slot = find_mount_slot(store, mount);
    if (slot < 0) return NULL;
    return used_bytes ? &store->mount_used_bytes[slot]
                      : &store->mount_use_pct[slot];
}

const metric_ring_t *metrics_store_disk_series(const metrics_store_t *store,
                                               const char *disk,
                                               metrics_disk_series_t id) {
    if (!store || !disk || id < 0 || id >= METRICS_DISK_SERIES_COUNT) return NULL;
    int slot = find_disk_slot(store, disk);
    if (slot < 0) return NULL;
    return &store->disk_series[slot][id];
}

void metrics_store_push(metrics_store_t *store, const metrics_snapshot_t *snapshot) {
    if (!store || !snapshot) return;
    unsigned int mask = snapshot->updated;

    if (mask & METRICS_UPDATE_FAST) {
        double ts = snapshot->fast_timestamp;
        struct {
            metrics_series_t id;
            double value;
        } scalars[] = {
            {METRICS_SERIES_CPU_PCT, snapshot->cpu_util_pct},
            {METRICS_SERIES_MEM_USED_MB, snapshot->mem_used_mb},
            {METRICS_SERIES_MEM_PCT, snapshot->mem_util_pct},
            {METRICS_SERIES_SWAP_USED_MB, snapshot->swap_used_mb},
            {METRICS_SERIES_SWAP_PCT, snapshot->swap_util_pct},
            {METRICS_SERIES_NET_PUBLIC_MBPS, snapshot->net_public_tx_mbps},
            {METRICS_SERIES_NET_INTERNAL_MBPS, snapshot->net_internal_tx_mbps},
            {METRICS_SERIES_DISK_READ_KBPS, snapshot->disk_read_kbps},
            {METRICS_SERIES_DISK_WRITE_KBPS, snapshot->disk_write_kbps},
            {METRICS_SERIES_AWAIT_MS, snapshot->io_await_ms},
            {METRICS_SERIES_SVCTM_MS, snapshot->io_svctm_ms},
            {METRICS_SERIES_BUSY_PCT, snapshot->io_busy_pct}
        };
        for (size_t i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++) {
            metric_ring_push(&store->series[scalars[i].id], scalars[i].value, ts);
        }
    }
    if (mask & METRICS_UPDATE_GPU) {
        double ts = snapshot->gpu_timestamp;
        metric_ring_push(&store->series[METRICS_SERIES_GPU_UTIL_PCT],
                         snapshot->gpu_util_pct, ts);
        metric_ring_push(&store->series[METRICS_SERIES_GPU_MEM_USED_MB],
                         snapshot->gpu_mem_used_mb, ts);
        metric_ring_push(&store->series[METRICS_SERIES_GPU_TEMP_C],
                         snapshot->gpu_temp_c, ts);
    }

    if (mask & METRICS_UPDATE_DISK_USAGE) {
        double group_ts = snapshot->disk_usage_timestamp;
        /* Update existing mount slots only when that mount actually carries
         * a new observation; its own sample timestamp is preserved. */
        int mount_present[METRICS_MAX_MOUNTS] = {0};
        for (int slot = 0; slot < METRICS_MAX_MOUNTS; slot++) {
            if (store->mount_names[slot][0] == '\0') continue;
            const metrics_disk_usage_t *found = NULL;
            for (size_t j = 0; j < snapshot->disk_usage_count; j++) {
                if (strcmp(snapshot->disk_usages[j].mount_key,
                           store->mount_names[slot]) == 0) {
                    found = &snapshot->disk_usages[j];
                    break;
                }
            }
            if (found) {
                mount_present[slot] = 1;
                if (found->updated) {
                    double ts = found->timestamp;
                    metric_ring_push(&store->mount_use_pct[slot],
                                     found->use_pct, ts);
                    metric_ring_push(&store->mount_used_bytes[slot],
                                     found->used_bytes, ts);
                }
            } else {
                /* Mount disappeared from the snapshot: append explicit NAN
                 * gap at the group/disappearance timestamp. */
                metric_ring_push(&store->mount_use_pct[slot], NAN, group_ts);
                metric_ring_push(&store->mount_used_bytes[slot], NAN, group_ts);
            }
        }
        /* Assign empty slots, recycling slots whose mount disappeared. */
        for (size_t j = 0; j < snapshot->disk_usage_count; j++) {
            const metrics_disk_usage_t *u = &snapshot->disk_usages[j];
            int existing = find_mount_slot(store, u->mount_key);
            if (existing >= 0) {
                mount_present[existing] = 1;
                continue;
            }
            int slot = -1;
            for (int i = 0; i < METRICS_MAX_MOUNTS; i++) {
                if (store->mount_names[i][0] == '\0') {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                for (int i = 0; i < METRICS_MAX_MOUNTS; i++) {
                    if (!mount_present[i]) {
                        slot = i;
                        break;
                    }
                }
            }
            if (slot < 0) continue;
            memset(store->mount_names[slot], 0, sizeof(store->mount_names[slot]));
            strncpy(store->mount_names[slot], u->mount_key,
                    sizeof(store->mount_names[slot]) - 1);
            metric_ring_clear(&store->mount_use_pct[slot]);
            metric_ring_clear(&store->mount_used_bytes[slot]);
            if (u->updated) {
                double ts = u->timestamp;
                metric_ring_push(&store->mount_use_pct[slot], u->use_pct, ts);
                metric_ring_push(&store->mount_used_bytes[slot], u->used_bytes,
                                 ts);
            }
            mount_present[slot] = 1;
        }
    }

    if (mask & METRICS_UPDATE_FAST) {
        double ts = snapshot->fast_timestamp;
        /* Update existing disk slots. */
        int disk_present[METRICS_MAX_DISKS] = {0};
        for (int slot = 0; slot < METRICS_MAX_DISKS; slot++) {
        if (store->disk_names[slot][0] == '\0') continue;
        const metrics_disk_io_t *found = NULL;
        for (size_t j = 0; j < snapshot->disk_io_count; j++) {
            if (strcmp(snapshot->disks[j].name, store->disk_names[slot]) == 0) {
                found = &snapshot->disks[j];
                break;
            }
        }
        if (found) disk_present[slot] = 1;
        double r = found ? found->read_kbps : NAN;
        double w = found ? found->write_kbps : NAN;
        double a = found ? found->await_ms : NAN;
        double s = found ? found->svctm_ms : NAN;
        double b = found ? found->busy_pct : NAN;
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_READ], r, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_WRITE], w, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_AWAIT], a, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_SVCTM], s, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_BUSY], b, ts);
        }
        /* Assign empty slots, recycling slots whose disk disappeared. */
        for (size_t j = 0; j < snapshot->disk_io_count; j++) {
        const metrics_disk_io_t *d = &snapshot->disks[j];
        int existing = find_disk_slot(store, d->name);
        if (existing >= 0) {
            disk_present[existing] = 1;
            continue;
        }
        int slot = -1;
        for (int i = 0; i < METRICS_MAX_DISKS; i++) {
            if (store->disk_names[i][0] == '\0') {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            for (int i = 0; i < METRICS_MAX_DISKS; i++) {
                if (!disk_present[i]) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot < 0) continue;
        memset(store->disk_names[slot], 0, sizeof(store->disk_names[slot]));
        strncpy(store->disk_names[slot], d->name,
                sizeof(store->disk_names[slot]) - 1);
        for (int k = 0; k < METRICS_DISK_SERIES_COUNT; k++) {
            metric_ring_clear(&store->disk_series[slot][k]);
        }
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_READ],
                         d->read_kbps, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_WRITE],
                         d->write_kbps, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_AWAIT],
                         d->await_ms, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_SVCTM],
                         d->svctm_ms, ts);
        metric_ring_push(&store->disk_series[slot][METRICS_DISK_SERIES_BUSY],
                         d->busy_pct, ts);
            disk_present[slot] = 1;
        }
    }
}

/* ---------------- service sorting ---------------- */

static double service_sort_key(const metrics_service_t *s,
                               metrics_sort_mode_t mode) {
    switch (mode) {
    case METRICS_SORT_CPU:
        return s->cpu_pct;
    case METRICS_SORT_MEMORY:
        return s->memory_bytes;
    case METRICS_SORT_IO: {
        int have_in = isfinite(s->input_bps);
        int have_out = isfinite(s->output_bps);
        if (!have_in && !have_out) return NAN;
        double total = 0.0;
        if (have_in) total += s->input_bps;
        if (have_out) total += s->output_bps;
        return total;
    }
    case METRICS_SORT_NAME:
    default:
        return 0.0;
    }
}

static int service_identity_tiebreak(const metrics_service_t *a,
                                     const metrics_service_t *b) {
    if (a->path_hash != b->path_hash) {
        return a->path_hash < b->path_hash ? -1 : 1;
    }
    if (a->dev != b->dev) return a->dev < b->dev ? -1 : 1;
    if (a->ino != b->ino) return a->ino < b->ino ? -1 : 1;
    return 0;
}

int metrics_service_less(const metrics_service_t *a,
                         const metrics_service_t *b,
                         metrics_sort_mode_t mode) {
    if (mode != METRICS_SORT_NAME) {
        double ka = service_sort_key(a, mode);
        double kb = service_sort_key(b, mode);
        int fa = isfinite(ka);
        int fb = isfinite(kb);
        if (fa != fb) return fa; /* finite before non-finite */
        if (fa && fb && ka != kb) return ka > kb;
    }
    int cmp = strcmp(a->name, b->name);
    if (cmp != 0) return cmp < 0;
    int ident = service_identity_tiebreak(a, b);
    if (ident < 0) return 1;
    if (ident > 0) return 0;
    return 0;
}

static _Thread_local metrics_sort_mode_t g_service_sort_mode;

static int service_qsort_cmp(const void *pa, const void *pb) {
    const metrics_service_t *a = (const metrics_service_t *)pa;
    const metrics_service_t *b = (const metrics_service_t *)pb;
    if (metrics_service_less(a, b, g_service_sort_mode)) return -1;
    if (metrics_service_less(b, a, g_service_sort_mode)) return 1;
    return 0;
}

void metrics_sort_services(metrics_service_t *services, size_t count,
                           metrics_sort_mode_t mode) {
    if (!services || count < 2) return;
    g_service_sort_mode = mode;
    qsort(services, count, sizeof(*services), service_qsort_cmp);
}

/* ---------------- v0.4b per-column service sorting ---------------- */

static int identity_tiebreak_asc(const metrics_service_t *a,
                                 const metrics_service_t *b) {
    if (a->path_hash != b->path_hash) return a->path_hash < b->path_hash ? -1 : 1;
    if (a->dev != b->dev) return a->dev < b->dev ? -1 : 1;
    if (a->ino != b->ino) return a->ino < b->ino ? -1 : 1;
    return 0;
}

static int service_column_tiebreak(const metrics_service_t *a,
                                   const metrics_service_t *b) {
    int cmp = strcmp(a->name, b->name);
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    return identity_tiebreak_asc(a, b);
}

static int double_less_missing_last(double va, double vb, int descending,
                                    int *decided) {
    int fa = isfinite(va);
    int fb = isfinite(vb);
    if (fa != fb) {
        *decided = 1;
        return fa; /* finite sorts before missing in both directions */
    }
    if (!fa && !fb) {
        *decided = 0;
        return 0;
    }
    if (va == vb) {
        *decided = 0;
        return 0;
    }
    *decided = 1;
    return descending ? (va > vb) : (va < vb);
}

int metrics_service_column_less(const metrics_service_t *a,
                                const metrics_service_t *b,
                                metrics_svc_column_t column, int descending) {
    if (!a || !b) return 0;
    int decided = 0;
    int less = 0;
    switch (column) {
    case METRICS_SVC_SORT_PID: {
        int ma = a->pid == 0;
        int mb = b->pid == 0;
        if (ma != mb) return !ma; /* missing PID last */
        if (a->pid != b->pid) {
            if (descending) return a->pid > b->pid;
            return a->pid < b->pid;
        }
        break;
    }
    case METRICS_SVC_SORT_TASKS:
        if (a->tasks != b->tasks) {
            if (descending) return a->tasks > b->tasks;
            return a->tasks < b->tasks;
        }
        break;
    case METRICS_SVC_SORT_CPU:
        less = double_less_missing_last(a->cpu_pct, b->cpu_pct, descending,
                                        &decided);
        if (decided) return less;
        break;
    case METRICS_SVC_SORT_MEMORY:
        less = double_less_missing_last(a->memory_bytes, b->memory_bytes,
                                        descending, &decided);
        if (decided) return less;
        break;
    case METRICS_SVC_SORT_INPUT:
        less = double_less_missing_last(a->input_bps, b->input_bps,
                                        descending, &decided);
        if (decided) return less;
        break;
    case METRICS_SVC_SORT_OUTPUT:
        less = double_less_missing_last(a->output_bps, b->output_bps,
                                        descending, &decided);
        if (decided) return less;
        break;
    case METRICS_SVC_SORT_NAME:
    default: {
        int cmp = strcmp(a->name, b->name);
        if (cmp != 0) {
            if (descending) return cmp > 0;
            return cmp < 0;
        }
        break;
    }
    }
    return service_column_tiebreak(a, b) < 0;
}

static _Thread_local metrics_svc_column_t g_service_column;
static _Thread_local int g_service_descending;

static int service_column_qsort_cmp(const void *pa, const void *pb) {
    const metrics_service_t *a = (const metrics_service_t *)pa;
    const metrics_service_t *b = (const metrics_service_t *)pb;
    if (metrics_service_column_less(a, b, g_service_column,
                                    g_service_descending)) {
        return -1;
    }
    if (metrics_service_column_less(b, a, g_service_column,
                                    g_service_descending)) {
        return 1;
    }
    return 0;
}

void metrics_sort_services_by(metrics_service_t *services, size_t count,
                              metrics_svc_column_t column, int descending) {
    if (!services || count < 2) return;
    if (column < 0 || column >= METRICS_SVC_SORT_COLUMN_COUNT) {
        column = METRICS_SVC_SORT_CPU;
    }
    g_service_column = column;
    g_service_descending = descending ? 1 : 0;
    qsort(services, count, sizeof(*services), service_column_qsort_cmp);
}
