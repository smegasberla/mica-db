/*
 * mica_internal.h - shared internal declarations for MicaDB.
 *
 * Nothing in this header is part of the public API.
 *
 * Layout of this file:
 *   1. portability helpers (endian access, overflow checks, errors)
 *   2. memory helpers (tracked allocator, growable buffer, arena)
 *   3. platform layer
 *   4. on-disk page layout
 *   5. pager (file + bounded page cache + copy-on-write working set)
 *   6. write ahead log
 *   7. B+ tree
 *   8. documents / values / codec / index keys
 *   9. catalog
 *  10. database handle and transactions
 *  11. query engine
 *  12. maintenance (integrity, backup, compaction), JSON, CLI helpers
 */
#ifndef MICA_INTERNAL_H
#define MICA_INTERNAL_H

/* printf-style checking on the variadic helpers, where the compiler can. */
#if defined(__GNUC__) || defined(__clang__)
#define MICA_PRINTF(fmt_index, arg_index) \
    __attribute__((format(printf, fmt_index, arg_index)))
#else
#define MICA_PRINTF(fmt_index, arg_index)
#endif

/* Feature test macros must be visible before the first system header:
 * pthreads, flock(), pread()/pwrite() and fsync() all need them. */
#ifndef _POSIX_C_SOURCE
#  define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#  define _DEFAULT_SOURCE 1
#endif
#ifndef _DARWIN_C_SOURCE
#  define _DARWIN_C_SOURCE 1
#endif

#include "mica.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#  define MICA_LIKELY(x)   __builtin_expect(!!(x), 1)
#  define MICA_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define MICA_LIKELY(x)   (x)
#  define MICA_UNLIKELY(x) (x)
#endif

/* =========================================================================
 * 1. Portability helpers
 * ====================================================================== */

/* Explicit little-endian accessors: the file format is endian independent
 * because every field is encoded through these helpers. */
static inline uint16_t mica_rd16(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}
static inline uint32_t mica_rd32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
           ((uint32_t)b[3] << 24);
}
static inline uint64_t mica_rd64(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint64_t)mica_rd32(b) | ((uint64_t)mica_rd32(b + 4) << 32);
}
static inline void mica_wr16(void *p, uint16_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xff);
    b[1] = (uint8_t)(v >> 8);
}
static inline void mica_wr32(void *p, uint32_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xff);
    b[1] = (uint8_t)((v >> 8) & 0xff);
    b[2] = (uint8_t)((v >> 16) & 0xff);
    b[3] = (uint8_t)((v >> 24) & 0xff);
}
static inline void mica_wr64(void *p, uint64_t v) {
    uint8_t *b = (uint8_t *)p;
    mica_wr32(b, (uint32_t)(v & 0xffffffffu));
    mica_wr32(b + 4, (uint32_t)(v >> 32));
}

/* Byte-wise comparison with length tie break: the ordering used by every
 * B+ tree key in the engine. */
static inline int mica_keycmp(const void *a, size_t alen, const void *b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    int c = n ? memcmp(a, b, n) : 0;
    if (c) return c;
    if (alen == blen) return 0;
    return alen < blen ? -1 : 1;
}

/* Overflow safe arithmetic.  Return 1 when the operation overflows. */
static inline int mica_add_ovf(size_t a, size_t b, size_t *out) {
    if (a > SIZE_MAX - b) return 1;
    *out = a + b;
    return 0;
}
static inline int mica_mul_ovf(size_t a, size_t b, size_t *out) {
    if (a != 0 && b > SIZE_MAX / a) return 1;
    *out = a * b;
    return 0;
}

/* Record an error.  Always returns `code` so callers can `return
 * mica_err_set(...)`.  `err` may be NULL. */
int mica_err_set(mica_err *err, int code, const char *fmt, ...) MICA_PRINTF(3, 4);

/* =========================================================================
 * 2. Memory helpers
 * ====================================================================== */

void *mica_malloc(size_t size);
void *mica_calloc(size_t count, size_t size);
void *mica_realloc(void *ptr, size_t size);
void  mica_mfree(void *ptr);
char *mica_strdup(const char *s);
char *mica_strndup(const char *s, size_t len);
uint64_t mica_mem_used(void);

/* Growable byte buffer.  All appends are overflow checked; on allocation
 * failure the buffer is marked `oom` and further appends are ignored, so
 * callers may batch several appends and check once. */
typedef struct mica_buf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      oom;
} mica_buf;

void mica_buf_init(mica_buf *b);
void mica_buf_free(mica_buf *b);
void mica_buf_reset(mica_buf *b);
int  mica_buf_reserve(mica_buf *b, size_t extra);
int  mica_buf_append(mica_buf *b, const void *data, size_t len);
int  mica_buf_append_u8(mica_buf *b, uint8_t v);
int  mica_buf_append_u16(mica_buf *b, uint16_t v);
int  mica_buf_append_u32(mica_buf *b, uint32_t v);
int  mica_buf_append_u64(mica_buf *b, uint64_t v);
int  mica_buf_append_str(mica_buf *b, const char *s);
int  mica_buf_append_zeros(mica_buf *b, size_t n);
/* Detach the buffer contents: *out receives the malloc'd block (may be NULL
 * when empty) and the buffer is reset. */
void mica_buf_detach(mica_buf *b, void **out, size_t *len);

/* Bump allocator for short lived, per-operation data (query evaluation,
 * decoding scratch, JSON parsing).  One mica_arena_free() releases
 * everything; individual allocations cannot be freed. */
typedef struct mica_arena_chunk {
    struct mica_arena_chunk *next;
    size_t used;
    size_t cap;
} mica_arena_chunk;

typedef struct mica_arena {
    mica_arena_chunk *head;
    size_t total;
} mica_arena;

void  mica_arena_init(mica_arena *a);
void *mica_arena_alloc(mica_arena *a, size_t size);
void *mica_arena_calloc(mica_arena *a, size_t size);
void  mica_arena_free(mica_arena *a);

/* =========================================================================
 * 3. Platform layer
 * ====================================================================== */

int  mica_os_open_rw(const char *path, int create, int *fd, mica_err *err);
int  mica_os_open_ro(const char *path, int *fd, mica_err *err);
int  mica_os_close(int fd);
int  mica_os_pread(int fd, void *buf, size_t len, uint64_t off, mica_err *err);
int  mica_os_pwrite(int fd, const void *buf, size_t len, uint64_t off, mica_err *err);
int  mica_os_fsync(int fd, mica_err *err);
int  mica_os_ftruncate(int fd, uint64_t size, mica_err *err);
int  mica_os_fsize(int fd, uint64_t *size, mica_err *err);
int  mica_os_lock(int fd, int exclusive, mica_err *err);
void mica_os_unlock(int fd);
int  mica_os_sync_dir(const char *path, mica_err *err);
int  mica_os_rename(const char *from, const char *to, mica_err *err);
int  mica_os_unlink(const char *path);
int  mica_os_exists(const char *path, int *exists);
int  mica_os_mkstemp_path(char *path_buf, size_t buf_len, int *fd);
int64_t mica_now_ms(void);
void  mica_sleep_ms(unsigned ms);
uint32_t mica_crc32(uint32_t crc, const void *data, size_t len);
void  mica_random_bytes(void *out, size_t len);
/* Write a scatter/gather list completely (handles short writes). */
int  mica_os_writev(int fd, const void *iov, int iovcnt, mica_err *err);
int  mica_os_pwritev(int fd, const void *iov, int iovcnt, uint64_t offset,
                     mica_err *err);

#ifdef MICA_FAULT_INJECTION
/* Test-only hooks.  Enabled by building with -DMICA_FAULT_INJECTION. */
void mica_fi_reset(void);
void mica_fi_crash_after_writes(long n);   /* _exit() on the n-th write */
void mica_fi_fail_after_writes(long n);    /* EIO on the n-th write */
void mica_fi_crash_after_fsyncs(long n);
long mica_fi_write_count(void);
#endif

/* =========================================================================
 * 4. On-disk page layout
 *
 * Every page starts with a 40 byte header.  All multi byte fields are
 * little-endian.  The checksum covers bytes [4, page_size).
 *
 *   off  size  field
 *     0     4  crc32 of bytes [4, page_size)
 *     4     2  page type
 *     6     2  flags
 *     8     4  cell count (B+ tree) / payload bytes (overflow)
 *    12     4  start offset of the cell content area
 *    16     8  page number (self reference, validated on load)
 *    24     8  next: right sibling (leaf) / leftmost child (internal) /
 *              next overflow page / next free page
 *    32     8  prev: left sibling (leaf), else 0
 *
 * Page 0 additionally carries the database header at offset 40:
 *    40     8  magic "MICADB\0\x1a"
 *    48     4  format version
 *    52     4  page size
 *    56     8  page count
 *    64     8  free list head page (0 = empty)
 *    72     8  free list length
 *    80     8  catalog tree root page
 *    88     8  change log tree root page (0 = none)
 *    96     8  last change sequence number
 *   104     8  retained change records
 *   112     8  reserved (must be zero)
 *   120     8  database id: a random value written at creation and repeated
 *              in the write-ahead log header, so a log that belongs to some
 *              other database file can never be replayed into this one
 * ====================================================================== */
#define MICA_PH_CRC       0
#define MICA_PH_TYPE      4
#define MICA_PH_FLAGS     6
#define MICA_PH_NCELL     8
#define MICA_PH_CELLSTART 12
#define MICA_PH_PGNO      16
#define MICA_PH_NEXT      24
#define MICA_PH_PREV      32
#define MICA_PH_SIZE      40

#define MICA_PT_FREE      0
#define MICA_PT_HEADER    1
#define MICA_PT_INTERNAL  2
#define MICA_PT_LEAF      3
#define MICA_PT_OVERFLOW  4

#define MICA_HDR_MAGIC        40
#define MICA_HDR_VERSION      48
#define MICA_HDR_PAGESIZE     52
#define MICA_HDR_PAGECOUNT    56
#define MICA_HDR_FREEHEAD     64
#define MICA_HDR_FREECOUNT    72
#define MICA_HDR_CATROOT      80
#define MICA_HDR_CHANGEROOT   88
#define MICA_HDR_CHANGESEQ    96
#define MICA_HDR_CHANGECOUNT 104
#define MICA_HDR_RESERVED    112
#define MICA_HDR_DBID        120   /* random id binding a WAL to this database */
#define MICA_HDR_END         128

#define MICA_MAGIC_BYTES "MICADB\x00\x1a"
#define MICA_MAGIC_LEN   8

#define MICA_MIN_PAGE_SIZE 512u
#define MICA_MAX_PAGE_SIZE 65536u
#define MICA_DEFAULT_PAGE_SIZE 4096u
#define MICA_DEFAULT_CACHE_BYTES (4u * 1024u * 1024u)
#define MICA_DEFAULT_CHECKPOINT_BYTES (4u * 1024u * 1024u)
#define MICA_DEFAULT_CHANGEFEED_MAX 1000u

/* Largest key and largest inline cell, both derived from the page size so
 * that a page can always hold at least four cells (splits stay possible). */
#define MICA_MAX_KEY_FOR_PAGE(ps)   ((size_t)(ps) / 4 - 32)
#define MICA_MAX_CELL_FOR_PAGE(ps)  ((size_t)(ps) / 4)

/* Leaf cell:  u32 klen, u32 vlen, [u64 ovf_head, u32 ovf_total], key, value
 *             vlen == 0xffffffff marks an overflow value.
 * Internal cell: u32 klen, u64 child, key */
#define MICA_LEAF_HDR      8
#define MICA_LEAF_OVF_HDR  20
#define MICA_INT_CELL_HDR  12
#define MICA_OVF_MAX       0xffffffffu

/* =========================================================================
 * 5. Pager
 * ====================================================================== */

typedef struct mica_page {
    uint64_t pgno;
    uint8_t *data;
    struct mica_page *hnext;      /* hash chain */
    struct mica_page *lru_prev;   /* committed LRU list */
    struct mica_page *lru_next;
    int32_t  pin;                 /* outstanding pins */
    uint8_t  dirty;               /* committed page that must reach the file */
    uint8_t  orphan;              /* removed from the cache while pinned */
    uint8_t  working;             /* member of the working set */
    uint8_t  in_lru;
} mica_page;

typedef struct mica_wal mica_wal;

typedef struct mica_pager {
    int       fd;
    char     *path;
    uint32_t  page_size;
    uint64_t  file_pages;         /* pages currently present in the file */
    uint64_t  db_id;              /* 0 while the file is still empty */
    int       read_only;

    /* committed cache */
    mica_page **chash;
    size_t      chash_size;
    mica_page  *lru_head;
    mica_page  *lru_tail;
    size_t      n_committed;
    size_t      cache_limit;      /* in pages */

    /* working set (copy-on-write, private to the open transaction) */
    mica_page **whash;
    size_t      whash_size;
    size_t      n_working;
    uint64_t    working_txn;      /* 0 when no transaction owns the set */

    /* recycled page frames, so eviction does not churn the allocator */
    mica_page  *spare;
    size_t      n_spare;
    size_t      spare_limit;

    mica_wal *wal;                /* synced before committed pages are written */

    uint64_t hits, misses, evictions;
    uint64_t bytes_read, bytes_written;

    pthread_mutex_t mu;           /* guards every field above */
} mica_pager;

/* Views.  The working view is only valid while a transaction is open and
 * only for the thread that owns it. */
#define MICA_VIEW_COMMITTED 0
#define MICA_VIEW_WORKING   1

/* Open the file, take the advisory lock and size the caches.  The header is
 * NOT validated yet: WAL recovery has to run first, because a crash can
 * leave a torn page 0 whose only good copy is in the log. */
int  mica_pager_open(const char *path, const mica_config *cfg, mica_pager **out,
                     mica_err *err);
/* Validate page 0 and adopt its counters (after recovery). */
int  mica_pager_load(mica_pager *p, mica_err *err);
/* Write a fresh database: header page plus an empty catalog root. */
int  mica_pager_create(mica_pager *p, mica_err *err);
int  mica_pager_close(mica_pager *p, mica_err *err);

/* Pin a page for reading.  In the working view a missing page is fetched
 * from the committed cache/file and copied into the working set. */
int  mica_pager_get(mica_pager *p, uint64_t pgno, int working, mica_page **out,
                    mica_err *err);
/* Pin a page for modification.  Working view only: the page is copied into
 * the working set on first touch and the copy is marked dirty. */
int  mica_pager_get_write(mica_pager *p, uint64_t pgno, mica_page **out, mica_err *err);
/* Allocate a fresh zeroed page in the working set (takes it off the free
 * list, or extends the database) and pin it. */
int  mica_pager_new_page(mica_pager *p, mica_page **out, mica_err *err);
/* Return a page to the free list.  `pg` must be a pinned working page; it
 * is unpinned by this call. */
int  mica_pager_free_page(mica_pager *p, mica_page *pg, mica_err *err);
void mica_pager_put(mica_pager *p, mica_page *pg);

/* Write every dirty committed page and fsync the file. */
int  mica_pager_flush(mica_pager *p, mica_err *err);
/* Write a page straight to the file (used by WAL recovery). */
int  mica_pager_write_raw(mica_pager *p, uint64_t pgno, const uint8_t *data,
                          mica_err *err);
/* Discard the working set (rollback). */
void mica_pager_working_discard(mica_pager *p);
/* Number of pages in the working set. */
size_t mica_pager_working_count(mica_pager *p);
/* Number of dirty pages in the working set. */
size_t mica_pager_working_dirty(mica_pager *p);
/* Commit the working set: every dirty page is appended to the WAL, a commit
 * record follows, then the pages become the committed versions. */
int  mica_pager_working_commit(mica_pager *p, uint64_t txn_id, int sync_wal,
                               mica_err *err);
/* Begin a transaction on the pager (resets the working set ownership). */
void mica_pager_working_begin(mica_pager *p, uint64_t txn_id);
/* Write every dirty working page straight to the file, fsync, and drop the
 * working set without logging anything.  Only safe for throwaway files (a
 * compaction target): there is no log to recover from if the process dies. */
int  mica_pager_working_writeout(mica_pager *p, mica_err *err);
/* Snapshot of the cache counters (takes the pager mutex). */
void mica_pager_stats(mica_pager *p, uint64_t *hits, uint64_t *misses,
                      uint64_t *evictions, uint64_t *pages, uint64_t *bytes);

/* Page helpers. */
static inline uint8_t *mica_page_data(mica_page *pg) { return pg->data; }
static inline uint32_t mica_page_type(const mica_page *pg) {
    return mica_rd16(pg->data + MICA_PH_TYPE);
}
static inline uint32_t mica_page_ncell(const mica_page *pg) {
    return mica_rd32(pg->data + MICA_PH_NCELL);
}
static inline uint64_t mica_page_next(const mica_page *pg) {
    return mica_rd64(pg->data + MICA_PH_NEXT);
}
static inline uint64_t mica_page_prev(const mica_page *pg) {
    return mica_rd64(pg->data + MICA_PH_PREV);
}
void mica_page_set_crc(mica_page *pg, uint32_t page_size);
int  mica_page_verify(const uint8_t *data, uint32_t page_size, uint64_t expect_pgno,
                      mica_err *err);

/* Header field access through a pinned page 0. */
static inline uint64_t mica_hdr_u64(const mica_page *pg, size_t off) {
    return mica_rd64(pg->data + off);
}
static inline void mica_hdr_set_u64(mica_page *pg, size_t off, uint64_t v) {
    mica_wr64(pg->data + off, v);
}

/* =========================================================================
 * 6. Write ahead log
 *
 * File layout:
 *    0  8  magic "MICAWAL\0"
 *    8  4  format version
 *   12  4  page size
 *   16  8  database id (must match the main file's header)
 *   24  4  crc32 of bytes [0,24)
 *   28  4  reserved
 *   32  .. records
 *
 * Record (32 byte header + payload):
 *    0  4  record magic 0x4d524543 ("MREC")
 *    4  4  type (1 = page image, 2 = commit)
 *    8  4  payload length
 *   12  4  crc32 over bytes [0,12) + [16,32) + payload
 *   16  8  transaction id
 *   24  8  page number (page records) / page count (commit records)
 * ====================================================================== */
#define MICA_WAL_MAGIC     "MICAWAL\x00"
#define MICA_WAL_HDR_SIZE  32
#define MICA_WAL_REC_HDR   32
#define MICA_WAL_REC_MAGIC 0x4d524543u
#define MICA_WAL_REC_PAGE   1u
#define MICA_WAL_REC_COMMIT 2u
#define MICA_WAL_VERSION    1u

struct mica_wal {
    int      fd;
    char    *path;
    uint32_t page_size;
    uint64_t db_id;
    uint64_t size;          /* logical size in bytes */
    uint64_t records;       /* records appended since the last truncation */
    uint64_t committed;     /* commit records since the last truncation */
    int      synced;        /* everything appended so far is fsynced */
    int      opened;
};

/* Build "<db_path>-wal" (malloc'd, caller frees with mica_mfree). */
char *mica_wal_path(const char *db_path);
/* `db_id` is the identifier of the database this log belongs to; a log whose
 * header carries a different id is stale and must not be replayed. */
int  mica_wal_open(const char *db_path, uint32_t page_size, uint64_t db_id, int create,
                   mica_wal **out, mica_err *err);
void mica_wal_close(mica_wal *w);
/* Replay every committed transaction into the main file, fsync, then
 * truncate the log.  Returns MICA_OK, or MICA_ERR_CORRUPT when the log
 * contains a record that cannot be trusted (the log is then left alone). */
int  mica_wal_recover(mica_wal *w, mica_pager *p, mica_err *err);
int  mica_wal_append_commit(mica_wal *w, mica_page **pages, size_t npages,
                            uint64_t txn_id, int sync, mica_err *err);
int  mica_wal_sync(mica_wal *w, mica_err *err);
int  mica_wal_truncate(mica_wal *w, mica_err *err);
uint64_t mica_wal_size(mica_wal *w);
/* Inspect a WAL without replaying it (used by diagnostics). */
int  mica_wal_inspect(const char *db_path, uint32_t page_size, mica_wal_info *out,
                      mica_err *err);

/* =========================================================================
 * 7. B+ tree
 *
 * Keys are compared byte-wise (mica_keycmp).  Values live in the leaf
 * cells, either inline or in a chain of overflow pages.  A tree never
 * contains duplicate keys.
 * ====================================================================== */
typedef struct mica_btree {
    mica_pager *pager;
    int         working;
    uint64_t    root;      /* 0 = empty tree (no root page yet) */
} mica_btree;

int mica_bt_get(mica_btree *t, const void *key, size_t klen, mica_buf *out, int *found,
                mica_err *err);
int mica_bt_put(mica_btree *t, const void *key, size_t klen, const void *val,
                size_t vlen, mica_err *err);
int mica_bt_del(mica_btree *t, const void *key, size_t klen, int *deleted, mica_err *err);
/* Release every page of a tree (leaves, internal nodes, overflow chains)
 * back to the free list.  Used when a collection or index is dropped. */
int mica_bt_free_tree(mica_btree *t, mica_err *err);

/* Cursor over a tree.  It pins the search path; pins are released by
 * mica_bt_cursor_close() or by the next seek. */
typedef struct mica_bt_cursor {
    mica_pager *pager;
    int         working;
    uint64_t    root;
    mica_page  *leaf;      /* pinned current leaf, NULL when unpositioned */
    uint32_t    slot;
    int         valid;     /* positioned on a cell */
    int         started;
} mica_bt_cursor;

int  mica_bt_cursor_open(mica_btree *t, mica_bt_cursor *c, mica_err *err);
int  mica_bt_cursor_first(mica_bt_cursor *c, mica_err *err);
int  mica_bt_cursor_last(mica_bt_cursor *c, mica_err *err);
int  mica_bt_cursor_seek_ge(mica_bt_cursor *c, const void *key, size_t klen,
                            mica_err *err);
int  mica_bt_cursor_seek_le(mica_bt_cursor *c, const void *key, size_t klen,
                            mica_err *err);
int  mica_bt_cursor_next(mica_bt_cursor *c, mica_err *err);  /* MICA_DONE at the end */
int  mica_bt_cursor_prev(mica_bt_cursor *c, mica_err *err);
int  mica_bt_cursor_key(mica_bt_cursor *c, const void **key, size_t *klen, mica_err *err);
int  mica_bt_cursor_value(mica_bt_cursor *c, mica_buf *out, mica_err *err);
void mica_bt_cursor_close(mica_bt_cursor *c);

/* Structural verification used by mica_check().  Reports problems through
 * the callback and returns the number of records walked. */
typedef int (*mica_bt_visit_fn)(const void *key, size_t klen, const void *val,
                                size_t vlen, void *ctx, mica_err *err);
int mica_bt_verify(mica_btree *t, mica_bt_visit_fn visit, void *ctx,
                   uint64_t *records, mica_err *err);

/* =========================================================================
 * 8. Documents, values, codec, index keys
 * ====================================================================== */

struct mica_doc {
    mica_field *fields;
    size_t      count;
    size_t      cap;
};

/* Internal record layout stored as the primary tree value:
 *   u8 flags (bit0 = has expiry)
 *   u64 expire_at_ms (only when bit0 is set)
 *   encoded document */
#define MICA_REC_FLAG_EXPIRE 0x01

int mica_value_cmp(const mica_value *a, const mica_value *b);
const mica_value *mica_doc_lookup(const mica_doc *doc, const char *key, size_t klen);
const mica_value *mica_path_resolve(const mica_doc *doc, const char *path, size_t len);
int  mica_doc_field_set(mica_doc *doc, const char *key, size_t klen, const mica_value *v);

/* Codec (MicaDoc v1). */
int mica_codec_encode_doc(const mica_doc *doc, mica_buf *out, mica_err *err);
int mica_codec_decode_doc(const uint8_t *data, size_t len, mica_doc **out, mica_err *err);
int mica_codec_validate(const uint8_t *data, size_t len, mica_err *err);

/* Index key encoding.  The encoding is order preserving: comparing two
 * encoded values byte-wise yields the same order as mica_value_compare. */
int  mica_idx_encode_value(const mica_value *v, mica_buf *out, mica_err *err);
/* Length of the encoded value prefix inside an index key. */
size_t mica_idx_value_len(const uint8_t *key, size_t klen);
/* Full index key: encoded value + escaped primary key. */
int  mica_idx_encode_key(const mica_value *v, const void *pk, size_t pklen, mica_buf *out,
                         mica_err *err);
/* Append `len` bytes with 0x00 escaped as 0x00 0xFF (order preserving). */
int  mica_idx_append_escaped(mica_buf *out, const void *data, size_t len);

/* JSON. */
int mica_json_parse_doc(const char *text, size_t len, mica_doc **out, mica_err *err);
int mica_json_write_doc(const mica_doc *doc, mica_buf *out, mica_err *err);
int mica_json_write_value(const mica_value *v, mica_buf *out, mica_err *err);

/* =========================================================================
 * 9. Catalog
 *
 * The catalog is a B+ tree keyed by collection name.  Each entry holds the
 * collection's tree roots, counters and its secondary index list.
 * ====================================================================== */
typedef struct mica_index_meta {
    char    *name;
    size_t   name_len;
    char    *path;
    size_t   path_len;
    uint64_t root;
    uint64_t entries;
    uint32_t unique;
    uint32_t kind;          /* MICA_INDEX_ORDERED */
} mica_index_meta;

#define MICA_INDEX_ORDERED 1

typedef struct mica_coll_meta {
    char    *name;
    size_t   name_len;
    uint64_t primary_root;
    uint64_t ttl_root;
    uint64_t doc_count;
    uint64_t ttl_entries;      /* records carrying an expiry */
    uint64_t default_ttl_ms;
    uint32_t flags;
    mica_index_meta *indexes;
    size_t   nindexes;
    int      dropped;       /* working overlay only */
    int      dirty;         /* working overlay only */
    struct mica_coll_meta *next;
} mica_coll_meta;

typedef struct mica_cat_table {
    mica_coll_meta **buckets;
    size_t           nbuckets;
    size_t           count;
} mica_cat_table;

void mica_cat_table_init(mica_cat_table *t);
void mica_cat_table_free(mica_cat_table *t);
mica_coll_meta *mica_cat_table_find(mica_cat_table *t, const char *name, size_t len);
int  mica_cat_table_insert(mica_cat_table *t, mica_coll_meta *m, mica_err *err);
mica_coll_meta *mica_cat_table_remove(mica_cat_table *t, const char *name, size_t len);

void mica_coll_meta_free(mica_coll_meta *m);
mica_coll_meta *mica_coll_meta_clone(const mica_coll_meta *src);
int  mica_cat_encode(const mica_coll_meta *m, mica_buf *out, mica_err *err);
int  mica_cat_decode(const uint8_t *data, size_t len, mica_coll_meta **out, mica_err *err);
mica_index_meta *mica_coll_find_index(mica_coll_meta *m, const char *name, size_t len);
/* Load the whole catalog tree into a table. */
int  mica_cat_load(mica_btree *cat_tree, mica_cat_table *table, mica_err *err);

/* =========================================================================
 * 10. Database handle
 * ====================================================================== */

typedef struct mica_txn_stats {
    uint64_t changes;
} mica_txn_stats;

struct mica_db {
    mica_config  cfg;
    char        *path;
    mica_pager  *pager;
    mica_wal    *wal;
    int          read_only;
    int          open;
    pthread_rwlock_t rw;

    /* transaction state, guarded by `rw` */
    int       txn_active;
    int       txn_explicit;
    pthread_t txn_owner;
    uint64_t  txn_id;
    uint64_t  txn_counter;
    uint64_t  txn_changes;
    mica_cat_table cat;          /* committed catalog */
    mica_cat_table wcat;         /* working overlay */
    uint64_t  commit_version;    /* bumped on every commit */
    uint64_t  working_version;   /* bumped on every working-set change */
    int64_t   last_expire_check;
    uint64_t  cat_root;          /* committed catalog tree root */
    uint64_t  wcat_root;         /* working catalog tree root (valid in a txn) */

    /* counters */
    atomic_uint_fast64_t s_queries;
    atomic_uint_fast64_t s_index_scans;
    atomic_uint_fast64_t s_full_scans;
    atomic_uint_fast64_t s_docs_examined;
    atomic_uint_fast64_t s_results;
    uint64_t s_committed;        /* guarded by the write lock */
    uint64_t s_rolled_back;      /* guarded by the write lock */
    atomic_uint_fast64_t s_expired;
};

/* Internal helpers shared by the core, query and maintenance modules. */
int  mica_db_view(mica_db *db);                 /* view for the calling thread */
int  mica_db_lock_read(mica_db *db, mica_err *err);
int  mica_db_lock_write(mica_db *db, mica_err *err);
void mica_db_unlock(mica_db *db);
int  mica_db_begin_internal(mica_db *db, int explicit_txn, mica_err *err);
int  mica_db_commit_internal(mica_db *db, mica_err *err);
void mica_db_rollback_internal(mica_db *db);
int  mica_db_write_begin(mica_db *db, mica_err *err);  /* begin if needed */
mica_coll_meta *mica_db_coll_find(mica_db *db, int working, const char *name, size_t len);
mica_coll_meta *mica_db_coll_writable(mica_db *db, const char *name, size_t len,
                                      mica_err *err);
int  mica_db_hdr_get(mica_db *db, int working, size_t off, uint64_t *out, mica_err *err);
int  mica_db_hdr_set(mica_db *db, size_t off, uint64_t v, mica_err *err);
int  mica_db_ensure_txn(mica_db *db, mica_err *err);
/* Raw record access used by CRUD, TTL, the query engine and the CLI. */
int  mica_db_record_get(mica_db *db, int working, mica_coll_meta *m, const void *key,
                        size_t klen, mica_buf *out, int64_t *expire_at, int *found,
                        mica_err *err);
/* `view` is an already decoded copy of `doc` when the caller has one; it
 * saves a decode when secondary indexes have to be maintained. */
int  mica_db_record_put(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                        const uint8_t *doc, size_t doc_len, const mica_doc *view,
                        int64_t expire_at, int mode, mica_err *err);
int  mica_db_record_del(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                        int *deleted, mica_err *err);
/* Build the index key one index would store for `doc`.  `*has` is 0 when the
 * record must not appear in the index at all (unique index over a missing or
 * null field).  Shared with compaction, which rebuilds indexes from scratch. */
int  mica_db_index_key_for(const mica_index_meta *ix, const mica_doc *doc,
                           const void *pk, size_t pklen, mica_buf *out, int *has,
                           mica_err *err);
/* Bring every secondary index of `m` in line with a record transition.
 * `old_doc` is NULL for an insert, `new_doc` is NULL for a delete.  Both
 * are decoded documents.  The call validates everything it can before it
 * mutates anything, so a unique violation leaves the transaction untouched. */
int  mica_db_index_apply(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                         const mica_doc *old_doc, const mica_doc *new_doc, mica_err *err);
int  mica_db_ttl_maintain(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                          int64_t old_expire, int64_t new_expire, mica_err *err);
int  mica_db_change_append(mica_db *db, int op, const char *coll, size_t coll_len,
                           const void *key, size_t klen, const uint8_t *doc, size_t doc_len,
                           mica_err *err);
int mica_db_change_trim(mica_db *db, int exact, mica_err *err);
int  mica_db_expire_locked(mica_db *db, size_t max_records, size_t *removed,
                           mica_err *err);
int  mica_db_validate_name(const char *name, size_t len);
int  mica_db_build_record(const uint8_t *doc, size_t doc_len, int64_t expire_at,
                          mica_buf *out, mica_err *err);

/* Write modes for mica_db_record_put. */
#define MICA_WRITE_INSERT 0
#define MICA_WRITE_UPDATE 1
#define MICA_WRITE_UPSERT 2

/* =========================================================================
 * 11. Query engine
 * ====================================================================== */

typedef enum mica_cond_kind {
    MICA_COND_CMP = 0,
    MICA_COND_EXISTS,
    MICA_COND_AND,
    MICA_COND_OR,
    MICA_COND_NOT
} mica_cond_kind;

struct mica_cond {
    int    kind;
    int    op;             /* mica_cmp_op */
    int    exists;
    char  *path;
    size_t path_len;
    mica_value value;
    struct mica_cond *a;
    struct mica_cond *b;
};

struct mica_query {
    mica_cond *filter;
    char      *sort_path;
    size_t     sort_len;
    int        descending;
    size_t     limit;
    size_t     offset;
    char     **proj;
    size_t    *proj_len;
    size_t     nproj;
};

typedef struct mica_sortent {
    uint8_t *sort_key;    /* encoded sort value, owned */
    size_t   sort_len;
    uint8_t *pk;
    size_t   pk_len;
    uint8_t *doc;
    size_t   doc_len;
    int64_t  expire_at;
} mica_sortent;

#define MICA_CUR_TREE  0
#define MICA_CUR_SORT  1

struct mica_cursor {
    mica_db   *db;
    char      *coll;
    size_t     coll_len;
    mica_cond *filter;
    char     **proj;
    size_t    *proj_len;
    size_t     nproj;
    size_t     limit;
    size_t     offset;
    int        descending;
    char      *sort_path;
    size_t     sort_len;

    int        mode;              /* MICA_CUR_TREE or MICA_CUR_SORT */
    int        source_index;      /* iterating a secondary index */
    uint64_t   tree_root;         /* root of the tree being iterated */
    mica_bt_cursor tc;
    int        tc_open;

    /* bounds: encoded values for index scans, raw keys for primary scans */
    uint8_t   *lo_key;
    size_t     lo_len;
    int        lo_incl;
    int        has_lo;
    uint8_t   *hi_key;
    size_t     hi_len;
    int        hi_incl;
    int        has_hi;

    /* materialised (sorted) results */
    mica_sortent *ents;
    size_t        nents;
    size_t        cap;
    size_t        pos;

    uint64_t   view_version;
    int        view_working;
    int        eof;
    int        started;
    size_t     skipped;
    size_t     emitted;
    uint8_t   *last_key;          /* last tree key handed out (for re-seeks) */
    size_t     last_key_len;
    int        has_last;
    mica_buf   pk_scratch;
    mica_buf   rec_scratch;
    mica_buf   key_scratch;       /* holds the key handed to the caller */
};

int mica_cursor_open_scan(mica_db *db, const char *collection, const mica_key *start,
                          const mica_key *end, unsigned flags, mica_cursor **out,
                          mica_err *err);

/* =========================================================================
 * 12. Maintenance and diagnostics
 * ====================================================================== */

int mica_check_locked(mica_db *db, mica_check_report *report, mica_err *err);
int mica_backup_locked(mica_db *db, const char *path, mica_err *err);
int mica_compact_locked(mica_db *db, mica_err *err);
int mica_report_add(mica_check_report *r, const char *fmt, ...) MICA_PRINTF(2, 3);

/* Shared by backup/restore/compaction. */
#define MICA_BACKUP_MAGIC "MICABKUP\x00"
#define MICA_BACKUP_END   "MICAEND\x00"
#define MICA_BACKUP_HDR   40
#define MICA_BACKUP_VERSION 1

#endif /* MICA_INTERNAL_H */
