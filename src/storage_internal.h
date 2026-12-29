#ifndef MTRTOOL_STORAGE_INTERNAL_H
#define MTRTOOL_STORAGE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "storage.h"

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int oom;
} storage_dbuf_t;

typedef struct {
    char **cols;
    size_t count;
    size_t cap;
} storage_tsv_fields_t;

typedef struct {
    char (*keys)[STORAGE_HASH_HEX_SIZE];
    unsigned char *used;
    size_t cap;
    size_t count;
} storage_cleanup_hash_set_t;

int64_t storage_get_i64_le(const uint8_t *p);
int storage_normalize_hash_hex(const char *s, char out[STORAGE_HASH_HEX_SIZE]);
int storage_valid_device_name(const char *dev);
int storage_build_history_relname(storage_kind_t kind, const char *series,
                                  int64_t epoch, char *out, size_t outsz);
int storage_build_series_prefix(storage_kind_t kind, const char *name,
                                char *out, size_t outsz);
int64_t storage_date_range_for(int64_t start, int64_t end,
                               char start_date[STORAGE_DATE_LEN],
                               char end_date[STORAGE_DATE_LEN]);
int storage_has_suffix(const char *s, const char *suffix);
int storage_parse_history_date(const char *name,
                               char out_date[STORAGE_DATE_LEN]);

int open_storage_root_dir(const char *storage_dir);
int open_storage_subdir_at(int rootfd, const char *sub);
int storage_open_regular_at(int dirfd, const char *name, int flags);
int storage_open_subdir_checked(const char *storage_dir, const char *sub,
                                int create);
int storage_validate_regular_fd(int fd);
int storage_write_all_fd(int fd, const uint8_t *buf, size_t len);
int storage_flock_ex_bounded(int fd, int wait_ms);
void storage_append_test_dir_barrier(void);
int storage_append_record(const char *storage_dir, const char *relname,
                          const char *magic, uint32_t record_size,
                          const uint8_t *recbuf);
int storage_atomic_temp_create_at(int dirfd, const char *name,
                                  char tmp[256]);
int storage_write_atomic_text_at(int dirfd, const char *name,
                                 const char *content, size_t len);
void storage_copy_field(char *dst, size_t dstsz, const char *src);
void storage_dbuf_init(storage_dbuf_t *b);
void storage_dbuf_free(storage_dbuf_t *b);
void storage_dbuf_puts(storage_dbuf_t *b, const char *s);
void storage_dbuf_putc(storage_dbuf_t *b, char c);
void storage_dbuf_appendf(storage_dbuf_t *b, const char *fmt, ...);
void storage_dbuf_json_escape(storage_dbuf_t *b, const char *s);
void storage_dbuf_json_escape_display(storage_dbuf_t *b, const char *s);
void storage_dbuf_append_double_c(storage_dbuf_t *b, const char *fmt,
                                  double v);
void storage_tsv_escape_into(storage_dbuf_t *b, const char *s);
void storage_tsv_unescape_into(const char *src, size_t len, char *out,
                               size_t outsz);
int storage_load_tsv_at(int dirfd, const char *name,
                        storage_tsv_fields_t **out_rows, size_t *out_count);
void storage_free_tsv_rows(storage_tsv_fields_t *rows, size_t count);
void storage_cleanup_set_free(storage_cleanup_hash_set_t *set);
int storage_cleanup_set_contains(const storage_cleanup_hash_set_t *set,
                                 const char *hash);
int storage_cleanup_set_add(storage_cleanup_hash_set_t *set, const char *hash);

#endif /* MTRTOOL_STORAGE_INTERNAL_H */
