#ifndef MTRTOOL_FEISHU_H
#define MTRTOOL_FEISHU_H

#include <stddef.h>

#include "common.h"
#include "config.h"
#include "alerts.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Feishu custom bot webhook sender (v0.1 skeleton: documented stubs).
 *
 * Architecture reference: docs/architecture.md section 9.
 * Planned implementation: build JSON text payload, optional HMAC-SHA256
 * signature over timestamp + "\n" + secret using libcrypto, and send via
 * fork/exec /usr/bin/curl with --max-time. No secrets are logged in full.
 */

typedef struct {
    char hostname[128];
    char rule_name[64];
    alert_level_t level;
    double value;
    double threshold;
    double duration_seconds;
    double timestamp;
    char message[512];
} feishu_alert_t;

/* Build JSON payload (TODO section 9). */
int feishu_build_payload(const feishu_alert_t *alert, const config_t *cfg,
                         char *out, size_t outsz);

/* Compute Base64(HMAC-SHA256(timestamp + "\n" + secret)) (TODO section 9). */
int feishu_sign(const char *timestamp, const char *secret,
                char *out_base64, size_t outsz);

/* Send a test message with /usr/bin/curl and report the result (TODO section 9). */
int feishu_send_test(const config_t *cfg, char *errbuf, size_t errbuf_sz);

/* Send an alert message; returns MTRTOOL_ERR_NOT_IMPLEMENTED in v0.1 (TODO section 9). */
int feishu_send_alert(const config_t *cfg, const feishu_alert_t *alert,
                      char *errbuf, size_t errbuf_sz);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_FEISHU_H */
