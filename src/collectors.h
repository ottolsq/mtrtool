#ifndef MTRTOOL_COLLECTORS_H
#define MTRTOOL_COLLECTORS_H

#include <stddef.h>

#include "common.h"
#include "config.h"
#include "metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Collector API (v0.1 skeleton: documented stubs).
 *
 * Architecture reference: docs/architecture.md sections 4 and 6.
 * Every function currently returns MTRTOOL_ERR_NOT_IMPLEMENTED and does not
 * fabricate metric values. Full /proc, /sys, statvfs and cgroup v2 collection
 * lands in v0.2.
 */

/* /proc/stat first "cpu" line -> CPU utilization percent. TODO section 6. */
int collectors_cpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);

/* /proc/meminfo -> memory and Swap used MB and percent. TODO section 6. */
int collectors_memory_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);

/* /proc/net/dev configured interfaces -> public/internal TX Mbps. TODO section 6. */
int collectors_network_sample(const config_t *cfg, metrics_snapshot_t *out,
                              char *errbuf, size_t errbuf_sz);

/* /proc/diskstats whole disks -> read/write KB/s, await, svctm, busy %. TODO section 6. */
int collectors_disk_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);

/* statvfs real mounted filesystems -> usage bytes and percent. TODO section 6. */
int collectors_disk_usage_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);

/* cgroup v2 + systemd/Docker scopes -> service resource table. TODO section 6. */
int collectors_services_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);

/* Optional GPU detection/collection; no subprocess when no GPU is present. TODO sections 4 and 6. */
int collectors_gpu_sample(metrics_snapshot_t *out, char *errbuf, size_t errbuf_sz);

/* Run all due collectors for one sampling tick. TODO section 4 event loop. */
int collectors_collect(const config_t *cfg, metrics_snapshot_t *out,
                       char *errbuf, size_t errbuf_sz);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_COLLECTORS_H */
