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
 * Feishu custom bot webhook sender (v0.3).
 *
 * Architecture reference: docs/architecture.md section 9.
 * JSON text payload, optional HMAC-SHA256 Base64 signature via libcrypto,
 * and delivery through fork/execve /usr/bin/curl (overridable with the
 * MTRTOOL_CURL_PATH environment variable for tests only; never set in
 * production). HTTPS is required; the webhook is passed through a curl config
 * on stdin rather than argv, the payload through an inherited pipe fd, and
 * curl receives only a minimal allow-listed environment. Webhooks and secrets
 * are never printed in full and are scrubbed from error diagnostics.
 */

typedef struct {
    char hostname[128];
    char rule_name[64]; /* raw rule name: cpu/memory/swap/disk/io_busy/await */
    alert_level_t level;
    double value;
    double threshold;
    double duration_seconds;
    double timestamp; /* Unix epoch seconds used for display */
    char message[512]; /* optional note / event type */
} feishu_alert_t;

/*
 * Build a JSON payload using the current time for signing when
 * cfg->feishu_secret is non-empty; when the secret is empty the payload is
 * unsigned and never contains "timestamp"/"sign". Use
 * feishu_build_signed_payload() when an explicit signing timestamp is needed.
 *
 * The text includes hostname, localized rule name, level, value, threshold,
 * duration, readable time + epoch, and alert->message when non-empty.
 * Returns MTRTOOL_OK, MTRTOOL_ERR_INVALID_ARG or MTRTOOL_ERR_BUFFER.
 */
int feishu_build_payload(const feishu_alert_t *alert, const config_t *cfg,
                         char *out, size_t outsz);

/*
 * Build a signed JSON payload with an explicit timestamp string (Unix epoch
 * seconds, e.g. "1700000000"): adds top-level "timestamp" and "sign" fields.
 * Requires cfg->feishu_secret to be non-empty. Returns MTRTOOL_OK,
 * MTRTOOL_ERR_INVALID_ARG, MTRTOOL_ERR_BUFFER or MTRTOOL_ERR_IO.
 */
int feishu_build_signed_payload(const feishu_alert_t *alert, const config_t *cfg,
                                const char *timestamp_str, char *out,
                                size_t outsz);

/* Build the localized test message payload (signed when secret is set). */
int feishu_build_test_payload(const config_t *cfg, char *out, size_t outsz);

/*
 * Build a text-message payload for arbitrary plain text (e.g. the v0.4a
 * daily report), signed when cfg->feishu_secret is non-empty using the
 * current time. Returns MTRTOOL_OK, MTRTOOL_ERR_INVALID_ARG or
 * MTRTOOL_ERR_BUFFER.
 */
int feishu_build_text_payload(const config_t *cfg, const char *text, char *out,
                              size_t outsz);

/*
 * Synchronously send arbitrary plain text through the same validated,
 * redacted curl job machinery as alerts/test messages. Returns MTRTOOL_OK
 * only when the response confirms success; on failure writes a localized,
 * redacted diagnostic to errbuf and returns a negative status. Only one
 * send may be in flight (returns MTRTOOL_ERR_BUSY when an async alert send
 * is active).
 */
int feishu_send_text(const config_t *cfg, const char *text, char *errbuf,
                     size_t errbuf_sz);

/*
 * Start sending arbitrary plain text asynchronously through the same single
 * in-flight curl job machinery used by alerts. Returns MTRTOOL_OK after the
 * child is launched; the caller must drive completion with feishu_poll_async()
 * and cancel/reap with feishu_cancel_async(). Returns MTRTOOL_ERR_BUSY when
 * another send is already active.
 */
int feishu_send_text_async(const config_t *cfg, const char *text,
                           char *errbuf, size_t errbuf_sz);

/*
 * Compute Base64(HMAC-SHA256(key=timestamp + "\n" + secret, msg="")).
 * Empty timestamp/secret, NULL arguments or too small an output buffer return
 * MTRTOOL_ERR_INVALID_ARG. Output is NUL-terminated.
 */
int feishu_sign(const char *timestamp, const char *secret,
                char *out_base64, size_t outsz);

/*
 * Validate that a webhook is an https:// URL with no whitespace/control
 * characters and a valid authority: hostname, dotted IPv4, or bracketed IPv6
 * literal plus optional numeric port 1-65535; empty hosts, invalid labels,
 * userinfo (@), unclosed brackets, bad ports and plain http:// are rejected.
 * Returns 1 when valid, 0 otherwise.
 */
int feishu_validate_webhook(const char *url);

/*
 * Redact a webhook URL to scheme://host (plus "/..." when a path exists), or
 * "[redacted]" when it cannot be parsed. Returns 0 on success.
 */
int feishu_redact_webhook(const char *url, char *out, size_t outsz);

/*
 * Synchronous test-message send. On success prints a localized message to
 * stdout and returns MTRTOOL_OK. On failure writes a localized, redacted
 * diagnostic to errbuf and returns a negative status.
 */
int feishu_send_test(const config_t *cfg, char *errbuf, size_t errbuf_sz);

/*
 * Start an asynchronous alert send (used by watch). At most one send may be
 * in flight; while one is active this returns MTRTOOL_ERR_BUSY. The child is
 * launched immediately and returns without waiting; the caller drives
 * completion with feishu_poll_async(). On validation/launch failure a
 * localized, redacted diagnostic is written to errbuf and a negative status
 * is returned.
 */
int feishu_send_alert(const config_t *cfg, const feishu_alert_t *alert,
                      char *errbuf, size_t errbuf_sz);

/* Async single in-flight send coordination (watch loop). */
typedef enum {
    FEISHU_ASYNC_IDLE = 0,
    FEISHU_ASYNC_RUNNING,
    FEISHU_ASYNC_SUCCESS,
    FEISHU_ASYNC_FAILED
} feishu_async_state_t;

/* 1 while a child curl process is in flight (not yet reaped). */
int feishu_has_async(void);

/*
 * Advance the in-flight send without blocking: nonblocking stdin write,
 * bounded stdout/stderr read, waitpid(WNOHANG), and SIGKILL on timeout
 * (timeout_seconds + 0.5 s grace) with bounded reaping. Returns 1 when the
 * send completed during this call (see feishu_async_state()/message), 0
 * otherwise.
 */
int feishu_poll_async(void);

feishu_async_state_t feishu_async_state(void);

/* Localized result detail for the last completed send (never contains secrets). */
const char *feishu_async_message(void);

/*
 * 1 when the last failed send is known not to have been accepted by Feishu:
 * pre-request failures (validation/launch, URL/proxy/DNS resolution,
 * connection refused, TLS setup/verification; e.g. curl exit 6/7/35/60),
 * explicit HTTP 4xx rejection (except 408 Request Timeout) when curl exited
 * normally and a complete valid 3-digit HTTP status was captured on its
 * dedicated -w stdout stream (body output is decoupled on fd 4, so the body
 * may be NUL-containing, oversized, truncated or unparseable without
 * affecting a 4xx verdict), or a complete valid bounded JSON body with
 * numeric non-zero code/StatusCode (business rejection such as
 * 11232/19006). 0 when delivery is uncertain: timeout/cancel/signal,
 * interrupted transfer, TLS shutdown (curl exit 80), missing/incomplete
 * HTTP status, empty/truncated/malformed/unparseable response for 2xx,
 * body NUL/overflow for 2xx, or HTTP 1xx/3xx/408/5xx where an upstream may
 * already have accepted the message. Success requires HTTP 2xx plus a
 * complete bounded valid JSON body whose numeric code/StatusCode is 0.
 * Always 0 after a successful send.
 */
int feishu_last_failure_definite(void);

/* Cancel and reap any in-flight send (SIGKILL + bounded waitpid loop). */
void feishu_cancel_async(void);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_FEISHU_H */
