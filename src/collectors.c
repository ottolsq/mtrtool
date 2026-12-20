#include "collectors.h"

/*
 * Collector stubs (v0.1 skeleton).
 *
 * Architecture reference: docs/architecture.md sections 4 and 6.
 * TODO(v0.2): implement direct /proc, /sys, statvfs, and cgroup v2 reads.
 * None of these functions fabricate metric values; they all return
 * MTRTOOL_ERR_NOT_IMPLEMENTED until v0.2.
 */

static void clear_err(char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
}

int collectors_cpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): parse /proc/stat "cpu" line; busy = total - idle - iowait. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_memory_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): /proc/meminfo; used = MemTotal - MemAvailable; swap separate. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_network_sample(const config_t *cfg, metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz) {
    (void)cfg;
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): /proc/net/dev tx_bytes for configured public/internal interfaces. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_disk_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): /proc/diskstats whole disks -> KB/s, await, svctm, busy %. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_disk_usage_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): statvfs real filesystems, skip pseudo filesystems and duplicates. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_services_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): cgroup v2 tasks/cpu/memory/io for systemd units and Docker scopes. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_gpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz) {
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): detect /dev/nvidia* or AMD sysfs; no subprocess when no GPU. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int collectors_collect(const config_t *cfg, metrics_snapshot_t *out,
                       char *errbuf, size_t errbuf_sz) {
    (void)cfg;
    (void)out;
    clear_err(errbuf, errbuf_sz);
    /* TODO(v0.2): dispatch due collectors on the 1s/2s/5s schedule. */
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}
