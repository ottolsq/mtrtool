#include "collectors.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "util.h"
#include "collectors_internal.h"

/* ---------------- services (cgroup v2) ---------------- */

static int ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suf_len = strlen(suffix);
    if (slen < suf_len) return 0;
    return strcmp(s + slen - suf_len, suffix) == 0;
}

/* Returns 1 when basename is a displayable service/scope cgroup. */
static int classify_service(const char *base, char *display, size_t display_sz) {
    if (!base || base[0] == '\0') return 0;
    if (ends_with(base, ".slice")) return 0;
    if (ends_with(base, ".service")) {
        collectors_copy_str(display, display_sz, base);
        return 1;
    }
    if (collectors_has_prefix(base, "docker-") && ends_with(base, ".scope")) {
        const char *id = base + strlen("docker-");
        char short_id[13];
        size_t n = strlen(id) - strlen(".scope");
        if (n > 12) n = 12;
        if (n == 0) return 0;
        memcpy(short_id, id, n);
        short_id[n] = '\0';
        snprintf(display, display_sz, "docker:%s", short_id);
        return 1;
    }
    if (ends_with(base, ".scope")) {
        if (strcmp(base, "init.scope") == 0) return 0;
        collectors_copy_str(display, display_sz, base);
        return 1;
    }
    return 0;
}

static int read_fd_all(int fd, char *buf, size_t bufsz) {
    if (fd < 0 || !buf || bufsz == 0) return -1;
    size_t total = 0;
    while (total + 1 < bufsz) {
        ssize_t r = read(fd, buf + total, bufsz - 1 - total);
        if (r > 0) {
            total += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    buf[total] = '\0';
    return (int)total;
}

static int read_at_file(int dirfd, const char *name, char *buf, size_t bufsz) {
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = read_fd_all(fd, buf, bufsz);
    close(fd);
    /* A buffer-filling read is treated as a possible truncation and rejected
     * rather than parsing a partial value prefix. */
    if (rc == (int)(bufsz - 1)) return -1;
    return rc;
}

/*
 * cgroup v2 leader PID: read cgroup.procs (bounded first 64 KiB) and take the
 * smallest valid positive PID found. This is approximate semantics: for a
 * cgroup whose cgroup.procs file exceeds the 64 KiB bound, only complete PID
 * lines in that bounded prefix participate (an incomplete trailing line is
 * ignored), so the result is the smallest PID within the prefix, not
 * guaranteed global minimum. Missing/unreadable/malformed files yield 0
 * (rendered as "--"). The service itself is still kept when pids.current>0;
 * PID availability never changes identity or top-K selection.
 */
static unsigned int read_cgroup_leader_pid(int dirfd) {
    char buf[COLLECTORS_CGROUP_PID_BUF];
    int fd = openat(dirfd, "cgroup.procs", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int n = read_fd_all(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) return 0;
    size_t len = (size_t)n;
    int truncated = (len + 1 >= sizeof(buf)) && buf[len - 1] != '\n';
    unsigned int best = 0;
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && buf[i] != '\n') i++;
        size_t end = i;
        int complete = 1;
        if (i < len) {
            i++;
        } else if (truncated) {
            complete = 0;
        }
        if (!complete) break;
        while (start < end &&
               (buf[start] == ' ' || buf[start] == '\t' || buf[start] == '\r')) {
            start++;
        }
        while (end > start &&
               (buf[end - 1] == ' ' || buf[end - 1] == '\t' ||
                buf[end - 1] == '\r')) {
            end--;
        }
        if (end == start || end - start >= 20) continue;
        char tok[24];
        memcpy(tok, buf + start, end - start);
        tok[end - start] = '\0';
        int all_digits = 1;
        for (size_t k = 0; k < end - start; k++) {
            if (!isdigit((unsigned char)tok[k])) {
                all_digits = 0;
                break;
            }
        }
        if (!all_digits) continue;
        char *ep = NULL;
        errno = 0;
        unsigned long v = strtoul(tok, &ep, 10);
        if (errno != 0 || ep == tok || *ep != '\0' || v == 0 ||
            v > (unsigned long)INT_MAX) {
            continue;
        }
        if (best == 0 || v < best) best = (unsigned int)v;
    }
    return best;
}

/* Parse one non-empty io.stat line; returns 0 entry, 1 blank, -2 malformed. */
static int parse_io_stat_line(const char *line, int *have_r, double *sum_r,
                              int *have_w, double *sum_w) {
    const char *p = line;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (*p == '\0') return 1;
    char devtok[128];
    size_t dl = 0;
    int overflow = 0;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r') {
        if (dl + 1 < sizeof(devtok)) devtok[dl++] = *p;
        else overflow = 1;
        p++;
    }
    devtok[dl] = '\0';
    if (overflow || dl == 0) return -2;
    const char *colon = strchr(devtok, ':');
    if (!colon || colon == devtok || colon[1] == '\0' ||
        strchr(colon + 1, ':') != NULL) {
        return -2;
    }
    for (const char *q = devtok; *q; q++) {
        if (*q != ':' && !isdigit((unsigned char)*q)) return -2;
    }
    int fields_found = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p == '\0') break;
        char key[64];
        size_t kl = 0;
        int koverflow = 0;
        while (*p != '\0' && *p != '=' && *p != ' ' && *p != '\t' &&
               *p != '\r') {
            if (kl + 1 < sizeof(key)) key[kl++] = *p;
            else koverflow = 1;
            p++;
        }
        key[kl] = '\0';
        if (koverflow || kl == 0 || *p != '=') return -2;
        p++;
        unsigned long long v = 0;
        const char *end = NULL;
        if (collectors_parse_u64_token(p, &end, &v) != 0) return -2;
        if (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\r') {
            return -2;
        }
        p = end;
        fields_found++;
        if (strcmp(key, "rbytes") == 0) {
            *sum_r += (double)v;
            *have_r = 1;
        } else if (strcmp(key, "wbytes") == 0) {
            *sum_w += (double)v;
            *have_w = 1;
        }
    }
    return fields_found == 0 ? -2 : 0;
}

/*
 * Stream the complete io.stat file line by line (getline) and sum every
 * record: never returns a truncated prefix as a complete cumulative value.
 * Missing/unreadable/malformed files return negative (caller treats values as
 * unavailable and resets the baseline); a readable empty file is valid zero
 * traffic.
 */
static int io_stat_line_reserve(collectors_ctx_t *ctx, size_t need) {
    if (!ctx) return -1;
    if (ctx->io_stat_line && ctx->io_stat_line_cap >= need) return 0;
    size_t cap = ctx->io_stat_line_cap ? ctx->io_stat_line_cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) return -1;
        cap *= 2;
    }
    char *nbuf = (char *)realloc(ctx->io_stat_line, cap);
    if (!nbuf) return -1;
    ctx->io_stat_line = nbuf;
    ctx->io_stat_line_cap = cap;
    return 0;
}

/* Parse one accumulated physical line (newline already stripped). Returns 0
 * ok, 1 blank, -2 malformed. */
static int io_stat_process_line(collectors_ctx_t *ctx, size_t *line_len,
                                int *have_r, double *sum_r, int *have_w,
                                double *sum_w, int *non_empty) {
    while (*line_len > 0 && ctx->io_stat_line[*line_len - 1] == '\r') {
        (*line_len)--;
    }
    ctx->io_stat_line[*line_len] = '\0';
    int rc = parse_io_stat_line(ctx->io_stat_line, have_r, sum_r, have_w,
                                sum_w);
    if (rc < 0) return -2;
    if (rc == 0) *non_empty = 1;
    return 0;
}

static int read_io_stat_at(collectors_ctx_t *ctx, int dirfd, int *have_r,
                           double *sum_r, int *have_w, double *sum_w) {
    *have_r = 0;
    *have_w = 0;
    *sum_r = 0.0;
    *sum_w = 0.0;
    int fd = openat(dirfd, "io.stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int non_empty = 0;
    int status = 0;
    size_t line_len = 0;
    char chunk[4096];
    /* Stream the whole file line by line using a reusable line buffer; reject
       overlong lines and embedded NUL as a whole (never parse a prefix). */
    for (;;) {
        ssize_t r = read(fd, chunk, sizeof(chunk));
        if (r > 0) {
            for (ssize_t i = 0; i < r; i++) {
                char c = chunk[i];
                if (c == '\n') {
                    if (line_len >= COLLECTORS_IO_STAT_LINE_MAX) {
                        status = -2;
                        break;
                    }
                    if (io_stat_process_line(ctx, &line_len, have_r, sum_r,
                                             have_w, sum_w,
                                             &non_empty) != 0) {
                        status = -2;
                        break;
                    }
                    line_len = 0;
                    continue;
                }
                if (c == '\0' ||
                    line_len + 1 > COLLECTORS_IO_STAT_LINE_MAX) {
                    status = -2;
                    break;
                }
                if (io_stat_line_reserve(ctx, line_len + 2) != 0) {
                    status = -1;
                    break;
                }
                ctx->io_stat_line[line_len++] = c;
            }
            if (status != 0) break;
            continue;
        }
        if (r == 0) {
            if (line_len > 0) {
                if (io_stat_process_line(ctx, &line_len, have_r, sum_r,
                                         have_w, sum_w,
                                         &non_empty) != 0) {
                    status = -2;
                }
            }
            break;
        }
        if (errno == EINTR) continue;
        status = -1;
        break;
    }
    close(fd);
    if (status != 0) {
        *have_r = 0;
        *have_w = 0;
        *sum_r = 0.0;
        *sum_w = 0.0;
        return status;
    }
    if (!non_empty) {
        *have_r = 1;
        *have_w = 1;
        *sum_r = 0.0;
        *sum_w = 0.0;
    }
    return 0;
}

static int parse_cpu_stat_content(char *buf, double *usage_usec) {
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        unsigned long long v = 0;
        if (collectors_parse_u64_field(line, "usage_usec", &v) == 0) {
            *usage_usec = (double)v;
            return 0;
        }
    }
    return -1;
}

static double delta_rate_metric(int *has_last, double *last_time, double *last_val,
                                int have_val, double value, double now,
                                double scale) {
    if (!have_val) {
        *has_last = 0;
        return NAN;
    }
    double rate = NAN;
    if (*has_last) {
        double dt = now - *last_time;
        double dv = value - *last_val;
        if (dt > 0.0 && dv >= 0.0) {
            rate = dv / dt * scale;
        }
    }
    *last_time = now;
    *last_val = value;
    *has_last = 1;
    return rate;
}

static void reset_service_baselines(service_state_t *ss) {
    ss->has_cpu = 0;
    ss->cpu_last_time = 0.0;
    ss->cpu_last_value = 0.0;
    ss->has_r = 0;
    ss->r_last_time = 0.0;
    ss->r_last_value = 0.0;
    ss->has_w = 0;
    ss->w_last_time = 0.0;
    ss->w_last_value = 0.0;
}

static int ensure_service_state_capacity(collectors_ctx_t *ctx,
                                         size_t min_count) {
    if (min_count <= ctx->service_cap) return 0;
    size_t new_cap = ctx->service_cap ? ctx->service_cap
                                      : COLLECTORS_INITIAL_SERVICE_STATES;
    while (new_cap < min_count) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = min_count;
            break;
        }
        new_cap *= 2;
    }
    service_state_t *ns =
        (service_state_t *)realloc(ctx->services, new_cap * sizeof(*ns));
    if (!ns) return -1;
    memset(ns + ctx->service_cap, 0,
           (new_cap - ctx->service_cap) * sizeof(*ns));
    ctx->services = ns;
    ctx->service_cap = new_cap;
    return 0;
}

static int alloc_service_state_slot(collectors_ctx_t *ctx) {
    if (ctx->service_free_head >= 0) {
        int slot = ctx->service_free_head;
        ctx->service_free_head = ctx->services[slot].free_next;
        free(ctx->services[slot].path);
        memset(&ctx->services[slot], 0, sizeof(ctx->services[slot]));
        ctx->services[slot].free_next = -1;
        return slot;
    }
    if (ensure_service_state_capacity(ctx, ctx->service_count + 1) != 0) {
        return -1;
    }
    int slot = (int)ctx->service_count++;
    memset(&ctx->services[slot], 0, sizeof(ctx->services[slot]));
    ctx->services[slot].free_next = -1;
    return slot;
}

static char *scan_path_reserve(collectors_ctx_t *ctx, int depth,
                               size_t need) {
    if (!ctx || depth < 0 ||
        depth >= (int)(sizeof(ctx->scan_path_buf) /
                       sizeof(ctx->scan_path_buf[0]))) {
        return NULL;
    }
    if (ctx->scan_path_buf[depth] && ctx->scan_path_cap[depth] >= need) {
        return ctx->scan_path_buf[depth];
    }
    size_t cap = ctx->scan_path_cap[depth] ? ctx->scan_path_cap[depth] : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) return NULL;
        cap *= 2;
    }
    char *nbuf = (char *)realloc(ctx->scan_path_buf[depth], cap);
    if (!nbuf) return NULL;
    ctx->scan_path_buf[depth] = nbuf;
    ctx->scan_path_cap[depth] = cap;
    return nbuf;
}

static size_t service_index_mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return (size_t)h;
}

static int service_index_rebuild(collectors_ctx_t *ctx) {
    size_t need = ctx->service_count ? ctx->service_count * 2 + 1 : 64;
    size_t cap = 64;
    while (cap < need && cap <= SIZE_MAX / 2) cap *= 2;
    service_index_entry_t *tab = NULL;
    int reused = 0;
    if (ctx->service_index && ctx->service_index_cap == cap) {
        tab = ctx->service_index;
        reused = 1;
    } else {
        tab = (service_index_entry_t *)malloc(cap * sizeof(*tab));
        if (!tab) return -1;
    }
    for (size_t i = 0; i < cap; i++) {
        tab[i].path_hash = 0;
        tab[i].slot = -1;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < ctx->service_count; i++) {
        if (!ctx->services[i].has_identity) continue;
        uint64_t h = ctx->services[i].path_hash;
        size_t pos = service_index_mix(h) & mask;
        while (tab[pos].slot >= 0) pos = (pos + 1) & mask;
        tab[pos].path_hash = h;
        tab[pos].slot = (int)i;
    }
    if (!reused) {
        free(ctx->service_index);
        ctx->service_index = tab;
        ctx->service_index_cap = cap;
    }
    return 0;
}

static int service_index_insert(collectors_ctx_t *ctx, uint64_t h, int slot) {
    if (!ctx->service_index ||
        (ctx->service_count + 1) * 2 > ctx->service_index_cap) {
        /* Rebuild includes the new state entry once has_identity is set. */
        return service_index_rebuild(ctx);
    }
    size_t mask = ctx->service_index_cap - 1;
    size_t pos = service_index_mix(h) & mask;
    while (ctx->service_index[pos].slot >= 0) {
        if (ctx->service_index[pos].path_hash == h &&
            ctx->service_index[pos].slot == slot) {
            return 0;
        }
        pos = (pos + 1) & mask;
    }
    ctx->service_index[pos].path_hash = h;
    ctx->service_index[pos].slot = slot;
    return 0;
}

static int service_index_find(const collectors_ctx_t *ctx, uint64_t h) {
    if (!ctx->service_index || ctx->service_index_cap == 0) return -1;
    size_t mask = ctx->service_index_cap - 1;
    size_t pos = service_index_mix(h) & mask;
    for (size_t n = 0; n < ctx->service_index_cap; n++) {
        int slot = ctx->service_index[pos].slot;
        if (slot < 0) return -1;
        if (ctx->service_index[pos].path_hash == h) return slot;
        pos = (pos + 1) & mask;
    }
    return -1;
}

int collectors_ctx_service_path(const collectors_ctx_t *ctx, uint64_t path_hash,
                                char *out, size_t outsz) {
    if (!ctx || !out || outsz == 0) return -1;
    out[0] = '\0';
    int slot = service_index_find(ctx, path_hash);
    if (slot < 0 || (size_t)slot >= ctx->service_count) return -1;
    const service_state_t *ss = &ctx->services[slot];
    if (!ss->has_identity || !ss->path || ss->path[0] == '\0') return -1;
    size_t len = strlen(ss->path);
    if (len + 1 > outsz) {
        out[0] = '\0';
        return -1; /* caller buffer too small; never return a truncated path */
    }
    memcpy(out, ss->path, len + 1);
    return 0;
}

int collectors_ctx_for_each_service(const collectors_ctx_t *ctx,
                                    collectors_service_iter_fn cb, void *user) {
    if (!ctx || !cb) return MTRTOOL_ERR_INVALID_ARG;
    for (size_t i = 0; i < ctx->service_count; i++) {
        const service_state_t *ss = &ctx->services[i];
        if (!ss->has_identity || ss->seen_gen != ctx->service_generation) {
            continue;
        }
        collectors_service_sample_t sample;
        memset(&sample, 0, sizeof(sample));
        collectors_copy_str(sample.svc.name, sizeof(sample.svc.name), ss->display);
        sample.svc.tasks = ss->tasks;
        sample.svc.pid = ss->pid;
        sample.svc.cpu_pct = ss->cpu_pct;
        sample.svc.memory_bytes = ss->memory_bytes;
        sample.svc.input_bps = ss->input_bps;
        sample.svc.output_bps = ss->output_bps;
        sample.svc.path_hash = ss->path_hash;
        sample.svc.dev = (unsigned long long)ss->dev;
        sample.svc.ino = (unsigned long long)ss->ino;
        sample.sample_time = ss->sample_time;
        sample.wall_epoch = ss->sample_wall_epoch;
        int rc = cb(&sample, ss->path ? ss->path : "", user);
        if (rc != 0) return rc;
    }
    return 0;
}

static int service_identity_equal(const metrics_service_t *a,
                                   const metrics_service_t *b) {
    return a->path_hash == b->path_hash && a->dev == b->dev && a->ino == b->ino;
}

static size_t service_identity_hash(const metrics_service_t *svc) {
    uint64_t h = svc->path_hash;
    h ^= svc->dev * 0x9e3779b97f4a7c15ULL;
    h ^= svc->ino * 0xbf58476d1ce4e5b9ULL;
    return (size_t)h;
}

static int ensure_service_top_heaps(collectors_ctx_t *ctx) {
    if (ctx->service_top[0]) return 0;
    for (int m = 0; m < 3; m++) {
        ctx->service_top[m] = (metrics_service_t *)calloc(
            METRICS_SERVICE_TOP_K, sizeof(metrics_service_t));
        if (!ctx->service_top[m]) {
            for (int k = 0; k < m; k++) {
                free(ctx->service_top[k]);
                ctx->service_top[k] = NULL;
            }
            return -1;
        }
        ctx->service_top_count[m] = 0;
    }
    return 0;
}

static void service_topk_offer(collectors_ctx_t *ctx, int mode_idx,
                               metrics_sort_mode_t mode,
                               const metrics_service_t *svc) {
    metrics_service_t *heap = ctx->service_top[mode_idx];
    if (!heap) return;
    size_t *count = &ctx->service_top_count[mode_idx];
    const size_t cap = METRICS_SERVICE_TOP_K;
    if (*count < cap) {
        size_t i = (*count)++;
        heap[i] = *svc;
        while (i > 0) {
            size_t parent = (i - 1) / 2;
            if (!metrics_service_less(&heap[parent], &heap[i], mode)) break;
            metrics_service_t tmp = heap[parent];
            heap[parent] = heap[i];
            heap[i] = tmp;
            i = parent;
        }
        return;
    }
    if (!metrics_service_less(svc, &heap[0], mode)) return;
    heap[0] = *svc;
    size_t i = 0;
    for (;;) {
        size_t left = 2 * i + 1;
        if (left >= cap) break;
        size_t right = left + 1;
        size_t worst = left;
        if (right < cap && !metrics_service_less(&heap[right], &heap[left],
                                                 mode)) {
            worst = right;
        }
        if (!metrics_service_less(&heap[i], &heap[worst], mode)) break;
        metrics_service_t tmp = heap[i];
        heap[i] = heap[worst];
        heap[worst] = tmp;
        i = worst;
    }
}

/*
 * Traverse cgroup v2 relative to an already-open parent directory fd using
 * openat() only (no truncating path joins). The full relative path is folded
 * into a rolling FNV hash so arbitrarily deep service paths keep a stable
 * identity; identity/read races are avoided by fstat()/_openat() on the same
 * child dirfd.
 */
static void scan_cgroup_dir(collectors_ctx_t *ctx, int parent_dirfd, int depth,
                            uint64_t base_hash, const char *parent_path,
                            double now, int64_t wall_epoch) {
    if (depth > COLLECTORS_MAX_CGROUP_DEPTH) {
        close(parent_dirfd);
        return;
    }
    DIR *dir = fdopendir(parent_dirfd);
    if (!dir) {
        close(parent_dirfd);
        return;
    }
    int dfd = dirfd(dir);
    struct dirent *ent;
    size_t parent_len = parent_path ? strlen(parent_path) : 0;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN) continue;
        int cfd = openat(dfd, ent->d_name,
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cfd < 0) continue;
        struct stat cst;
        if (fstat(cfd, &cst) != 0 || !S_ISDIR(cst.st_mode)) {
            close(cfd);
            continue;
        }
        uint64_t h = base_hash;
        if (depth > 0) h = collectors_fnv_byte(h, (unsigned char)'/');
        h = collectors_fnv_str(h, ent->d_name);
        size_t name_len = strlen(ent->d_name);
        size_t child_len = parent_len + (depth > 0 ? 1 : 0) + name_len;
        char *child_path = scan_path_reserve(ctx, depth, child_len + 1);
        if (!child_path) {
            close(cfd);
            continue;
        }
        size_t cpo = 0;
        if (depth > 0 && parent_len > 0) {
            memcpy(child_path, parent_path, parent_len);
            cpo = parent_len;
            child_path[cpo++] = '/';
        }
        memcpy(child_path + cpo, ent->d_name, name_len);
        cpo += name_len;
        child_path[cpo] = '\0';

        char display[128];
        if (classify_service(ent->d_name, display, sizeof(display))) {
            char display_safe[sizeof(display) * 3 + 1];
            util_sanitize_display(display, display_safe,
                                  sizeof(display_safe));
            char pbuf[128];
            unsigned long long pids = 0;
            if (read_at_file(cfd, "pids.current", pbuf, sizeof(pbuf)) >= 0 &&
                collectors_parse_u64_field(pbuf, "", &pids) == 0 && pids > 0) {
                unsigned int leader_pid = read_cgroup_leader_pid(cfd);
                int slot = service_index_find(ctx, h);
                int added = 0;
                if (slot >= 0) {
                    service_state_t *ss = &ctx->services[slot];
                    if (!ss->has_identity || ss->path_hash != h) {
                        slot = -1;
                    } else if (ss->dev != cst.st_dev ||
                               ss->ino != cst.st_ino) {
                        /* Same path recreated (new inode/device): reset baselines. */
                        reset_service_baselines(ss);
                    }
                }
                if (slot < 0) {
                    slot = alloc_service_state_slot(ctx);
                    added = 1;
                }
                if (slot >= 0) {
                    service_state_t *ss = &ctx->services[slot];
                    ss->has_identity = 1;
                    ss->dev = cst.st_dev;
                    ss->ino = cst.st_ino;
                    ss->path_hash = h;
                    if (added) {
                        if (service_index_insert(ctx, h, slot) != 0) {
                            /* OOM fallback: leave index incomplete but keep
                             * functional behavior via rebuild next sample. */
                        }
                    }
                    collectors_copy_str(ss->display, sizeof(ss->display), display_safe);
                    if (!ss->path || strcmp(ss->path, child_path) != 0) {
                        char *copy = strdup(child_path);
                        if (copy) {
                            free(ss->path);
                            ss->path = copy;
                        }
                    }
                    ss->seen_gen = ctx->service_generation;

                    char fbuf[8192];
                    double mem_bytes = NAN;
                    if (read_at_file(cfd, "memory.current", fbuf,
                                     sizeof(fbuf)) >= 0) {
                        unsigned long long mc = 0;
                        if (collectors_parse_u64_field(fbuf, "", &mc) == 0) {
                            mem_bytes = (double)mc;
                        }
                    }

                    double usage = 0.0;
                    int have_cpu = 0;
                    if (read_at_file(cfd, "cpu.stat", fbuf, sizeof(fbuf)) >= 0) {
                        have_cpu = parse_cpu_stat_content(fbuf, &usage) == 0;
                    }
                    double cpu_pct = delta_rate_metric(
                        &ss->has_cpu, &ss->cpu_last_time,
                        &ss->cpu_last_value, have_cpu, usage, now,
                        100.0 / 1e6);

                    int have_r = 0, have_w = 0;
                    double sum_r = 0.0, sum_w = 0.0;
                    if (read_io_stat_at(ctx, cfd, &have_r, &sum_r, &have_w,
                                        &sum_w) != 0) {
                        have_r = 0;
                        have_w = 0;
                        sum_r = 0.0;
                        sum_w = 0.0;
                    }
                    double in_bps = delta_rate_metric(
                        &ss->has_r, &ss->r_last_time, &ss->r_last_value,
                        have_r, sum_r, now, 1.0);
                    double out_bps = delta_rate_metric(
                        &ss->has_w, &ss->w_last_time, &ss->w_last_value,
                        have_w, sum_w, now, 1.0);

                    ss->tasks = (unsigned int)pids;
                    ss->pid = leader_pid;
                    ss->cpu_pct = cpu_pct;
                    ss->memory_bytes = mem_bytes;
                    ss->input_bps = in_bps;
                    ss->output_bps = out_bps;
                    ss->sample_time = now;
                    ss->sample_wall_epoch = wall_epoch;

                    metrics_service_t svc;
                    memset(&svc, 0, sizeof(svc));
                    collectors_copy_str(svc.name, sizeof(svc.name), display_safe);
                    svc.tasks = (unsigned int)pids;
                    svc.pid = leader_pid;
                    svc.cpu_pct = cpu_pct;
                    svc.memory_bytes = mem_bytes;
                    svc.input_bps = in_bps;
                    svc.output_bps = out_bps;
                    svc.path_hash = h;
                    svc.dev = (unsigned long long)cst.st_dev;
                    svc.ino = (unsigned long long)cst.st_ino;
                    service_topk_offer(ctx, 0, METRICS_SORT_CPU, &svc);
                    service_topk_offer(ctx, 1, METRICS_SORT_MEMORY, &svc);
                    service_topk_offer(ctx, 2, METRICS_SORT_IO, &svc);
                }
            }
        }
        scan_cgroup_dir(ctx, cfd, depth + 1, h, child_path, now, wall_epoch);
    }
    closedir(dir);
}

void collectors_cgroup_free_service_tables(collectors_ctx_t *ctx) {
    if (!ctx) return;
    for (size_t i = 0; i < ctx->service_count; i++) {
        free(ctx->services[i].path);
        ctx->services[i].path = NULL;
    }
    free(ctx->services);
    ctx->services = NULL;
    ctx->service_count = 0;
    ctx->service_cap = 0;
    ctx->service_free_head = -1;
    free(ctx->service_index);
    ctx->service_index = NULL;
    ctx->service_index_cap = 0;
    for (int m = 0; m < 3; m++) {
        free(ctx->service_top[m]);
        ctx->service_top[m] = NULL;
        ctx->service_top_count[m] = 0;
    }
    for (size_t i = 0;
         i < sizeof(ctx->scan_path_buf) / sizeof(ctx->scan_path_buf[0]);
         i++) {
        free(ctx->scan_path_buf[i]);
        ctx->scan_path_buf[i] = NULL;
        ctx->scan_path_cap[i] = 0;
    }
    free(ctx->io_stat_line);
    ctx->io_stat_line = NULL;
    ctx->io_stat_line_cap = 0;
}

void collectors_cgroup_sample_services(collectors_ctx_t *ctx, double now,
                            metrics_snapshot_t *snap, int64_t wall_epoch) {
    snap->service_count = 0;
    ctx->service_generation++;
    if (ctx->service_generation == 0) {
        for (size_t i = 0; i < ctx->service_count; i++) {
            ctx->services[i].seen_gen = 0;
        }
        ctx->service_generation = 1;
    }
    (void)ensure_service_top_heaps(ctx);
    for (int m = 0; m < 3; m++) ctx->service_top_count[m] = 0;
    int root_fd = open(ctx->paths.cgroup_root,
                       O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        scan_cgroup_dir(ctx, root_fd, 0, FNV_OFFSET_BASIS, "", now,
                        wall_epoch);
    }
    /* Prune disappeared cgroups and return their state slots to a free list
     * so baseline lookup/allocation stays O(1) amortized. */
    for (size_t i = 0; i < ctx->service_count; i++) {
        if (ctx->services[i].has_identity &&
            ctx->services[i].seen_gen != ctx->service_generation) {
            free(ctx->services[i].path);
            memset(&ctx->services[i], 0, sizeof(ctx->services[i]));
            ctx->services[i].free_next = ctx->service_free_head;
            ctx->service_free_head = (int)i;
        }
    }
    (void)service_index_rebuild(ctx);
    /* Union of top-K by CPU/Memory/IO, deduplicated by cgroup identity
     * (path/device/inode, not display name) and bounded by 3*K. */
    int union_table[4096];
    for (int i = 0; i < 4096; i++) union_table[i] = -1;
    size_t out_n = 0;
    for (int m = 0; m < 3; m++) {
        if (!ctx->service_top[m]) continue;
        for (size_t j = 0; j < ctx->service_top_count[m]; j++) {
            const metrics_service_t *svc = &ctx->service_top[m][j];
            size_t h = service_identity_hash(svc) & 4095u;
            int duplicate = 0;
            while (union_table[h] >= 0) {
                if (service_identity_equal(&snap->services[union_table[h]],
                                           svc)) {
                    duplicate = 1;
                    break;
                }
                h = (h + 1) & 4095u;
            }
            if (duplicate || out_n >= METRICS_MAX_SERVICES) continue;
            union_table[h] = (int)out_n;
            snap->services[out_n++] = *svc;
        }
    }
    metrics_sort_services(snap->services, out_n, METRICS_SORT_CPU);
    snap->service_count = out_n;
}
