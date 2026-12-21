#ifndef MTRTOOL_COMMON_H
#define MTRTOOL_COMMON_H

/*
 * mtrtool common definitions shared across modules.
 *
 * Architecture reference: docs/architecture.md (section 5 module layout).
 */

#define MTRTOOL_VERSION "0.2.0"

/* Shared status codes. Negative values indicate errors. */
typedef enum {
    MTRTOOL_OK = 0,
    MTRTOOL_ERR_INVALID_ARG = -1,
    MTRTOOL_ERR_NOT_IMPLEMENTED = -2,
    MTRTOOL_ERR_IO = -3,
    MTRTOOL_ERR_PARSE = -4,
    MTRTOOL_ERR_NOMEM = -5,
    MTRTOOL_ERR_NO_TTY = -6,
    MTRTOOL_ERR_LOCALE = -7,
    MTRTOOL_ERR_TERM = -8
} mtrtool_status_t;

/* Human-readable English description for diagnostics and stub messages. */
const char *mtrtool_status_str(mtrtool_status_t status);

#endif /* MTRTOOL_COMMON_H */
