#include "feishu.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "i18n.h"
#include "util.h"

/*
 * Feishu webhook delivery (v0.3).
 *
 * Architecture reference: docs/architecture.md section 9.
 * Payload: {"msg_type":"text","content":{"text":"..."}} with optional
 * top-level "timestamp"/"sign" fields (Base64 HMAC-SHA256 with key
 * timestamp + "\n" + secret over an empty message, per the Feishu custom-bot
 * protocol). Delivery uses fork/execve of curl: the webhook URL is supplied
 * through stdin as a curl config file (-K -), the JSON payload through a
 * dedicated inherited fd (3), the response body through a dedicated output
 * fd/pipe (-o /dev/fd/4) and the HTTP status through -w %{http_code} on
 * stdout, and the child receives a minimal allow-listed environment. Only
 * HTTPS is accepted. At most one child is in flight. Error diagnostics are
 * localized and scrubbed of the webhook/secret.
 */

#define FEISHU_PAYLOAD_MAX 32768
#define FEISHU_RESPONSE_MAX 4096
#define FEISHU_RESPONSE_CAPTURE (FEISHU_RESPONSE_MAX)
#define FEISHU_STATUS_CAPTURE 32
#define FEISHU_STDERR_MAX 2048
#define FEISHU_MSG_MAX 512
#define FEISHU_SNIPPET_MAX 160
#define FEISHU_MAX_READS_PER_POLL 16
#define FEISHU_GRACE_SECONDS 0.5
/* Bounded post-exit drain window for bytes still buffered in the response
 * pipes after curl exits (only reachable if a grandchild keeps a pipe open). */
#define FEISHU_POST_EXIT_DRAIN_MS 2000

/* ---------------- small helpers ---------------- */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int overflow;
} strbuf_t;

static void sb_init(strbuf_t *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0;
    sb->overflow = 0;
    if (cap > 0) buf[0] = '\0';
}

static void sb_append_n(strbuf_t *sb, const char *s, size_t n) {
    if (sb->overflow) return;
    if (sb->len + n + 1 > sb->cap) {
        sb->overflow = 1;
        return;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

static void sb_append(strbuf_t *sb, const char *s) {
    if (!s) return;
    sb_append_n(sb, s, strlen(s));
}

static void set_err_lang(i18n_lang_t lang, char *errbuf, size_t errbuf_sz,
                         const char *key, ...) {
    if (!errbuf || errbuf_sz == 0) return;
    errbuf[0] = '\0';
    va_list ap;
    va_start(ap, key);
    vsnprintf(errbuf, errbuf_sz, i18n_get_for(lang, key), ap);
    va_end(ap);
}

static i18n_lang_t cfg_lang(const config_t *cfg) {
    if (cfg && strcmp(cfg->language, "en") == 0) return I18N_LANG_EN;
    return I18N_LANG_ZH;
}

static double mono_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void copy_str_n(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dstsz) n = dstsz - 1;
    if (n > 0 && src) memcpy(dst, src, n);
    dst[n] = '\0';
}

static void get_hostname_buf(char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    char tmp[256];
    char clean[256 * 3 + 1];
    if (gethostname(tmp, sizeof(tmp)) == 0 && tmp[0] != '\0') {
        tmp[sizeof(tmp) - 1] = '\0';
        util_sanitize_display(tmp, clean, sizeof(clean));
        copy_str_n(out, outsz, clean);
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
            if (strcmp(raw, k_raw[i]) == 0) {
                return i18n_get_for(lang, k_keys[i]);
            }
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

static void append_kv(strbuf_t *sb, i18n_lang_t lang, const char *label_key,
                      const char *value) {
    sb_append(sb, i18n_get_for(lang, label_key));
    sb_append(sb, ": ");
    sb_append(sb, value ? value : "");
    sb_append(sb, "\n");
}

static void append_time_line(strbuf_t *sb, i18n_lang_t lang, double timestamp) {
    time_t t = time(NULL);
    if (isfinite(timestamp) && timestamp > 0.0) t = (time_t)timestamp;
    struct tm tmv;
    char tstr[64];
    if (localtime_r(&t, &tmv) != NULL &&
        strftime(tstr, sizeof(tstr), "%Y-%m-%d %H:%M:%S %Z", &tmv) > 0) {
        /* keep tstr */
    } else {
        snprintf(tstr, sizeof(tstr), "%lld", (long long)t);
    }
    char line[192];
    i18n_format_for(lang, line, sizeof(line), "alert.msg.time_fmt", tstr,
                     (double)t);
    append_kv(sb, lang, "alert.msg.time", line);
}

/* ---------------- signing ---------------- */

int feishu_sign(const char *timestamp, const char *secret,
                char *out_base64, size_t outsz) {
    if (out_base64 && outsz > 0) out_base64[0] = '\0';
    if (!timestamp || !secret || !out_base64 || outsz == 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (timestamp[0] == '\0' || secret[0] == '\0') {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    size_t tlen = strlen(timestamp);
    size_t slen = strlen(secret);
    if (tlen > (size_t)-1 - slen - 2 || slen > (size_t)INT_MAX ||
        tlen > (size_t)INT_MAX || tlen + 1 + slen > (size_t)INT_MAX) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    size_t keylen = tlen + 1 + slen;
    char *key = (char *)malloc(keylen);
    if (!key) return MTRTOOL_ERR_NOMEM;
    memcpy(key, timestamp, tlen);
    key[tlen] = '\n';
    memcpy(key + tlen + 1, secret, slen);

    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int dlen = 0;
    /* Feishu custom bot: key = timestamp + "\n" + secret, message = "",
     * Base64( HMAC-SHA256(key, "") ). */
    unsigned char *res = HMAC(EVP_sha256(), key, (int)keylen,
                              (const unsigned char *)"", 0, digest, &dlen);
    free(key);
    if (!res || dlen != 32) return MTRTOOL_ERR_IO;

    size_t b64len = 4 * ((dlen + 2) / 3);
    if (outsz < b64len + 1) return MTRTOOL_ERR_INVALID_ARG;
    int n = EVP_EncodeBlock((unsigned char *)out_base64, digest, (int)dlen);
    if (n < 0 || (size_t)n != b64len) {
        out_base64[0] = '\0';
        return MTRTOOL_ERR_IO;
    }
    out_base64[b64len] = '\0';
    return MTRTOOL_OK;
}

/* ---------------- URL validation / redaction ---------------- */

static int webhook_valid_port(const char *p, size_t len) {
    if (len == 0 || len > 5) return 0;
    unsigned long value = 0;
    for (size_t i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') return 0;
        value = value * 10 + (unsigned long)(p[i] - '0');
    }
    return value >= 1 && value <= 65535;
}

static int webhook_valid_hostname(const char *host, size_t len) {
    if (len == 0 || len > 253) return 0;
    int numeric_dots = 1;
    for (size_t i = 0; i < len; i++) {
        char c = host[i];
        if (!((c >= '0' && c <= '9') || c == '.')) numeric_dots = 0;
    }
    if (numeric_dots) {
        /* Hosts consisting only of digits/dots must be valid dotted IPv4. */
        if (len >= 32) return 0;
        char tmp[32];
        memcpy(tmp, host, len);
        tmp[len] = '\0';
        struct in_addr addr;
        return inet_pton(AF_INET, tmp, &addr) == 1;
    }
    size_t label = 0;
    for (size_t i = 0; i < len; i++) {
        char c = host[i];
        if (c == '.') {
            if (label == 0 || label > 63) return 0;
            if (host[i - 1] == '-') return 0;
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-')) {
            return 0;
        }
        if (label == 0 && c == '-') return 0;
        label++;
        if (label > 63) return 0;
    }
    if (label == 0 || label > 63 || host[len - 1] == '-') return 0;
    return 1;
}

/* Validate authority as host[:port] where host is a hostname, dotted IPv4,
 * or bracketed IPv6 literal. Userinfo is intentionally rejected (Feishu
 * webhook URLs never use it). */
static int webhook_valid_authority(const char *auth, size_t len) {
    if (len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)auth[i];
        if (c <= 0x20 || c == 0x7f || c == '@') return 0;
    }
    if (auth[0] == '[') {
        const char *close = memchr(auth, ']', len);
        if (!close) return 0;
        size_t inner = (size_t)(close - (auth + 1));
        if (inner == 0 || inner >= 64) return 0;
        char ip[64];
        memcpy(ip, auth + 1, inner);
        ip[inner] = '\0';
        struct in6_addr addr6;
        if (inet_pton(AF_INET6, ip, &addr6) != 1) return 0;
        size_t consumed = (size_t)(close - auth) + 1;
        if (consumed == len) return 1;
        if (auth[consumed] != ':') return 0;
        return webhook_valid_port(auth + consumed + 1, len - consumed - 1);
    }
    size_t colon = len;
    for (size_t i = 0; i < len; i++) {
        if (auth[i] == ':') {
            if (colon != len) return 0;
            colon = i;
        }
    }
    size_t hostlen = colon;
    if (hostlen == 0) return 0;
    if (!webhook_valid_hostname(auth, hostlen)) return 0;
    if (colon == len) return 1;
    return webhook_valid_port(auth + colon + 1, len - colon - 1);
}

int feishu_validate_webhook(const char *url) {
    if (!url || url[0] == '\0') return 0;
    const char *rest = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        rest = url + 8;
    } else {
        /* Production only accepts HTTPS; plain http:// is rejected. */
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f) return 0;
    }
    if (rest[0] == '\0' || rest[0] == '/' || rest[0] == '?' || rest[0] == '#') {
        return 0;
    }
    const char *end = rest;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    if (end == rest) return 0;
    return webhook_valid_authority(rest, (size_t)(end - rest));
}

int feishu_redact_webhook(const char *url, char *out, size_t outsz) {
    if (!out || outsz == 0) return -1;
    out[0] = '\0';
    const char *scheme = NULL;
    const char *rest = NULL;
    if (url && strncmp(url, "https://", 8) == 0) {
        scheme = "https://";
        rest = url + 8;
    } else if (url && strncmp(url, "http://", 7) == 0) {
        scheme = "http://";
        rest = url + 7;
    }
    if (!scheme || !rest || *rest == '\0') {
        snprintf(out, outsz, "%s", i18n_get("feishu.err.redacted"));
        return 0;
    }
    const char *end = rest;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    if (end == rest) {
        snprintf(out, outsz, "%s", i18n_get("feishu.err.redacted"));
        return 0;
    }
    size_t hostlen = (size_t)(end - rest);
    size_t max_host = hostlen > 200 ? 200 : hostlen;
    snprintf(out, outsz, "%s%.*s%s", scheme, (int)max_host, rest,
             *end != '\0' ? "/..." : "");
    return 0;
}

/* ---------------- JSON / text building ---------------- */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int overflow;
} jbuf_t;

static void jb_init(jbuf_t *jb, char *buf, size_t cap) {
    jb->buf = buf;
    jb->cap = cap;
    jb->len = 0;
    jb->overflow = 0;
    if (cap > 0) buf[0] = '\0';
}

static void jb_append_n(jbuf_t *jb, const char *s, size_t n) {
    if (jb->overflow) return;
    if (jb->len + n + 1 > jb->cap) {
        jb->overflow = 1;
        return;
    }
    memcpy(jb->buf + jb->len, s, n);
    jb->len += n;
    jb->buf[jb->len] = '\0';
}

static void jb_puts(jbuf_t *jb, const char *s) {
    jb_append_n(jb, s, strlen(s));
}

/* Escape a UTF-8 string as a JSON string body (without surrounding quotes).
 * Quotes, backslashes, newlines and other control characters are escaped;
 * valid UTF-8 bytes are preserved verbatim. */
static void jb_json_escape(jbuf_t *jb, const char *s) {
    if (!s) return;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"':
            jb_puts(jb, "\\\"");
            break;
        case '\\':
            jb_puts(jb, "\\\\");
            break;
        case '\b':
            jb_puts(jb, "\\b");
            break;
        case '\f':
            jb_puts(jb, "\\f");
            break;
        case '\n':
            jb_puts(jb, "\\n");
            break;
        case '\r':
            jb_puts(jb, "\\r");
            break;
        case '\t':
            jb_puts(jb, "\\t");
            break;
        default:
            if (c < 0x20 || c == 0x7f) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                jb_puts(jb, esc);
            } else {
                jb_append_n(jb, (const char *)p, 1);
            }
            break;
        }
    }
}

static int build_alert_text(const feishu_alert_t *alert, const config_t *cfg,
                            char *out, size_t outsz) {
    if (!alert || !cfg || !out || outsz == 0) return MTRTOOL_ERR_INVALID_ARG;
    i18n_lang_t lang = cfg_lang(cfg);
    char text[FEISHU_PAYLOAD_MAX];
    strbuf_t sb;
    sb_init(&sb, text, sizeof(text));

    char host[128];
    if (alert->hostname[0] != '\0') {
        char raw_host[128];
        copy_str_n(raw_host, sizeof(raw_host), alert->hostname);
        util_sanitize_display(raw_host, host, sizeof(host));
    } else {
        get_hostname_buf(host, sizeof(host));
    }

    sb_append(&sb, i18n_get_for(lang, "alert.msg.title"));
    sb_append(&sb, "\n");
    append_kv(&sb, lang, "alert.msg.host", host);
    append_kv(&sb, lang, "alert.msg.rule",
              localized_rule(lang, alert->rule_name));
    append_kv(&sb, lang, "alert.msg.level", level_label(lang, alert->level));

    char num[64];
    snprintf(num, sizeof(num), "%.2f", alert->value);
    append_kv(&sb, lang, "alert.msg.value", num);
    snprintf(num, sizeof(num), "%.2f", alert->threshold);
    append_kv(&sb, lang, "alert.msg.threshold", num);
    char dur[128];
    i18n_format_for(lang, dur, sizeof(dur), "alert.msg.duration_fmt",
                     alert->duration_seconds);
    append_kv(&sb, lang, "alert.msg.duration", dur);
    append_time_line(&sb, lang, alert->timestamp);
    if (alert->message[0] != '\0') {
        append_kv(&sb, lang, "alert.msg.note", alert->message);
    }
    if (sb.overflow) return MTRTOOL_ERR_BUFFER;
    if (sb.len + 1 > outsz) return MTRTOOL_ERR_BUFFER;
    memcpy(out, text, sb.len + 1);
    return MTRTOOL_OK;
}

static int serialize_payload_text(const char *text, const char *timestamp_str,
                                  const char *secret, char *out, size_t outsz) {
    if (!text || !out || outsz == 0) return MTRTOOL_ERR_INVALID_ARG;
    int signed_payload = (timestamp_str != NULL && timestamp_str[0] != '\0');
    char sign_buf[128];
    sign_buf[0] = '\0';
    if (signed_payload) {
        if (!secret || secret[0] == '\0') return MTRTOOL_ERR_INVALID_ARG;
        int src = feishu_sign(timestamp_str, secret, sign_buf, sizeof(sign_buf));
        if (src != MTRTOOL_OK) return src;
    }

    jbuf_t jb;
    jb_init(&jb, out, outsz);
    jb_puts(&jb, "{");
    if (signed_payload) {
        jb_puts(&jb, "\"timestamp\":\"");
        jb_json_escape(&jb, timestamp_str);
        jb_puts(&jb, "\",\"sign\":\"");
        jb_json_escape(&jb, sign_buf);
        jb_puts(&jb, "\",");
    }
    jb_puts(&jb, "\"msg_type\":\"text\",\"content\":{\"text\":\"");
    jb_json_escape(&jb, text);
    jb_puts(&jb, "\"}}");
    if (jb.overflow) {
        if (outsz > 0) out[0] = '\0';
        return MTRTOOL_ERR_BUFFER;
    }
    return MTRTOOL_OK;
}

int feishu_build_payload(const feishu_alert_t *alert, const config_t *cfg,
                         char *out, size_t outsz) {
    if (!alert || !cfg || !out || outsz == 0) return MTRTOOL_ERR_INVALID_ARG;
    char text[FEISHU_PAYLOAD_MAX];
    int trc = build_alert_text(alert, cfg, text, sizeof(text));
    if (trc != MTRTOOL_OK) return trc;
    if (cfg->feishu_secret[0] != '\0') {
        char ts[32];
        snprintf(ts, sizeof(ts), "%lld", (long long)time(NULL));
        return serialize_payload_text(text, ts, cfg->feishu_secret, out, outsz);
    }
    return serialize_payload_text(text, NULL, NULL, out, outsz);
}

int feishu_build_signed_payload(const feishu_alert_t *alert, const config_t *cfg,
                                const char *timestamp_str, char *out,
                                size_t outsz) {
    if (!alert || !cfg || !timestamp_str || timestamp_str[0] == '\0' || !out ||
        outsz == 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (cfg->feishu_secret[0] == '\0') return MTRTOOL_ERR_INVALID_ARG;
    char text[FEISHU_PAYLOAD_MAX];
    int trc = build_alert_text(alert, cfg, text, sizeof(text));
    if (trc != MTRTOOL_OK) return trc;
    return serialize_payload_text(text, timestamp_str, cfg->feishu_secret, out,
                                  outsz);
}

int feishu_build_test_payload(const config_t *cfg, char *out, size_t outsz) {
    if (!cfg || !out || outsz == 0) return MTRTOOL_ERR_INVALID_ARG;
    i18n_lang_t lang = cfg_lang(cfg);
    char text[FEISHU_PAYLOAD_MAX];
    strbuf_t sb;
    sb_init(&sb, text, sizeof(text));
    char host[128];
    get_hostname_buf(host, sizeof(host));
    sb_append(&sb, i18n_get_for(lang, "feishu.test.title"));
    sb_append(&sb, "\n");
    append_kv(&sb, lang, "alert.msg.host", host);
    append_time_line(&sb, lang, (double)time(NULL));
    if (sb.overflow) return MTRTOOL_ERR_BUFFER;
    if (cfg->feishu_secret[0] != '\0') {
        char ts[32];
        snprintf(ts, sizeof(ts), "%lld", (long long)time(NULL));
        return serialize_payload_text(text, ts, cfg->feishu_secret, out, outsz);
    }
    return serialize_payload_text(text, NULL, NULL, out, outsz);
}

int feishu_build_text_payload(const config_t *cfg, const char *text, char *out,
                              size_t outsz) {
    if (!cfg || !text || !out || outsz == 0) {
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (cfg->feishu_secret[0] != '\0') {
        char ts[32];
        snprintf(ts, sizeof(ts), "%lld", (long long)time(NULL));
        return serialize_payload_text(text, ts, cfg->feishu_secret, out, outsz);
    }
    return serialize_payload_text(text, NULL, NULL, out, outsz);
}

/* ---------------- curl child job ---------------- */

typedef struct {
    int active;
    pid_t pid;
    int in_fd;
    int body_fd;
    int status_fd;
    int err_fd;
    char payload[FEISHU_PAYLOAD_MAX];
    size_t payload_len;
    size_t payload_off;
    char output[FEISHU_RESPONSE_CAPTURE];
    size_t output_len;
    int output_overflow; /* response exceeded the capture buffer / truncated */
    int output_has_nul;  /* response contained an embedded NUL byte */
    char status_output[FEISHU_STATUS_CAPTURE];
    size_t status_len;
    int status_overflow;
    char err_output[FEISHU_STDERR_MAX];
    size_t err_output_len;
    int killed;
    int reaped;
    int reaped_status;
    int drain_incomplete;
    double start_time;
    double kill_deadline;
    double post_exit_drain_deadline;
    int timeout_int;
    i18n_lang_t lang;
    char secret[CONFIG_STR_MAX];
    char webhook[CONFIG_STR_MAX];
    int success;
    char message[FEISHU_MSG_MAX];
    int sigpipe_saved;
    struct sigaction old_sigpipe;
} feishu_job_t;

static feishu_job_t g_job;
static feishu_async_state_t g_state = FEISHU_ASYNC_IDLE;

static int validate_send_config(const config_t *cfg, i18n_lang_t *out_lang,
                                char *errbuf, size_t errbuf_sz) {
    i18n_lang_t lang = cfg_lang(cfg);
    if (out_lang) *out_lang = lang;
    if (!cfg) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.webhook_missing");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (cfg->feishu_webhook[0] == '\0') {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.webhook_missing");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (strncmp(cfg->feishu_webhook, "http://", 7) == 0) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.webhook_insecure");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (!feishu_validate_webhook(cfg->feishu_webhook)) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.webhook_invalid");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (cfg->feishu_timeout_seconds <= 0) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.timeout_invalid");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    return MTRTOOL_OK;
}

static void arm_sigpipe_ignore(void) {
    if (g_job.sigpipe_saved) return;
    if (sigaction(SIGPIPE, NULL, &g_job.old_sigpipe) == 0) {
        struct sigaction ign;
        memset(&ign, 0, sizeof(ign));
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        if (sigaction(SIGPIPE, &ign, NULL) == 0) {
            g_job.sigpipe_saved = 1;
        }
    }
}

static void restore_sigpipe(void) {
    if (g_job.sigpipe_saved) {
        sigaction(SIGPIPE, &g_job.old_sigpipe, NULL);
        g_job.sigpipe_saved = 0;
    }
}

static int set_nonblock_fd(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void set_cloexec_fd(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

#define FEISHU_SCRUB_MIN_FRAGMENT 6
#define FEISHU_SCRUB_CAND_MAX 1600

static void feishu_percent_encode(const char *src, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    size_t o = 0;
    out[0] = '\0';
    if (!src) return;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        int unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                         c == '.' || c == '~';
        if (unreserved) {
            if (o + 2 > outsz) break;
            out[o++] = (char)c;
        } else {
            if (o + 4 > outsz) break;
            static const char hex[] = "0123456789ABCDEF";
            out[o++] = '%';
            out[o++] = hex[(c >> 4) & 0x0f];
            out[o++] = hex[c & 0x0f];
        }
    }
    out[o] = '\0';
}

static int feishu_hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t feishu_percent_decode(const char *src, size_t len, char *out,
                                    size_t outsz) {
    if (!out || outsz == 0) return 0;
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < outsz; i++) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = feishu_hex_val((unsigned char)src[i + 1]);
            int lo = feishu_hex_val((unsigned char)src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out[o++] = src[i];
    }
    out[o] = '\0';
    return o;
}

static int feishu_scrub_word_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '%' ||
           c == '+' || c == '~';
}

/*
 * Collect sensitive token candidates: the secret, the webhook path/query
 * (after scheme://host), and percent-encoded variants of both. Hostnames are
 * intentionally excluded so diagnostics can still show the endpoint host.
 */
static size_t feishu_collect_scrub_candidates(
    const char *secret, const char *webhook,
    char cand[][FEISHU_SCRUB_CAND_MAX], size_t max_cand) {
    size_t n = 0;
    if (n < max_cand && secret && secret[0] != '\0') {
        snprintf(cand[n], FEISHU_SCRUB_CAND_MAX, "%s", secret);
        n++;
        if (n < max_cand) {
            feishu_percent_encode(secret, cand[n], FEISHU_SCRUB_CAND_MAX);
            if (cand[n][0] != '\0') n++;
        }
    }
    const char *path = NULL;
    if (webhook && webhook[0] != '\0') {
        const char *rest = strstr(webhook, "://");
        rest = rest ? rest + 3 : webhook;
        while (*rest && *rest != '/' && *rest != '?' && *rest != '#') rest++;
        if (*rest != '\0') path = rest;
        if (path && n < max_cand) {
            snprintf(cand[n], FEISHU_SCRUB_CAND_MAX, "%s", path);
            n++;
            if (n < max_cand) {
                feishu_percent_encode(path, cand[n],
                                      FEISHU_SCRUB_CAND_MAX);
                if (cand[n][0] != '\0') n++;
            }
        }
    }
    return n;
}

/*
 * True when a token-character run is a full or partial sensitive token: match
 * raw substrings (catches truncated URL/token fragments) and percent-decoded
 * substrings (catches percent-encoded or mixed-encoding tokens).
 */
static int feishu_scrub_fragment_matches(
    const char *run, size_t runlen,
    char cand[][FEISHU_SCRUB_CAND_MAX], size_t cand_count) {
    if (!run || runlen < FEISHU_SCRUB_MIN_FRAGMENT) return 0;
    char tmp[FEISHU_SCRUB_CAND_MAX];
    if (runlen >= sizeof(tmp)) return 0;
    memcpy(tmp, run, runlen);
    tmp[runlen] = '\0';
    for (size_t i = 0; i < cand_count; i++) {
        if (cand[i][0] != '\0' && strstr(cand[i], tmp) != NULL) return 1;
    }
    char dec[FEISHU_SCRUB_CAND_MAX];
    size_t dlen = feishu_percent_decode(tmp, runlen, dec, sizeof(dec));
    if (dlen < FEISHU_SCRUB_MIN_FRAGMENT || dlen >= sizeof(dec)) return 0;
    for (size_t i = 0; i < cand_count; i++) {
        if (cand[i][0] != '\0' && strstr(cand[i], dec) != NULL) return 1;
    }
    return 0;
}

/* Scrub secret/webhook substrings and token fragments from src into dst. */
static void scrub_into(const char *src, const char *secret, const char *webhook,
                       const char *replacement, char *dst, size_t dstsz) {
    if (!dst || dstsz == 0) return;
    dst[0] = '\0';
    if (!src) return;
    size_t slen = secret ? strlen(secret) : 0;
    size_t wlen = webhook ? strlen(webhook) : 0;
    const char *repl = replacement ? replacement : "";
    size_t rlen = strlen(repl);
    char cand[6][FEISHU_SCRUB_CAND_MAX];
    memset(cand, 0, sizeof(cand));
    size_t cand_count =
        feishu_collect_scrub_candidates(secret, webhook, cand, 6);
    size_t o = 0;
    const char *p = src;
    while (*p && o + 1 < dstsz) {
        if (rlen > 0 && strncmp(p, repl, rlen) == 0) {
            size_t take = rlen < dstsz - 1 - o ? rlen : dstsz - 1 - o;
            memcpy(dst + o, repl, take);
            o += take;
            p += rlen;
            continue;
        }
        if (slen > 0 && strncmp(p, secret, slen) == 0) {
            size_t take = rlen < dstsz - 1 - o ? rlen : dstsz - 1 - o;
            memcpy(dst + o, repl, take);
            o += take;
            p += slen;
            continue;
        }
        if (wlen > 0 && strncmp(p, webhook, wlen) == 0) {
            size_t take = rlen < dstsz - 1 - o ? rlen : dstsz - 1 - o;
            memcpy(dst + o, repl, take);
            o += take;
            p += wlen;
            continue;
        }
        if (feishu_scrub_word_char((unsigned char)*p)) {
            const char *start = p;
            while (*p && feishu_scrub_word_char((unsigned char)*p)) p++;
            size_t runlen = (size_t)(p - start);
            if (feishu_scrub_fragment_matches(start, runlen, cand,
                                              cand_count)) {
                size_t take = rlen < dstsz - 1 - o ? rlen : dstsz - 1 - o;
                memcpy(dst + o, repl, take);
                o += take;
            } else {
                size_t take = runlen;
                if (take > dstsz - 1 - o) take = dstsz - 1 - o;
                memcpy(dst + o, start, take);
                o += take;
            }
            continue;
        }
        dst[o++] = *p++;
    }
    dst[o] = '\0';
}

static void make_snippet(const char *body, const char *secret,
                         const char *webhook, const char *redacted, char *out,
                         size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!body) return;
    /* Scrub the whole (bounded) response first, then truncate, so a truncated
     * snippet can never expose a partial webhook/secret. */
    char scrubbed[65536];
    scrub_into(body, secret, webhook, redacted, scrubbed, sizeof(scrubbed));
    char raw[FEISHU_SNIPPET_MAX + 4];
    size_t n = 0;
    const char *p = scrubbed;
    while (*p && isspace((unsigned char)*p)) p++;
    while (*p && n < FEISHU_SNIPPET_MAX) {
        unsigned char c = (unsigned char)*p++;
        raw[n++] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
    }
    int truncated = (*p != '\0');
    while (n > 0 && isspace((unsigned char)raw[n - 1])) n--;
    if (truncated && n + 3 <= FEISHU_SNIPPET_MAX + 3) {
        memcpy(raw + n, "...", 3);
        n += 3;
    }
    raw[n] = '\0';
    copy_str_n(out, outsz, raw);
}

/* ---------------- Feishu response JSON parser ---------------- */

typedef struct {
    int code_present;
    int code_is_zero;
    int code_is_num;
    int status_present;
    int status_is_zero;
    int status_is_num;
} resp_status_t;

static void resp_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    *pp = p;
}

static int resp_validate_utf8_seq(const unsigned char *s, size_t *used) {
    unsigned char b0 = s[0];
    if (b0 < 0x80) {
        *used = 1;
        return 1;
    }
    size_t need;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        need = 1;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        need = 2;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        need = 3;
    } else {
        return 0;
    }
    for (size_t i = 1; i <= need; i++) {
        if (s[i] == '\0') return 0;
        if ((s[i] & 0xC0) != 0x80) return 0;
    }
    if (b0 == 0xE0 && s[1] < 0xA0) return 0;   /* overlong */
    if (b0 == 0xED && s[1] >= 0xA0) return 0;  /* UTF-16 surrogates */
    if (b0 == 0xF0 && s[1] < 0x90) return 0;   /* overlong */
    if (b0 == 0xF4 && s[1] >= 0x90) return 0;  /* > U+10FFFF */
    *used = need + 1;
    return 1;
}

static int resp_hex4(const char *p, unsigned int *out) {
    unsigned int v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char h = (unsigned char)p[i];
        if (!isxdigit(h)) return 0;
        v <<= 4;
        if (h >= '0' && h <= '9') {
            v |= (unsigned int)(h - '0');
        } else if (h >= 'a' && h <= 'f') {
            v |= (unsigned int)(h - 'a' + 10);
        } else {
            v |= (unsigned int)(h - 'A' + 10);
        }
    }
    *out = v;
    return 1;
}

static void resp_emit_utf8(char *out, size_t outsz, size_t *o, int *ovf,
                           unsigned int cp) {
    unsigned char enc[4];
    size_t elen;
    if (cp < 0x80) {
        enc[0] = (unsigned char)cp;
        elen = 1;
    } else if (cp < 0x800) {
        enc[0] = (unsigned char)(0xC0 | (cp >> 6));
        enc[1] = (unsigned char)(0x80 | (cp & 0x3F));
        elen = 2;
    } else if (cp < 0x10000) {
        enc[0] = (unsigned char)(0xE0 | (cp >> 12));
        enc[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        enc[2] = (unsigned char)(0x80 | (cp & 0x3F));
        elen = 3;
    } else {
        enc[0] = (unsigned char)(0xF0 | (cp >> 18));
        enc[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
        enc[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        enc[3] = (unsigned char)(0x80 | (cp & 0x3F));
        elen = 4;
    }
    if (out && outsz > 0) {
        for (size_t i = 0; i < elen; i++) {
            if (*o + 1 < outsz) {
                out[(*o)++] = (char)enc[i];
            } else {
                *ovf = 1;
            }
        }
    }
}

/* Parse a JSON string at *pp (pointing at '"'). When out != NULL, decode up
 * to outsz - 1 bytes (escaping decoded; \uXXXX encoded as UTF-8) and set
 * *overflow when the decoded key does not fit. Raw bytes >= 0x80 must form
 * valid UTF-8; escaped surrogates must form a valid pair. Returns 1 on
 * success. */
static int resp_parse_string(const char **pp, char *out, size_t outsz,
                             int *overflow) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    int ovf = 0;
    if (overflow) *overflow = 0;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            p++;
            if (out && outsz > 0) {
                if (o < outsz) {
                    out[o] = '\0';
                } else {
                    out[outsz - 1] = '\0';
                    ovf = 1;
                }
            }
            if (overflow) *overflow = ovf;
            *pp = p;
            return 1;
        }
        if (c < 0x20) return 0;
        if (c >= 0x80) {
            size_t used = 0;
            if (!resp_validate_utf8_seq((const unsigned char *)p, &used)) {
                return 0;
            }
            if (out && outsz > 0) {
                for (size_t i = 0; i < used; i++) {
                    if (o + 1 < outsz) {
                        out[o++] = p[i];
                    } else {
                        ovf = 1;
                    }
                }
            }
            p += used;
            continue;
        }
        if (c == '\\') {
            p++;
            char e = *p;
            if (e == '\0') return 0;
            if (e == 'u') {
                p++;
                unsigned int v = 0;
                if (!resp_hex4(p, &v)) return 0;
                p += 4;
                if (v >= 0xD800 && v <= 0xDBFF) {
                    if (p[0] != '\\' || p[1] != 'u') return 0;
                    unsigned int lo = 0;
                    if (!resp_hex4(p + 2, &lo)) return 0;
                    if (lo < 0xDC00 || lo > 0xDFFF) return 0;
                    p += 6;
                    v = 0x10000U + ((v - 0xD800U) << 10) + (lo - 0xDC00U);
                } else if (v >= 0xDC00 && v <= 0xDFFF) {
                    return 0; /* unpaired low surrogate */
                }
                resp_emit_utf8(out, outsz, &o, &ovf, v);
                continue;
            }
            char lit = '\0';
            switch (e) {
            case '"': lit = '"'; break;
            case '\\': lit = '\\'; break;
            case '/': lit = '/'; break;
            case 'b': lit = '\b'; break;
            case 'f': lit = '\f'; break;
            case 'n': lit = '\n'; break;
            case 'r': lit = '\r'; break;
            case 't': lit = '\t'; break;
            default: return 0;
            }
            p++;
            if (out && outsz > 0) {
                if (o + 1 < outsz) {
                    out[o++] = lit;
                } else {
                    ovf = 1;
                }
            }
            continue;
        }
        if (out && outsz > 0) {
            if (o + 1 < outsz) {
                out[o++] = (char)c;
            } else {
                ovf = 1;
            }
        }
        p++;
    }
    return 0;
}

/* Parse a JSON number; report whether it is numeric and exactly zero. */
static int resp_parse_number(const char **pp, int *is_number, int *is_zero) {
    const char *p = *pp;
    int zero = 1;
    if (*p == '-') p++;
    if (*p == '0') {
        p++;
        if (*p >= '0' && *p <= '9') return 0; /* leading zero is invalid */
    } else if (*p >= '1' && *p <= '9') {
        zero = 0;
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return 0;
    }
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') {
            if (*p != '0') zero = 0;
            p++;
        }
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (is_number) *is_number = 1;
    if (is_zero) *is_zero = zero;
    *pp = p;
    return 1;
}

static int resp_parse_value(const char **pp, int depth, int top,
                            resp_status_t *st, int *out_is_number,
                            int *out_is_zero);

static int resp_parse_object(const char **pp, int depth, int top,
                             resp_status_t *st) {
    if (depth > 64) return 0;
    const char *p = *pp;
    if (*p != '{') return 0;
    p++;
    resp_skip_ws(&p);
    if (*p == '}') {
        *pp = p + 1;
        return 1;
    }
    for (;;) {
        char key[64];
        int key_ovf = 0;
        if (!resp_parse_string(&p, key, sizeof(key), &key_ovf)) return 0;
        resp_skip_ws(&p);
        if (*p != ':') return 0;
        p++;
        resp_skip_ws(&p);
        int is_code = 0;
        int is_status = 0;
        if (top && !key_ovf) {
            is_code = strcmp(key, "code") == 0;
            is_status = strcmp(key, "StatusCode") == 0;
        }
        if (is_code || is_status) {
            int is_num = 0;
            int is_zero = 0;
            if (!resp_parse_value(&p, depth + 1, 0, NULL, &is_num, &is_zero)) {
                return 0;
            }
            if (is_code) {
                st->code_present = 1;
                st->code_is_zero = is_num && is_zero;
                st->code_is_num = is_num;
            } else {
                st->status_present = 1;
                st->status_is_zero = is_num && is_zero;
                st->status_is_num = is_num;
            }
        } else {
            if (!resp_parse_value(&p, depth + 1, 0, NULL, NULL, NULL)) {
                return 0;
            }
        }
        resp_skip_ws(&p);
        if (*p == ',') {
            p++;
            resp_skip_ws(&p);
            continue;
        }
        if (*p == '}') {
            *pp = p + 1;
            return 1;
        }
        return 0;
    }
}

static int resp_parse_value(const char **pp, int depth, int top,
                            resp_status_t *st, int *out_is_number,
                            int *out_is_zero) {
    if (depth > 64) return 0;
    if (out_is_number) *out_is_number = 0;
    if (out_is_zero) *out_is_zero = 0;
    const char *p = *pp;
    resp_skip_ws(&p);
    if (*p == '{') {
        if (!resp_parse_object(&p, depth, top, st)) return 0;
        *pp = p;
        return 1;
    }
    if (*p == '[') {
        p++;
        resp_skip_ws(&p);
        if (*p == ']') {
            *pp = p + 1;
            return 1;
        }
        for (;;) {
            if (!resp_parse_value(&p, depth + 1, 0, NULL, NULL, NULL)) {
                return 0;
            }
            resp_skip_ws(&p);
            if (*p == ',') {
                p++;
                resp_skip_ws(&p);
                continue;
            }
            if (*p == ']') {
                *pp = p + 1;
                return 1;
            }
            return 0;
        }
    }
    if (*p == '"') {
        if (!resp_parse_string(&p, NULL, 0, NULL)) return 0;
        *pp = p;
        return 1;
    }
    if (strncmp(p, "true", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (strncmp(p, "false", 5) == 0) {
        *pp = p + 5;
        return 1;
    }
    if (strncmp(p, "null", 4) == 0) {
        *pp = p + 4;
        return 1;
    }
    if (!resp_parse_number(&p, out_is_number, out_is_zero)) return 0;
    *pp = p;
    return 1;
}

/* Return 1 only when body is a complete, valid JSON object whose top-level
 * "code" or "StatusCode" member is the numeric value 0. Strings such as "0",
 * booleans, null, nested values and malformed/trailing input are rejected. */
/* Classify a Feishu response body: 1 = explicit success (numeric code or
 * StatusCode == 0), 2 = explicit failure (numeric code or StatusCode != 0),
 * 0 = missing, malformed, truncated or otherwise not interpretable. */
static int response_classify(const char *body) {
    if (!body) return 0;
    const char *p = body;
    resp_skip_ws(&p);
    if (*p != '{') return 0;
    resp_status_t st;
    memset(&st, 0, sizeof(st));
    if (!resp_parse_object(&p, 0, 1, &st)) return 0;
    resp_skip_ws(&p);
    if (*p != '\0') return 0;
    if ((st.code_present && st.code_is_zero) ||
        (st.status_present && st.status_is_zero)) {
        return 1;
    }
    if ((st.code_present && st.code_is_num && !st.code_is_zero) ||
        (st.status_present && st.status_is_num && !st.status_is_zero)) {
        return 2;
    }
    return 0;
}

/* 1 when the last send failed in a way that proves the request was not
 * accepted: pre-request validation/launch/URL/proxy/DNS/connection/TLS setup
 * failures, explicit HTTP 4xx rejection (408 Request Timeout excluded), or
 * a complete JSON body with numeric non-zero code/StatusCode (explicit
 * Feishu business rejection such as 11232/19006). 0 when delivery is
 * uncertain: timeout/cancel/signal, interrupted transfer, empty/truncated/
 * malformed response, HTTP 1xx/3xx/5xx, TLS shutdown (curl exit 80) and
 * other post-send transport errors. */
static int g_last_failure_definite = 0;

int feishu_last_failure_definite(void) {
    return g_last_failure_definite;
}

static int curl_exit_definite(int code) {
    switch (code) {
    case 1:   /* unsupported protocol */
    case 2:   /* failed initialization */
    case 3:   /* URL malformed */
    case 4:   /* required feature not built in (pre-send) */
    case 5:   /* proxy resolve failure */
    case 6:   /* host resolve failure */
    case 7:   /* connection failed */
    case 35:  /* SSL connect error */
    case 43:  /* bad function argument (local setup error) */
    case 48:  /* unknown option (local setup error) */
    case 51:  /* peer certificate/transfer */
    case 53:  /* SSL engine not found */
    case 54:  /* SSL engine set failure */
    case 58:  /* client certificate */
    case 59:  /* SSL cipher */
    case 60:  /* peer certificate verification */
    case 64:  /* use SSL failed */
    case 66:  /* SSL engine init */
    case 77:  /* CA certificate */
    case 83:  /* issuer check */
    case 90:  /* pinned key */
    case 91:  /* invalid cert status */
    case 126: /* cannot execute */
    case 127: /* executable not found */
        return 1;
    /* Exit 80 (SSL shutdown) and other transfer/recv/send errors happen
     * after the request bytes may already have reached Feishu: never treat
     * them as proof of non-delivery. */
    default:
        return 0;
    }
}

static void job_close_fds(void) {
    if (g_job.in_fd >= 0) {
        close(g_job.in_fd);
        g_job.in_fd = -1;
    }
    if (g_job.body_fd >= 0) {
        close(g_job.body_fd);
        g_job.body_fd = -1;
    }
    if (g_job.status_fd >= 0) {
        close(g_job.status_fd);
        g_job.status_fd = -1;
    }
    if (g_job.err_fd >= 0) {
        close(g_job.err_fd);
        g_job.err_fd = -1;
    }
}

static void job_finish(int success) {
    job_close_fds();
    restore_sigpipe();
    g_job.active = 0;
    g_job.pid = 0;
    g_job.success = success;
    g_state = success ? FEISHU_ASYNC_SUCCESS : FEISHU_ASYNC_FAILED;
}

static void job_drain_stream(int *fd_ptr, char *dst, size_t dstsz,
                             size_t *dst_len, int *overflow, int *has_nul) {
    int reads = 0;
    while (*fd_ptr >= 0 && reads < FEISHU_MAX_READS_PER_POLL) {
        char buf[1024];
        ssize_t n = read(*fd_ptr, buf, sizeof(buf));
        if (n > 0) {
            if (has_nul && memchr(buf, '\0', (size_t)n) != NULL) *has_nul = 1;
            if (dst && dstsz > 0 && dst_len) {
                size_t space = dstsz - 1 - *dst_len;
                size_t take = (size_t)n < space ? (size_t)n : space;
                if (take > 0) {
                    memcpy(dst + *dst_len, buf, take);
                    *dst_len += take;
                    dst[*dst_len] = '\0';
                }
                if (overflow && take < (size_t)n) *overflow = 1;
            } else if (overflow) {
                *overflow = 1;
            }
            reads++;
            continue;
        }
        if (n == 0) {
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        close(*fd_ptr);
        *fd_ptr = -1;
        break;
    }
}

static void job_drain_output(void) {
    /* Body output goes to its own dedicated fd/pipe (-o /dev/fd/4) and the
       HTTP status to stdout (-w %{http_code}), so an arbitrarily large or
       malformed body can never displace/truncate the status. Both pipes plus
       stderr are drained nonblocking every poll; excess bytes are discarded
       after the bounded capture limit so curl can never deadlock. */
    job_drain_stream(&g_job.body_fd, g_job.output, sizeof(g_job.output),
                     &g_job.output_len, &g_job.output_overflow,
                     &g_job.output_has_nul);
    job_drain_stream(&g_job.status_fd, g_job.status_output,
                     sizeof(g_job.status_output), &g_job.status_len,
                     &g_job.status_overflow, NULL);
    job_drain_stream(&g_job.err_fd, g_job.err_output, sizeof(g_job.err_output),
                     &g_job.err_output_len, NULL, NULL);
}

/* Status stdout is exactly curl's %{http_code}: trim surrounding whitespace
 * and require a complete 3-digit 1xx-5xx status. */
static int parse_http_status(const char *buf, size_t len, int overflow,
                             int *status) {
    if (!buf || !len || !status || overflow) return 0;
    size_t b = 0, e = len;
    while (b < e && (buf[b] == ' ' || buf[b] == '\t' || buf[b] == '\r' ||
                     buf[b] == '\n')) {
        b++;
    }
    while (e > b && (buf[e - 1] == ' ' || buf[e - 1] == '\t' ||
                     buf[e - 1] == '\r' || buf[e - 1] == '\n')) {
        e--;
    }
    if (e - b != 3) return 0;
    int v = 0;
    for (size_t i = b; i < e; i++) {
        if (buf[i] < '0' || buf[i] > '9') return 0;
        v = v * 10 + (buf[i] - '0');
    }
    if (v < 100 || v > 599) return 0;
    *status = v;
    return 1;
}

static void job_evaluate(int status) {
    i18n_lang_t lang = g_job.lang;
    const char *redacted = i18n_get_for(lang, "feishu.err.redacted");
    int have_status = 0;
    int http_status = 0;
    if (parse_http_status(g_job.status_output, g_job.status_len,
                          g_job.status_overflow, &http_status)) {
        have_status = 1;
    }
    int body_truncated = g_job.output_overflow || g_job.drain_incomplete;
    char out_snippet[FEISHU_MSG_MAX];
    char err_snippet[FEISHU_MSG_MAX];
    make_snippet(g_job.output, g_job.secret, g_job.webhook, redacted,
                 out_snippet, sizeof(out_snippet));
    make_snippet(g_job.err_output, g_job.secret, g_job.webhook, redacted,
                 err_snippet, sizeof(err_snippet));
    char msg[FEISHU_MSG_MAX];
    msg[0] = '\0';
    int success = 0;
    int definite_failure = 0;
    if (g_job.killed) {
        i18n_format_for(lang, msg, sizeof(msg), "feishu.err.timeout",
                         g_job.timeout_int);
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        int definite_http =
            have_status && http_status >= 400 && http_status < 500 &&
            http_status != 408;
        if (!have_status) {
            snprintf(msg, sizeof(msg), "%s",
                     i18n_get_for(lang, "feishu.err.http_status_missing"));
        } else if (definite_http) {
            /* A complete, valid HTTP 4xx (except 408) status is an explicit
               endpoint rejection even when the response body is unparseable,
               over the capture limit, truncated/backlogged, or contains NUL
               bytes. */
            definite_failure = 1;
            i18n_format_for(lang, msg, sizeof(msg), "feishu.err.http_status",
                             http_status);
        } else if (http_status < 200 || http_status > 299) {
            /* 408 Request Timeout, 5xx gateway/upstream errors and 3xx/1xx
               are ambiguous: an upstream may already have accepted the
               message before returning the error, so they are unknown and
               never auto-retried. */
            i18n_format_for(lang, msg, sizeof(msg), "feishu.err.http_status",
                             http_status);
        } else if (g_job.output_has_nul) {
            snprintf(msg, sizeof(msg), "%s",
                     i18n_get_for(lang, "feishu.err.response_nul"));
        } else if (body_truncated) {
            snprintf(msg, sizeof(msg), "%s",
                     i18n_get_for(lang, "feishu.err.response_truncated"));
        } else {
            int cls = response_classify(g_job.output);
            if (cls == 1) {
                success = 1;
                snprintf(msg, sizeof(msg), "%s",
                         i18n_get_for(lang, "feishu.result.ok"));
            } else if (out_snippet[0] == '\0') {
                snprintf(msg, sizeof(msg), "%s",
                         i18n_get_for(lang, "feishu.err.response_empty"));
            } else {
                definite_failure = (cls == 2) ? 1 : 0;
                i18n_format_for(lang, msg, sizeof(msg),
                                 "feishu.err.response_not_ok", out_snippet);
            }
        }
    } else if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        const char *diag = err_snippet[0] != '\0' ? err_snippet : out_snippet;
        if (code == 28) {
            i18n_format_for(lang, msg, sizeof(msg), "feishu.err.timeout",
                             g_job.timeout_int);
        } else if (diag[0] != '\0') {
            definite_failure = curl_exit_definite(code);
            i18n_format_for(lang, msg, sizeof(msg),
                             "feishu.err.curl_exit_snippet", code, diag);
        } else {
            definite_failure = curl_exit_definite(code);
            i18n_format_for(lang, msg, sizeof(msg), "feishu.err.curl_exit",
                             code);
        }
    } else if (WIFSIGNALED(status)) {
        i18n_format_for(lang, msg, sizeof(msg), "feishu.err.curl_signal",
                         WTERMSIG(status));
    } else {
        i18n_format_for(lang, msg, sizeof(msg), "feishu.err.curl_exit", -1);
    }
    /* Defense in depth: scrub any secret/webhook echo from the final message. */
    scrub_into(msg, g_job.secret, g_job.webhook, redacted, g_job.message,
               sizeof(g_job.message));
    g_job.success = success;
    g_last_failure_definite = success ? 0 : definite_failure;
}

static void job_kill_and_reap_bounded(pid_t pid) {
    if (pid <= 0) return;
    (void)kill(pid, SIGKILL);
    for (int i = 0; i < 100; i++) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

static void job_flush_input(void);

static int write_all_small(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) errno = EIO;
        return -1;
    }
    return 0;
}

/* Build the curl config text supplied on stdin (-K -) so the webhook URL is
 * never present in the curl process argv. */
static int build_curl_config(const char *url, char *out, size_t outsz) {
    if (!url || !out || outsz == 0) return -1;
    static const char k_prefix[] = "url = \"";
    size_t o = 0;
    for (size_t i = 0; i < sizeof(k_prefix) - 1; i++) {
        if (o + 1 >= outsz) return -1;
        out[o++] = k_prefix[i];
    }
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f) return -1;
        if (c == '"' || c == '\\') {
            if (o + 2 >= outsz) return -1;
            out[o++] = '\\';
            out[o++] = (char)c;
        } else {
            if (o + 1 >= outsz) return -1;
            out[o++] = (char)c;
        }
    }
    if (o + 2 >= outsz) return -1;
    out[o++] = '"';
    out[o++] = '\n';
    out[o] = '\0';
    return 0;
}

extern char **environ;

static int curl_env_name_allowed(const char *name, size_t len, int test_mode) {
    static const char *const k_exact[] = {
        "PATH",
        "http_proxy", "https_proxy", "all_proxy", "no_proxy",
        "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "NO_PROXY",
        "CURL_CA_BUNDLE", "SSL_CERT_FILE", "SSL_CERT_DIR"
    };
    for (size_t i = 0; i < sizeof(k_exact) / sizeof(k_exact[0]); i++) {
        if (strlen(k_exact[i]) == len &&
            strncmp(name, k_exact[i], len) == 0) {
            return 1;
        }
    }
    /* Test fake-curl behavior switches are forwarded only while the test-only
     * MTRTOOL_CURL_PATH override is active. Production credentials
     * (MTRTOOL_FEISHU_*), HOME and unrelated environment are never passed. */
    if (test_mode && len > 10 && strncmp(name, "FAKE_CURL_", 10) == 0) {
        return 1;
    }
    if (test_mode &&
        ((len == 13 && strncmp(name, "FAKE_OUT_FILE", 13) == 0) ||
         (len == 13 && strncmp(name, "FAKE_ERR_FILE", 13) == 0))) {
        return 1;
    }
    return 0;
}

static char **build_curl_env(int test_mode) {
    size_t cap = 64;
    size_t n = 0;
    char **envp = (char **)malloc(cap * sizeof(char *));
    if (!envp) return NULL;
    for (char **e = environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq) continue;
        size_t nlen = (size_t)(eq - *e);
        if (!curl_env_name_allowed(*e, nlen, test_mode)) continue;
        if (n + 1 >= cap) {
            size_t ncap = cap * 2;
            char **grown = (char **)realloc(envp, ncap * sizeof(char *));
            if (!grown) {
                free(envp);
                return NULL;
            }
            envp = grown;
            cap = ncap;
        }
        envp[n++] = *e;
    }
    envp[n] = NULL;
    return envp;
}

static int job_start(const config_t *cfg, i18n_lang_t lang, const char *payload,
                     size_t payload_len, char *errbuf, size_t errbuf_sz) {
    if (payload_len >= sizeof(g_job.payload)) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.payload_buffer");
        return MTRTOOL_ERR_BUFFER;
    }
    const char *env_curl = util_test_env("MTRTOOL_CURL_PATH");
    if (!env_curl || env_curl[0] == '\0') env_curl = "/usr/bin/curl";
    char curl_path[1024];
    if (strlen(env_curl) >= sizeof(curl_path)) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.curl_missing",
                     env_curl);
        return MTRTOOL_ERR_INVALID_ARG;
    }
    copy_str_n(curl_path, sizeof(curl_path), env_curl);
    if (access(curl_path, X_OK) != 0) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.curl_missing",
                     curl_path);
        return MTRTOOL_ERR_INVALID_ARG;
    }

    char curl_cfg[CONFIG_STR_MAX + 32];
    if (build_curl_config(cfg->feishu_webhook, curl_cfg, sizeof(curl_cfg)) !=
        0) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.webhook_invalid");
        return MTRTOOL_ERR_INVALID_ARG;
    }

    int cfgpipe[2] = {-1, -1};
    int inpipe[2] = {-1, -1};
    int statuspipe[2] = {-1, -1};
    int bodypipe[2] = {-1, -1};
    int errpipe[2] = {-1, -1};
    char **envp = NULL;
    int saved_errno = 0;
    int curl_overridden = 0;
    {
        const char *override = util_test_env("MTRTOOL_CURL_PATH");
        if (override && override[0] != '\0') curl_overridden = 1;
    }
    if (pipe(cfgpipe) != 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    set_cloexec_fd(cfgpipe[0]);
    set_cloexec_fd(cfgpipe[1]);
    if (write_all_small(cfgpipe[1], curl_cfg, strlen(curl_cfg)) != 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    close(cfgpipe[1]);
    cfgpipe[1] = -1;
    if (pipe(inpipe) != 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    set_cloexec_fd(inpipe[0]);
    set_cloexec_fd(inpipe[1]);
    if (pipe(statuspipe) != 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    set_cloexec_fd(statuspipe[0]);
    set_cloexec_fd(statuspipe[1]);
    if (pipe(bodypipe) != 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    set_cloexec_fd(bodypipe[0]);
    set_cloexec_fd(bodypipe[1]);
    if (pipe(errpipe) != 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    set_cloexec_fd(errpipe[0]);
    set_cloexec_fd(errpipe[1]);

    char timeout_str[32];
    snprintf(timeout_str, sizeof(timeout_str), "%d",
             cfg->feishu_timeout_seconds);
    char *const argv[] = {
        curl_path, "-q", "--silent", "--show-error", "--globoff",
        "--proto", "=https", "--proto-redir", "=https",
        "--max-redirs", "0", "--max-time", timeout_str,
        "-X", "POST", "-H", "Content-Type: application/json",
        "-K", "-", "--data-binary", "@/dev/fd/3",
        "-o", "/dev/fd/4", "-w", "%{http_code}", NULL
    };

    envp = build_curl_env(curl_overridden);
    if (!envp) {
        saved_errno = ENOMEM;
        goto launch_failed;
    }
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        saved_errno = errno;
        goto launch_failed;
    }
    if (pid == 0) {
        if (util_child_arm_parent_death(parent_pid) != 0) _exit(127);
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        (void)sigaction(SIGPIPE, &dfl, NULL);
        (void)sigaction(SIGINT, &dfl, NULL);
        (void)sigaction(SIGTERM, &dfl, NULL);
        (void)sigaction(SIGHUP, &dfl, NULL);
        /* Move every source fd outside 0-3 before installing the final
         * targets. When mtrtool is started with stdin/stdout/stderr closed,
         * the pipe fds can themselves be 0/1/2/3; dup2(x, x) would keep their
         * FD_CLOEXEC flag and the exec'd curl would lose its config pipe or
         * payload fd. */
        int src_cfg = fcntl(cfgpipe[0], F_DUPFD_CLOEXEC, 8);
        int src_status = fcntl(statuspipe[1], F_DUPFD_CLOEXEC, 8);
        int src_body = fcntl(bodypipe[1], F_DUPFD_CLOEXEC, 8);
        int src_err = fcntl(errpipe[1], F_DUPFD_CLOEXEC, 8);
        int src_in = fcntl(inpipe[0], F_DUPFD_CLOEXEC, 8);
        if (src_cfg < 0 || src_status < 0 || src_body < 0 || src_err < 0 ||
            src_in < 0) {
            _exit(127);
        }
        if (dup2(src_cfg, STDIN_FILENO) < 0) _exit(127);
        if (dup2(src_status, STDOUT_FILENO) < 0) _exit(127);
        if (dup2(src_err, STDERR_FILENO) < 0) _exit(127);
        /* Dedicated payload fd (3) referenced as /dev/fd/3 in argv. */
        if (dup2(src_in, 3) < 0) _exit(127);
        /* Dedicated body output fd (4) referenced as /dev/fd/4 by -o. */
        if (dup2(src_body, 4) < 0) _exit(127);
        close(src_cfg);
        close(src_status);
        close(src_body);
        close(src_err);
        close(src_in);
        /* dup2 clears FD_CLOEXEC on the new target; enforce it explicitly in
         * case a source/target pair ever coincides. */
        for (int fd = 0; fd <= 4; fd++) {
            int fdfl = fcntl(fd, F_GETFD, 0);
            if (fdfl >= 0) (void)fcntl(fd, F_SETFD, fdfl & ~FD_CLOEXEC);
        }
        /* Do not leak any parent descriptors (collector helper pipes, config
         * or test files) into curl: close every fd >= 5 (including above the
         * old 4096 cap) while preserving fd 3 (payload) and fd 4 (body). */
        util_close_fds_from(5);
        execve(curl_path, argv, envp);
        _exit(127);
    }

    /* Parent */
    free(envp);
    envp = NULL;
    close(cfgpipe[0]);
    cfgpipe[0] = -1;
    close(inpipe[0]);
    inpipe[0] = -1;
    close(statuspipe[1]);
    statuspipe[1] = -1;
    close(bodypipe[1]);
    bodypipe[1] = -1;
    close(errpipe[1]);
    errpipe[1] = -1;
    if (set_nonblock_fd(inpipe[1]) != 0 ||
        set_nonblock_fd(statuspipe[0]) != 0 ||
        set_nonblock_fd(bodypipe[0]) != 0 ||
        set_nonblock_fd(errpipe[0]) != 0) {
        int saved = errno;
        close(inpipe[1]);
        close(statuspipe[0]);
        close(bodypipe[0]);
        close(errpipe[0]);
        job_kill_and_reap_bounded(pid);
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.launch_failed",
                     strerror(saved));
        return MTRTOOL_ERR_IO;
    }

    memset(&g_job, 0, sizeof(g_job));
    g_job.active = 1;
    g_job.pid = pid;
    g_job.in_fd = inpipe[1];
    g_job.body_fd = bodypipe[0];
    g_job.status_fd = statuspipe[0];
    g_job.err_fd = errpipe[0];
    g_job.payload_len = payload_len;
    memcpy(g_job.payload, payload, payload_len);
    g_job.payload[payload_len] = '\0';
    g_job.payload_off = 0;
    g_job.output[0] = '\0';
    g_job.output_len = 0;
    g_job.output_overflow = 0;
    g_job.output_has_nul = 0;
    g_job.status_output[0] = '\0';
    g_job.status_len = 0;
    g_job.status_overflow = 0;
    g_job.err_output[0] = '\0';
    g_job.err_output_len = 0;
    g_job.reaped = 0;
    g_job.reaped_status = 0;
    g_job.drain_incomplete = 0;
    g_job.post_exit_drain_deadline = 0;
    g_job.timeout_int = cfg->feishu_timeout_seconds;
    g_job.lang = lang;
    copy_str_n(g_job.secret, sizeof(g_job.secret), cfg->feishu_secret);
    copy_str_n(g_job.webhook, sizeof(g_job.webhook), cfg->feishu_webhook);
    double now = mono_now();
    g_job.start_time = now;
    g_job.kill_deadline =
        now + (double)cfg->feishu_timeout_seconds + FEISHU_GRACE_SECONDS;
    g_state = FEISHU_ASYNC_RUNNING;
    arm_sigpipe_ignore();
    /* Push the payload into the pipe immediately when it fits (nonblocking);
     * any remainder is continued by feishu_poll_async(). */
    job_flush_input();
    return MTRTOOL_OK;

launch_failed:
    if (cfgpipe[0] >= 0) close(cfgpipe[0]);
    if (cfgpipe[1] >= 0) close(cfgpipe[1]);
    if (inpipe[0] >= 0) close(inpipe[0]);
    if (inpipe[1] >= 0) close(inpipe[1]);
    if (statuspipe[0] >= 0) close(statuspipe[0]);
    if (statuspipe[1] >= 0) close(statuspipe[1]);
    if (bodypipe[0] >= 0) close(bodypipe[0]);
    if (bodypipe[1] >= 0) close(bodypipe[1]);
    if (errpipe[0] >= 0) close(errpipe[0]);
    if (errpipe[1] >= 0) close(errpipe[1]);
    free(envp);
    set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.launch_failed",
                 strerror(saved_errno ? saved_errno : EIO));
    return MTRTOOL_ERR_IO;
}

static void job_flush_input(void) {
    while (g_job.in_fd >= 0 && g_job.payload_off < g_job.payload_len) {
        ssize_t n = write(g_job.in_fd, g_job.payload + g_job.payload_off,
                          g_job.payload_len - g_job.payload_off);
        if (n > 0) {
            g_job.payload_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        close(g_job.in_fd);
        g_job.in_fd = -1;
        break;
    }
    if (g_job.in_fd >= 0 && g_job.payload_off >= g_job.payload_len) {
        close(g_job.in_fd);
        g_job.in_fd = -1;
    }
}

int feishu_has_async(void) {
    return g_job.active ? 1 : 0;
}

feishu_async_state_t feishu_async_state(void) {
    return g_state;
}

const char *feishu_async_message(void) {
    return g_job.message;
}

int feishu_poll_async(void) {
    if (!g_job.active) return 0;

    /* Nonblocking stdin write. */
    job_flush_input();
    job_drain_output();

    if (!g_job.reaped) {
        int status = 0;
        pid_t r = waitpid(g_job.pid, &status, WNOHANG);
        if (r == 0) {
            double now = mono_now();
            if (now >= g_job.kill_deadline) {
                if (!g_job.killed) {
                    (void)kill(g_job.pid, SIGKILL);
                    g_job.killed = 1;
                }
            }
            return 0;
        }
        if (r < 0 && errno == EINTR) return 0;
        if (r == g_job.pid) {
            g_job.reaped = 1;
            g_job.reaped_status = status;
        } else if (r < 0 && errno == ECHILD) {
            /* Already reaped elsewhere: treat as a killed/failed job. */
            g_job.reaped = 1;
            g_job.killed = 1;
            g_job.reaped_status = 0;
        } else {
            return 0;
        }
        g_job.post_exit_drain_deadline =
            mono_now() + (double)FEISHU_POST_EXIT_DRAIN_MS;
    }

    /* Keep draining across polls until every output pipe reaches EOF (or a
       bounded post-exit drain deadline expires) before classifying; a large
       backlog must never lose a real status or misclassify a body tail. */
    job_drain_output();
    if (g_job.body_fd >= 0 || g_job.status_fd >= 0 || g_job.err_fd >= 0) {
        if (mono_now() < g_job.post_exit_drain_deadline) return 0;
        if (g_job.body_fd >= 0) g_job.drain_incomplete = 1;
        if (g_job.status_fd >= 0) g_job.status_overflow = 1;
        if (g_job.err_fd >= 0) {
            /* stderr is diagnostic only; discard remaining unread bytes. */
        }
        job_close_fds();
    }
    job_close_fds();
    job_evaluate(g_job.reaped_status);
    int success = g_job.success;
    job_finish(success);
    return 1;
}

void feishu_cancel_async(void) {
    if (!g_job.active) return;
    pid_t pid = g_job.pid;
    job_close_fds();
    if (pid > 0) job_kill_and_reap_bounded(pid);
    restore_sigpipe();
    g_job.active = 0;
    g_job.pid = 0;
    g_state = FEISHU_ASYNC_IDLE;
    g_last_failure_definite = 0;
}

int feishu_send_alert(const config_t *cfg, const feishu_alert_t *alert,
                      char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    i18n_lang_t lang;
    int vrc = validate_send_config(cfg, &lang, errbuf, errbuf_sz);
    if (vrc != MTRTOOL_OK) return vrc;
    if (!alert) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.payload_buffer");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (g_job.active) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.busy");
        return MTRTOOL_ERR_BUSY;
    }
    char payload[FEISHU_PAYLOAD_MAX];
    int prc = feishu_build_payload(alert, cfg, payload, sizeof(payload));
    if (prc != MTRTOOL_OK) {
        set_err_lang(lang, errbuf, errbuf_sz,
                     prc == MTRTOOL_ERR_BUFFER ? "feishu.err.payload_buffer"
                                               : "feishu.err.sign");
        return prc;
    }
    return job_start(cfg, lang, payload, strlen(payload), errbuf, errbuf_sz);
}

static void wait_until_job_completes(double hard_timeout_s) {
    double hard = mono_now() + hard_timeout_s;
    while (g_job.active) {
        if (feishu_poll_async()) return;
        if (mono_now() >= hard) {
            if (!g_job.killed && g_job.pid > 0) {
                (void)kill(g_job.pid, SIGKILL);
                g_job.killed = 1;
            }
            for (int i = 0; i < 200 && g_job.active; i++) {
                if (feishu_poll_async()) return;
                struct timespec ts = {0, 5 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
            if (g_job.active) feishu_cancel_async();
            return;
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

int feishu_send_test(const config_t *cfg, char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    i18n_lang_t lang;
    int vrc = validate_send_config(cfg, &lang, errbuf, errbuf_sz);
    if (vrc != MTRTOOL_OK) return vrc;
    char payload[FEISHU_PAYLOAD_MAX];
    int prc = feishu_build_test_payload(cfg, payload, sizeof(payload));
    if (prc != MTRTOOL_OK) {
        set_err_lang(lang, errbuf, errbuf_sz,
                     prc == MTRTOOL_ERR_BUFFER ? "feishu.err.payload_buffer"
                                               : "feishu.err.sign");
        return prc;
    }
    int src = job_start(cfg, lang, payload, strlen(payload), errbuf, errbuf_sz);
    if (src != MTRTOOL_OK) return src;
    wait_until_job_completes((double)cfg->feishu_timeout_seconds + 3.0);
    if (g_state == FEISHU_ASYNC_SUCCESS) {
        char host[128];
        get_hostname_buf(host, sizeof(host));
        char msg[512];
        i18n_format_for(lang, msg, sizeof(msg), "feishu.test.success", host);
        fputs(msg, stdout);
        fflush(stdout);
        return MTRTOOL_OK;
    }
    if (errbuf && errbuf_sz > 0) {
        if (g_job.message[0] != '\0') {
            copy_str_n(errbuf, errbuf_sz, g_job.message);
        } else {
            i18n_format_for(lang, errbuf, errbuf_sz, "feishu.err.timeout",
                            cfg->feishu_timeout_seconds);
        }
    }
    return MTRTOOL_ERR_IO;
}

int feishu_send_text_async(const config_t *cfg, const char *text,
                           char *errbuf, size_t errbuf_sz) {
    if (errbuf && errbuf_sz > 0) errbuf[0] = '\0';
    /* Any early validation/launch failure happens before a request bytes are
       sent; job_evaluate overwrites this with the response-based outcome. */
    g_last_failure_definite = 1;
    i18n_lang_t lang;
    int vrc = validate_send_config(cfg, &lang, errbuf, errbuf_sz);
    if (vrc != MTRTOOL_OK) return vrc;
    if (!text) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.payload_buffer");
        return MTRTOOL_ERR_INVALID_ARG;
    }
    if (g_job.active) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.busy");
        return MTRTOOL_ERR_BUSY;
    }
    char *payload = malloc(FEISHU_PAYLOAD_MAX);
    if (!payload) {
        set_err_lang(lang, errbuf, errbuf_sz, "feishu.err.payload_buffer");
        return MTRTOOL_ERR_NOMEM;
    }
    int prc = feishu_build_text_payload(cfg, text, payload, FEISHU_PAYLOAD_MAX);
    if (prc != MTRTOOL_OK) {
        free(payload);
        set_err_lang(lang, errbuf, errbuf_sz,
                     prc == MTRTOOL_ERR_BUFFER ? "feishu.err.payload_buffer"
                                               : "feishu.err.sign");
        return prc;
    }
    int src = job_start(cfg, lang, payload, strlen(payload), errbuf, errbuf_sz);
    free(payload);
    return src;
}

int feishu_send_text(const config_t *cfg, const char *text, char *errbuf,
                     size_t errbuf_sz) {
    i18n_lang_t lang = cfg_lang(cfg);
    int src = feishu_send_text_async(cfg, text, errbuf, errbuf_sz);
    if (src != MTRTOOL_OK) return src;
    wait_until_job_completes((double)cfg->feishu_timeout_seconds + 3.0);
    if (g_state == FEISHU_ASYNC_SUCCESS) return MTRTOOL_OK;
    if (errbuf && errbuf_sz > 0) {
        if (g_job.message[0] != '\0') {
            copy_str_n(errbuf, errbuf_sz, g_job.message);
        } else {
            i18n_format_for(lang, errbuf, errbuf_sz, "feishu.err.timeout",
                            cfg->feishu_timeout_seconds);
        }
    }
    return MTRTOOL_ERR_IO;
}
