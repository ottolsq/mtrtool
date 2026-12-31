#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "util.h"
#include "storage_internal.h"

/* Parse one mounts.tsv line directly without materializing a row array. */
static int parse_mount_line(const char *line, storage_mount_meta_t *m) {
    if (!line || !m) return -1;
    const char *cols[5];
    size_t lens[5];
    const char *p = line;
    for (int i = 0; i < 4; i++) {
        const char *tab = strchr(p, '\t');
        if (!tab) return -1;
        cols[i] = p;
        lens[i] = (size_t)(tab - p);
        p = tab + 1;
    }
    cols[4] = p;
    const char *last_tab = strchr(p, '\t');
    lens[4] = last_tab ? (size_t)(last_tab - p) : strlen(p);
    char hash[STORAGE_HASH_HEX_SIZE];
    if (lens[0] == 0 || lens[0] >= STORAGE_HASH_HEX_SIZE) return -1;
    char raw[STORAGE_HASH_HEX_SIZE];
    memcpy(raw, cols[0], lens[0]);
    raw[lens[0]] = '\0';
    if (storage_normalize_hash_hex(raw, hash) != 0) return -1;
    memset(m, 0, sizeof(*m));
    storage_copy_field(m->hash, sizeof(m->hash), hash);
    storage_tsv_unescape_into(cols[1], lens[1], m->key, sizeof(m->key));
    storage_tsv_unescape_into(cols[2], lens[2], m->mount, sizeof(m->mount));
    storage_tsv_unescape_into(cols[3], lens[3], m->device, sizeof(m->device));
    storage_tsv_unescape_into(cols[4], lens[4], m->fstype, sizeof(m->fstype));
    return 0;
}

static int mount_entries_push(storage_mount_meta_t **entries, size_t *n,
                              size_t *cap, const storage_mount_meta_t *m) {
    if (*n >= *cap) {
        size_t ncap = *cap ? *cap * 2 : 16;
        storage_mount_meta_t *ne = (storage_mount_meta_t *)realloc(
            *entries, ncap * sizeof(*ne));
        if (!ne) return -1;
        *entries = ne;
        *cap = ncap;
    }
    (*entries)[(*n)++] = *m;
    return 0;
}

/* Parse one services.tsv line directly without materializing a row array. */
static int parse_service_line(const char *line, storage_service_meta_t *s) {
    if (!line || !s) return -1;
    const char *tab1 = strchr(line, '\t');
    if (!tab1) return -1;
    const char *tab2 = strchr(tab1 + 1, '\t');
    if (!tab2) return -1;
    size_t hlen = (size_t)(tab1 - line);
    if (hlen == 0 || hlen >= STORAGE_HASH_HEX_SIZE) return -1;
    char raw[STORAGE_HASH_HEX_SIZE];
    memcpy(raw, line, hlen);
    raw[hlen] = '\0';
    char hash[STORAGE_HASH_HEX_SIZE];
    if (storage_normalize_hash_hex(raw, hash) != 0) return -1;
    const char *p2 = tab1 + 1;
    size_t p2len = (size_t)(tab2 - p2);
    const char *p3 = tab2 + 1;
    const char *tab3 = strchr(p3, '\t');
    size_t p3len = tab3 ? (size_t)(tab3 - p3) : strlen(p3);
    memset(s, 0, sizeof(*s));
    storage_copy_field(s->hash, sizeof(s->hash), hash);
    storage_tsv_unescape_into(p2, p2len, s->path, sizeof(s->path));
    storage_tsv_unescape_into(p3, p3len, s->name, sizeof(s->name));
    return 0;
}

static int rewrite_mounts_file_at(int dirfd, const char *name,
                                  const storage_mount_meta_t *entries,
                                  size_t count) {
    storage_dbuf_t b;
    storage_dbuf_init(&b);
    for (size_t i = 0; i < count; i++) {
        storage_tsv_escape_into(&b, entries[i].hash);
        storage_dbuf_putc(&b, '\t');
        storage_tsv_escape_into(&b, entries[i].key);
        storage_dbuf_putc(&b, '\t');
        storage_tsv_escape_into(&b, entries[i].mount);
        storage_dbuf_putc(&b, '\t');
        storage_tsv_escape_into(&b, entries[i].device);
        storage_dbuf_putc(&b, '\t');
        storage_tsv_escape_into(&b, entries[i].fstype);
        storage_dbuf_putc(&b, '\n');
    }
    int rc = STORAGE_OK;
    if (b.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else {
        rc = storage_write_atomic_text_at(dirfd, name, b.buf ? b.buf : "", b.len);
    }
    storage_dbuf_free(&b);
    return rc;
}

int storage_meta_upsert_mounts(const char *storage_dir,
                               const storage_mount_meta_t *items, size_t count) {
    if (!storage_dir || (count > 0 && !items)) return STORAGE_ERR_INVALID;
    int meta_fd = storage_open_subdir_checked(storage_dir, "meta", 1);
    if (meta_fd < 0) return STORAGE_ERR_IO;
    int rc = STORAGE_OK;
    storage_mount_meta_t *entries = NULL;
    size_t n = 0, cap = 0;
    int fd = storage_open_regular_at(meta_fd, "mounts.tsv", O_RDONLY);
    if (fd < 0) {
        rc = errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    } else {
        FILE *fp = fdopen(fd, "rb");
        if (!fp) {
            close(fd);
            rc = STORAGE_ERR_IO;
        } else {
            char line[STORAGE_LINE_MAX + 1];
            for (;;) {
                size_t nread = 0;
                int rr = util_read_line_clean(fp, line, sizeof(line),
                                              STORAGE_LINE_MAX, &nread);
                if (rr <= 0) break;
                if (rr == 2) continue;
                storage_mount_meta_t m;
                if (parse_mount_line(line, &m) != 0) continue;
                int found = -1;
                for (size_t j = 0; j < n; j++) {
                    if (strcmp(entries[j].hash, m.hash) == 0) {
                        found = (int)j;
                        break;
                    }
                }
                if (found >= 0) {
                    entries[found] = m;
                } else if (mount_entries_push(&entries, &n, &cap, &m) != 0) {
                    rc = STORAGE_ERR_NOMEM;
                    break;
                }
            }
            if (rc == STORAGE_OK && ferror(fp)) rc = STORAGE_ERR_IO;
            fclose(fp);
        }
    }
    if (rc != STORAGE_OK) {
        free(entries);
        close(meta_fd);
        return rc;
    }
    int changed = 0;
    for (size_t i = 0; i < count; i++) {
        if (!storage_is_hash_hex(items[i].hash)) {
            rc = STORAGE_ERR_INVALID;
            break;
        }
        storage_mount_meta_t normalized = items[i];
        for (int k = 0; k < 16; k++) {
            normalized.hash[k] =
                (char)tolower((unsigned char)normalized.hash[k]);
        }
        normalized.hash[16] = '\0';
        int found = -1;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(entries[j].hash, normalized.hash) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            if (memcmp(&entries[found], &normalized, sizeof(normalized)) != 0) {
                entries[found] = normalized;
                changed = 1;
            }
        } else {
            if (mount_entries_push(&entries, &n, &cap, &normalized) != 0) {
                rc = STORAGE_ERR_NOMEM;
                break;
            }
            changed = 1;
        }
    }
    if (rc == STORAGE_OK && changed) {
        rc = rewrite_mounts_file_at(meta_fd, "mounts.tsv", entries, n);
    }
    free(entries);
    close(meta_fd);
    return rc;
}

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    size_t item_idx;
    size_t order;
    int emitted;
    int used;
} svc_upsert_slot_t;

typedef struct {
    svc_upsert_slot_t *slots;
    size_t cap;
    size_t count;
    size_t *order;
    size_t order_count;
} svc_upsert_map_t;

typedef void (*svc_item_getter_t)(const void *items, size_t idx,
                                  storage_service_meta_view_t *out);

static void svc_get_meta_item(const void *items, size_t idx,
                              storage_service_meta_view_t *out) {
    const storage_service_meta_t *arr =
        (const storage_service_meta_t *)items;
    out->hash = arr[idx].hash;
    out->path = arr[idx].path;
    out->name = arr[idx].name;
}

static void svc_get_view_item(const void *items, size_t idx,
                              storage_service_meta_view_t *out) {
    const storage_service_meta_view_t *arr =
        (const storage_service_meta_view_t *)items;
    *out = arr[idx];
}

static void normalize_service_view(const storage_service_meta_view_t *in,
                                   storage_service_meta_t *out) {
    memset(out, 0, sizeof(*out));
    const char *hash = in->hash ? in->hash : "";
    for (int k = 0; k < 16; k++) {
        unsigned char c = (unsigned char)hash[k];
        out->hash[k] = c ? (char)tolower(c) : '\0';
    }
    out->hash[16] = '\0';
    storage_copy_field(out->path, sizeof(out->path), in->path);
    storage_copy_field(out->name, sizeof(out->name), in->name);
}

static svc_upsert_slot_t *svc_upsert_find(svc_upsert_map_t *map,
                                          const char *norm_hash) {
    size_t slot = storage_hash_fnv1a64(norm_hash) & (map->cap - 1);
    for (;;) {
        svc_upsert_slot_t *e = &map->slots[slot];
        if (!e->used) return NULL;
        if (strcmp(e->hash, norm_hash) == 0) return e;
        slot = (slot + 1) & (map->cap - 1);
    }
}

static int svc_upsert_build_map(svc_upsert_map_t *map,
                                const void *items, svc_item_getter_t get,
                                size_t count) {
    size_t cap = 16;
    while (cap < (count + 1) * 2) cap *= 2;
    map->slots = calloc(cap, sizeof(*map->slots));
    map->order = calloc(count ? count : 1, sizeof(*map->order));
    if (!map->slots || !map->order) {
        free(map->slots);
        free(map->order);
        memset(map, 0, sizeof(*map));
        return -1;
    }
    map->cap = cap;
    for (size_t i = 0; i < count; i++) {
        char norm[STORAGE_HASH_HEX_SIZE];
        storage_service_meta_view_t item;
        get(items, i, &item);
        if (!item.hash || !storage_is_hash_hex(item.hash)) {
            free(map->slots);
            free(map->order);
            memset(map, 0, sizeof(*map));
            return STORAGE_ERR_INVALID;
        }
        for (int k = 0; k < 16; k++) {
            norm[k] = (char)tolower((unsigned char)item.hash[k]);
        }
        norm[16] = '\0';
        size_t slot = storage_hash_fnv1a64(norm) & (cap - 1);
        for (;;) {
            svc_upsert_slot_t *e = &map->slots[slot];
            if (!e->used) {
                e->used = 1;
                memcpy(e->hash, norm, STORAGE_HASH_HEX_SIZE);
                e->item_idx = i;
                e->order = map->order_count;
                e->emitted = 0;
                map->order[map->order_count++] = slot;
                map->count++;
                break;
            }
            if (strcmp(e->hash, norm) == 0) {
                e->item_idx = i;
                break;
            }
            slot = (slot + 1) & (cap - 1);
        }
    }
    return STORAGE_OK;
}

static void svc_upsert_free_map(svc_upsert_map_t *map) {
    free(map->slots);
    free(map->order);
    memset(map, 0, sizeof(*map));
}

static int write_service_line_fd(int fd, const storage_service_meta_t *s) {
    storage_dbuf_t line;
    storage_dbuf_init(&line);
    storage_tsv_escape_into(&line, s->hash);
    storage_dbuf_putc(&line, '\t');
    storage_tsv_escape_into(&line, s->path);
    storage_dbuf_putc(&line, '\t');
    storage_tsv_escape_into(&line, s->name);
    storage_dbuf_putc(&line, '\n');
    int rc = STORAGE_OK;
    if (line.oom) {
        rc = STORAGE_ERR_NOMEM;
    } else if (storage_write_all_fd(fd, (const uint8_t *)line.buf, line.len) != 0) {
        rc = STORAGE_ERR_IO;
    }
    storage_dbuf_free(&line);
    return rc;
}

/* Stream services.tsv in two passes (scan for change, then rewrite through an
 * atomic temp file) using a hash index for input items and one parsed row at
 * a time; never materializes a 4 KiB path struct per retained row. Inputs
 * are read through a getter so callers can supply either full meta structs or
 * compact views. */
static int upsert_services_source(const char *storage_dir, const void *items,
                                  svc_item_getter_t get, size_t count) {
    if (!storage_dir || (count > 0 && !items)) return STORAGE_ERR_INVALID;
    int meta_fd = storage_open_subdir_checked(storage_dir, "meta", 1);
    if (meta_fd < 0) return STORAGE_ERR_IO;
    svc_upsert_map_t map;
    memset(&map, 0, sizeof(map));
    int rc = svc_upsert_build_map(&map, items, get, count);
    if (rc != STORAGE_OK) {
        close(meta_fd);
        return rc;
    }
    /* Pass 1: determine whether any input row is new or changed. */
    int changed = 0;
    int fd = storage_open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    if (fd < 0 && errno != ENOENT) {
        svc_upsert_free_map(&map);
        close(meta_fd);
        return STORAGE_ERR_IO;
    }
    if (fd >= 0) {
        FILE *fp = fdopen(fd, "rb");
        if (!fp) {
            close(fd);
            svc_upsert_free_map(&map);
            close(meta_fd);
            return STORAGE_ERR_IO;
        }
        char line[STORAGE_LINE_MAX + 1];
        for (;;) {
            size_t nread = 0;
            int rr = util_read_line_clean(fp, line, sizeof(line),
                                          STORAGE_LINE_MAX, &nread);
            if (rr <= 0) break;
            if (rr == 2) continue;
            storage_service_meta_t s;
            if (parse_service_line(line, &s) != 0) continue;
            svc_upsert_slot_t *e = svc_upsert_find(&map, s.hash);
            if (!e) continue;
            storage_service_meta_view_t item;
            get(items, e->item_idx, &item);
            storage_service_meta_t inorm;
            normalize_service_view(&item, &inorm);
            if (strcmp(inorm.hash, s.hash) != 0 ||
                strcmp(inorm.path, s.path) != 0 ||
                strcmp(inorm.name, s.name) != 0) {
                changed = 1;
            }
            e->emitted = 1;
        }
        if (ferror(fp)) {
            fclose(fp);
            svc_upsert_free_map(&map);
            close(meta_fd);
            return STORAGE_ERR_IO;
        }
        fclose(fp);
    }
    for (size_t i = 0; i < map.order_count; i++) {
        svc_upsert_slot_t *e = &map.slots[map.order[i]];
        if (!e->emitted) changed = 1;
        e->emitted = 0;
    }
    if (!changed) {
        svc_upsert_free_map(&map);
        close(meta_fd);
        return STORAGE_OK;
    }
    /* Pass 2: stream unique existing rows (updated in place if provided),
       then append unseen input items in first-occurrence order. */
    char tmp[256];
    int tfd = storage_atomic_temp_create_at(meta_fd, "services.tsv", tmp);
    if (tfd < 0) {
        svc_upsert_free_map(&map);
        close(meta_fd);
        return STORAGE_ERR_IO;
    }
    storage_cleanup_hash_set_t seen;
    memset(&seen, 0, sizeof(seen));
    rc = STORAGE_OK;
    fd = storage_open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    if (fd < 0 && errno != ENOENT) {
        rc = STORAGE_ERR_IO;
    } else if (fd >= 0) {
        FILE *fp = fdopen(fd, "rb");
        if (!fp) {
            close(fd);
            rc = STORAGE_ERR_IO;
        } else {
            char line[STORAGE_LINE_MAX + 1];
            while (rc == STORAGE_OK) {
                size_t nread = 0;
                int rr = util_read_line_clean(fp, line, sizeof(line),
                                              STORAGE_LINE_MAX, &nread);
                if (rr <= 0) break;
                if (rr == 2) continue;
                storage_service_meta_t s;
                if (parse_service_line(line, &s) != 0) continue;
                svc_upsert_slot_t *e = svc_upsert_find(&map, s.hash);
                if (e) {
                    if (e->emitted) continue;
                    storage_service_meta_view_t item;
                    get(items, e->item_idx, &item);
                    storage_service_meta_t inorm;
                    normalize_service_view(&item, &inorm);
                    rc = write_service_line_fd(tfd, &inorm);
                    e->emitted = 1;
                } else {
                    if (storage_cleanup_set_contains(&seen, s.hash)) continue;
                    if (storage_cleanup_set_add(&seen, s.hash) != 0) {
                        rc = STORAGE_ERR_NOMEM;
                        break;
                    }
                    rc = write_service_line_fd(tfd, &s);
                }
            }
            if (rc == STORAGE_OK && ferror(fp)) rc = STORAGE_ERR_IO;
            fclose(fp);
        }
    }
    for (size_t i = 0; rc == STORAGE_OK && i < map.order_count; i++) {
        svc_upsert_slot_t *e = &map.slots[map.order[i]];
        if (e->emitted) continue;
        storage_service_meta_view_t item;
        get(items, e->item_idx, &item);
        storage_service_meta_t inorm;
        normalize_service_view(&item, &inorm);
        rc = write_service_line_fd(tfd, &inorm);
    }
    storage_cleanup_set_free(&seen);
    if (rc == STORAGE_OK && fsync(tfd) != 0) rc = STORAGE_ERR_IO;
    if (close(tfd) != 0 && rc == STORAGE_OK) rc = STORAGE_ERR_IO;
    if (rc == STORAGE_OK &&
        renameat(meta_fd, tmp, meta_fd, "services.tsv") != 0) {
        rc = STORAGE_ERR_IO;
    }
    if (rc != STORAGE_OK) {
        (void)unlinkat(meta_fd, tmp, 0);
    } else {
        int frc = fsync(meta_fd);
        int saved = errno;
        if (frc != 0 && saved != EINVAL && saved != EROFS && saved != EBADF) {
            rc = STORAGE_ERR_IO;
        }
    }
    svc_upsert_free_map(&map);
    close(meta_fd);
    return rc;
}

int storage_meta_upsert_services(const char *storage_dir,
                                 const storage_service_meta_t *items,
                                 size_t count) {
    return upsert_services_source(storage_dir, items, svc_get_meta_item,
                                  count);
}

int storage_meta_upsert_services_view(const char *storage_dir,
                                      const storage_service_meta_view_t *items,
                                      size_t count) {
    return upsert_services_source(storage_dir, items, svc_get_view_item,
                                  count);
}

static int meta_lookup_mount_root(int rootfd, const char *hash,
                                  storage_mount_meta_t *out) {
    if (rootfd < 0 || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    if (storage_normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    int meta_fd = open_storage_subdir_at(rootfd, "meta");
    if (meta_fd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int fd = storage_open_regular_at(meta_fd, "mounts.tsv", O_RDONLY);
    int saved = errno;
    close(meta_fd);
    if (fd < 0) return saved == ENOENT ? 0 : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    int found = 0;
    char line[STORAGE_LINE_MAX + 1];
    for (;;) {
        size_t nread = 0;
        int rr = util_read_line_clean(fp, line, sizeof(line),
                                      STORAGE_LINE_MAX, &nread);
        if (rr <= 0) break;
        if (rr == 2) continue;
        storage_mount_meta_t m;
        if (parse_mount_line(line, &m) != 0) continue;
        if (strcmp(m.hash, norm) == 0) {
            if (out) *out = m;
            found = 1;
            break;
        }
    }
    if (ferror(fp) && !found) found = STORAGE_ERR_IO;
    fclose(fp);
    return found;
}

int storage_meta_lookup_mount(const char *storage_dir, const char *hash,
                              storage_mount_meta_t *out) {
    if (!storage_dir || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int rc = meta_lookup_mount_root(rootfd, hash, out);
    close(rootfd);
    return rc;
}

int storage_meta_lookup_mount_at(int rootfd, const char *hash,
                                 storage_mount_meta_t *out) {
    return meta_lookup_mount_root(rootfd, hash, out);
}

static int meta_lookup_service_root(int rootfd, const char *hash,
                                    storage_service_meta_t *out) {
    if (rootfd < 0 || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    char norm[STORAGE_HASH_HEX_SIZE];
    if (storage_normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    int meta_fd = open_storage_subdir_at(rootfd, "meta");
    if (meta_fd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int fd = storage_open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    int saved = errno;
    close(meta_fd);
    if (fd < 0) return saved == ENOENT ? 0 : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    char line[STORAGE_LINE_MAX + 1];
    int found = 0;
    for (;;) {
        size_t nread = 0;
        int rr = util_read_line_clean(fp, line, sizeof(line),
                                      STORAGE_LINE_MAX, &nread);
        if (rr <= 0) break;
        if (rr == 2) continue;
        const char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        size_t hlen = (size_t)(tab1 - line);
        if (hlen == 0 || hlen >= STORAGE_HASH_HEX_SIZE) continue;
        char raw[STORAGE_HASH_HEX_SIZE];
        memcpy(raw, line, hlen);
        raw[hlen] = '\0';
        char hnorm[STORAGE_HASH_HEX_SIZE];
        if (storage_normalize_hash_hex(raw, hnorm) != 0) continue;
        if (strcmp(hnorm, norm) != 0) continue;
        storage_service_meta_t s;
        if (parse_service_line(line, &s) == 0) {
            if (out) *out = s;
            found = 1;
            break;
        }
    }
    if (ferror(fp) && !found) found = STORAGE_ERR_IO;
    fclose(fp);
    return found;
}

int storage_meta_lookup_service(const char *storage_dir, const char *hash,
                                storage_service_meta_t *out) {
    if (!storage_dir || !storage_is_hash_hex(hash)) return STORAGE_ERR_INVALID;
    int rootfd = open_storage_root_dir(storage_dir);
    if (rootfd < 0) return errno == ENOENT ? 0 : STORAGE_ERR_IO;
    int rc = meta_lookup_service_root(rootfd, hash, out);
    close(rootfd);
    return rc;
}

int storage_meta_lookup_service_at(int rootfd, const char *hash,
                                   storage_service_meta_t *out) {
    return meta_lookup_service_root(rootfd, hash, out);
}

/* ---------------- export metadata index ---------------- */

typedef struct {
    char hash[STORAGE_HASH_HEX_SIZE];
    char *a;
    char *b;
    char *c;
    char *d;
} meta_index_row_t;

struct storage_meta_index {
    storage_kind_t kind;
    meta_index_row_t *rows;
    size_t count;
    size_t cap;
    size_t *slots; /* row index + 1, 0 empty */
    size_t slot_cap;
    size_t bytes;      /* approximate heap bytes held by rows */
    size_t max_rows;   /* bounded metadata index memory budget */
    size_t max_bytes;
};

#define STORAGE_META_INDEX_MAX_ROWS 4096u
#define STORAGE_META_INDEX_MAX_BYTES (2u * 1024u * 1024u)

static size_t meta_index_limit(const char *env_name, size_t fallback) {
#ifdef MTRTOOL_TEST_HOOKS
    const char *v = util_test_env(env_name);
    if (!v || !*v) return fallback;
    char *end = NULL;
    errno = 0;
    unsigned long long n = strtoull(v, &end, 10);
    if (errno != 0 || end == v || *end != '\0' || n == 0) return fallback;
    if (n > (unsigned long long)SIZE_MAX) return fallback;
    return (size_t)n;
#else
    (void)env_name;
    return fallback;
#endif
}

static int meta_index_rehash(storage_meta_index_t *idx, size_t ncap) {
    size_t *slots = (size_t *)calloc(ncap, sizeof(*slots));
    if (!slots) return -1;
    for (size_t i = 0; i < idx->count; i++) {
        size_t pos = (size_t)storage_hash_fnv1a64(idx->rows[i].hash) &
                     (ncap - 1);
        while (slots[pos]) pos = (pos + 1) & (ncap - 1);
        slots[pos] = i + 1;
    }
    free(idx->slots);
    idx->slots = slots;
    idx->slot_cap = ncap;
    return 0;
}

static int meta_index_add(storage_meta_index_t *idx, const char *hash,
                          const char *a, const char *b, const char *c,
                          const char *d) {
    if (!idx || !hash || !a || !b) return -1;
    size_t row_bytes = sizeof(meta_index_row_t) + 2 * sizeof(size_t) +
                       strlen(hash) + 1 +
                       strlen(a) + 1 + strlen(b) + 1 +
                       (c ? strlen(c) + 1 : 0) + (d ? strlen(d) + 1 : 0);
    if (!idx->slots) {
        if (meta_index_rehash(idx, 64) != 0) return -1;
    }
    size_t pos = (size_t)storage_hash_fnv1a64(hash) & (idx->slot_cap - 1);
    while (idx->slots[pos]) {
        if (strcmp(idx->rows[idx->slots[pos] - 1].hash, hash) == 0) {
            return 0; /* first valid row wins, like the lookup paths */
        }
        pos = (pos + 1) & (idx->slot_cap - 1);
    }
    if (idx->count >= idx->max_rows || idx->bytes >= idx->max_bytes ||
        row_bytes > idx->max_bytes - idx->bytes) {
        return -2; /* bounded index limit: caller falls back to lookup */
    }
    if ((idx->count + 1) * 10 >= idx->slot_cap * 7) {
        if (meta_index_rehash(idx, idx->slot_cap * 2) != 0) return -1;
        pos = (size_t)storage_hash_fnv1a64(hash) & (idx->slot_cap - 1);
        while (idx->slots[pos]) {
            pos = (pos + 1) & (idx->slot_cap - 1);
        }
    }
    if (idx->count == idx->cap) {
        size_t ncap = idx->cap ? idx->cap * 2 : 16;
        meta_index_row_t *rows = (meta_index_row_t *)realloc(
            idx->rows, ncap * sizeof(*rows));
        if (!rows) return -1;
        idx->rows = rows;
        idx->cap = ncap;
    }
    char *sa = strdup(a);
    char *sb = strdup(b);
    char *sc = c ? strdup(c) : NULL;
    char *sd = d ? strdup(d) : NULL;
    if (!sa || !sb || (c && !sc) || (d && !sd)) {
        free(sa);
        free(sb);
        free(sc);
        free(sd);
        return -1;
    }
    meta_index_row_t *row = &idx->rows[idx->count];
    memset(row, 0, sizeof(*row));
    storage_copy_field(row->hash, sizeof(row->hash), hash);
    row->a = sa;
    row->b = sb;
    row->c = sc;
    row->d = sd;
    idx->count++;
    idx->slots[pos] = idx->count;
    idx->bytes += row_bytes;
    return 0;
}

static const meta_index_row_t *meta_index_find(
    const storage_meta_index_t *idx, const char *hash) {
    if (!idx || !idx->slots || !hash) return NULL;
    size_t pos = (size_t)storage_hash_fnv1a64(hash) & (idx->slot_cap - 1);
    for (size_t n = 0; n < idx->slot_cap; n++) {
        size_t v = idx->slots[pos];
        if (!v) return NULL;
        const meta_index_row_t *row = &idx->rows[v - 1];
        if (strcmp(row->hash, hash) == 0) return row;
        pos = (pos + 1) & (idx->slot_cap - 1);
    }
    return NULL;
}

static int meta_index_load_mounts(int meta_fd, storage_meta_index_t *idx) {
    int fd = storage_open_regular_at(meta_fd, "mounts.tsv", O_RDONLY);
    if (fd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    char line[STORAGE_LINE_MAX + 1];
    int rc = STORAGE_OK;
    for (;;) {
        size_t nread = 0;
        int rr = util_read_line_clean(fp, line, sizeof(line),
                                      STORAGE_LINE_MAX, &nread);
        if (rr <= 0) break;
        if (rr == 2) continue;
        storage_mount_meta_t m;
        if (parse_mount_line(line, &m) != 0) continue;
        if (meta_index_add(idx, m.hash, m.key, m.mount, m.device, m.fstype) !=
            0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
    }
    if (rc == STORAGE_OK && ferror(fp)) rc = STORAGE_ERR_IO;
    fclose(fp);
    return rc;
}

static int meta_index_load_services(int meta_fd, storage_meta_index_t *idx) {
    int fd = storage_open_regular_at(meta_fd, "services.tsv", O_RDONLY);
    if (fd < 0) return errno == ENOENT ? STORAGE_OK : STORAGE_ERR_IO;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return STORAGE_ERR_IO;
    }
    char line[STORAGE_LINE_MAX + 1];
    int rc = STORAGE_OK;
    for (;;) {
        size_t nread = 0;
        int rr = util_read_line_clean(fp, line, sizeof(line),
                                      STORAGE_LINE_MAX, &nread);
        if (rr <= 0) break;
        if (rr == 2) continue;
        const char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        size_t hlen = (size_t)(tab1 - line);
        if (hlen == 0 || hlen >= STORAGE_HASH_HEX_SIZE) continue;
        char raw[STORAGE_HASH_HEX_SIZE];
        memcpy(raw, line, hlen);
        raw[hlen] = '\0';
        char hnorm[STORAGE_HASH_HEX_SIZE];
        if (storage_normalize_hash_hex(raw, hnorm) != 0) continue;
        storage_service_meta_t s;
        if (parse_service_line(line, &s) != 0) continue;
        if (meta_index_add(idx, hnorm, s.path, s.name, NULL, NULL) != 0) {
            rc = STORAGE_ERR_NOMEM;
            break;
        }
    }
    if (rc == STORAGE_OK && ferror(fp)) rc = STORAGE_ERR_IO;
    fclose(fp);
    return rc;
}

int storage_meta_index_load_at(int rootfd, storage_kind_t kind,
                               storage_meta_index_t **out) {
    if (!out || rootfd < 0 ||
        (kind != STORAGE_KIND_MOUNT && kind != STORAGE_KIND_SERVICE)) {
        return STORAGE_ERR_INVALID;
    }
    *out = NULL;
    storage_meta_index_t *idx =
        (storage_meta_index_t *)calloc(1, sizeof(*idx));
    if (!idx) return STORAGE_ERR_NOMEM;
    idx->kind = kind;
    idx->max_rows = meta_index_limit("MTRTOOL_TEST_META_INDEX_MAX_ROWS",
                                     STORAGE_META_INDEX_MAX_ROWS);
    idx->max_bytes = meta_index_limit("MTRTOOL_TEST_META_INDEX_MAX_BYTES",
                                      STORAGE_META_INDEX_MAX_BYTES);
    int meta_fd = open_storage_subdir_at(rootfd, "meta");
    if (meta_fd < 0) {
        if (errno == ENOENT) {
            *out = idx;
            return STORAGE_OK;
        }
        free(idx);
        return STORAGE_ERR_IO;
    }
    int rc = kind == STORAGE_KIND_MOUNT ? meta_index_load_mounts(meta_fd, idx)
                                        : meta_index_load_services(meta_fd, idx);
    close(meta_fd);
    if (rc != STORAGE_OK) {
        storage_meta_index_free(idx);
        return rc;
    }
    *out = idx;
    return STORAGE_OK;
}

int storage_meta_index_lookup_mount(const storage_meta_index_t *idx,
                                    const char *hash,
                                    storage_mount_meta_t *out) {
    if (!idx || idx->kind != STORAGE_KIND_MOUNT ||
        !storage_is_hash_hex(hash)) {
        return STORAGE_ERR_INVALID;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (storage_normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    const meta_index_row_t *row = meta_index_find(idx, norm);
    if (!row) return 0;
    if (out) {
        memset(out, 0, sizeof(*out));
        storage_copy_field(out->hash, sizeof(out->hash), row->hash);
        storage_copy_field(out->key, sizeof(out->key), row->a);
        storage_copy_field(out->mount, sizeof(out->mount), row->b);
        storage_copy_field(out->device, sizeof(out->device), row->c);
        storage_copy_field(out->fstype, sizeof(out->fstype), row->d);
    }
    return 1;
}

int storage_meta_index_lookup_service(const storage_meta_index_t *idx,
                                      const char *hash,
                                      storage_service_meta_t *out) {
    if (!idx || idx->kind != STORAGE_KIND_SERVICE ||
        !storage_is_hash_hex(hash)) {
        return STORAGE_ERR_INVALID;
    }
    char norm[STORAGE_HASH_HEX_SIZE];
    if (storage_normalize_hash_hex(hash, norm) != 0) return STORAGE_ERR_INVALID;
    const meta_index_row_t *row = meta_index_find(idx, norm);
    if (!row) return 0;
    if (out) {
        memset(out, 0, sizeof(*out));
        storage_copy_field(out->hash, sizeof(out->hash), row->hash);
        storage_copy_field(out->path, sizeof(out->path), row->a);
        storage_copy_field(out->name, sizeof(out->name), row->b);
    }
    return 1;
}

void storage_meta_index_free(storage_meta_index_t *idx) {
    if (!idx) return;
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->rows[i].a);
        free(idx->rows[i].b);
        free(idx->rows[i].c);
        free(idx->rows[i].d);
    }
    free(idx->rows);
    free(idx->slots);
    free(idx);
}
