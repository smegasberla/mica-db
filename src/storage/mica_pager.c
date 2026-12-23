/*
 * mica_pager.c - file access, bounded page cache, copy-on-write working set.
 *
 * Design
 * ------
 * Two page views exist at any moment:
 *
 *   committed  the last committed state.  Pages are immutable once
 *              committed; readers may hold pointers into them.
 *   working    private copies owned by the open transaction.  A page is
 *              copied into the working set the first time a transaction
 *              writes it (copy-on-write), so readers keep seeing the
 *              committed version and a rollback is a matter of dropping
 *              the working set.
 *
 * Nothing is ever written to the main file before the transaction that
 * produced it has been logged and (depending on the durability mode)
 * synced, which is what makes the WAL the single source of recovery truth.
 *
 * The committed cache is bounded and evicts least-recently-used pages.
 * Dirty pages may be evicted, but only after the WAL has been synced, so a
 * page that reaches the main file is always backed by a durable log record.
 */
#include "mica_internal.h"

#include <stdlib.h>

#define MICA_SPARE_LIMIT 32

/* =========================================================================
 * Small helpers
 * ====================================================================== */

static uint32_t hash_pgno(uint64_t pgno, size_t nbuckets) {
    uint64_t h = pgno * 0x9E3779B97F4A7C15ULL;
    return (uint32_t)((h >> 29) % (uint64_t)nbuckets);
}

void mica_page_set_crc(mica_page *pg, uint32_t page_size) {
    uint32_t crc = mica_crc32(0, pg->data + 4, page_size - 4);
    mica_wr32(pg->data + MICA_PH_CRC, crc);
}

int mica_page_verify(const uint8_t *data, uint32_t page_size, uint64_t expect_pgno,
                     mica_err *err) {
    uint32_t stored = mica_rd32(data + MICA_PH_CRC);
    uint32_t calc = mica_crc32(0, data + 4, page_size - 4);
    if (stored != calc)
        return mica_err_set(err, MICA_ERR_CHECKSUM,
                            "page %llu: checksum mismatch (stored %08x, computed %08x)",
                            (unsigned long long)expect_pgno, stored, calc);
    uint64_t pgno = mica_rd64(data + MICA_PH_PGNO);
    if (pgno != expect_pgno)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu: header claims to be page %llu",
                            (unsigned long long)expect_pgno, (unsigned long long)pgno);
    uint16_t type = mica_rd16(data + MICA_PH_TYPE);
    if (type > MICA_PT_OVERFLOW)
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: unknown page type %u",
                            (unsigned long long)expect_pgno, type);
    uint32_t ncell = mica_rd32(data + MICA_PH_NCELL);
    uint32_t cellstart = mica_rd32(data + MICA_PH_CELLSTART);
    if (type == MICA_PT_INTERNAL || type == MICA_PT_LEAF) {
        size_t ptr_end = (size_t)MICA_PH_SIZE + (size_t)ncell * 2u;
        if (ptr_end > page_size || cellstart < ptr_end || cellstart > page_size)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: cell directory out of bounds "
                                "(cells=%u, content=%u, page=%u)",
                                (unsigned long long)expect_pgno, ncell, cellstart,
                                page_size);
    } else if (type == MICA_PT_OVERFLOW) {
        if (ncell > page_size - MICA_PH_SIZE)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: overflow payload out of bounds",
                                (unsigned long long)expect_pgno);
    }
    return MICA_OK;
}

/* ------------------------------------------------------------------------
 * Frames
 * ---------------------------------------------------------------------- */

static void frame_init(mica_page *pg) {
    pg->pgno = 0;
    pg->hnext = NULL;
    pg->lru_prev = NULL;
    pg->lru_next = NULL;
    pg->pin = 0;
    pg->dirty = 0;
    pg->orphan = 0;
    pg->working = 0;
    pg->in_lru = 0;
}

static mica_page *frame_alloc(mica_pager *p) {
    mica_page *pg;
    if (p->spare) {
        pg = p->spare;
        p->spare = pg->hnext;
        p->n_spare--;
    } else {
        pg = (mica_page *)mica_calloc(1, sizeof(mica_page));
        if (!pg) return NULL;
    }
    if (!pg->data) {
        pg->data = (uint8_t *)mica_malloc(p->page_size);
        if (!pg->data) {
            pg->hnext = p->spare;
            p->spare = pg;
            p->n_spare++;
            return NULL;
        }
    }
    frame_init(pg);
    return pg;
}

static void frame_release(mica_pager *p, mica_page *pg) {
    if (p->n_spare < MICA_SPARE_LIMIT) {
        pg->hnext = p->spare;
        p->spare = pg;
        p->n_spare++;
        return;
    }
    mica_mfree(pg->data);
    mica_mfree(pg);
}

/* ------------------------------------------------------------------------
 * Hash tables
 * ---------------------------------------------------------------------- */

static void chash_insert(mica_pager *p, mica_page *pg) {
    uint32_t b = hash_pgno(pg->pgno, p->chash_size);
    pg->hnext = p->chash[b];
    p->chash[b] = pg;
}

static mica_page *chash_find(mica_pager *p, uint64_t pgno) {
    mica_page *pg = p->chash[hash_pgno(pgno, p->chash_size)];
    while (pg) {
        if (pg->pgno == pgno) return pg;
        pg = pg->hnext;
    }
    return NULL;
}

static void chash_remove(mica_pager *p, mica_page *pg) {
    mica_page **pp = &p->chash[hash_pgno(pg->pgno, p->chash_size)];
    while (*pp) {
        if (*pp == pg) {
            *pp = pg->hnext;
            pg->hnext = NULL;
            return;
        }
        pp = &(*pp)->hnext;
    }
}

static void whash_insert(mica_pager *p, mica_page *pg) {
    uint32_t b = hash_pgno(pg->pgno, p->whash_size);
    pg->hnext = p->whash[b];
    p->whash[b] = pg;
}

static mica_page *whash_find(mica_pager *p, uint64_t pgno) {
    mica_page *pg = p->whash[hash_pgno(pgno, p->whash_size)];
    while (pg) {
        if (pg->pgno == pgno) return pg;
        pg = pg->hnext;
    }
    return NULL;
}

static void whash_remove(mica_pager *p, mica_page *pg) {
    mica_page **pp = &p->whash[hash_pgno(pg->pgno, p->whash_size)];
    while (*pp) {
        if (*pp == pg) {
            *pp = pg->hnext;
            pg->hnext = NULL;
            return;
        }
        pp = &(*pp)->hnext;
    }
}

/* Grow the working hash when the set more than doubles its bucket count. */
static int whash_grow(mica_pager *p) {
    size_t nsize = p->whash_size * 2;
    mica_page **nb = (mica_page **)mica_calloc(nsize, sizeof(mica_page *));
    if (!nb) return MICA_ERR_NOMEM;
    for (size_t b = 0; b < p->whash_size; b++) {
        mica_page *pg = p->whash[b];
        while (pg) {
            mica_page *next = pg->hnext;
            uint32_t nbucket = hash_pgno(pg->pgno, nsize);
            pg->hnext = nb[nbucket];
            nb[nbucket] = pg;
            pg = next;
        }
    }
    mica_mfree(p->whash);
    p->whash = nb;
    p->whash_size = nsize;
    return MICA_OK;
}

/* ------------------------------------------------------------------------
 * LRU list (committed pages only)
 * ---------------------------------------------------------------------- */

static void lru_add_front(mica_pager *p, mica_page *pg) {
    pg->lru_prev = NULL;
    pg->lru_next = p->lru_head;
    if (p->lru_head)
        p->lru_head->lru_prev = pg;
    else
        p->lru_tail = pg;
    p->lru_head = pg;
    pg->in_lru = 1;
}

static void lru_remove(mica_pager *p, mica_page *pg) {
    if (!pg->in_lru) return;
    if (pg->lru_prev)
        pg->lru_prev->lru_next = pg->lru_next;
    else
        p->lru_head = pg->lru_next;
    if (pg->lru_next)
        pg->lru_next->lru_prev = pg->lru_prev;
    else
        p->lru_tail = pg->lru_prev;
    pg->lru_prev = NULL;
    pg->lru_next = NULL;
    pg->in_lru = 0;
}

/* ------------------------------------------------------------------------
 * Disk writes
 * ---------------------------------------------------------------------- */

static int ensure_file_pages(mica_pager *p, uint64_t pages, mica_err *err) {
    if (pages <= p->file_pages) return MICA_OK;
    uint64_t bytes;
    if (mica_mul_ovf(pages, p->page_size, &bytes) || bytes > (uint64_t)INT64_MAX)
        return mica_err_set(err, MICA_ERR_LIMIT, "database file would be too large");
    if (mica_os_ftruncate(p->fd, bytes, err) != MICA_OK) return MICA_ERR_IO;
    p->file_pages = pages;
    return MICA_OK;
}

static int page_write_locked(mica_pager *p, mica_page *pg, mica_err *err) {
    mica_page_set_crc(pg, p->page_size);
    if (pg->pgno == 0) {
        /* The header must never claim more pages than the file holds: grow
         * the file first so a crash cannot leave a page count that points
         * past the end of the file. */
        uint64_t count = mica_rd64(pg->data + MICA_HDR_PAGECOUNT);
        int rc = ensure_file_pages(p, count, err);
        if (rc != MICA_OK) return rc;
    }
    uint64_t off;
    if (mica_mul_ovf(pg->pgno, p->page_size, &off))
        return mica_err_set(err, MICA_ERR_LIMIT, "page offset overflow");
    if (mica_os_pwrite(p->fd, pg->data, p->page_size, off, err) != MICA_OK)
        return MICA_ERR_IO;
    if (pg->pgno + 1 > p->file_pages) p->file_pages = pg->pgno + 1;
    p->bytes_written += p->page_size;
    pg->dirty = 0;
    return MICA_OK;
}

static int wal_sync_if_needed(mica_pager *p, mica_err *err) {
    if (!p->wal) return MICA_OK;
    if (mica_wal_sync(p->wal, err) != MICA_OK) return MICA_ERR_IO;
    return MICA_OK;
}

/* Evict one unpinned committed page, preferring a clean one. */
static int cache_make_room(mica_pager *p, mica_err *err) {
    mica_page *victim = NULL;
    for (mica_page *pg = p->lru_tail; pg; pg = pg->lru_prev) {
        if (pg->pin == 0 && !pg->dirty) {
            victim = pg;
            break;
        }
    }
    if (!victim) {
        for (mica_page *pg = p->lru_tail; pg; pg = pg->lru_prev) {
            if (pg->pin == 0) {
                victim = pg;
                break;
            }
        }
    }
    if (!victim)
        return mica_err_set(err, MICA_ERR_BUSY,
                            "page cache is full and every page is pinned "
                            "(cache holds %zu pages)", p->n_committed);
    if (victim->dirty) {
        int rc = wal_sync_if_needed(p, err);
        if (rc != MICA_OK) return rc;
        rc = page_write_locked(p, victim, err);
        if (rc != MICA_OK) return rc;
    }
    chash_remove(p, victim);
    lru_remove(p, victim);
    p->n_committed--;
    p->evictions++;
    frame_release(p, victim);
    return MICA_OK;
}

/* Read a page from the file into a fresh frame (not yet inserted). */
static int page_read(mica_pager *p, uint64_t pgno, mica_page **out, mica_err *err) {
    if (pgno >= p->file_pages)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu is past the end of the file (%llu pages)",
                            (unsigned long long)pgno, (unsigned long long)p->file_pages);
    uint64_t off;
    if (mica_mul_ovf(pgno, p->page_size, &off))
        return mica_err_set(err, MICA_ERR_LIMIT, "page offset overflow");
    mica_page *pg = frame_alloc(p);
    if (!pg) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory for page frame");
    pg->pgno = pgno;
    if (mica_os_pread(p->fd, pg->data, p->page_size, off, err) != MICA_OK) {
        frame_release(p, pg);
        return MICA_ERR_IO;
    }
    p->bytes_read += p->page_size;
    int vrc = mica_page_verify(pg->data, p->page_size, pgno, err);
    if (vrc != MICA_OK) {
        frame_release(p, pg);
        return vrc;
    }
    *out = pg;
    return MICA_OK;
}

/* =========================================================================
 * Opening and closing
 * ====================================================================== */

static int valid_page_size(uint64_t ps) {
    if (ps < MICA_MIN_PAGE_SIZE || ps > MICA_MAX_PAGE_SIZE) return 0;
    return (ps & (ps - 1)) == 0;
}

int mica_pager_open(const char *path, const mica_config *cfg, mica_pager **out,
                    mica_err *err) {
    if (!path || !cfg || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    if (!valid_page_size(cfg->page_size))
        return mica_err_set(err, MICA_ERR_INVALID_ARG,
                            "page size %zu must be a power of two between %u and %u",
                            cfg->page_size, MICA_MIN_PAGE_SIZE, MICA_MAX_PAGE_SIZE);

    int fd = -1;
    int rc;
    if (cfg->read_only) {
        rc = mica_os_open_ro(path, &fd, err);
        if (rc != MICA_OK) return rc;
    } else {
        rc = mica_os_open_rw(path, cfg->create_if_missing, &fd, err);
        if (rc != MICA_OK) return rc;
    }
    rc = mica_os_lock(fd, cfg->read_only ? 0 : 1, err);
    if (rc != MICA_OK) {
        mica_os_close(fd);
        return rc;
    }

    mica_pager *p = (mica_pager *)mica_calloc(1, sizeof(mica_pager));
    if (!p) {
        mica_os_unlock(fd);
        mica_os_close(fd);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    p->fd = fd;
    p->path = mica_strdup(path);
    p->read_only = cfg->read_only;
    p->page_size = (uint32_t)cfg->page_size;
    pthread_mutex_init(&p->mu, NULL);

    uint64_t size = 0;
    rc = mica_os_fsize(fd, &size, err);
    if (rc != MICA_OK) goto fail;

    if (size > 0) {
        /* Sniff the header: magic, version and page size live in the first
         * 512 bytes, which is the smallest page the format allows. */
        if (size < MICA_MIN_PAGE_SIZE) {
            mica_err_set(err, MICA_ERR_FORMAT,
                         "'%s' is %llu bytes: too small to be a MicaDB file", path,
                         (unsigned long long)size);
            rc = MICA_ERR_FORMAT;
            goto fail;
        }
        uint8_t head[MICA_MIN_PAGE_SIZE];
        rc = mica_os_pread(fd, head, sizeof(head), 0, err);
        if (rc != MICA_OK) goto fail;
        if (memcmp(head + MICA_HDR_MAGIC, MICA_MAGIC_BYTES, MICA_MAGIC_LEN) != 0) {
            mica_err_set(err, MICA_ERR_FORMAT, "'%s' is not a MicaDB database file", path);
            rc = MICA_ERR_FORMAT;
            goto fail;
        }
        uint32_t version = mica_rd32(head + MICA_HDR_VERSION);
        if (version != MICA_FORMAT_VERSION) {
            mica_err_set(err, MICA_ERR_VERSION,
                         "'%s' uses format version %u; this build supports version %d",
                         path, version, MICA_FORMAT_VERSION);
            rc = MICA_ERR_VERSION;
            goto fail;
        }
        uint32_t psize = mica_rd32(head + MICA_HDR_PAGESIZE);
        if (!valid_page_size(psize)) {
            mica_err_set(err, MICA_ERR_FORMAT, "'%s' declares an invalid page size %u",
                         path, psize);
            rc = MICA_ERR_FORMAT;
            goto fail;
        }
        p->page_size = psize;
        p->db_id = mica_rd64(head + MICA_HDR_DBID);
    }
    p->file_pages = size / p->page_size;

    size_t limit = cfg->cache_bytes / p->page_size;
    if (limit < 8) limit = 8;
    p->cache_limit = limit;
    p->chash_size = 64;
    while (p->chash_size < limit && p->chash_size < (1u << 20)) p->chash_size *= 2;
    p->chash = (mica_page **)mica_calloc(p->chash_size, sizeof(mica_page *));
    p->whash_size = 64;
    p->whash = (mica_page **)mica_calloc(p->whash_size, sizeof(mica_page *));
    if (!p->chash || !p->whash || !p->path) {
        mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        rc = MICA_ERR_NOMEM;
        goto fail;
    }
    *out = p;
    return MICA_OK;

fail:
    mica_mfree(p->chash);
    mica_mfree(p->whash);
    mica_mfree(p->path);
    pthread_mutex_destroy(&p->mu);
    mica_mfree(p);
    mica_os_unlock(fd);
    mica_os_close(fd);
    return rc;
}

int mica_pager_load(mica_pager *p, mica_err *err) {
    uint64_t size = 0;
    int rc = mica_os_fsize(p->fd, &size, err);
    if (rc != MICA_OK) return rc;
    if (size < p->page_size)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "database file is %llu bytes, smaller than one page",
                            (unsigned long long)size);
    p->file_pages = size / p->page_size;

    mica_page *pg = NULL;
    pthread_mutex_lock(&p->mu);
    rc = page_read(p, 0, &pg, err);
    if (rc != MICA_OK) {
        pthread_mutex_unlock(&p->mu);
        return rc;
    }
    uint64_t count = mica_rd64(pg->data + MICA_HDR_PAGECOUNT);
    uint64_t free_head = mica_rd64(pg->data + MICA_HDR_FREEHEAD);
    uint64_t free_count = mica_rd64(pg->data + MICA_HDR_FREECOUNT);
    uint64_t cat_root = mica_rd64(pg->data + MICA_HDR_CATROOT);
    uint64_t change_root = mica_rd64(pg->data + MICA_HDR_CHANGEROOT);
    frame_release(p, pg);
    pthread_mutex_unlock(&p->mu);

    if (count < 2)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "header declares only %llu pages", (unsigned long long)count);
    if (count > p->file_pages)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "header declares %llu pages but the file holds %llu",
                            (unsigned long long)count, (unsigned long long)p->file_pages);
    /* A catalog root of 0 is legal: it means the database has no collections
     * (the tree collapses to nothing when the last one is dropped). */
    if (cat_root >= count)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "catalog root page %llu is out of range",
                            (unsigned long long)cat_root);
    if (free_head >= count || free_count > count)
        return mica_err_set(err, MICA_ERR_CORRUPT, "free list header is out of range");
    if (change_root >= count)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "change log root page %llu is out of range",
                            (unsigned long long)change_root);
    return MICA_OK;
}

int mica_pager_create(mica_pager *p, mica_err *err) {
    if (p->read_only)
        return mica_err_set(err, MICA_ERR_READONLY, "cannot create a read-only database");
    uint32_t ps = p->page_size;
    if (p->db_id == 0) {
        uint64_t id = 0;
        mica_random_bytes(&id, sizeof(id));
        if (id == 0) id = 1;
        p->db_id = id;
    }
    uint8_t *page0 = (uint8_t *)mica_calloc(1, ps);
    uint8_t *page1 = (uint8_t *)mica_calloc(1, ps);
    if (!page0 || !page1) {
        mica_mfree(page0);
        mica_mfree(page1);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    /* Page 1: an empty leaf, the root of the catalog tree. */
    mica_wr16(page1 + MICA_PH_TYPE, MICA_PT_LEAF);
    mica_wr32(page1 + MICA_PH_NCELL, 0);
    mica_wr32(page1 + MICA_PH_CELLSTART, ps);
    mica_wr64(page1 + MICA_PH_PGNO, 1);
    mica_wr32(page1 + MICA_PH_CRC, mica_crc32(0, page1 + 4, ps - 4));

    /* Page 0: the database header. */
    mica_wr16(page0 + MICA_PH_TYPE, MICA_PT_HEADER);
    mica_wr32(page0 + MICA_PH_NCELL, 0);
    mica_wr32(page0 + MICA_PH_CELLSTART, ps);
    mica_wr64(page0 + MICA_PH_PGNO, 0);
    memcpy(page0 + MICA_HDR_MAGIC, MICA_MAGIC_BYTES, MICA_MAGIC_LEN);
    mica_wr32(page0 + MICA_HDR_VERSION, MICA_FORMAT_VERSION);
    mica_wr32(page0 + MICA_HDR_PAGESIZE, ps);
    mica_wr64(page0 + MICA_HDR_PAGECOUNT, 2);
    mica_wr64(page0 + MICA_HDR_FREEHEAD, 0);
    mica_wr64(page0 + MICA_HDR_FREECOUNT, 0);
    mica_wr64(page0 + MICA_HDR_CATROOT, 1);
    mica_wr64(page0 + MICA_HDR_CHANGEROOT, 0);
    mica_wr64(page0 + MICA_HDR_CHANGESEQ, 0);
    mica_wr64(page0 + MICA_HDR_CHANGECOUNT, 0);
    mica_wr64(page0 + MICA_HDR_DBID, p->db_id);
    mica_wr32(page0 + MICA_PH_CRC, mica_crc32(0, page0 + 4, ps - 4));

    /* Write page 1 first: page 0 is what makes the file a database, and it
     * must never be readable while a page it references is missing. */
    int rc = mica_os_pwrite(p->fd, page1, ps, ps, err);
    if (rc == MICA_OK) rc = mica_os_pwrite(p->fd, page0, ps, 0, err);
    if (rc == MICA_OK) rc = mica_os_fsync(p->fd, err);
    if (rc == MICA_OK) rc = mica_os_sync_dir(p->path, err);
    mica_mfree(page0);
    mica_mfree(page1);
    if (rc != MICA_OK) return rc;
    p->file_pages = 2;
    return MICA_OK;
}

int mica_pager_close(mica_pager *p, mica_err *err) {
    if (!p) return MICA_OK;
    int rc = MICA_OK;
    if (!p->read_only) rc = mica_pager_flush(p, err);
    for (size_t b = 0; b < p->chash_size; b++) {
        mica_page *pg = p->chash[b];
        while (pg) {
            mica_page *next = pg->hnext;
            mica_mfree(pg->data);
            mica_mfree(pg);
            pg = next;
        }
    }
    for (size_t b = 0; b < p->whash_size; b++) {
        mica_page *pg = p->whash[b];
        while (pg) {
            mica_page *next = pg->hnext;
            mica_mfree(pg->data);
            mica_mfree(pg);
            pg = next;
        }
    }
    mica_page *sp = p->spare;
    while (sp) {
        mica_page *next = sp->hnext;
        mica_mfree(sp->data);
        mica_mfree(sp);
        sp = next;
    }
    mica_mfree(p->chash);
    mica_mfree(p->whash);
    mica_mfree(p->path);
    pthread_mutex_destroy(&p->mu);
    mica_os_unlock(p->fd);
    mica_os_close(p->fd);
    mica_mfree(p);
    return rc;
}

/* =========================================================================
 * Page access
 * ====================================================================== */

/* Fetch a committed page (pinning it), loading it from disk if needed. */
static int committed_get_locked(mica_pager *p, uint64_t pgno, mica_page **out,
                                mica_err *err) {
    mica_page *pg = chash_find(p, pgno);
    if (pg) {
        pg->pin++;
        lru_remove(p, pg);
        lru_add_front(p, pg);
        p->hits++;
        *out = pg;
        return MICA_OK;
    }
    p->misses++;
    if (p->n_committed >= p->cache_limit) {
        int rc = cache_make_room(p, err);
        if (rc != MICA_OK) return rc;
    }
    int rc = page_read(p, pgno, &pg, err);
    if (rc != MICA_OK) return rc;
    pg->pin = 1;
    chash_insert(p, pg);
    lru_add_front(p, pg);
    p->n_committed++;
    *out = pg;
    return MICA_OK;
}

/* Copy a committed page (or read it from disk) into the working set. */
static int working_fetch_locked(mica_pager *p, uint64_t pgno, mica_page **out,
                                mica_err *err) {
    mica_page *wp = whash_find(p, pgno);
    if (wp) {
        wp->pin++;
        p->hits++;
        *out = wp;
        return MICA_OK;
    }
    p->misses++;
    mica_page *src = chash_find(p, pgno);
    mica_page *frame = frame_alloc(p);
    if (!frame) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory for page frame");
    frame->pgno = pgno;
    if (src) {
        memcpy(frame->data, src->data, p->page_size);
        p->hits++;
    } else {
        mica_page *loaded = NULL;
        int rc = page_read(p, pgno, &loaded, err);
        if (rc != MICA_OK) {
            frame_release(p, frame);
            return rc;
        }
        memcpy(frame->data, loaded->data, p->page_size);
        /* Keep the freshly read page in the committed cache: readers may
         * want it, and it costs nothing extra. */
        if (p->n_committed < p->cache_limit) {
            chash_insert(p, loaded);
            lru_add_front(p, loaded);
            p->n_committed++;
        } else {
            frame_release(p, loaded);
        }
    }
    frame->working = 1;
    frame->pin = 1;
    whash_insert(p, frame);
    p->n_working++;
    if (p->n_working > p->whash_size * 2) {
        if (whash_grow(p) != MICA_OK) {
            /* Growth failure is not fatal: lookups still work, chains get
             * longer. */
        }
    }
    *out = frame;
    return MICA_OK;
}

int mica_pager_get(mica_pager *p, uint64_t pgno, int working, mica_page **out,
                   mica_err *err) {
    if (!p || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    pthread_mutex_lock(&p->mu);
    int rc;
    if (working) {
        if (p->working_txn == 0) {
            pthread_mutex_unlock(&p->mu);
            return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction owns the working set");
        }
        rc = working_fetch_locked(p, pgno, out, err);
    } else {
        rc = committed_get_locked(p, pgno, out, err);
    }
    pthread_mutex_unlock(&p->mu);
    return rc;
}

int mica_pager_get_write(mica_pager *p, uint64_t pgno, mica_page **out, mica_err *err) {
    if (!p || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    pthread_mutex_lock(&p->mu);
    if (p->working_txn == 0) {
        pthread_mutex_unlock(&p->mu);
        return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction owns the working set");
    }
    mica_page *pg = NULL;
    int rc = working_fetch_locked(p, pgno, &pg, err);
    if (rc == MICA_OK) {
        pg->dirty = 1;
        *out = pg;
    }
    pthread_mutex_unlock(&p->mu);
    return rc;
}

int mica_pager_new_page(mica_pager *p, mica_page **out, mica_err *err) {
    if (!p || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    pthread_mutex_lock(&p->mu);
    if (p->working_txn == 0) {
        pthread_mutex_unlock(&p->mu);
        return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction owns the working set");
    }
    mica_page *hdr = NULL;
    int rc = working_fetch_locked(p, 0, &hdr, err);
    if (rc != MICA_OK) {
        pthread_mutex_unlock(&p->mu);
        return rc;
    }
    hdr->dirty = 1;
    uint64_t free_head = mica_rd64(hdr->data + MICA_HDR_FREEHEAD);
    uint64_t pgno;
    mica_page *pg = NULL;
    if (free_head != 0) {
        pgno = free_head;
        rc = working_fetch_locked(p, pgno, &pg, err);
        if (rc != MICA_OK) {
            hdr->pin--;
            pthread_mutex_unlock(&p->mu);
            return rc;
        }
        uint64_t next = mica_rd64(pg->data + MICA_PH_NEXT);
        uint64_t count = mica_rd64(hdr->data + MICA_HDR_FREECOUNT);
        mica_wr64(hdr->data + MICA_HDR_FREEHEAD, next);
        mica_wr64(hdr->data + MICA_HDR_FREECOUNT, count ? count - 1 : 0);
    } else {
        pgno = mica_rd64(hdr->data + MICA_HDR_PAGECOUNT);
        mica_wr64(hdr->data + MICA_HDR_PAGECOUNT, pgno + 1);
        pg = frame_alloc(p);
        if (!pg) {
            mica_wr64(hdr->data + MICA_HDR_PAGECOUNT, pgno);
            hdr->pin--;
            pthread_mutex_unlock(&p->mu);
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory for page frame");
        }
        pg->pgno = pgno;
        pg->working = 1;
        pg->pin = 1;
        whash_insert(p, pg);
        p->n_working++;
    }
    hdr->pin--;
    memset(pg->data, 0, p->page_size);
    mica_wr16(pg->data + MICA_PH_TYPE, MICA_PT_FREE);
    mica_wr32(pg->data + MICA_PH_CELLSTART, p->page_size);
    mica_wr64(pg->data + MICA_PH_PGNO, pgno);
    pg->dirty = 1;
    *out = pg;
    pthread_mutex_unlock(&p->mu);
    return MICA_OK;
}

int mica_pager_free_page(mica_pager *p, mica_page *pg, mica_err *err) {
    if (!p || !pg) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    pthread_mutex_lock(&p->mu);
    if (!pg->working || p->working_txn == 0) {
        pthread_mutex_unlock(&p->mu);
        return mica_err_set(err, MICA_ERR_INTERNAL, "freeing a page outside a transaction");
    }
    mica_page *hdr = NULL;
    int rc = working_fetch_locked(p, 0, &hdr, err);
    if (rc != MICA_OK) {
        pthread_mutex_unlock(&p->mu);
        return rc;
    }
    hdr->dirty = 1;
    uint64_t head = mica_rd64(hdr->data + MICA_HDR_FREEHEAD);
    uint64_t count = mica_rd64(hdr->data + MICA_HDR_FREECOUNT);

    memset(pg->data, 0, p->page_size);
    mica_wr16(pg->data + MICA_PH_TYPE, MICA_PT_FREE);
    mica_wr32(pg->data + MICA_PH_CELLSTART, p->page_size);
    mica_wr64(pg->data + MICA_PH_PGNO, pg->pgno);
    mica_wr64(pg->data + MICA_PH_NEXT, head);
    pg->dirty = 1;

    mica_wr64(hdr->data + MICA_HDR_FREEHEAD, pg->pgno);
    mica_wr64(hdr->data + MICA_HDR_FREECOUNT, count + 1);
    hdr->pin--;
    if (pg->pin > 0) pg->pin--;
    pthread_mutex_unlock(&p->mu);
    return MICA_OK;
}

void mica_pager_put(mica_pager *p, mica_page *pg) {
    if (!p || !pg) return;
    pthread_mutex_lock(&p->mu);
    if (pg->pin > 0) pg->pin--;
    if (pg->orphan && pg->pin == 0) {
        frame_release(p, pg);
    }
    pthread_mutex_unlock(&p->mu);
}

/* =========================================================================
 * Flushing
 * ====================================================================== */

static int cmp_page_pgno(const void *a, const void *b) {
    uint64_t x = (*(mica_page *const *)a)->pgno;
    uint64_t y = (*(mica_page *const *)b)->pgno;
    return x < y ? -1 : (x > y ? 1 : 0);
}

int mica_pager_flush(mica_pager *p, mica_err *err) {
    if (!p) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (p->read_only) return MICA_OK;
    pthread_mutex_lock(&p->mu);

    size_t n = 0;
    for (mica_page *pg = p->lru_head; pg; pg = pg->lru_next)
        if (pg->dirty) n++;
    if (n == 0) {
        pthread_mutex_unlock(&p->mu);
        return MICA_OK;
    }
    mica_page **list = (mica_page **)mica_malloc(n * sizeof(mica_page *));
    if (!list) {
        pthread_mutex_unlock(&p->mu);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory flushing pages");
    }
    size_t i = 0;
    for (mica_page *pg = p->lru_head; pg; pg = pg->lru_next)
        if (pg->dirty) list[i++] = pg;
    qsort(list, n, sizeof(mica_page *), cmp_page_pgno);

    int rc = wal_sync_if_needed(p, err);
    /* Page 0 goes last: it must never reference a page that is not yet in
     * the file. */
    for (i = 0; rc == MICA_OK && i < n; i++) {
        if (list[i]->pgno == 0) continue;
        rc = page_write_locked(p, list[i], err);
    }
    for (i = 0; rc == MICA_OK && i < n; i++) {
        if (list[i]->pgno != 0) continue;
        rc = page_write_locked(p, list[i], err);
    }
    mica_mfree(list);
    if (rc == MICA_OK) rc = mica_os_fsync(p->fd, err);
    pthread_mutex_unlock(&p->mu);
    return rc;
}

int mica_pager_write_raw(mica_pager *p, uint64_t pgno, const uint8_t *data,
                         mica_err *err) {
    if (!p) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    uint64_t off;
    if (mica_mul_ovf(pgno, p->page_size, &off))
        return mica_err_set(err, MICA_ERR_LIMIT, "page offset overflow");
    int rc = mica_os_pwrite(p->fd, data, p->page_size, off, err);
    if (rc != MICA_OK) return rc;
    if (pgno + 1 > p->file_pages) p->file_pages = pgno + 1;
    pthread_mutex_lock(&p->mu);
    p->bytes_written += p->page_size;
    /* A cached copy would now be stale; recovery runs before anything is
     * cached, but stay defensive. */
    mica_page *pg = chash_find(p, pgno);
    if (pg) {
        memcpy(pg->data, data, p->page_size);
        pg->dirty = 0;
    }
    pthread_mutex_unlock(&p->mu);
    return MICA_OK;
}

/* =========================================================================
 * Working set lifecycle
 * ====================================================================== */

void mica_pager_working_begin(mica_pager *p, uint64_t txn_id) {
    pthread_mutex_lock(&p->mu);
    p->working_txn = txn_id;
    pthread_mutex_unlock(&p->mu);
}

size_t mica_pager_working_count(mica_pager *p) {
    pthread_mutex_lock(&p->mu);
    size_t n = p->n_working;
    pthread_mutex_unlock(&p->mu);
    return n;
}

size_t mica_pager_working_dirty(mica_pager *p) {
    pthread_mutex_lock(&p->mu);
    size_t n = 0;
    for (size_t b = 0; b < p->whash_size; b++)
        for (mica_page *pg = p->whash[b]; pg; pg = pg->hnext)
            if (pg->dirty) n++;
    pthread_mutex_unlock(&p->mu);
    return n;
}

void mica_pager_working_discard(mica_pager *p) {
    pthread_mutex_lock(&p->mu);
    for (size_t b = 0; b < p->whash_size; b++) {
        mica_page *pg = p->whash[b];
        p->whash[b] = NULL;
        while (pg) {
            mica_page *next = pg->hnext;
            if (pg->pin > 0) {
                /* Someone still holds this page; keep the memory alive but
                 * detach it from the set. */
                pg->orphan = 1;
                pg->hnext = NULL;
            } else {
                frame_release(p, pg);
            }
            pg = next;
        }
    }
    p->n_working = 0;
    p->working_txn = 0;
    pthread_mutex_unlock(&p->mu);
}

int mica_pager_working_commit(mica_pager *p, uint64_t txn_id, int sync_wal,
                              mica_err *err) {
    if (!p) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    pthread_mutex_lock(&p->mu);
    if (p->working_txn == 0) {
        pthread_mutex_unlock(&p->mu);
        return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction to commit");
    }

    size_t n = 0;
    for (size_t b = 0; b < p->whash_size; b++)
        for (mica_page *pg = p->whash[b]; pg; pg = pg->hnext)
            if (pg->dirty) n++;

    mica_page **list = NULL;
    int rc = MICA_OK;
    if (n) {
        list = (mica_page **)mica_malloc(n * sizeof(mica_page *));
        if (!list) {
            pthread_mutex_unlock(&p->mu);
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory committing");
        }
        size_t i = 0;
        for (size_t b = 0; b < p->whash_size; b++)
            for (mica_page *pg = p->whash[b]; pg; pg = pg->hnext)
                if (pg->dirty) {
                    mica_page_set_crc(pg, p->page_size);
                    list[i++] = pg;
                }
        qsort(list, n, sizeof(mica_page *), cmp_page_pgno);
        rc = mica_wal_append_commit(p->wal, list, n, txn_id, sync_wal, err);
        if (rc != MICA_OK) {
            /* Leave the working set untouched: the caller may retry or roll
             * back. */
            mica_mfree(list);
            pthread_mutex_unlock(&p->mu);
            return rc;
        }
    }

    /* Swap dirty working pages in as the new committed versions. */
    for (size_t i = 0; i < n; i++) {
        mica_page *wp = list[i];
        mica_page *old = chash_find(p, wp->pgno);
        if (old) {
            chash_remove(p, old);
            lru_remove(p, old);
            p->n_committed--;
            if (old->pin > 0)
                old->orphan = 1; /* a reader still holds the old version */
            else
                frame_release(p, old);
        }
        whash_remove(p, wp);
        p->n_working--;
        wp->working = 0;
        wp->dirty = 1;
        chash_insert(p, wp);
        lru_add_front(p, wp);
        p->n_committed++;
    }
    mica_mfree(list);

    /* A large transaction can swap in more pages than the cache holds.
     * Trim back to the limit; dirty pages are written out first, which is
     * safe because the WAL already holds them. */
    while (p->n_committed > p->cache_limit) {
        mica_err ignored;
        mica_err_clear(&ignored);
        if (cache_make_room(p, &ignored) != MICA_OK) break; /* everything pinned */
    }

    /* Clean working copies are just duplicates: drop them. */
    for (size_t b = 0; b < p->whash_size; b++) {
        mica_page *pg = p->whash[b];
        p->whash[b] = NULL;
        while (pg) {
            mica_page *next = pg->hnext;
            p->n_working--;
            if (pg->pin > 0)
                pg->orphan = 1;
            else
                frame_release(p, pg);
            pg = next;
        }
    }
    p->n_working = 0;
    p->working_txn = 0;
    pthread_mutex_unlock(&p->mu);
    return MICA_OK;
}

void mica_pager_stats(mica_pager *p, uint64_t *hits, uint64_t *misses,
                      uint64_t *evictions, uint64_t *pages, uint64_t *bytes) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    if (hits) *hits = p->hits;
    if (misses) *misses = p->misses;
    if (evictions) *evictions = p->evictions;
    if (pages) *pages = (uint64_t)p->n_committed;
    if (bytes) *bytes = (uint64_t)p->n_committed * p->page_size;
    pthread_mutex_unlock(&p->mu);
}

int mica_pager_working_writeout(mica_pager *p, mica_err *err) {
    if (!p) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (p->read_only)
        return mica_err_set(err, MICA_ERR_READONLY, "cannot write out a read-only pager");
    pthread_mutex_lock(&p->mu);
    int rc = MICA_OK;
    /* Page 0 goes last so the file never claims pages it does not hold. */
    mica_page *hdr = whash_find(p, 0);
    for (size_t b = 0; rc == MICA_OK && b < p->whash_size; b++) {
        for (mica_page *pg = p->whash[b]; pg; pg = pg->hnext) {
            if (!pg->dirty || pg == hdr) continue;
            rc = page_write_locked(p, pg, err);
            if (rc != MICA_OK) break;
        }
    }
    if (rc == MICA_OK && hdr && hdr->dirty) rc = page_write_locked(p, hdr, err);
    if (rc == MICA_OK) rc = mica_os_fsync(p->fd, err);
    pthread_mutex_unlock(&p->mu);
    if (rc != MICA_OK) return rc;
    mica_pager_working_discard(p);
    return MICA_OK;
}
