#include "metrics.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void metrics_snapshot_init(metrics_snapshot_t *snapshot) {
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->timestamp = 0.0;

    snapshot->cpu_util_pct = NAN;
    snapshot->mem_used_mb = NAN;
    snapshot->mem_total_mb = NAN;
    snapshot->mem_util_pct = NAN;
    snapshot->swap_used_mb = NAN;
    snapshot->swap_total_mb = NAN;
    snapshot->swap_util_pct = NAN;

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

    snapshot->disk_usage_count = 0;
    snapshot->service_count = 0;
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
