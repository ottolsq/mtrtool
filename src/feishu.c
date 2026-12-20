#include "feishu.h"

/*
 * Feishu webhook stubs (v0.1 skeleton).
 * Architecture reference: docs/architecture.md section 9.
 * TODO(v0.3): JSON text payload, optional HMAC-SHA256 signature via libcrypto,
 * fork/exec /usr/bin/curl with stdin JSON, timeout, and single in-flight send.
 */

int feishu_build_payload(const feishu_alert_t *alert, const config_t *cfg,
                         char *out, size_t outsz) {
    (void)alert;
    (void)cfg;
    (void)out;
    (void)outsz;
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int feishu_sign(const char *timestamp, const char *secret,
                char *out_base64, size_t outsz) {
    (void)timestamp;
    (void)secret;
    (void)out_base64;
    (void)outsz;
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int feishu_send_test(const config_t *cfg, char *errbuf, size_t errbuf_sz) {
    (void)cfg;
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}

int feishu_send_alert(const config_t *cfg, const feishu_alert_t *alert,
                      char *errbuf, size_t errbuf_sz) {
    (void)cfg;
    (void)alert;
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    return MTRTOOL_ERR_NOT_IMPLEMENTED;
}
