/*
 * mica.h - MicaDB public C API
 *
 * MicaDB is a lightweight embedded NoSQL database engine: a hybrid
 * document-oriented / key-value store that runs inside the calling process
 * and needs no server.  This header is the complete public interface.
 *
 * Conventions used throughout this header
 * ---------------------------------------
 *  - Every function that can fail takes a trailing `mica_err *err`.  It may
 *    be NULL if the caller does not care about the detail message; the
 *    returned status code is always authoritative.  On success the error
 *    object is left untouched.
 *  - Return value: MICA_OK (0) on success, MICA_DONE when an iterator is
 *    exhausted, otherwise one of the MICA_ERR_* codes.
 *  - Ownership is stated per function.  "Borrows" means the callee keeps no
 *    reference after returning; "copies" means the callee duplicates the data
 *    and the caller keeps ownership of its own buffer; "takes ownership"
 *    means the callee is responsible for freeing.
 *  - Thread safety: a mica_db handle may be used from multiple threads.
 *    Read operations run concurrently; write operations are serialised
 *    (single writer, multiple readers).  mica_doc / mica_value / mica_cond /
 *    mica_query objects are NOT thread safe and must not be shared between
 *    threads without external synchronisation.
 *
 * This file is part of MicaDB.  Licensed under the MIT license (see LICENSE).
 */
#ifndef MICA_H
#define MICA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------
 * Version and identity
 * --------------------------------------------------------------------- */
#define MICA_VERSION_MAJOR 1
#define MICA_VERSION_MINOR 0
#define MICA_VERSION_PATCH 0
#define MICA_VERSION_STRING "1.0.0"

/* On-disk format version.  A database file written by a different format
 * version is rejected with MICA_ERR_VERSION instead of being misread. */
#define MICA_FORMAT_VERSION 1

#define MICA_FILE_EXTENSION ".mica"
#define MICA_WAL_EXTENSION  "-wal"
#define MICA_TMP_EXTENSION  "-tmp"

/* Hard limits.  All are documented and enforced; none is arbitrary.
 *  - MICA_MAX_NAME:      collection / index / field name length in bytes.
 *  - MICA_MAX_KEY:       primary key length; the real limit is page_size/4-32
 *                        which is always <= this value for supported pages.
 *  - MICA_MAX_VALUE:     encoded record size (1 GiB) - keeps all length
 *                        arithmetic inside 32 bits with room to spare.
 *  - MICA_MAX_DEPTH:     nesting depth of documents (arrays/objects).
 *  - MICA_MAX_TREE_DEPTH: B+ tree height; bounds the search path memory. */
#define MICA_MAX_NAME        128
#define MICA_MAX_FIELD_NAME  1024
#define MICA_MAX_KEY         16384
#define MICA_MAX_VALUE       (1024u * 1024u * 1024u)
#define MICA_MAX_DEPTH       64
#define MICA_MAX_TREE_DEPTH  24

/* ------------------------------------------------------------------------
 * Status codes
 * --------------------------------------------------------------------- */
typedef enum mica_code {
    MICA_OK                  = 0,   /* success */
    MICA_DONE                = 1,   /* iterator exhausted - not an error */

    MICA_ERR_INVALID_ARG     = 2,   /* NULL / out of range argument */
    MICA_ERR_NOMEM           = 3,   /* allocation failure */
    MICA_ERR_IO              = 4,   /* read/write/fsync system error */
    MICA_ERR_NOT_FOUND       = 5,   /* key / collection / index missing */
    MICA_ERR_EXISTS          = 6,   /* collection / index already exists */
    MICA_ERR_DUPLICATE_KEY   = 7,   /* insert of an existing primary key */
    MICA_ERR_UNIQUE_VIOLATION= 8,   /* unique secondary index conflict */
    MICA_ERR_TXN_ACTIVE      = 9,   /* operation requires no open txn */
    MICA_ERR_NO_TXN          = 10,  /* commit/rollback without a txn */
    MICA_ERR_BUSY            = 11,  /* another writer / lock contention */
    MICA_ERR_CORRUPT         = 12,  /* structural corruption detected */
    MICA_ERR_FORMAT          = 13,  /* not a MicaDB file / bad signature */
    MICA_ERR_VERSION         = 14,  /* unsupported format version */
    MICA_ERR_KEY_TOO_LARGE   = 15,  /* key exceeds the page-derived limit */
    MICA_ERR_VALUE_TOO_LARGE = 16,  /* value exceeds MICA_MAX_VALUE */
    MICA_ERR_NOT_INDEXABLE   = 17,  /* indexed field holds array/object */
    MICA_ERR_READONLY        = 18,  /* write attempted on a read-only db */
    MICA_ERR_LIMIT           = 19,  /* documented engine limit exceeded */
    MICA_ERR_INTERNAL        = 20,  /* invariant violation (bug) */
    MICA_ERR_TXN_ABORTED     = 21,  /* transaction already rolled back */
    MICA_ERR_CHECKSUM        = 22,  /* page / WAL record checksum mismatch */
    MICA_ERR_LOCKED          = 23,  /* file locked by another handle/process */
    MICA_ERR_NOT_EMPTY       = 24   /* drop of a non-empty collection */
} mica_code;

/* Human readable one-line description of a status code.  Never NULL.
 * The returned pointer is static and must not be freed. */
const char *mica_strerror(int code);

/* Error detail object.  `code` mirrors the function return value, `msg`
 * carries a specific explanation (empty string when unused). */
typedef struct mica_err {
    int  code;
    char msg[256];
} mica_err;

/* Reset an error object to the "no error" state. */
void mica_err_clear(mica_err *err);

/* Library version string ("1.0.0").  Static storage. */
const char *mica_version(void);

/* Bytes currently allocated by the library through its own tracked
 * allocator (page cache, working set, buffers, decoded documents).
 * Useful for memory accounting in benchmarks and leak hunting; it does not
 * count allocations made by the caller or by the C library on its behalf. */
uint64_t mica_memory_usage(void);

/* Release a buffer returned by a MicaDB function that documents
 * "caller frees with mica_free()" (encoded documents, JSON text, key lists,
 * change records).  Passing NULL is a no-op. */
void mica_free(void *ptr);

/* ------------------------------------------------------------------------
 * Values
 *
 * A mica_value is a self-describing tagged union.  Values created by the
 * mica_value_* constructors OWN their payload; release it with
 * mica_value_free().  Values obtained from mica_doc_get()/mica_doc_get_path()
 * are BORROWED views into the owning document and must not be freed or
 * modified.
 * --------------------------------------------------------------------- */
typedef enum mica_type {
    MICA_TYPE_NULL      = 0,
    MICA_TYPE_BOOL      = 1,
    MICA_TYPE_INT       = 2,   /* signed 64 bit */
    MICA_TYPE_UINT      = 3,   /* unsigned 64 bit */
    MICA_TYPE_DOUBLE    = 4,
    MICA_TYPE_STRING    = 5,   /* UTF-8 recommended, not enforced */
    MICA_TYPE_BINARY    = 6,   /* arbitrary bytes */
    MICA_TYPE_ARRAY     = 7,
    MICA_TYPE_OBJECT    = 8,
    MICA_TYPE_TIMESTAMP = 9    /* milliseconds since the Unix epoch */
} mica_type;

typedef struct mica_value mica_value;
typedef struct mica_field mica_field;

struct mica_value {
    mica_type type;
    union {
        int      boolean;
        int64_t  i64;
        uint64_t u64;
        double   f64;
        struct { char  *ptr; size_t len; } bytes;   /* STRING / BINARY */
        struct { mica_value *items;  size_t count; } array;
        struct { mica_field *fields; size_t count; } object;   /* mica_field below */
    } v;
};

struct mica_field {
    char      *key;      /* NUL terminated, owned by the containing value */
    size_t     key_len;
    mica_value value;    /* owned by the containing value */
};

/* Name of a type ("int", "string", ...).  Static storage. */
const char *mica_type_name(mica_type type);

/* Scalar constructors.  Never fail; string/binary copy the input. */
mica_value mica_value_null(void);
mica_value mica_value_bool(int value);
mica_value mica_value_int(int64_t value);
mica_value mica_value_uint(uint64_t value);
mica_value mica_value_double(double value);
mica_value mica_value_timestamp(int64_t milliseconds);
/* Copies `len` bytes from `data`; `data` may be NULL when len == 0. */
mica_value mica_value_string_n(const char *data, size_t len);
/* Convenience: copies the NUL terminated string. */
mica_value mica_value_string(const char *cstr);
mica_value mica_value_binary(const void *data, size_t len);

/* Container constructors.
 * mica_value_array(n) returns an array of n NULL slots. */
mica_value mica_value_array(size_t count);
mica_value mica_value_object(void);

/* Container mutators.  Both COPY `value`; the caller keeps ownership of it
 * and should still release it.  array_set replaces an existing slot,
 * array_append grows the array, object_set replaces an existing key in place
 * or appends a new field.
 * Return MICA_OK or MICA_ERR_NOMEM / MICA_ERR_INVALID_ARG. */
int mica_value_array_set(mica_value *array, size_t index, const mica_value *value);
int mica_value_array_append(mica_value *array, const mica_value *value);
int mica_value_object_set(mica_value *object, const char *key, const mica_value *value);

/* Release any payload owned by `value` and reset it to NULL.  Safe on a
 * zeroed or already freed value. */
void mica_value_free(mica_value *value);

/* Deep copy src into dst (dst must be uninitialised or already freed).
 * Returns MICA_OK or MICA_ERR_NOMEM. */
int mica_value_clone(mica_value *dst, const mica_value *src);

/* Total order over all values, used by sorting and by index keys:
 *   NULL < BOOL < numbers < STRING < BINARY < ARRAY < OBJECT
 * Numbers (INT, UINT, DOUBLE, TIMESTAMP) compare by numeric value; two
 * integers compare exactly, any comparison involving a DOUBLE uses IEEE
 * double semantics.  Strings and binary compare byte-wise.  Arrays compare
 * element-wise; objects compare field-wise (key order, then value).
 * Returns <0, 0 or >0. */
int mica_value_compare(const mica_value *a, const mica_value *b);

/* 1 when the two values are equal under mica_value_compare, else 0. */
int mica_value_equals(const mica_value *a, const mica_value *b);

/* ------------------------------------------------------------------------
 * Documents
 *
 * A document is an ordered set of named fields; field order is preserved
 * across encode/decode and is stable for iteration.  Field names are
 * NUL terminated C strings (max MICA_MAX_FIELD_NAME bytes).
 * --------------------------------------------------------------------- */
typedef struct mica_doc mica_doc;

/* New empty document.  Returns NULL on allocation failure. */
mica_doc *mica_doc_new(void);

/* Free a document and everything it owns.  NULL is a no-op. */
void mica_doc_free(mica_doc *doc);

/* Deep copy.  Returns NULL on allocation failure. */
mica_doc *mica_doc_clone(const mica_doc *doc);

/* Set field `key` to a COPY of `value`.  An existing field keeps its
 * position.  Returns MICA_OK, MICA_ERR_INVALID_ARG or MICA_ERR_NOMEM. */
int mica_doc_set(mica_doc *doc, const char *key, const mica_value *value);

/* Set a nested field addressed by a dotted path ("profile.address.city").
 * Missing intermediate objects are created; an intermediate segment that is
 * not an object makes the call fail with MICA_ERR_INVALID_ARG.  A path
 * segment that is a decimal number indexes an existing array. */
int mica_doc_set_path(mica_doc *doc, const char *path, const mica_value *value);

/* BORROWED pointer to a top level field, or NULL when absent.  The pointer
 * stays valid until the document is modified or freed. */
const mica_value *mica_doc_get(const mica_doc *doc, const char *key);

/* BORROWED pointer to a nested field ("a.b.0.c"), or NULL when any segment
 * of the path is missing or of the wrong type. */
const mica_value *mica_doc_get_path(const mica_doc *doc, const char *path);

/* Remove a top level field.  MICA_OK, or MICA_ERR_NOT_FOUND. */
int mica_doc_remove(mica_doc *doc, const char *key);

/* Number of top level fields. */
size_t mica_doc_count(const mica_doc *doc);

/* Field access by position (0 <= i < mica_doc_count()). */
const char      *mica_doc_key_at(const mica_doc *doc, size_t index);
const mica_value *mica_doc_value_at(const mica_doc *doc, size_t index);

/* Encode a document to the native binary representation (MicaDoc v1).
 * On success *data is a malloc'd buffer the caller frees with mica_free()
 * and *len its size.  Thread safe; does not touch any database. */
int mica_doc_encode(const mica_doc *doc, void **data, size_t *len, mica_err *err);

/* Decode a document previously produced by mica_doc_encode().  Validates
 * every length, type tag and nesting depth; malformed input yields
 * MICA_ERR_CORRUPT and *out == NULL.  *out is owned by the caller. */
int mica_doc_decode(const void *data, size_t len, mica_doc **out, mica_err *err);

/* Serialise to compact JSON text.  *out is NUL terminated and must be
 * released with mica_free().  BINARY values become {"$binary":"<base64>"}
 * and TIMESTAMP values {"$date":<ms>} so that from_json round-trips them. */
int mica_doc_to_json(const mica_doc *doc, char **out, size_t *len, mica_err *err);

/* Parse one JSON document (object).  Rejects trailing garbage, duplicate
 * keys keep the last occurrence, nesting deeper than MICA_MAX_DEPTH is
 * rejected.  *out is owned by the caller. */
int mica_doc_from_json(const char *json, size_t len, mica_doc **out, mica_err *err);

/* ------------------------------------------------------------------------
 * Keys
 * --------------------------------------------------------------------- */
/* A binary safe key: explicit length, may contain NUL bytes. */
typedef struct mica_key {
    const void *ptr;
    size_t      len;
} mica_key;

/* Build a key from a NUL terminated string (no copy). */
static inline mica_key mica_key_cstr(const char *cstr) {
    mica_key k;
    k.ptr = cstr;
    k.len = cstr ? 0 : 0;   /* filled in below */
    if (cstr) {
        const char *p = cstr;
        while (*p) p++;
        k.len = (size_t)(p - cstr);
    }
    return k;
}

/* A record for batch operations.  Both members are borrowed for the
 * duration of the call. */
typedef struct mica_record {
    mica_key        key;
    const mica_doc *doc;
} mica_record;

/* ------------------------------------------------------------------------
 * Database configuration
 * --------------------------------------------------------------------- */
typedef enum mica_durability {
    /* fsync the WAL on every commit.  A committed transaction survives a
     * process crash and a power loss.  This is the default. */
    MICA_DURABILITY_FULL   = 0,
    /* Write the WAL on every commit but fsync it only before pages reach
     * the main file (checkpoint / eviction).  A power loss can lose the
     * most recent commits; the database stays internally consistent. */
    MICA_DURABILITY_NORMAL = 1,
    /* Never fsync.  Safe against process crashes, not against power loss. */
    MICA_DURABILITY_OFF    = 2
} mica_durability;

typedef struct mica_config {
    size_t page_size;              /* bytes, power of two in [512, 65536]; 4096 */
    size_t cache_bytes;            /* bounded page cache; 4 MiB */
    int    durability;             /* mica_durability; MICA_DURABILITY_FULL */
    int    read_only;              /* open without write permission */
    int    create_if_missing;      /* create the file when absent; 1 */
    size_t changefeed_max;         /* retained change records; 0 disables; 1000 */
    size_t auto_checkpoint_bytes;  /* WAL size that triggers a checkpoint; 4 MiB */
} mica_config;

/* Fill `cfg` with the documented defaults. */
void mica_config_default(mica_config *cfg);

/* ------------------------------------------------------------------------
 * Database handle
 * --------------------------------------------------------------------- */
typedef struct mica_db mica_db;

/* Open (and optionally create) a database file.
 *
 * `path` is the main database file (conventionally "*.mica"); the write
 * ahead log lives next to it at "<path>-wal".
 *
 * On success *out receives a handle the caller must close with
 * mica_close().  The handle owns an exclusive advisory lock on the file, so
 * a second handle (in this or another process) fails with MICA_ERR_LOCKED.
 *
 * Errors: MICA_ERR_IO, MICA_ERR_FORMAT (not a MicaDB file),
 * MICA_ERR_VERSION (unsupported format), MICA_ERR_CORRUPT (unrecoverable
 * damage), MICA_ERR_LOCKED, MICA_ERR_NOMEM, MICA_ERR_INVALID_ARG.
 *
 * Thread safety: safe to call concurrently for different paths. */
int mica_open(const char *path, const mica_config *cfg, mica_db **out, mica_err *err);

/* Commit nothing extra, checkpoint the WAL into the main file and release
 * the handle.  A read-only database is closed without writing.  Passing a
 * NULL handle is a no-op.  Returns MICA_OK or MICA_ERR_IO. */
int mica_close(mica_db *db, mica_err *err);

/* Force a checkpoint: flush every committed page to the main file and
 * truncate the WAL.  Committed data is already durable when this returns. */
int mica_flush(mica_db *db, mica_err *err);

/* Snapshot of engine counters.  Cheap; safe from any thread. */
typedef struct mica_stats {
    uint64_t page_size;
    uint64_t page_count;          /* pages in the main file */
    uint64_t free_pages;          /* pages on the free list */
    uint64_t db_size_bytes;       /* page_count * page_size */
    uint64_t collections;
    uint64_t indexes;
    uint64_t records;             /* live records across all collections */
    uint64_t ttl_entries;         /* records carrying an expiry */
    uint64_t expired_records;     /* records dropped by TTL cleanup */
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t cache_evictions;
    uint64_t cache_pages;         /* pages currently cached */
    uint64_t cache_bytes;         /* memory used by cached pages */
    uint64_t working_pages;       /* pages held by the open transaction */
    uint64_t wal_size_bytes;
    uint64_t wal_records;
    uint64_t changes_pending;     /* retained change feed records */
    uint64_t last_change_seq;     /* sequence of the newest change */
    uint64_t txns_committed;
    uint64_t txns_rolled_back;
    uint64_t queries;             /* find() calls */
    uint64_t index_scans;         /* queries answered with an index */
    uint64_t full_scans;          /* queries answered by collection scan */
    uint64_t docs_examined;       /* documents decoded by query execution */
    uint64_t results_returned;    /* documents handed to callers */
    uint64_t bytes_read;          /* bytes read from disk */
    uint64_t bytes_written;       /* bytes written to disk */
    uint64_t memory_bytes;        /* library heap usage */
    uint64_t cache_limit_bytes;   /* configured upper bound of the page cache */
} mica_stats;

int mica_get_stats(mica_db *db, mica_stats *out, mica_err *err);

typedef struct mica_wal_info {
    int      exists;              /* a WAL file is present */
    int      valid;               /* header and every record check out */
    uint64_t size_bytes;
    uint64_t records;             /* records currently in the WAL */
    uint64_t committed_txns;      /* commit records currently in the WAL */
    int      recovery_pending;    /* committed records not yet checkpointed */
} mica_wal_info;

int mica_get_wal_info(mica_db *db, mica_wal_info *out, mica_err *err);

typedef struct mica_file_info {
    uint32_t format_version;
    uint32_t page_size;
    uint64_t page_count;
    uint64_t free_pages;
    uint64_t file_size;
    uint64_t catalog_root;
    uint64_t change_seq;
} mica_file_info;

/* Read the header of a database file without opening it as a database.
 * Useful for diagnostics and for rejecting foreign files.  Performs the
 * same signature / version / checksum validation as mica_open(). */
int mica_read_file_info(const char *path, mica_file_info *out, mica_err *err);

/* ------------------------------------------------------------------------
 * Collections
 * --------------------------------------------------------------------- */

/* Create a collection.  Names are 1..MICA_MAX_NAME bytes and must not
 * contain '/' or NUL.  MICA_ERR_EXISTS if it already exists. */
int mica_collection_create(mica_db *db, const char *name, mica_err *err);

/* Drop a collection together with its records and indexes.  The pages are
 * returned to the free list.  MICA_ERR_NOT_FOUND when unknown. */
int mica_collection_drop(mica_db *db, const char *name, mica_err *err);

int mica_collection_exists(mica_db *db, const char *name, int *exists, mica_err *err);

/* List collection names in ascending byte order.  *names receives a
 * malloc'd array of malloc'd strings; release it with
 * mica_string_list_free().  An empty database yields *count == 0 and
 * *names == NULL. */
int mica_collection_list(mica_db *db, char ***names, size_t *count, mica_err *err);
void mica_string_list_free(char **list, size_t count);

typedef struct mica_collection_info {
    char     name[MICA_MAX_NAME + 1];
    uint64_t records;
    uint64_t indexes;
    uint64_t default_ttl_ms;      /* 0 = no collection default */
    uint64_t ttl_entries;         /* records carrying an expiry */
} mica_collection_info;

int mica_get_collection_info(mica_db *db, const char *name,
                             mica_collection_info *out, mica_err *err);

/* Default time-to-live applied to records inserted without an explicit
 * expiry.  0 disables the default.  Existing records are unaffected. */
int mica_collection_set_ttl(mica_db *db, const char *name, uint64_t ttl_ms, mica_err *err);

/* ------------------------------------------------------------------------
 * CRUD
 *
 * Every write runs inside a transaction: implicitly (one transaction per
 * call, committed on return) or explicitly (see mica_txn_begin).  All of
 * these functions are atomic - a failure leaves the database unchanged.
 * --------------------------------------------------------------------- */

/* Insert a new record.  MICA_ERR_DUPLICATE_KEY when the key exists,
 * MICA_ERR_NOT_FOUND when the collection does not.  `doc` is copied. */
int mica_put(mica_db *db, const char *collection, const void *key, size_t key_len,
             const mica_doc *doc, mica_err *err);

/* Insert with an explicit time-to-live in milliseconds (0 = no expiry,
 * unless the collection has a default). */
int mica_put_ttl(mica_db *db, const char *collection, const void *key, size_t key_len,
                 const mica_doc *doc, uint64_t ttl_ms, mica_err *err);

/* Replace an existing record.  MICA_ERR_NOT_FOUND when the key is absent. */
int mica_update(mica_db *db, const char *collection, const void *key, size_t key_len,
                const mica_doc *doc, mica_err *err);

/* Insert or replace. */
int mica_upsert(mica_db *db, const char *collection, const void *key, size_t key_len,
                const mica_doc *doc, mica_err *err);

/* Remove a record.  MICA_ERR_NOT_FOUND when the key is absent. */
int mica_delete(mica_db *db, const char *collection, const void *key, size_t key_len,
                mica_err *err);

/* Fetch a record.  *out receives a document owned by the caller (release
 * with mica_doc_free) or NULL when the key is absent, in which case
 * MICA_ERR_NOT_FOUND is returned.  Expired records are treated as absent. */
int mica_get(mica_db *db, const char *collection, const void *key, size_t key_len,
             mica_doc **out, mica_err *err);

/* 1 when a live record exists, 0 otherwise (MICA_OK either way). */
int mica_exists(mica_db *db, const char *collection, const void *key, size_t key_len,
                int *exists, mica_err *err);

/* Number of live records in a collection. */
int mica_count(mica_db *db, const char *collection, uint64_t *count, mica_err *err);

/* Lower level record access: the payload is the native binary document
 * produced by mica_doc_encode().  Avoids decoding for callers that only
 * copy or forward records.  *data is owned by the caller (mica_free).
 * *expire_at receives the absolute expiry in milliseconds or 0. */
int mica_get_raw(mica_db *db, const char *collection, const void *key, size_t key_len,
                 void **data, size_t *len, int64_t *expire_at, mica_err *err);

/* Insert or replace a raw record.  The payload is validated (it must be a
 * well formed MicaDoc v1 buffer) but never re-encoded.  expire_at == 0
 * means "no expiry". */
int mica_put_raw(mica_db *db, const char *collection, const void *key, size_t key_len,
                 const void *data, size_t len, int64_t expire_at, mica_err *err);

/* Batch operations.  The whole batch runs in one transaction: either all
 * records are applied or none.  Order of application is the array order.
 *  - put_many:     fails with MICA_ERR_DUPLICATE_KEY on the first clash.
 *  - upsert_many:  inserts or replaces.
 *  - delete_many:  missing keys are skipped silently.
 *  - get_many:     *docs receives n document pointers (NULL when absent);
 *                  *found (optional) receives 1/0 per key.  Release each
 *                  non-NULL document with mica_doc_free. */
int mica_put_many(mica_db *db, const char *collection, const mica_record *records,
                  size_t count, mica_err *err);
int mica_upsert_many(mica_db *db, const char *collection, const mica_record *records,
                     size_t count, mica_err *err);
int mica_delete_many(mica_db *db, const char *collection, const mica_key *keys,
                     size_t count, mica_err *err);
int mica_get_many(mica_db *db, const char *collection, const mica_key *keys,
                  size_t count, mica_doc **docs, int *found, mica_err *err);

/* ------------------------------------------------------------------------
 * Time to live
 * --------------------------------------------------------------------- */

/* Set (expire_at_ms > 0) or clear (0) the absolute expiry of a record.
 * MICA_ERR_NOT_FOUND when the key is absent. */
int mica_set_expiry(mica_db *db, const char *collection, const void *key, size_t key_len,
                    int64_t expire_at_ms, mica_err *err);

/* Absolute expiry of a record, 0 when it never expires. */
int mica_get_expiry(mica_db *db, const char *collection, const void *key, size_t key_len,
                    int64_t *expire_at_ms, mica_err *err);

/* Delete expired records, oldest first, at most `max_records` of them
 * (0 = all).  *removed receives the number deleted.  Cleanup walks the
 * per-collection expiry index, so its cost is proportional to the number
 * of expired records, not to the size of the database.  Runs in one
 * transaction. */
int mica_expire(mica_db *db, size_t max_records, size_t *removed, mica_err *err);

/* ------------------------------------------------------------------------
 * Transactions
 *
 * Isolation: a transaction sees its own uncommitted writes; concurrent
 * readers see the last committed state (they never observe partial
 * transactions).  Readers are never blocked by a writer and a writer is
 * never blocked by readers except for the duration of a single call.
 *
 * Only one write transaction may be open at a time; a second
 * mica_txn_begin() returns MICA_ERR_BUSY.  Reads from other threads keep
 * working while a transaction is open.
 *
 * Nested mica_txn_begin() calls from the owning thread return
 * MICA_ERR_TXN_ACTIVE.  A transaction that is neither committed nor rolled
 * back is rolled back by mica_close().
 * --------------------------------------------------------------------- */
int mica_txn_begin(mica_db *db, mica_err *err);
int mica_txn_commit(mica_db *db, mica_err *err);
int mica_txn_rollback(mica_db *db, mica_err *err);

/* 1 when a write transaction is open on this handle, else 0. */
int mica_txn_active(mica_db *db);

/* ------------------------------------------------------------------------
 * Secondary indexes
 *
 * Indexes are created explicitly: each one costs an extra B+ tree entry
 * per write and extra pages, and is only worth its cost when queries
 * filter or sort on that field.  Indexes are ordered (B+ tree) and support
 * equality and range lookups; they are persisted in the catalog and
 * maintained automatically by every insert/update/delete.
 *
 * A field that is missing from a document is indexed as NULL.  For a
 * UNIQUE index, NULL and missing fields are not indexed at all, so any
 * number of documents may omit the field.  Values of type ARRAY or OBJECT
 * cannot be indexed: writing such a document returns
 * MICA_ERR_NOT_INDEXABLE.
 * --------------------------------------------------------------------- */
int mica_index_create(mica_db *db, const char *collection, const char *name,
                      const char *path, int unique, mica_err *err);

/* Drop an index and release its pages.  MICA_ERR_NOT_FOUND when unknown. */
int mica_index_drop(mica_db *db, const char *collection, const char *name, mica_err *err);

int mica_index_list(mica_db *db, const char *collection, char ***names, size_t *count,
                    mica_err *err);

typedef struct mica_index_info {
    char     name[MICA_MAX_NAME + 1];
    char     path[MICA_MAX_FIELD_NAME + 1];
    int      unique;
    uint64_t entries;
} mica_index_info;

int mica_get_index_info(mica_db *db, const char *collection, const char *name,
                        mica_index_info *out, mica_err *err);

/* ------------------------------------------------------------------------
 * Query engine
 *
 * A query is a filter tree plus optional sort / limit / offset /
 * projection.  The planner picks an index when the filter restricts an
 * indexed field, and otherwise scans the collection in primary key order.
 * --------------------------------------------------------------------- */
typedef enum mica_cmp_op {
    MICA_OP_EQ  = 0,
    MICA_OP_NE  = 1,
    MICA_OP_GT  = 2,
    MICA_OP_LT  = 3,
    MICA_OP_GTE = 4,
    MICA_OP_LTE = 5
} mica_cmp_op;

typedef struct mica_cond mica_cond;

/* Comparison against a field addressed by a dotted path.  The value is
 * copied.  Returns NULL on allocation failure or invalid arguments. */
mica_cond *mica_cond_cmp(mica_cmp_op op, const char *path, const mica_value *value);

/* Convenience wrappers around mica_cond_cmp(). */
mica_cond *mica_cond_eq(const char *path, const mica_value *value);
mica_cond *mica_cond_ne(const char *path, const mica_value *value);
mica_cond *mica_cond_gt(const char *path, const mica_value *value);
mica_cond *mica_cond_lt(const char *path, const mica_value *value);
mica_cond *mica_cond_gte(const char *path, const mica_value *value);
mica_cond *mica_cond_lte(const char *path, const mica_value *value);

/* Field existence test (exists != 0 -> the path must resolve). */
mica_cond *mica_cond_exists(const char *path, int exists);

/* Boolean combinators.  Each TAKES OWNERSHIP of its operands (they are
 * freed even when the combinator fails) and returns a new condition. */
mica_cond *mica_cond_and(mica_cond *a, mica_cond *b);
mica_cond *mica_cond_or(mica_cond *a, mica_cond *b);
mica_cond *mica_cond_not(mica_cond *a);

void mica_cond_free(mica_cond *cond);

typedef struct mica_query mica_query;

mica_query *mica_query_new(void);
void        mica_query_free(mica_query *query);

/* Install the filter (TAKES OWNERSHIP of `cond`; NULL clears it). */
int mica_query_set_filter(mica_query *query, mica_cond *cond);

/* Sort by a field path.  Missing fields sort as NULL.  The path is copied. */
int mica_query_set_sort(mica_query *query, const char *path, int descending);

/* Maximum number of results (0 = unlimited) and number of leading results
 * to skip. */
int mica_query_set_limit(mica_query *query, size_t limit);
int mica_query_set_offset(mica_query *query, size_t offset);

/* Restrict the returned documents to the given paths (copied).  A
 * projection may not be combined with sorting on a path that is not
 * projected; the engine handles this transparently by sorting before
 * projecting. */
int mica_query_set_projection(mica_query *query, const char *const *paths, size_t count);

typedef struct mica_cursor mica_cursor;

/* Run a query.  *out receives a cursor the caller closes with
 * mica_cursor_close().  The cursor holds no lock between calls, so other
 * threads may read and write while it is open; each step observes a
 * consistent snapshot. */
int mica_find(mica_db *db, const char *collection, const mica_query *query,
              mica_cursor **out, mica_err *err);

/* Iterate every record of a collection in primary key order. */
int mica_scan(mica_db *db, const char *collection, mica_cursor **out, mica_err *err);

/* Iterate a primary key range.  `start`/`end` may be NULL for unbounded;
 * flags is a combination of MICA_RANGE_INCL_START and MICA_RANGE_INCL_END. */
#define MICA_RANGE_INCL_START 1u
#define MICA_RANGE_INCL_END   2u

int mica_scan_range(mica_db *db, const char *collection, const mica_key *start,
                    const mica_key *end, unsigned flags, mica_cursor **out,
                    mica_err *err);

/* Fetch the next result.
 *  - MICA_OK:   *key (borrowed, valid until the next call on this cursor)
 *               and *doc (OWNED by the caller, free with mica_doc_free).
 *  - MICA_DONE: no more results; *doc is set to NULL.
 *  - other:     an error; the cursor must still be closed.
 * `key` may be NULL when the caller does not need the primary key. */
int mica_cursor_next(mica_cursor *cursor, mica_key *key, mica_doc **doc, mica_err *err);

void mica_cursor_close(mica_cursor *cursor);

/* ------------------------------------------------------------------------
 * Maintenance
 * --------------------------------------------------------------------- */

/* Rewrite the database into a densely packed file: dead space is reclaimed,
 * expired records and dropped data disappear, and the file shrinks to the
 * minimum that holds the live data.  Streaming - memory use stays bounded
 * by the page cache.  No transaction may be open.  The new file replaces
 * the old one atomically. */
int mica_compact(mica_db *db, mica_err *err);

/* Write a consistent backup of the database to `path`.  The backup is a
 * self contained file with its own signature, version, page count and
 * trailing checksum; it is written while holding the writer lock so it
 * always represents a committed state. */
int mica_backup(mica_db *db, const char *path, mica_err *err);

/* Restore a backup produced by mica_backup() into a new database file at
 * `db_path` (which must not exist).  Validates the backup signature,
 * version, per page checksums and trailing checksum, then runs a full
 * integrity check on the restored file and removes it if that fails. */
int mica_restore(const char *backup_path, const char *db_path, mica_err *err);

typedef struct mica_check_report {
    int      ok;                     /* 1 when no problem was found */
    uint64_t pages_checked;
    uint64_t pages_corrupt;          /* bad checksum / bad header */
    uint64_t btree_errors;
    uint64_t record_errors;
    uint64_t index_errors;
    uint64_t meta_errors;
    uint64_t leaked_pages;           /* pages owned by nothing */
    uint64_t records_checked;
    uint64_t index_entries_checked;
    uint64_t collections_checked;
    int      wal_pending;            /* committed WAL records not checkpointed */
    char   **messages;               /* human readable findings */
    size_t   message_count;
} mica_check_report;

/* Verify the whole database: page checksums, page references, free list,
 * catalog, every B+ tree (ordering, depth, leaf chain, cell bounds),
 * record decoding, overflow chains and index/record agreement.  The check
 * is read only and never repairs anything.  *report must be released with
 * mica_check_report_free(). */
int mica_check(mica_db *db, mica_check_report *report, mica_err *err);
void mica_check_report_free(mica_check_report *report);

/* ------------------------------------------------------------------------
 * Change feed
 *
 * When changefeed_max > 0 every committed insert/update/delete appends a
 * record to an internal change log with a monotonically increasing
 * sequence number.  The log keeps the newest changefeed_max records and
 * drops older ones, so retention is bounded and the oldest entries
 * disappear first.  The log is part of the same transaction as the data
 * change, so it can never disagree with it.
 * --------------------------------------------------------------------- */
typedef enum mica_change_op {
    MICA_CHANGE_INSERT = 1,
    MICA_CHANGE_UPDATE = 2,
    MICA_CHANGE_DELETE = 3
} mica_change_op;

typedef struct mica_change {
    uint64_t seq;
    int      op;                 /* mica_change_op */
    int64_t  timestamp_ms;
    char    *collection;         /* owned */
    void    *key;                /* owned */
    size_t   key_len;
    void    *doc;                /* owned encoded document, NULL for DELETE */
    size_t   doc_len;
} mica_change;

/* Read up to `max` changes with sequence > after_seq, oldest first.
 * *changes receives a malloc'd array released with mica_changes_free(). */
int mica_changes_read(mica_db *db, uint64_t after_seq, size_t max, mica_change **changes,
                      size_t *count, mica_err *err);
void mica_changes_free(mica_change *changes, size_t count);

/* Sequence number of the newest change (0 when the log is empty). */
int mica_changes_last_seq(mica_db *db, uint64_t *seq, mica_err *err);

/* Change the retention limit.  A limit of 0 disables the change feed and
 * discards the log. */
int mica_changes_set_max(mica_db *db, size_t max, mica_err *err);

/* ------------------------------------------------------------------------
 * JSON interoperability
 *
 * The native binary format remains the storage format; these helpers only
 * move data in and out of it.
 * --------------------------------------------------------------------- */

/* Export a collection as JSON Lines (one document per line).  Each line
 * carries the primary key in the "_id" field.  Expired records are
 * skipped. */
int mica_export_json(mica_db *db, const char *collection, const char *path,
                     mica_err *err);

/* Import JSON Lines or a single JSON array of objects into a collection.
 * The primary key comes from the "_id" field when present, otherwise a
 * unique key is generated.  The whole import runs in one transaction.
 * *imported receives the number of documents written. */
int mica_import_json(mica_db *db, const char *collection, const char *path,
                     size_t *imported, mica_err *err);

#ifdef __cplusplus
}
#endif

#endif /* MICA_H */
