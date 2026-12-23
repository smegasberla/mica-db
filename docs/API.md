# MicaDB API reference

Everything is declared in `include/mica.h`.  Link against `libmica.a` (or
`libmica.so`) and compile with `-Iinclude`.

## Conventions

* Functions return `MICA_OK` (0) on success, `MICA_DONE` (1) when an
  iterator is exhausted, and a negative-free error code from `mica_code`
  otherwise.  `mica_strerror()` turns a code into a sentence; an optional
  `mica_err *` carries a specific message.
* `mica_err` is optional everywhere (pass `NULL`).
* Documents, values and encoded buffers returned by the library are owned by
  the caller: `mica_doc_free()`, `mica_value_free()`, `mica_free()`.
* Keys are binary safe `(pointer, length)` pairs and may contain NUL bytes;
  the empty key is a valid key.
* Conditions and filters **take ownership** of the operands passed to the
  combinators, so a failed `mica_cond_and()` still frees what it was given.

## Values and documents

```c
mica_value mica_value_null(void);
mica_value mica_value_bool(int);
mica_value mica_value_int(int64_t);
mica_value mica_value_uint(uint64_t);
mica_value mica_value_double(double);
mica_value mica_value_timestamp(int64_t milliseconds);
mica_value mica_value_string(const char *cstr);
mica_value mica_value_string_n(const char *data, size_t len);
mica_value mica_value_binary(const void *data, size_t len);
mica_value mica_value_array(size_t count);
mica_value mica_value_object(void);
int  mica_value_array_set(mica_value *array, size_t index, const mica_value *v);
int  mica_value_array_append(mica_value *array, const mica_value *v);
int  mica_value_object_set(mica_value *object, const char *key, const mica_value *v);
int  mica_value_clone(mica_value *dst, const mica_value *src);
int  mica_value_compare(const mica_value *a, const mica_value *b);
int  mica_value_equals(const mica_value *a, const mica_value *b);
void mica_value_free(mica_value *v);

mica_doc *mica_doc_new(void);
mica_doc *mica_doc_clone(const mica_doc *doc);
void      mica_doc_free(mica_doc *doc);
int  mica_doc_set(mica_doc *doc, const char *key, const mica_value *v);
int  mica_doc_set_path(mica_doc *doc, const char *path, const mica_value *v);
int  mica_doc_remove(mica_doc *doc, const char *key);
const mica_value *mica_doc_get(const mica_doc *doc, const char *key);
const mica_value *mica_doc_get_path(const mica_doc *doc, const char *path);
size_t      mica_doc_count(const mica_doc *doc);
const char *mica_doc_key_at(const mica_doc *doc, size_t index);
const mica_value *mica_doc_value_at(const mica_doc *doc, size_t index);
```

Paths are dotted and address array elements by index
(`profile.address.city`, `tags.0`).  Total ordering across types is
`null < bool < numbers < timestamp < string < binary < array < object`,
and numeric values compare by value across int64/uint64/double/timestamp.

Native encoding (the storage format) and JSON conversion:

```c
int mica_doc_encode(const mica_doc *doc, void **data, size_t *len, mica_err *err);
int mica_doc_decode(const void *data, size_t len, mica_doc **out, mica_err *err);
int mica_doc_to_json(const mica_doc *doc, char **out, size_t *len, mica_err *err);
int mica_doc_from_json(const char *json, size_t len, mica_doc **out, mica_err *err);
```

JSON cannot express binary or timestamps, so they round trip through
`{"$binary":"<base64>"}` and `{"$date":<milliseconds>}`.

## Database

```c
void mica_config_default(mica_config *cfg);
int  mica_open(const char *path, const mica_config *cfg, mica_db **out, mica_err *err);
int  mica_close(mica_db *db, mica_err *err);
int  mica_flush(mica_db *db, mica_err *err);      /* checkpoint */
int  mica_get_stats(mica_db *db, mica_stats *out, mica_err *err);
int  mica_get_wal_info(mica_db *db, mica_wal_info *out, mica_err *err);
int  mica_read_file_info(const char *path, mica_file_info *out, mica_err *err);
uint64_t mica_memory_usage(void);
const char *mica_version(void);
```

`mica_config`: `page_size` (power of two, 512..65536, default 4096),
`cache_bytes` (default 4 MiB, at least 8 pages), `durability`
(`MICA_DURABILITY_FULL|NORMAL|OFF`), `read_only`, `create_if_missing`,
`changefeed_max` (default 1000, 0 disables), `auto_checkpoint_bytes`
(default 4 MiB).

A handle holds an exclusive advisory lock on the file: a second handle on
the same path fails with `MICA_ERR_LOCKED`.

## Collections

```c
int mica_collection_create(mica_db *, const char *name, mica_err *);
int mica_collection_drop(mica_db *, const char *name, mica_err *);
int mica_collection_exists(mica_db *, const char *name, int *exists, mica_err *);
int mica_collection_list(mica_db *, char ***names, size_t *count, mica_err *);
void mica_string_list_free(char **list, size_t count);
int mica_get_collection_info(mica_db *, const char *name, mica_collection_info *, mica_err *);
int mica_collection_set_ttl(mica_db *, const char *name, uint64_t ttl_ms, mica_err *);
```

## Records

```c
int mica_put(mica_db *, const char *coll, const void *key, size_t klen, const mica_doc *, mica_err *);
int mica_put_ttl(mica_db *, const char *coll, const void *key, size_t klen, const mica_doc *,
                 uint64_t ttl_ms, mica_err *);
int mica_update(...);   /* MICA_ERR_NOT_FOUND when absent */
int mica_upsert(...);
int mica_delete(mica_db *, const char *coll, const void *key, size_t klen, mica_err *);
int mica_get(mica_db *, const char *coll, const void *key, size_t klen, mica_doc **out, mica_err *);
int mica_exists(mica_db *, const char *coll, const void *key, size_t klen, int *exists, mica_err *);
int mica_count(mica_db *, const char *coll, uint64_t *count, mica_err *);
int mica_get_raw(mica_db *, ..., void **data, size_t *len, int64_t *expire_at, mica_err *);
int mica_put_raw(mica_db *, ..., const void *data, size_t len, int64_t expire_at, mica_err *);
int mica_put_many(mica_db *, const char *coll, const mica_record *recs, size_t n, mica_err *);
int mica_upsert_many(...);
int mica_delete_many(mica_db *, const char *coll, const mica_key *keys, size_t n, mica_err *);
int mica_get_many(mica_db *, const char *coll, const mica_key *keys, size_t n,
                  mica_doc **docs, int *found, mica_err *);
```

Batch calls are one transaction: all or nothing.  `mica_get_many()` returns
`NULL` in `docs[i]` for a missing key and sets `found[i] = 0`.

## Time to live

```c
int mica_set_expiry(mica_db *, const char *coll, const void *key, size_t klen,
                    int64_t expire_at_ms, mica_err *);   /* 0 clears */
int mica_get_expiry(mica_db *, const char *coll, const void *key, size_t klen,
                    int64_t *expire_at_ms, mica_err *);
int mica_expire(mica_db *, size_t max_records, size_t *removed, mica_err *);
```

## Transactions

```c
int mica_txn_begin(mica_db *, mica_err *);
int mica_txn_commit(mica_db *, mica_err *);
int mica_txn_rollback(mica_db *, mica_err *);
int mica_txn_active(mica_db *);
```

## Indexes

```c
int mica_index_create(mica_db *, const char *coll, const char *name, const char *path,
                      int unique, mica_err *);
int mica_index_drop(mica_db *, const char *coll, const char *name, mica_err *);
int mica_index_list(mica_db *, const char *coll, char ***names, size_t *count, mica_err *);
int mica_get_index_info(mica_db *, const char *coll, const char *name,
                        mica_index_info *out, mica_err *);
```

Indexes are ordered (B+ tree): they serve equality and range lookups and can
provide sort order.  Arrays and objects cannot be indexed
(`MICA_ERR_NOT_INDEXABLE`); a unique index skips documents whose field is
missing or null.

## Queries

```c
mica_cond *mica_cond_eq|ne|gt|lt|gte|lte(const char *path, const mica_value *v);
mica_cond *mica_cond_cmp(mica_cmp_op op, const char *path, const mica_value *v);
mica_cond *mica_cond_exists(const char *path, int exists);
mica_cond *mica_cond_and(mica_cond *a, mica_cond *b);
mica_cond *mica_cond_or(mica_cond *a, mica_cond *b);
mica_cond *mica_cond_not(mica_cond *a);
void       mica_cond_free(mica_cond *);

mica_query *mica_query_new(void);
void        mica_query_free(mica_query *);
int mica_query_set_filter(mica_query *, mica_cond *);          /* takes ownership */
int mica_query_set_sort(mica_query *, const char *path, int descending);
int mica_query_set_limit(mica_query *, size_t limit);
int mica_query_set_offset(mica_query *, size_t offset);
int mica_query_set_projection(mica_query *, const char *const *paths, size_t count);

int mica_find(mica_db *, const char *coll, const mica_query *, mica_cursor **out, mica_err *);
int mica_scan(mica_db *, const char *coll, mica_cursor **out, mica_err *);
int mica_scan_range(mica_db *, const char *coll, const mica_key *start, const mica_key *end,
                    unsigned flags, mica_cursor **out, mica_err *);
int  mica_cursor_next(mica_cursor *, mica_key *key, mica_doc **doc, mica_err *);
void mica_cursor_close(mica_cursor *);
```

`mica_cursor_next()` returns `MICA_OK` with a caller-owned document and a
**borrowed** key (valid until the next call on the same cursor), or
`MICA_DONE` at the end.

## Maintenance, backup, diagnostics

```c
int mica_compact(mica_db *, mica_err *);
int mica_backup(mica_db *, const char *path, mica_err *);
int mica_restore(const char *backup_path, const char *db_path, mica_err *);
int mica_check(mica_db *, mica_check_report *report, mica_err *);
void mica_check_report_free(mica_check_report *);

int mica_changes_read(mica_db *, uint64_t after_seq, size_t max,
                      mica_change **changes, size_t *count, mica_err *);
void mica_changes_free(mica_change *changes, size_t count);
int mica_changes_last_seq(mica_db *, uint64_t *seq, mica_err *);
int mica_changes_set_max(mica_db *, size_t max, mica_err *);

int mica_export_json(mica_db *, const char *coll, const char *path, mica_err *);
int mica_import_json(mica_db *, const char *coll, const char *path, size_t *imported, mica_err *);
```

## Error codes

`MICA_OK`, `MICA_DONE`, `MICA_ERR_INVALID_ARG`, `MICA_ERR_NOMEM`,
`MICA_ERR_IO`, `MICA_ERR_NOT_FOUND`, `MICA_ERR_EXISTS`,
`MICA_ERR_DUPLICATE_KEY`, `MICA_ERR_UNIQUE_VIOLATION`,
`MICA_ERR_TXN_ACTIVE`, `MICA_ERR_NO_TXN`, `MICA_ERR_BUSY`,
`MICA_ERR_CORRUPT`, `MICA_ERR_FORMAT`, `MICA_ERR_VERSION`,
`MICA_ERR_KEY_TOO_LARGE`, `MICA_ERR_VALUE_TOO_LARGE`,
`MICA_ERR_NOT_INDEXABLE`, `MICA_ERR_READONLY`, `MICA_ERR_LIMIT`,
`MICA_ERR_INTERNAL`, `MICA_ERR_TXN_ABORTED`, `MICA_ERR_CHECKSUM`,
`MICA_ERR_LOCKED`, `MICA_ERR_NOT_EMPTY`.

## Limits

| limit | value |
|-------|-------|
| page size | 512 .. 65536 bytes, power of two |
| key | `page_size / 4 - 32` bytes (16384 with a 64 KiB page) |
| value | 1 GiB |
| document nesting | 64 levels |
| B+ tree depth | 24 levels |
| collection / index name | 128 bytes |
| field name | 1024 bytes |
