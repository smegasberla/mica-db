/*
 * mica_db.c - database handle, transactions, record layer, DDL, statistics.
 *
 * Concurrency model
 * -----------------
 * One writer at a time, many readers.  A read operation takes the shared
 * lock for its duration and reads the committed view; a write operation
 * takes the exclusive lock and writes the private working view.  Because
 * the working view is copy-on-write, an open transaction never blocks
 * readers and readers never observe a half-applied transaction.
 *
 * Every write runs inside a transaction.  Without an explicit
 * mica_txn_begin() the operation is its own transaction and is committed
 * (or rolled back) before the call returns.  Inside an explicit
 * transaction the changes accumulate in the working set until commit.
 *
 * The catalog is cached in memory: a committed table plus a working
 * overlay.  Commit writes the overlay's dirty entries into the catalog
 * B+ tree and then merges them into the committed table; rollback drops
 * the overlay.
 */
#include "mica_internal.h"

#include <stdlib.h>
#include <unistd.h>

/* =========================================================================
 * Configuration
 * ====================================================================== */

void mica_config_default(mica_config *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->page_size = MICA_DEFAULT_PAGE_SIZE;
    cfg->cache_bytes = MICA_DEFAULT_CACHE_BYTES;
    cfg->durability = MICA_DURABILITY_FULL;
    cfg->read_only = 0;
    cfg->create_if_missing = 1;
    cfg->changefeed_max = MICA_DEFAULT_CHANGEFEED_MAX;
    cfg->auto_checkpoint_bytes = MICA_DEFAULT_CHECKPOINT_BYTES;
}

static int config_validate(const mica_config *c, mica_err *err) {
    if (c->page_size < MICA_MIN_PAGE_SIZE || c->page_size > MICA_MAX_PAGE_SIZE ||
        (c->page_size & (c->page_size - 1)) != 0)
        return mica_err_set(err, MICA_ERR_INVALID_ARG,
                            "page_size %zu must be a power of two in [%u, %u]",
                            c->page_size, MICA_MIN_PAGE_SIZE, MICA_MAX_PAGE_SIZE);
    if (c->cache_bytes < c->page_size * 8)
        return mica_err_set(err, MICA_ERR_INVALID_ARG,
                            "cache_bytes %zu must hold at least 8 pages (%zu bytes)",
                            c->cache_bytes, c->page_size * 8);
    if (c->durability != MICA_DURABILITY_FULL && c->durability != MICA_DURABILITY_NORMAL &&
        c->durability != MICA_DURABILITY_OFF)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "unknown durability mode %d",
                            c->durability);
    return MICA_OK;
}

/* =========================================================================
 * Locking and views
 * ====================================================================== */

int mica_db_lock_read(mica_db *db, mica_err *err) {
    int rc = pthread_rwlock_rdlock(&db->rw);
    if (rc != 0) return mica_err_set(err, MICA_ERR_INTERNAL, "cannot take the read lock");
    return MICA_OK;
}

int mica_db_lock_write(mica_db *db, mica_err *err) {
    int rc = pthread_rwlock_wrlock(&db->rw);
    if (rc != 0) return mica_err_set(err, MICA_ERR_INTERNAL, "cannot take the write lock");
    return MICA_OK;
}

void mica_db_unlock(mica_db *db) { pthread_rwlock_unlock(&db->rw); }

int mica_db_view(mica_db *db) {
    if (db->txn_active && pthread_equal(db->txn_owner, pthread_self()))
        return MICA_VIEW_WORKING;
    return MICA_VIEW_COMMITTED;
}

/* =========================================================================
 * Header access
 * ====================================================================== */

int mica_db_hdr_get(mica_db *db, int working, size_t off, uint64_t *out, mica_err *err) {
    mica_page *pg = NULL;
    int rc = mica_pager_get(db->pager, 0, working, &pg, err);
    if (rc != MICA_OK) return rc;
    *out = mica_rd64(pg->data + off);
    mica_pager_put(db->pager, pg);
    return MICA_OK;
}

int mica_db_hdr_set(mica_db *db, size_t off, uint64_t v, mica_err *err) {
    mica_page *pg = NULL;
    int rc = mica_pager_get_write(db->pager, 0, &pg, err);
    if (rc != MICA_OK) return rc;
    mica_wr64(pg->data + off, v);
    mica_pager_put(db->pager, pg);
    return MICA_OK;
}

/* =========================================================================
 * Catalog access
 * ====================================================================== */

mica_coll_meta *mica_db_coll_find(mica_db *db, int working, const char *name, size_t len) {
    if (working) {
        mica_coll_meta *m = mica_cat_table_find(&db->wcat, name, len);
        if (m) return m->dropped ? NULL : m;
    }
    return mica_cat_table_find(&db->cat, name, len);
}

mica_coll_meta *mica_db_coll_writable(mica_db *db, const char *name, size_t len,
                                      mica_err *err) {
    mica_coll_meta *m = mica_cat_table_find(&db->wcat, name, len);
    if (m) return m->dropped ? NULL : m;
    mica_coll_meta *src = mica_cat_table_find(&db->cat, name, len);
    if (!src) return NULL;
    mica_coll_meta *copy = mica_coll_meta_clone(src);
    if (!copy) {
        mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        return NULL;
    }
    copy->dirty = 1;
    if (mica_cat_table_insert(&db->wcat, copy, err) != MICA_OK) {
        mica_coll_meta_free(copy);
        return NULL;
    }
    return copy;
}

int mica_db_validate_name(const char *name, size_t len) {
    if (!name || len == 0 || len > MICA_MAX_NAME) return MICA_ERR_INVALID_ARG;
    if (memchr(name, '\0', len)) return MICA_ERR_INVALID_ARG;
    if (memchr(name, '/', len)) return MICA_ERR_INVALID_ARG;
    return MICA_OK;
}

/* Write the overlay's dirty entries into the catalog tree. */
static int catalog_flush(mica_db *db, mica_err *err) {
    mica_btree cat = {db->pager, MICA_VIEW_WORKING, db->wcat_root};
    uint64_t old_root = cat.root;
    for (size_t b = 0; b < db->wcat.nbuckets; b++) {
        for (mica_coll_meta *m = db->wcat.buckets[b]; m; m = m->next) {
            if (!m->dirty) continue;
            if (m->dropped) {
                int deleted = 0;
                int rc = mica_bt_del(&cat, m->name, m->name_len, &deleted, err);
                if (rc != MICA_OK) return rc;
            } else {
                mica_buf enc;
                mica_buf_init(&enc);
                int rc = mica_cat_encode(m, &enc, err);
                if (rc == MICA_OK)
                    rc = mica_bt_put(&cat, m->name, m->name_len, enc.data, enc.len, err);
                mica_buf_free(&enc);
                if (rc != MICA_OK) return rc;
            }
        }
    }
    if (cat.root != old_root) {
        int rc = mica_db_hdr_set(db, MICA_HDR_CATROOT, cat.root, err);
        if (rc != MICA_OK) return rc;
    }
    db->wcat_root = cat.root;
    return MICA_OK;
}

/* Merge the overlay into the committed table (after a successful commit). */
static void catalog_promote(mica_db *db) {
    for (size_t b = 0; b < db->wcat.nbuckets; b++) {
        mica_coll_meta *m = db->wcat.buckets[b];
        while (m) {
            mica_coll_meta *next = m->next;
            mica_coll_meta *old = mica_cat_table_remove(&db->cat, m->name, m->name_len);
            if (old) mica_coll_meta_free(old);
            if (!m->dropped) {
                m->dirty = 0;
                m->next = NULL;
                if (mica_cat_table_insert(&db->cat, m, NULL) == MICA_OK) {
                    /* inserted: ownership moved to the committed table */
                } else {
                    mica_coll_meta_free(m);
                }
            } else {
                mica_coll_meta_free(m);
            }
            m = next;
        }
        db->wcat.buckets[b] = NULL;
    }
    mica_mfree(db->wcat.buckets);
    mica_cat_table_init(&db->wcat);
    db->cat_root = db->wcat_root;
}

/* =========================================================================
 * Transactions
 * ====================================================================== */

int mica_db_begin_internal(mica_db *db, int explicit_txn, mica_err *err) {
    if (db->txn_active) {
        if (pthread_equal(db->txn_owner, pthread_self()))
            return mica_err_set(err, MICA_ERR_TXN_ACTIVE, "a transaction is already open");
        return mica_err_set(err, MICA_ERR_BUSY,
                            "another thread owns the open transaction");
    }
    if (db->read_only)
        return mica_err_set(err, MICA_ERR_READONLY, "database is open read-only");
    db->txn_active = 1;
    db->txn_explicit = explicit_txn;
    db->txn_owner = pthread_self();
    db->txn_id = ++db->txn_counter;
    db->txn_changes = 0;
    db->wcat_root = db->cat_root;
    mica_pager_working_begin(db->pager, db->txn_id);
    return MICA_OK;
}

int mica_db_write_begin(mica_db *db, mica_err *err) {
    if (db->txn_active) {
        if (pthread_equal(db->txn_owner, pthread_self())) return MICA_OK;
        return mica_err_set(err, MICA_ERR_BUSY,
                            "another thread owns the open transaction");
    }
    return mica_db_begin_internal(db, 0, err);
}

void mica_db_rollback_internal(mica_db *db) {
    if (!db->txn_active) return;
    mica_pager_working_discard(db->pager);
    mica_cat_table_free(&db->wcat);
    mica_cat_table_init(&db->wcat);
    db->txn_active = 0;
    db->txn_explicit = 0;
    db->txn_changes = 0;
    db->wcat_root = db->cat_root;
    db->working_version++;
    db->s_rolled_back++;
}

static int checkpoint_locked(mica_db *db, mica_err *err) {
    int rc = mica_pager_flush(db->pager, err);
    if (rc != MICA_OK) return rc;
    if (db->wal) return mica_wal_truncate(db->wal, err);
    return MICA_OK;
}

int mica_db_commit_internal(mica_db *db, mica_err *err) {
    if (!db->txn_active) return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction is open");
    if (db->txn_explicit && !pthread_equal(db->txn_owner, pthread_self()))
        return mica_err_set(err, MICA_ERR_BUSY, "another thread owns the transaction");

    int rc = catalog_flush(db, err);
    if (rc == MICA_OK) rc = mica_db_change_trim(db, 0, err);
    if (rc != MICA_OK) {
        mica_db_rollback_internal(db);
        return rc;
    }
    int sync = (db->cfg.durability == MICA_DURABILITY_FULL);
    rc = mica_pager_working_commit(db->pager, db->txn_id, sync, err);
    if (rc != MICA_OK) {
        /* The log append failed: nothing reached the committed view. */
        mica_pager_working_discard(db->pager);
        mica_cat_table_free(&db->wcat);
        mica_cat_table_init(&db->wcat);
        db->txn_active = 0;
        db->txn_explicit = 0;
        db->wcat_root = db->cat_root;
        db->working_version++;
        db->s_rolled_back++;
        return rc;
    }
    catalog_promote(db);
    db->txn_active = 0;
    db->txn_explicit = 0;
    db->txn_changes = 0;
    db->commit_version++;
    db->s_committed++;

    if (db->cfg.auto_checkpoint_bytes && db->wal &&
        mica_wal_size(db->wal) >= db->cfg.auto_checkpoint_bytes) {
        int crc = checkpoint_locked(db, err);
        if (crc != MICA_OK) return crc; /* the commit itself already succeeded */
    }
    return MICA_OK;
}

int mica_txn_begin(mica_db *db, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_begin_internal(db, 1, err);
    mica_db_unlock(db);
    return rc;
}

int mica_txn_commit(mica_db *db, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    if (!db->txn_active) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction is open");
    }
    rc = mica_db_commit_internal(db, err);
    mica_db_unlock(db);
    return rc;
}

int mica_txn_rollback(mica_db *db, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    if (!db->txn_active) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NO_TXN, "no transaction is open");
    }
    if (db->txn_explicit && !pthread_equal(db->txn_owner, pthread_self())) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_BUSY, "another thread owns the transaction");
    }
    mica_db_rollback_internal(db);
    mica_db_unlock(db);
    return MICA_OK;
}

int mica_txn_active(mica_db *db) {
    if (!db) return 0;
    int rc = mica_db_lock_read(db, NULL);
    if (rc != MICA_OK) return 0;
    int active = db->txn_active;
    mica_db_unlock(db);
    return active;
}

/* =========================================================================
 * Record encoding
 * ====================================================================== */

typedef struct rec_view {
    int64_t        expire_at;
    const uint8_t *doc;
    size_t         doc_len;
} rec_view;

int mica_db_build_record(const uint8_t *doc, size_t doc_len, int64_t expire_at,
                         mica_buf *out, mica_err *err) {
    uint8_t flags = expire_at > 0 ? MICA_REC_FLAG_EXPIRE : 0;
    if (mica_buf_append_u8(out, flags) != MICA_OK) goto oom;
    if (flags) {
        if (mica_buf_append_u64(out, (uint64_t)expire_at) != MICA_OK) goto oom;
    }
    if (mica_buf_append(out, doc, doc_len) != MICA_OK) goto oom;
    return MICA_OK;
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory building a record");
}

static int record_parse(const uint8_t *rec, size_t len, rec_view *rv, mica_err *err) {
    if (len < 1) return mica_err_set(err, MICA_ERR_CORRUPT, "empty record");
    uint8_t flags = rec[0];
    if (flags & ~MICA_REC_FLAG_EXPIRE)
        return mica_err_set(err, MICA_ERR_CORRUPT, "unknown record flags 0x%02x", flags);
    if (flags & MICA_REC_FLAG_EXPIRE) {
        if (len < 9) return mica_err_set(err, MICA_ERR_CORRUPT, "truncated record header");
        rv->expire_at = (int64_t)mica_rd64(rec + 1);
        rv->doc = rec + 9;
        rv->doc_len = len - 9;
    } else {
        rv->expire_at = 0;
        rv->doc = rec + 1;
        rv->doc_len = len - 1;
    }
    return MICA_OK;
}

/* Expiry index key: big-endian expiry, then the primary key with a length
 * prefix.  Ordering by expiry is what lets cleanup stop at the first entry
 * that has not expired yet. */
static int ttl_key_build(int64_t expire_at, const void *pk, size_t pklen, mica_buf *out,
                         mica_err *err) {
    uint64_t u = (uint64_t)expire_at;
    for (int i = 0; i < 8; i++) {
        if (mica_buf_append_u8(out, (uint8_t)(u >> (56 - 8 * i))) != MICA_OK) goto oom;
    }
    if (mica_buf_append_u32(out, (uint32_t)pklen) != MICA_OK) goto oom;
    if (mica_buf_append(out, pk, pklen) != MICA_OK) goto oom;
    return MICA_OK;
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory building an expiry key");
}

static int ttl_key_parse(const uint8_t *key, size_t klen, int64_t *expire_at,
                         const uint8_t **pk, size_t *pklen) {
    if (klen < 12) return MICA_ERR_CORRUPT;
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) u = (u << 8) | key[i];
    *expire_at = (int64_t)u;
    uint32_t n = mica_rd32(key + 8);
    if ((size_t)n > klen - 12) return MICA_ERR_CORRUPT;
    *pk = key + 12;
    *pklen = n;
    return MICA_OK;
}

/* =========================================================================
 * Secondary index maintenance
 * ====================================================================== */

typedef struct idx_work {
    mica_buf oldkey;   /* entry to remove, when the record existed before */
    int      has_old;
    mica_buf newkey;   /* entry to add, when the record exists afterwards */
    int      has_new;
} idx_work;

/* Build the index key for one index.  `*has` is 0 when the record must not
 * appear in the index at all (unique index over a missing or null field). */
int mica_db_index_key_for(const mica_index_meta *ix, const mica_doc *doc, const void *pk,
                          size_t pklen, mica_buf *out, int *has, mica_err *err) {
    const mica_value *v = mica_path_resolve(doc, ix->path, ix->path_len);
    *has = 1;
    if (!v || v->type == MICA_TYPE_NULL) {
        if (ix->unique) {
            *has = 0; /* sparse unique index: nulls are not indexed */
            return MICA_OK;
        }
        mica_value null = mica_value_null();
        return mica_idx_encode_key(&null, pk, pklen, out, err);
    }
    if (v->type == MICA_TYPE_ARRAY || v->type == MICA_TYPE_OBJECT)
        return mica_err_set(err, MICA_ERR_NOT_INDEXABLE,
                            "index '%s' on '%s': a value of type %s cannot be indexed",
                            ix->name, ix->path, mica_type_name(v->type));
    return mica_idx_encode_key(v, pk, pklen, out, err);
}

/* Does another record already hold this value in a unique index? */
static int unique_check(mica_db *db, const mica_index_meta *ix, const uint8_t *full_key,
                        size_t full_len, const uint8_t *val_enc, size_t val_len,
                        mica_err *err) {
    mica_btree t = {db->pager, MICA_VIEW_WORKING, ix->root};
    mica_buf tmp;
    mica_buf_init(&tmp);
    int found = 0;
    int rc = mica_bt_get(&t, full_key, full_len, &tmp, &found, err);
    mica_buf_free(&tmp);
    if (rc != MICA_OK) return rc;
    if (found) return MICA_OK; /* our own entry */

    mica_bt_cursor c;
    rc = mica_bt_cursor_open(&t, &c, err);
    if (rc != MICA_OK) return rc;
    rc = mica_bt_cursor_seek_ge(&c, val_enc, val_len, err);
    if (rc == MICA_OK) {
        const void *k = NULL;
        size_t kl = 0;
        rc = mica_bt_cursor_key(&c, &k, &kl, err);
        if (rc == MICA_OK) {
            size_t vlen = mica_idx_value_len((const uint8_t *)k, kl);
            if (vlen == val_len && memcmp(k, val_enc, val_len) == 0) {
                rc = mica_err_set(err, MICA_ERR_UNIQUE_VIOLATION,
                                  "unique index '%s' on '%s' already holds this value",
                                  ix->name, ix->path);
            }
        }
    }
    mica_bt_cursor_close(&c);
    if (rc == MICA_DONE) rc = MICA_OK;
    return rc;
}

int mica_db_index_apply(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                        const mica_doc *old_doc, const mica_doc *new_doc, mica_err *err) {
    if (m->nindexes == 0) return MICA_OK;
    idx_work *work = (idx_work *)mica_calloc(m->nindexes, sizeof(idx_work));
    if (!work) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    for (size_t i = 0; i < m->nindexes; i++) {
        mica_buf_init(&work[i].oldkey);
        mica_buf_init(&work[i].newkey);
    }

    int rc = MICA_OK;
    /* ---- phase 1: build both keys and validate, mutating nothing ---- */
    for (size_t i = 0; rc == MICA_OK && i < m->nindexes; i++) {
        const mica_index_meta *ix = &m->indexes[i];
        if (old_doc) {
            int rc2 = mica_db_index_key_for(ix, old_doc, key, klen, &work[i].oldkey,
                                            &work[i].has_old, err);
            if (rc2 == MICA_ERR_NOT_INDEXABLE) {
                /* Such a record never made it into the index. */
                mica_buf_reset(&work[i].oldkey);
                work[i].has_old = 0;
            } else if (rc2 != MICA_OK) {
                rc = rc2;
            }
        }
        if (rc != MICA_OK || !new_doc) continue;
        rc = mica_db_index_key_for(ix, new_doc, key, klen, &work[i].newkey,
                                   &work[i].has_new, err);
        if (rc == MICA_OK && work[i].has_new && ix->unique) {
            size_t vlen = mica_idx_value_len(work[i].newkey.data, work[i].newkey.len);
            rc = unique_check(db, ix, work[i].newkey.data, work[i].newkey.len,
                              work[i].newkey.data, vlen, err);
        }
        if (rc == MICA_OK && work[i].has_old && work[i].has_new &&
            work[i].oldkey.len == work[i].newkey.len &&
            memcmp(work[i].oldkey.data, work[i].newkey.data, work[i].oldkey.len) == 0) {
            /* The indexed value did not change: nothing to do. */
            work[i].has_old = 0;
            work[i].has_new = 0;
        }
    }
    if (rc != MICA_OK) goto done;

    /* ---- phase 2: mutate the index trees ----
     * The entry of the previous version goes first so that a key that is
     * both removed and re-added (same value, new primary key prefix) can
     * never collide with itself. */
    for (size_t i = 0; i < m->nindexes; i++) {
        mica_index_meta *ix = &m->indexes[i];
        mica_btree t = {db->pager, MICA_VIEW_WORKING, ix->root};
        if (work[i].has_old) {
            int deleted = 0;
            rc = mica_bt_del(&t, work[i].oldkey.data, work[i].oldkey.len, &deleted, err);
            if (rc != MICA_OK) break;
            if (deleted && ix->entries) ix->entries--;
        }
        if (work[i].has_new) {
            rc = mica_bt_put(&t, work[i].newkey.data, work[i].newkey.len, "", 0, err);
            if (rc != MICA_OK) break;
            ix->entries++;
        }
        ix->root = t.root;
    }
    if (rc == MICA_OK) m->dirty = 1;

done:
    for (size_t i = 0; i < m->nindexes; i++) {
        mica_buf_free(&work[i].oldkey);
        mica_buf_free(&work[i].newkey);
    }
    mica_mfree(work);
    return rc;
}

int mica_db_ttl_maintain(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                         int64_t old_expire, int64_t new_expire, mica_err *err) {
    if (old_expire == new_expire) return MICA_OK;
    mica_btree t = {db->pager, MICA_VIEW_WORKING, m->ttl_root};
    mica_buf k;
    mica_buf_init(&k);
    int rc = MICA_OK;
    if (old_expire > 0) {
        rc = ttl_key_build(old_expire, key, klen, &k, err);
        if (rc == MICA_OK) {
            int deleted = 0;
            rc = mica_bt_del(&t, k.data, k.len, &deleted, err);
            if (rc == MICA_OK && deleted && m->ttl_entries) m->ttl_entries--;
        }
        mica_buf_reset(&k);
    }
    if (rc == MICA_OK && new_expire > 0) {
        rc = ttl_key_build(new_expire, key, klen, &k, err);
        if (rc == MICA_OK) {
            rc = mica_bt_put(&t, k.data, k.len, "", 0, err);
            if (rc == MICA_OK) m->ttl_entries++;
        }
    }
    mica_buf_free(&k);
    if (rc != MICA_OK) return rc;
    m->ttl_root = t.root;
    m->dirty = 1;
    return MICA_OK;
}

/* =========================================================================
 * Change feed
 * ====================================================================== */

static void be64(uint64_t v, uint8_t *out) {
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(v >> (56 - 8 * i));
}

int mica_db_change_append(mica_db *db, int op, const char *coll, size_t coll_len,
                          const void *key, size_t klen, const uint8_t *doc, size_t doc_len,
                          mica_err *err) {
    if (db->cfg.changefeed_max == 0) return MICA_OK;
    uint64_t seq = 0, root = 0, count = 0;
    int rc = mica_db_hdr_get(db, MICA_VIEW_WORKING, MICA_HDR_CHANGESEQ, &seq, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, MICA_VIEW_WORKING, MICA_HDR_CHANGEROOT, &root, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, MICA_VIEW_WORKING, MICA_HDR_CHANGECOUNT, &count, err);
    if (rc != MICA_OK) return rc;
    seq++;

    uint8_t kbuf[8];
    be64(seq, kbuf);
    mica_buf val;
    mica_buf_init(&val);
    if (mica_buf_append_u8(&val, (uint8_t)op) != MICA_OK) goto oom;
    if (mica_buf_append_u64(&val, (uint64_t)mica_now_ms()) != MICA_OK) goto oom;
    if (mica_buf_append_u32(&val, (uint32_t)coll_len) != MICA_OK) goto oom;
    if (mica_buf_append(&val, coll, coll_len) != MICA_OK) goto oom;
    if (mica_buf_append_u32(&val, (uint32_t)klen) != MICA_OK) goto oom;
    if (mica_buf_append(&val, key, klen) != MICA_OK) goto oom;
    if (mica_buf_append_u32(&val, (uint32_t)doc_len) != MICA_OK) goto oom;
    if (doc_len && mica_buf_append(&val, doc, doc_len) != MICA_OK) goto oom;

    mica_btree t = {db->pager, MICA_VIEW_WORKING, root};
    rc = mica_bt_put(&t, kbuf, sizeof(kbuf), val.data, val.len, err);
    mica_buf_free(&val);
    if (rc != MICA_OK) return rc;
    rc = mica_db_hdr_set(db, MICA_HDR_CHANGESEQ, seq, err);
    if (rc == MICA_OK) rc = mica_db_hdr_set(db, MICA_HDR_CHANGEROOT, t.root, err);
    if (rc == MICA_OK) rc = mica_db_hdr_set(db, MICA_HDR_CHANGECOUNT, count + 1, err);
    if (rc == MICA_OK) db->txn_changes++;
    return rc;
oom:
    mica_buf_free(&val);
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory appending a change record");
}

int mica_db_change_trim(mica_db *db, int exact, mica_err *err) {
    uint64_t root = 0, count = 0;
    int rc = mica_db_hdr_get(db, MICA_VIEW_WORKING, MICA_HDR_CHANGEROOT, &root, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, MICA_VIEW_WORKING, MICA_HDR_CHANGECOUNT, &count, err);
    if (rc != MICA_OK) return rc;
    uint64_t max = (uint64_t)db->cfg.changefeed_max;
    /* Trimming on every commit would dirty the oldest leaf of the log on
     * every write.  Instead the log is allowed to grow a little past the
     * retention limit and is trimmed in batches; `exact` (an explicit
     * retention change) trims down to the limit immediately. */
    uint64_t slack = (exact || max == 0) ? 0 : (max / 8 + 16);
    if (count <= max + slack) return MICA_OK;

    mica_btree t = {db->pager, MICA_VIEW_WORKING, root};
    if (max == 0) {
        rc = mica_bt_free_tree(&t, err);
        if (rc != MICA_OK) return rc;
        rc = mica_db_hdr_set(db, MICA_HDR_CHANGEROOT, 0, err);
        if (rc == MICA_OK) rc = mica_db_hdr_set(db, MICA_HDR_CHANGECOUNT, 0, err);
        return rc;
    }

    /* Drop the oldest entries in bounded batches. */
    while (count > max) {
        uint64_t batch = count - max;
        if (batch > 512) batch = 512;
        uint64_t *seqs = (uint64_t *)mica_malloc((size_t)batch * sizeof(uint64_t));
        if (!seqs) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        mica_bt_cursor c;
        rc = mica_bt_cursor_open(&t, &c, err);
        uint64_t got = 0;
        if (rc == MICA_OK) {
            int crc = mica_bt_cursor_first(&c, err);
            while (crc == MICA_OK && got < batch) {
                const void *k = NULL;
                size_t kl = 0;
                crc = mica_bt_cursor_key(&c, &k, &kl, err);
                if (crc != MICA_OK || kl != 8) break;
                uint64_t s = 0;
                for (int i = 0; i < 8; i++) s = (s << 8) | ((const uint8_t *)k)[i];
                seqs[got++] = s;
                crc = mica_bt_cursor_next(&c, err);
            }
            mica_bt_cursor_close(&c);
        }
        if (rc != MICA_OK || got == 0) {
            mica_mfree(seqs);
            if (rc == MICA_OK) rc = mica_err_set(err, MICA_ERR_CORRUPT,
                                                 "change log is shorter than its counter");
            return rc;
        }
        for (uint64_t i = 0; i < got; i++) {
            uint8_t kbuf[8];
            be64(seqs[i], kbuf);
            int deleted = 0;
            rc = mica_bt_del(&t, kbuf, sizeof(kbuf), &deleted, err);
            if (rc != MICA_OK) break;
            if (deleted) count--;
        }
        mica_mfree(seqs);
        if (rc != MICA_OK) return rc;
    }
    rc = mica_db_hdr_set(db, MICA_HDR_CHANGEROOT, t.root, err);
    if (rc == MICA_OK) rc = mica_db_hdr_set(db, MICA_HDR_CHANGECOUNT, count, err);
    return rc;
}

/* =========================================================================
 * Record access
 * ====================================================================== */

int mica_db_record_get(mica_db *db, int working, mica_coll_meta *m, const void *key,
                       size_t klen, mica_buf *out, int64_t *expire_at, int *found,
                       mica_err *err) {
    *found = 0;
    if (expire_at) *expire_at = 0;
    if (m->primary_root == 0) return MICA_OK;
    mica_btree t = {db->pager, working, m->primary_root};
    int hit = 0;
    int rc = mica_bt_get(&t, key, klen, out, &hit, err);
    if (rc != MICA_OK || !hit) return rc;
    rec_view rv;
    rc = record_parse(out->data, out->len, &rv, err);
    if (rc != MICA_OK) return rc;
    if (rv.expire_at > 0 && rv.expire_at <= mica_now_ms()) {
        /* Expired records are invisible; cleanup removes them later. */
        atomic_fetch_add_explicit(&db->s_expired, 1, memory_order_relaxed);
        mica_buf_reset(out);
        return MICA_OK;
    }
    if (expire_at) *expire_at = rv.expire_at;
    /* Hand back just the document bytes. */
    if (rv.doc != out->data) {
        memmove(out->data, rv.doc, rv.doc_len);
        out->len = rv.doc_len;
    }
    *found = 1;
    return MICA_OK;
}

int mica_db_record_del(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                       int *deleted, mica_err *err) {
    *deleted = 0;
    if (m->primary_root == 0) return MICA_OK;
    mica_btree t = {db->pager, MICA_VIEW_WORKING, m->primary_root};
    mica_buf old;
    mica_buf_init(&old);
    int found = 0;
    int rc = mica_bt_get(&t, key, klen, &old, &found, err);
    if (rc != MICA_OK || !found) {
        mica_buf_free(&old);
        return rc;
    }
    rec_view rv;
    rc = record_parse(old.data, old.len, &rv, err);
    if (rc != MICA_OK) {
        mica_buf_free(&old);
        return rc;
    }
    int expired = rv.expire_at > 0 && rv.expire_at <= mica_now_ms();

    /* Remove the secondary index entries first: if that fails the
     * transaction is rolled back by the caller. */
    if (m->nindexes) {
        mica_doc *old_doc = NULL;
        rc = mica_codec_decode_doc(rv.doc, rv.doc_len, &old_doc, err);
        if (rc == MICA_OK) {
            rc = mica_db_index_apply(db, m, key, klen, old_doc, NULL, err);
            mica_doc_free(old_doc);
        }
        if (rc != MICA_OK) {
            mica_buf_free(&old);
            return rc;
        }
    }
    rc = mica_db_ttl_maintain(db, m, key, klen, rv.expire_at, 0, err);
    if (rc != MICA_OK) {
        mica_buf_free(&old);
        return rc;
    }
    int d = 0;
    rc = mica_bt_del(&t, key, klen, &d, err);
    if (rc != MICA_OK) {
        mica_buf_free(&old);
        return rc;
    }
    m->primary_root = t.root;
    if (d) {
        *deleted = 1;
        if (m->doc_count) m->doc_count--;
        m->dirty = 1;
        /* Expired records are announced too: from a reader's point of view
         * the record did exist and is now gone. */
        rc = mica_db_change_append(db, MICA_CHANGE_DELETE, m->name, m->name_len, key, klen,
                                   NULL, 0, err);
        db->working_version++;
    }
    (void)expired;
    mica_buf_free(&old);
    return rc;
}

int mica_db_record_put(mica_db *db, mica_coll_meta *m, const void *key, size_t klen,
                       const uint8_t *doc, size_t doc_len, const mica_doc *view,
                       int64_t expire_at, int mode, mica_err *err) {
    size_t maxkey = MICA_MAX_KEY_FOR_PAGE(db->pager->page_size);
    if (klen > maxkey)
        return mica_err_set(err, MICA_ERR_KEY_TOO_LARGE,
                            "key of %zu bytes exceeds the %zu byte limit for a %u byte page",
                            klen, maxkey, db->pager->page_size);
    if (doc_len > MICA_MAX_VALUE)
        return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE, "document too large");

    /* ---- phase 1: read the current state and validate ---- */
    mica_btree t = {db->pager, MICA_VIEW_WORKING, m->primary_root};
    mica_buf old;
    mica_buf_init(&old);
    int found = 0;
    int rc = mica_bt_get(&t, key, klen, &old, &found, err);
    if (rc != MICA_OK) {
        mica_buf_free(&old);
        return rc;
    }
    rec_view ov = {0, NULL, 0};
    if (found) {
        rc = record_parse(old.data, old.len, &ov, err);
        if (rc != MICA_OK) {
            mica_buf_free(&old);
            return rc;
        }
    }
    int expired = found && ov.expire_at > 0 && ov.expire_at <= mica_now_ms();
    if (mode == MICA_WRITE_INSERT && found && !expired) {
        mica_buf_free(&old);
        return mica_err_set(err, MICA_ERR_DUPLICATE_KEY, "key already exists");
    }
    if (mode == MICA_WRITE_UPDATE && (!found || expired)) {
        mica_buf_free(&old);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "key does not exist");
    }

    mica_doc *old_dec = NULL;
    mica_doc *new_dec = NULL;
    const mica_doc *new_view = view;
    if (m->nindexes) {
        if (found) {
            rc = mica_codec_decode_doc(ov.doc, ov.doc_len, &old_dec, err);
            if (rc != MICA_OK) goto fail;
        }
        if (!new_view) {
            rc = mica_codec_decode_doc(doc, doc_len, &new_dec, err);
            if (rc != MICA_OK) goto fail;
            new_view = new_dec;
        }
        /* index_key_for() and the unique checks validate without mutating */
        rc = mica_db_index_apply(db, m, key, klen, old_dec, new_view, err);
        if (rc != MICA_OK) goto fail;
    }

    /* ---- phase 2: mutate ---- */
    rc = mica_db_ttl_maintain(db, m, key, klen, found ? ov.expire_at : 0, expire_at, err);
    if (rc != MICA_OK) goto fail;

    mica_buf rec;
    mica_buf_init(&rec);
    rc = mica_db_build_record(doc, doc_len, expire_at, &rec, err);
    if (rc == MICA_OK) rc = mica_bt_put(&t, key, klen, rec.data, rec.len, err);
    mica_buf_free(&rec);
    if (rc != MICA_OK) goto fail;
    m->primary_root = t.root;
    if (!found) m->doc_count++;
    m->dirty = 1;

    rc = mica_db_change_append(db, found ? MICA_CHANGE_UPDATE : MICA_CHANGE_INSERT, m->name,
                               m->name_len, key, klen, doc, doc_len, err);
    db->working_version++;

fail:
    mica_doc_free(old_dec);
    mica_doc_free(new_dec);
    mica_buf_free(&old);
    return rc;
}

/* =========================================================================
 * Opening and closing
 * ====================================================================== */

int mica_open(const char *path, const mica_config *cfg, mica_db **out, mica_err *err) {
    if (!path || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    mica_config c;
    if (cfg)
        c = *cfg;
    else
        mica_config_default(&c);
    int rc = config_validate(&c, err);
    if (rc != MICA_OK) return rc;

    mica_pager *pager = NULL;
    rc = mica_pager_open(path, &c, &pager, err);
    if (rc != MICA_OK) return rc;

    mica_wal *wal = NULL;
    if (!c.read_only) {
        /* A brand new file has no id yet: mint one now so the log that is
         * about to be created is already bound to it. */
        uint64_t fsize = 0;
        mica_os_fsize(pager->fd, &fsize, NULL);
        if (fsize == 0 && pager->db_id == 0) {
            uint64_t id = 0;
            mica_random_bytes(&id, sizeof(id));
            pager->db_id = id ? id : 1;
        }
        rc = mica_wal_open(path, pager->page_size, pager->db_id, 1, &wal, err);
        if (rc == MICA_OK) {
            pager->wal = wal;
            /* Only replay when the main file really owns this log: an empty
             * main file next to a populated log means the database was
             * deleted or replaced, and the log must not resurrect it. */
            if (fsize > 0) rc = mica_wal_recover(wal, pager, err);
            else rc = mica_wal_truncate(wal, err);
        }
    }
    if (rc == MICA_OK) {
        uint64_t fsize = 0;
        rc = mica_os_fsize(pager->fd, &fsize, err);
        if (rc == MICA_OK && fsize == 0) {
            if (c.read_only)
                rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "'%s' does not exist", path);
            else
                rc = mica_pager_create(pager, err);
        }
        if (rc == MICA_OK) rc = mica_pager_load(pager, err);
    }
    if (rc != MICA_OK) {
        pager->wal = NULL;
        mica_wal_close(wal);
        mica_pager_close(pager, NULL);
        return rc;
    }

    mica_db *db = (mica_db *)mica_calloc(1, sizeof(mica_db));
    if (!db) {
        pager->wal = NULL;
        mica_wal_close(wal);
        mica_pager_close(pager, NULL);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    db->cfg = c;
    db->path = mica_strdup(path);
    db->pager = pager;
    db->wal = wal;
    db->read_only = c.read_only;
    db->open = 1;
    db->last_expire_check = mica_now_ms();
    pthread_rwlock_init(&db->rw, NULL);
    mica_cat_table_init(&db->cat);
    mica_cat_table_init(&db->wcat);

    rc = mica_db_hdr_get(db, MICA_VIEW_COMMITTED, MICA_HDR_CATROOT, &db->cat_root, err);
    if (rc == MICA_OK && db->cat_root != 0) {
        mica_btree cat = {pager, MICA_VIEW_COMMITTED, db->cat_root};
        rc = mica_cat_load(&cat, &db->cat, err);
    }
    if (rc != MICA_OK) {
        mica_cat_table_free(&db->cat);
        mica_cat_table_free(&db->wcat);
        mica_mfree(db->path);
        pthread_rwlock_destroy(&db->rw);
        pager->wal = NULL;
        mica_wal_close(wal);
        mica_pager_close(pager, NULL);
        mica_mfree(db);
        return rc;
    }

    /* Drop what is already expired so a fresh handle starts clean. */
    if (!c.read_only && mica_db_lock_write(db, NULL) == MICA_OK) {
        if (mica_db_begin_internal(db, 0, NULL) == MICA_OK) {
            size_t removed = 0;
            mica_db_expire_locked(db, 4096, &removed, NULL);
            mica_db_commit_internal(db, NULL);
        }
        mica_db_unlock(db);
    }

    *out = db;
    return MICA_OK;
}

int mica_close(mica_db *db, mica_err *err) {
    if (!db) return MICA_OK;
    int rc = MICA_OK;
    if (!db->read_only) {
        if (mica_db_lock_write(db, NULL) == MICA_OK) {
            if (db->txn_active) mica_db_rollback_internal(db);
            mica_db_unlock(db);
        }
        rc = mica_pager_flush(db->pager, err);
        if (rc == MICA_OK && db->wal) {
            rc = mica_wal_truncate(db->wal, err);
            if (rc == MICA_OK) {
                /* The database file is complete and synced: the log is no
                 * longer needed and is removed so no stale file is left. */
                char *wp = mica_wal_path(db->path);
                if (wp) {
                    mica_os_unlink(wp);
                    mica_mfree(wp);
                }
            }
        }
    }
    db->pager->wal = NULL;
    mica_wal_close(db->wal);
    int rc2 = mica_pager_close(db->pager, NULL);
    if (rc == MICA_OK) rc = rc2;
    mica_cat_table_free(&db->cat);
    mica_cat_table_free(&db->wcat);
    mica_mfree(db->path);
    pthread_rwlock_destroy(&db->rw);
    db->open = 0;
    mica_mfree(db);
    return rc;
}

int mica_flush(mica_db *db, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    if (db->read_only) return MICA_OK;
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = checkpoint_locked(db, err);
    mica_db_unlock(db);
    return rc;
}

/* =========================================================================
 * Public CRUD
 * ====================================================================== */

/* Best effort expiry sweep, at most once a second, inside the caller's
 * transaction.  Keeps expired records from piling up without a full scan. */
static void maybe_expire(mica_db *db) {
    int64_t now = mica_now_ms();
    if (now - db->last_expire_check < 1000) return;
    db->last_expire_check = now;
    size_t removed = 0;
    mica_db_expire_locked(db, 64, &removed, NULL);
}

static int finish_write(mica_db *db, int rc, mica_err *err) {
    if (db->txn_explicit) return rc; /* the caller owns the transaction */
    if (rc == MICA_OK) return mica_db_commit_internal(db, err);
    mica_db_rollback_internal(db);
    return rc;
}

static int put_impl(mica_db *db, const char *coll, const void *key, size_t klen,
                    const mica_doc *doc, uint64_t ttl_ms, int mode, mica_err *err) {
    if (!db || !coll || !doc) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (!key && klen) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null key");
    size_t clen = strlen(coll);
    if (mica_db_validate_name(coll, clen) != MICA_OK)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "invalid collection name");

    mica_buf enc;
    mica_buf_init(&enc);
    int rc = mica_codec_encode_doc(doc, &enc, err);
    if (rc != MICA_OK) {
        mica_buf_free(&enc);
        return rc;
    }
    rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) {
        mica_buf_free(&enc);
        return rc;
    }
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        int implicit = !db->txn_explicit;
        if (implicit) maybe_expire(db);
        mica_coll_meta *m = mica_db_coll_writable(db, coll, clen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              coll);
        } else {
            int64_t expire_at = 0;
            if (ttl_ms > 0)
                expire_at = mica_now_ms() + (int64_t)ttl_ms;
            else if (m->default_ttl_ms > 0)
                expire_at = mica_now_ms() + (int64_t)m->default_ttl_ms;
            rc = mica_db_record_put(db, m, key, klen, enc.data, enc.len, doc, expire_at,
                                    mode, err);
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    mica_buf_free(&enc);
    return rc;
}

int mica_put(mica_db *db, const char *collection, const void *key, size_t key_len,
             const mica_doc *doc, mica_err *err) {
    return put_impl(db, collection, key, key_len, doc, 0, MICA_WRITE_INSERT, err);
}

int mica_put_ttl(mica_db *db, const char *collection, const void *key, size_t key_len,
                 const mica_doc *doc, uint64_t ttl_ms, mica_err *err) {
    return put_impl(db, collection, key, key_len, doc, ttl_ms, MICA_WRITE_INSERT, err);
}

int mica_update(mica_db *db, const char *collection, const void *key, size_t key_len,
                const mica_doc *doc, mica_err *err) {
    return put_impl(db, collection, key, key_len, doc, 0, MICA_WRITE_UPDATE, err);
}

int mica_upsert(mica_db *db, const char *collection, const void *key, size_t key_len,
                const mica_doc *doc, mica_err *err) {
    return put_impl(db, collection, key, key_len, doc, 0, MICA_WRITE_UPSERT, err);
}

static int del_impl(mica_db *db, const char *coll, const void *key, size_t klen,
                    mica_err *err) {
    if (!db || !coll) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (!key && klen) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null key");
    size_t clen = strlen(coll);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        if (!db->txn_explicit) maybe_expire(db);
        mica_coll_meta *m = mica_db_coll_writable(db, coll, clen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              coll);
        } else {
            int deleted = 0;
            rc = mica_db_record_del(db, m, key, klen, &deleted, err);
            if (rc == MICA_OK && !deleted)
                rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "key does not exist");
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_delete(mica_db *db, const char *collection, const void *key, size_t key_len,
                mica_err *err) {
    return del_impl(db, collection, key, key_len, err);
}

int mica_get(mica_db *db, const char *collection, const void *key, size_t key_len,
             mica_doc **out, mica_err *err) {
    if (!db || !collection || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    size_t clen = strlen(collection);
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    mica_coll_meta *m = mica_db_coll_find(db, view, collection, clen);
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    mica_buf rec;
    mica_buf_init(&rec);
    int found = 0;
    rc = mica_db_record_get(db, view, m, key, key_len, &rec, NULL, &found, err);
    if (rc == MICA_OK && !found) rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "key not found");
    if (rc == MICA_OK) rc = mica_codec_decode_doc(rec.data, rec.len, out, err);
    mica_buf_free(&rec);
    mica_db_unlock(db);
    return rc;
}

int mica_exists(mica_db *db, const char *collection, const void *key, size_t key_len,
                int *exists, mica_err *err) {
    if (!db || !collection || !exists)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *exists = 0;
    size_t clen = strlen(collection);
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    mica_coll_meta *m = mica_db_coll_find(db, view, collection, clen);
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    mica_buf rec;
    mica_buf_init(&rec);
    int found = 0;
    rc = mica_db_record_get(db, view, m, key, key_len, &rec, NULL, &found, err);
    mica_buf_free(&rec);
    mica_db_unlock(db);
    if (rc == MICA_OK) *exists = found;
    return rc;
}

int mica_count(mica_db *db, const char *collection, uint64_t *count, mica_err *err) {
    if (!db || !collection || !count)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *count = 0;
    size_t clen = strlen(collection);
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    mica_coll_meta *m = mica_db_coll_find(db, view, collection, clen);
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    /* Exact count: expired records are not counted.  This is O(n) by
     * design - the maintained counter in mica_get_stats() is O(1) but may
     * include records that expired and have not been cleaned up yet. */
    mica_btree t = {db->pager, view, m->primary_root};
    mica_bt_cursor c;
    rc = mica_bt_cursor_open(&t, &c, err);
    if (rc == MICA_OK) {
        int crc = mica_bt_cursor_first(&c, err);
        uint64_t n = 0;
        int64_t now = mica_now_ms();
        while (crc == MICA_OK) {
            mica_buf rec;
            mica_buf_init(&rec);
            crc = mica_bt_cursor_value(&c, &rec, err);
            if (crc == MICA_OK) {
                rec_view rv;
                crc = record_parse(rec.data, rec.len, &rv, err);
                if (crc == MICA_OK && !(rv.expire_at > 0 && rv.expire_at <= now)) n++;
            }
            mica_buf_free(&rec);
            if (crc != MICA_OK) break;
            crc = mica_bt_cursor_next(&c, err);
        }
        mica_bt_cursor_close(&c);
        if (crc == MICA_DONE) crc = MICA_OK;
        rc = crc;
        if (rc == MICA_OK) *count = n;
    }
    mica_db_unlock(db);
    return rc;
}

int mica_get_raw(mica_db *db, const char *collection, const void *key, size_t key_len,
                 void **data, size_t *len, int64_t *expire_at, mica_err *err) {
    if (!db || !collection || !data || !len)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *data = NULL;
    *len = 0;
    if (expire_at) *expire_at = 0;
    size_t clen = strlen(collection);
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    mica_coll_meta *m = mica_db_coll_find(db, view, collection, clen);
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    mica_buf rec;
    mica_buf_init(&rec);
    int found = 0;
    int64_t exp = 0;
    rc = mica_db_record_get(db, view, m, key, key_len, &rec, &exp, &found, err);
    mica_db_unlock(db);
    if (rc == MICA_OK && !found) rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "key not found");
    if (rc == MICA_OK) {
        mica_buf_detach(&rec, data, len);
        if (expire_at) *expire_at = exp;
    }
    mica_buf_free(&rec);
    return rc;
}

int mica_put_raw(mica_db *db, const char *collection, const void *key, size_t key_len,
                 const void *data, size_t len, int64_t expire_at, mica_err *err) {
    if (!db || !collection || (!data && len))
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    int rc = mica_codec_validate((const uint8_t *)data, len, err);
    if (rc != MICA_OK) return rc;
    size_t clen = strlen(collection);
    rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        if (!db->txn_explicit) maybe_expire(db);
        mica_coll_meta *m = mica_db_coll_writable(db, collection, clen, err);
        if (!m)
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              collection);
        else
            rc = mica_db_record_put(db, m, key, key_len, (const uint8_t *)data, len, NULL,
                                    expire_at, MICA_WRITE_UPSERT, err);
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

/* ------------------------------------------------------------------------
 * Batch operations
 * ---------------------------------------------------------------------- */

typedef struct batch_item {
    mica_buf enc;
    const mica_doc *doc;
} batch_item;

static int batch_write(mica_db *db, const char *collection, const mica_record *records,
                       size_t count, int mode, mica_err *err) {
    if (!db || !collection || (!records && count))
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t clen = strlen(collection);
    batch_item *items = NULL;
    if (count) {
        items = (batch_item *)mica_calloc(count, sizeof(batch_item));
        if (!items) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        for (size_t i = 0; i < count; i++) {
            mica_buf_init(&items[i].enc);
            if (!records[i].doc) {
                for (size_t j = 0; j < i; j++) mica_buf_free(&items[j].enc);
                mica_mfree(items);
                return mica_err_set(err, MICA_ERR_INVALID_ARG, "record %zu has no document",
                                    i);
            }
            int rc = mica_codec_encode_doc(records[i].doc, &items[i].enc, err);
            if (rc != MICA_OK) {
                for (size_t j = 0; j <= i; j++) mica_buf_free(&items[j].enc);
                mica_mfree(items);
                return rc;
            }
            items[i].doc = records[i].doc;
        }
    }

    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) goto done;
    rc = mica_db_write_begin(db, err);
    if (rc != MICA_OK) {
        mica_db_unlock(db);
        goto done;
    }
    if (!db->txn_explicit) maybe_expire(db);
    mica_coll_meta *m = mica_db_coll_writable(db, collection, clen, err);
    if (!m) {
        rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                          collection);
    } else {
        for (size_t i = 0; i < count; i++) {
            int64_t expire_at = m->default_ttl_ms > 0
                                    ? mica_now_ms() + (int64_t)m->default_ttl_ms
                                    : 0;
            rc = mica_db_record_put(db, m, records[i].key.ptr, records[i].key.len,
                                    items[i].enc.data, items[i].enc.len, items[i].doc,
                                    expire_at, mode, err);
            if (rc != MICA_OK) break;
        }
    }
    rc = finish_write(db, rc, err);
    mica_db_unlock(db);

done:
    if (items) {
        for (size_t i = 0; i < count; i++) mica_buf_free(&items[i].enc);
        mica_mfree(items);
    }
    return rc;
}

int mica_put_many(mica_db *db, const char *collection, const mica_record *records,
                  size_t count, mica_err *err) {
    return batch_write(db, collection, records, count, MICA_WRITE_INSERT, err);
}

int mica_upsert_many(mica_db *db, const char *collection, const mica_record *records,
                     size_t count, mica_err *err) {
    return batch_write(db, collection, records, count, MICA_WRITE_UPSERT, err);
}

int mica_delete_many(mica_db *db, const char *collection, const mica_key *keys, size_t count,
                     mica_err *err) {
    if (!db || !collection || (!keys && count))
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t clen = strlen(collection);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        if (!db->txn_explicit) maybe_expire(db);
        mica_coll_meta *m = mica_db_coll_writable(db, collection, clen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              collection);
        } else {
            for (size_t i = 0; i < count; i++) {
                int deleted = 0;
                rc = mica_db_record_del(db, m, keys[i].ptr, keys[i].len, &deleted, err);
                if (rc != MICA_OK) break;
            }
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_get_many(mica_db *db, const char *collection, const mica_key *keys, size_t count,
                  mica_doc **docs, int *found, mica_err *err) {
    if (!db || !collection || !docs || (!keys && count))
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    for (size_t i = 0; i < count; i++) {
        docs[i] = NULL;
        if (found) found[i] = 0;
    }
    size_t clen = strlen(collection);
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    mica_coll_meta *m = mica_db_coll_find(db, view, collection, clen);
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    for (size_t i = 0; i < count; i++) {
        mica_buf rec;
        mica_buf_init(&rec);
        int hit = 0;
        rc = mica_db_record_get(db, view, m, keys[i].ptr, keys[i].len, &rec, NULL, &hit, err);
        if (rc == MICA_OK && hit) {
            rc = mica_codec_decode_doc(rec.data, rec.len, &docs[i], err);
            if (rc == MICA_OK && found) found[i] = 1;
        }
        mica_buf_free(&rec);
        if (rc != MICA_OK) break;
    }
    mica_db_unlock(db);
    if (rc != MICA_OK) {
        for (size_t i = 0; i < count; i++) {
            mica_doc_free(docs[i]);
            docs[i] = NULL;
            if (found) found[i] = 0;
        }
    }
    return rc;
}

/* =========================================================================
 * Collections
 * ====================================================================== */

int mica_collection_create(mica_db *db, const char *name, mica_err *err) {
    if (!db || !name) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t nlen = strlen(name);
    if (mica_db_validate_name(name, nlen) != MICA_OK)
        return mica_err_set(err, MICA_ERR_INVALID_ARG,
                            "collection names must be 1..%d bytes without '/' or NUL",
                            MICA_MAX_NAME);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        if (mica_db_coll_find(db, MICA_VIEW_WORKING, name, nlen)) {
            rc = mica_err_set(err, MICA_ERR_EXISTS, "collection '%s' already exists", name);
        } else {
            mica_coll_meta *m = (mica_coll_meta *)mica_calloc(1, sizeof(mica_coll_meta));
            if (!m) {
                rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            } else {
                m->name = mica_strndup(name, nlen);
                m->name_len = nlen;
                m->dirty = 1;
                if (!m->name) {
                    mica_coll_meta_free(m);
                    rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                } else if (mica_cat_table_insert(&db->wcat, m, err) != MICA_OK) {
                    mica_coll_meta_free(m);
                    rc = err ? err->code : MICA_ERR_NOMEM;
                }
            }
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_collection_drop(mica_db *db, const char *name, mica_err *err) {
    if (!db || !name) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t nlen = strlen(name);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        mica_coll_meta *m = mica_db_coll_writable(db, name, nlen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              name);
        } else {
            /* Give every page of the collection back to the free list. */
            mica_btree t = {db->pager, MICA_VIEW_WORKING, m->primary_root};
            rc = mica_bt_free_tree(&t, err);
            if (rc == MICA_OK) {
                t.root = m->ttl_root;
                rc = mica_bt_free_tree(&t, err);
            }
            for (size_t i = 0; rc == MICA_OK && i < m->nindexes; i++) {
                t.root = m->indexes[i].root;
                rc = mica_bt_free_tree(&t, err);
            }
            if (rc == MICA_OK) {
                m->primary_root = 0;
                m->ttl_root = 0;
                m->doc_count = 0;
                m->ttl_entries = 0;
                /* The index descriptors go with the collection: their trees
                 * are already on the free list. */
                for (size_t i = 0; i < m->nindexes; i++) {
                    mica_mfree(m->indexes[i].name);
                    mica_mfree(m->indexes[i].path);
                }
                mica_mfree(m->indexes);
                m->indexes = NULL;
                m->nindexes = 0;
                m->dropped = 1;
                m->dirty = 1;
            }
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_collection_exists(mica_db *db, const char *name, int *exists, mica_err *err) {
    if (!db || !name || !exists)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    *exists = mica_db_coll_find(db, mica_db_view(db), name, strlen(name)) ? 1 : 0;
    mica_db_unlock(db);
    return MICA_OK;
}

static int cmp_cstr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int mica_collection_list(mica_db *db, char ***names, size_t *count, mica_err *err) {
    if (!db || !names || !count) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *names = NULL;
    *count = 0;
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    size_t n = 0;
    for (size_t b = 0; b < db->cat.nbuckets; b++)
        for (mica_coll_meta *m = db->cat.buckets[b]; m; m = m->next) {
            mica_coll_meta *w = view == MICA_VIEW_WORKING
                                    ? mica_cat_table_find(&db->wcat, m->name, m->name_len)
                                    : NULL;
            if (w && w->dropped) continue;
            n++;
        }
    if (view == MICA_VIEW_WORKING) {
        for (size_t b = 0; b < db->wcat.nbuckets; b++)
            for (mica_coll_meta *m = db->wcat.buckets[b]; m; m = m->next)
                if (!m->dropped && !mica_cat_table_find(&db->cat, m->name, m->name_len)) n++;
    }
    char **list = NULL;
    if (n) {
        list = (char **)mica_calloc(n, sizeof(char *));
        if (!list) {
            mica_db_unlock(db);
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        }
        size_t i = 0;
        for (size_t b = 0; b < db->cat.nbuckets; b++)
            for (mica_coll_meta *m = db->cat.buckets[b]; m; m = m->next) {
                mica_coll_meta *w = view == MICA_VIEW_WORKING
                                        ? mica_cat_table_find(&db->wcat, m->name, m->name_len)
                                        : NULL;
                if (w && w->dropped) continue;
                if (i < n) list[i++] = mica_strdup(m->name);
            }
        if (view == MICA_VIEW_WORKING) {
            for (size_t b = 0; b < db->wcat.nbuckets; b++)
                for (mica_coll_meta *m = db->wcat.buckets[b]; m; m = m->next)
                    if (!m->dropped && !mica_cat_table_find(&db->cat, m->name, m->name_len) &&
                        i < n)
                        list[i++] = mica_strdup(m->name);
        }
        for (size_t j = 0; j < i; j++) {
            if (!list[j]) {
                for (size_t k = 0; k < i; k++) mica_mfree(list[k]);
                mica_mfree(list);
                mica_db_unlock(db);
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            }
        }
        qsort(list, i, sizeof(char *), cmp_cstr);
        n = i;
    }
    mica_db_unlock(db);
    *names = list;
    *count = n;
    return MICA_OK;
}

void mica_string_list_free(char **list, size_t count) {
    if (!list) return;
    for (size_t i = 0; i < count; i++) mica_mfree(list[i]);
    mica_mfree(list);
}

int mica_get_collection_info(mica_db *db, const char *name, mica_collection_info *out,
                             mica_err *err) {
    if (!db || !name || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    memset(out, 0, sizeof(*out));
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    mica_coll_meta *m = mica_db_coll_find(db, mica_db_view(db), name, strlen(name));
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist", name);
    }
    snprintf(out->name, sizeof(out->name), "%s", m->name);
    out->records = m->doc_count;
    out->indexes = m->nindexes;
    out->default_ttl_ms = m->default_ttl_ms;
    out->ttl_entries = m->ttl_entries;
    mica_db_unlock(db);
    return MICA_OK;
}

int mica_collection_set_ttl(mica_db *db, const char *name, uint64_t ttl_ms, mica_err *err) {
    if (!db || !name) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t nlen = strlen(name);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        mica_coll_meta *m = mica_db_coll_writable(db, name, nlen, err);
        if (!m)
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              name);
        else {
            m->default_ttl_ms = ttl_ms;
            m->dirty = 1;
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

/* =========================================================================
 * Secondary indexes
 * ====================================================================== */

int mica_index_create(mica_db *db, const char *collection, const char *name,
                      const char *path, int unique, mica_err *err) {
    if (!db || !collection || !name || !path)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t clen = strlen(collection), nlen = strlen(name), plen = strlen(path);
    if (mica_db_validate_name(name, nlen) != MICA_OK)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "invalid index name");
    if (plen == 0 || plen > MICA_MAX_FIELD_NAME)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "invalid index path");

    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        mica_coll_meta *m = mica_db_coll_writable(db, collection, clen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              collection);
        } else if (mica_coll_find_index(m, name, nlen)) {
            rc = mica_err_set(err, MICA_ERR_EXISTS, "index '%s' already exists", name);
        } else {
            mica_index_meta ix;
            memset(&ix, 0, sizeof(ix));
            ix.name = mica_strndup(name, nlen);
            ix.name_len = nlen;
            ix.path = mica_strndup(path, plen);
            ix.path_len = plen;
            ix.unique = unique ? 1 : 0;
            ix.kind = MICA_INDEX_ORDERED;
            if (!ix.name || !ix.path) {
                mica_mfree(ix.name);
                mica_mfree(ix.path);
                rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            } else {
                /* Populate the index from the records that already exist. */
                mica_btree pt = {db->pager, MICA_VIEW_WORKING, m->primary_root};
                mica_bt_cursor c;
                int crc = mica_bt_cursor_open(&pt, &c, err);
                if (crc == MICA_OK) {
                    int step = mica_bt_cursor_first(&c, err);
                    while (step == MICA_OK && rc == MICA_OK) {
                        const void *k = NULL;
                        size_t kl = 0;
                        step = mica_bt_cursor_key(&c, &k, &kl, err);
                        if (step != MICA_OK) break;
                        mica_buf rec;
                        mica_buf_init(&rec);
                        step = mica_bt_cursor_value(&c, &rec, err);
                        if (step == MICA_OK) {
                            rec_view rv;
                            step = record_parse(rec.data, rec.len, &rv, err);
                            if (step == MICA_OK) {
                                mica_doc *doc = NULL;
                                rc = mica_codec_decode_doc(rv.doc, rv.doc_len, &doc, err);
                                if (rc == MICA_OK) {
                                    mica_buf ikey;
                                    mica_buf_init(&ikey);
                                    int has = 0;
                                    rc = mica_db_index_key_for(&ix, doc, k, kl, &ikey, &has, err);
                                    if (rc == MICA_OK && has) {
                                        if (ix.unique) {
                                            size_t vlen =
                                                mica_idx_value_len(ikey.data, ikey.len);
                                            rc = unique_check(db, &ix, ikey.data, ikey.len,
                                                              ikey.data, vlen, err);
                                        }
                                        if (rc == MICA_OK) {
                                            mica_btree it = {db->pager, MICA_VIEW_WORKING,
                                                             ix.root};
                                            rc = mica_bt_put(&it, ikey.data, ikey.len, "",
                                                             0, err);
                                            ix.root = it.root;
                                            if (rc == MICA_OK) ix.entries++;
                                        }
                                    }
                                    mica_buf_free(&ikey);
                                    mica_doc_free(doc);
                                }
                            }
                        }
                        mica_buf_free(&rec);
                        if (step != MICA_OK) break;
                        step = mica_bt_cursor_next(&c, err);
                    }
                    mica_bt_cursor_close(&c);
                    if (step == MICA_DONE) step = MICA_OK;
                    if (rc == MICA_OK && step != MICA_OK) rc = step;
                } else {
                    rc = crc;
                }
                if (rc == MICA_OK) {
                    mica_index_meta *arr = (mica_index_meta *)mica_realloc(
                        m->indexes, (m->nindexes + 1) * sizeof(mica_index_meta));
                    if (!arr) {
                        rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                    } else {
                        m->indexes = arr;
                        m->indexes[m->nindexes++] = ix;
                        m->dirty = 1;
                    }
                }
                if (rc != MICA_OK) {
                    /* Roll the half built index tree back with the txn. */
                    mica_btree it = {db->pager, MICA_VIEW_WORKING, ix.root};
                    mica_bt_free_tree(&it, NULL);
                    mica_mfree(ix.name);
                    mica_mfree(ix.path);
                }
            }
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_index_drop(mica_db *db, const char *collection, const char *name, mica_err *err) {
    if (!db || !collection || !name)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t clen = strlen(collection), nlen = strlen(name);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        mica_coll_meta *m = mica_db_coll_writable(db, collection, clen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              collection);
        } else {
            mica_index_meta *ix = mica_coll_find_index(m, name, nlen);
            if (!ix) {
                rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "index '%s' does not exist", name);
            } else {
                size_t pos = (size_t)(ix - m->indexes);
                mica_btree t = {db->pager, MICA_VIEW_WORKING, ix->root};
                rc = mica_bt_free_tree(&t, err);
                if (rc == MICA_OK) {
                    mica_mfree(ix->name);
                    mica_mfree(ix->path);
                    if (pos + 1 < m->nindexes)
                        memmove(&m->indexes[pos], &m->indexes[pos + 1],
                                (m->nindexes - pos - 1) * sizeof(mica_index_meta));
                    m->nindexes--;
                    m->dirty = 1;
                }
            }
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_index_list(mica_db *db, const char *collection, char ***names, size_t *count,
                    mica_err *err) {
    if (!db || !collection || !names || !count)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *names = NULL;
    *count = 0;
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    mica_coll_meta *m = mica_db_coll_find(db, mica_db_view(db), collection, strlen(collection));
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    char **list = NULL;
    if (m->nindexes) {
        list = (char **)mica_calloc(m->nindexes, sizeof(char *));
        if (!list) {
            mica_db_unlock(db);
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        }
        for (size_t i = 0; i < m->nindexes; i++) {
            list[i] = mica_strdup(m->indexes[i].name);
            if (!list[i]) {
                for (size_t j = 0; j < i; j++) mica_mfree(list[j]);
                mica_mfree(list);
                mica_db_unlock(db);
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            }
        }
        qsort(list, m->nindexes, sizeof(char *), cmp_cstr);
    }
    *names = list;
    *count = m->nindexes;
    mica_db_unlock(db);
    return MICA_OK;
}

int mica_get_index_info(mica_db *db, const char *collection, const char *name,
                        mica_index_info *out, mica_err *err) {
    if (!db || !collection || !name || !out)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    memset(out, 0, sizeof(*out));
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    mica_coll_meta *m = mica_db_coll_find(db, mica_db_view(db), collection, strlen(collection));
    mica_index_meta *ix = m ? mica_coll_find_index(m, name, strlen(name)) : NULL;
    if (!ix) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "index '%s' does not exist", name);
    }
    snprintf(out->name, sizeof(out->name), "%s", ix->name);
    snprintf(out->path, sizeof(out->path), "%s", ix->path);
    out->unique = ix->unique ? 1 : 0;
    out->entries = ix->entries;
    mica_db_unlock(db);
    return MICA_OK;
}

/* =========================================================================
 * Time to live
 * ====================================================================== */

int mica_set_expiry(mica_db *db, const char *collection, const void *key, size_t key_len,
                    int64_t expire_at_ms, mica_err *err) {
    if (!db || !collection) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    size_t clen = strlen(collection);
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        mica_coll_meta *m = mica_db_coll_writable(db, collection, clen, err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              collection);
        } else {
            mica_btree t = {db->pager, MICA_VIEW_WORKING, m->primary_root};
            mica_buf rec;
            mica_buf_init(&rec);
            int found = 0;
            rc = mica_bt_get(&t, key, key_len, &rec, &found, err);
            if (rc == MICA_OK && !found)
                rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "key does not exist");
            if (rc == MICA_OK) {
                rec_view rv;
                rc = record_parse(rec.data, rec.len, &rv, err);
                if (rc == MICA_OK) {
                    rc = mica_db_ttl_maintain(db, m, key, key_len, rv.expire_at,
                                              expire_at_ms, err);
                    if (rc == MICA_OK) {
                        mica_buf out;
                        mica_buf_init(&out);
                        rc = mica_db_build_record(rv.doc, rv.doc_len, expire_at_ms, &out,
                                                  err);
                        if (rc == MICA_OK)
                            rc = mica_bt_put(&t, key, key_len, out.data, out.len, err);
                        mica_buf_free(&out);
                        if (rc == MICA_OK) {
                            m->primary_root = t.root;
                            m->dirty = 1;
                            db->working_version++;
                        }
                    }
                }
            }
            mica_buf_free(&rec);
        }
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}

int mica_get_expiry(mica_db *db, const char *collection, const void *key, size_t key_len,
                    int64_t *expire_at_ms, mica_err *err) {
    if (!db || !collection || !expire_at_ms)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *expire_at_ms = 0;
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    mica_coll_meta *m = mica_db_coll_find(db, view, collection, strlen(collection));
    if (!m) {
        mica_db_unlock(db);
        return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                            collection);
    }
    mica_btree t = {db->pager, view, m->primary_root};
    mica_buf rec;
    mica_buf_init(&rec);
    int found = 0;
    rc = mica_bt_get(&t, key, key_len, &rec, &found, err);
    if (rc == MICA_OK && !found) rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "key not found");
    if (rc == MICA_OK) {
        rec_view rv;
        rc = record_parse(rec.data, rec.len, &rv, err);
        if (rc == MICA_OK) *expire_at_ms = rv.expire_at;
    }
    mica_buf_free(&rec);
    mica_db_unlock(db);
    return rc;
}

/* Walk one collection's expiry index, deleting what has expired. */
static int expire_collection(mica_db *db, mica_coll_meta *m, int64_t now, size_t max_records,
                             size_t *total, mica_err *err) {
    while (max_records == 0 || *total < max_records) {
        if (m->ttl_root == 0) break;
        mica_btree ttl = {db->pager, MICA_VIEW_WORKING, m->ttl_root};
        mica_bt_cursor c;
        int rc = mica_bt_cursor_open(&ttl, &c, err);
        if (rc != MICA_OK) return rc;
        int step = mica_bt_cursor_first(&c, err);
        if (step == MICA_DONE) {
            mica_bt_cursor_close(&c);
            break;
        }
        if (step != MICA_OK) {
            mica_bt_cursor_close(&c);
            return step;
        }
        const void *k = NULL;
        size_t kl = 0;
        step = mica_bt_cursor_key(&c, &k, &kl, err);
        if (step != MICA_OK) {
            mica_bt_cursor_close(&c);
            return step;
        }
        int64_t expire_at = 0;
        const uint8_t *pk = NULL;
        size_t pklen = 0;
        rc = ttl_key_parse((const uint8_t *)k, kl, &expire_at, &pk, &pklen);
        mica_bt_cursor_close(&c);
        if (rc != MICA_OK)
            return mica_err_set(err, MICA_ERR_CORRUPT, "corrupt expiry index entry");
        if (expire_at > now) break; /* the index is ordered: nothing else expired */

        /* Copy the key out: deleting invalidates the cursor's page. */
        uint8_t *keycopy = (uint8_t *)mica_malloc(pklen ? pklen : 1);
        if (!keycopy) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        if (pklen) memcpy(keycopy, pk, pklen);

        int deleted = 0;
        rc = mica_db_record_del(db, m, keycopy, pklen, &deleted, err);
        if (rc == MICA_OK && !deleted) {
            /* The record is already gone: drop the stale expiry entry so the
             * sweep makes progress. */
            mica_buf tk;
            mica_buf_init(&tk);
            rc = ttl_key_build(expire_at, keycopy, pklen, &tk, err);
            if (rc == MICA_OK) {
                mica_btree t2 = {db->pager, MICA_VIEW_WORKING, m->ttl_root};
                int d2 = 0;
                rc = mica_bt_del(&t2, tk.data, tk.len, &d2, err);
                if (rc == MICA_OK) {
                    m->ttl_root = t2.root;
                    if (d2 && m->ttl_entries) m->ttl_entries--;
                    m->dirty = 1;
                }
            }
            mica_buf_free(&tk);
        }
        mica_mfree(keycopy);
        if (rc != MICA_OK) return rc;
        if (deleted) {
            (*total)++;
            atomic_fetch_add_explicit(&db->s_expired, 1, memory_order_relaxed);
        }
    }
    return MICA_OK;
}

int mica_db_expire_locked(mica_db *db, size_t max_records, size_t *removed, mica_err *err) {
    size_t total = 0;
    int64_t now = mica_now_ms();
    /* Collections already in the overlay. */
    for (size_t b = 0; b < db->wcat.nbuckets; b++) {
        for (mica_coll_meta *m = db->wcat.buckets[b]; m; m = m->next) {
            if (m->dropped) continue;
            int rc = expire_collection(db, m, now, max_records, &total, err);
            if (rc != MICA_OK) return rc;
        }
    }
    /* Committed collections that the overlay has not touched. */
    for (size_t b = 0; b < db->cat.nbuckets; b++) {
        for (mica_coll_meta *cm = db->cat.buckets[b]; cm; cm = cm->next) {
            if (mica_cat_table_find(&db->wcat, cm->name, cm->name_len)) continue;
            mica_coll_meta *m = mica_db_coll_writable(db, cm->name, cm->name_len, err);
            if (!m) continue;
            int rc = expire_collection(db, m, now, max_records, &total, err);
            if (rc != MICA_OK) return rc;
        }
    }
    if (removed) *removed = total;
    return MICA_OK;
}

int mica_expire(mica_db *db, size_t max_records, size_t *removed, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    size_t total = 0;
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        rc = mica_db_expire_locked(db, max_records, &total, err);
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    if (removed) *removed = total;
    return rc;
}

/* =========================================================================
 * Statistics and diagnostics
 * ====================================================================== */

int mica_get_stats(mica_db *db, mica_stats *out, mica_err *err) {
    if (!db || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    memset(out, 0, sizeof(*out));
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);

    uint64_t page_count = 0, free_pages = 0, change_seq = 0, change_count = 0;
    mica_db_hdr_get(db, view, MICA_HDR_PAGECOUNT, &page_count, NULL);
    mica_db_hdr_get(db, view, MICA_HDR_FREECOUNT, &free_pages, NULL);
    mica_db_hdr_get(db, view, MICA_HDR_CHANGESEQ, &change_seq, NULL);
    mica_db_hdr_get(db, view, MICA_HDR_CHANGECOUNT, &change_count, NULL);

    uint64_t collections = 0, indexes = 0, records = 0, ttl = 0;
    for (size_t b = 0; b < db->cat.nbuckets; b++) {
        for (mica_coll_meta *m = db->cat.buckets[b]; m; m = m->next) {
            mica_coll_meta *w = view == MICA_VIEW_WORKING
                                    ? mica_cat_table_find(&db->wcat, m->name, m->name_len)
                                    : NULL;
            if (w && w->dropped) continue;
            const mica_coll_meta *src = w ? w : m;
            collections++;
            indexes += src->nindexes;
            records += src->doc_count;
            ttl += src->ttl_entries;
        }
    }
    if (view == MICA_VIEW_WORKING) {
        for (size_t b = 0; b < db->wcat.nbuckets; b++) {
            for (mica_coll_meta *m = db->wcat.buckets[b]; m; m = m->next) {
                if (m->dropped || mica_cat_table_find(&db->cat, m->name, m->name_len))
                    continue;
                collections++;
                indexes += m->nindexes;
                records += m->doc_count;
                ttl += m->ttl_entries;
            }
        }
    }

    out->page_size = db->pager->page_size;
    out->page_count = page_count;
    out->free_pages = free_pages;
    out->db_size_bytes = page_count * db->pager->page_size;
    out->collections = collections;
    out->indexes = indexes;
    out->records = records;
    out->ttl_entries = ttl;
    out->expired_records = atomic_load_explicit(&db->s_expired, memory_order_relaxed);
    mica_pager_stats(db->pager, &out->cache_hits, &out->cache_misses, &out->cache_evictions,
                     &out->cache_pages, &out->cache_bytes);
    out->working_pages = mica_pager_working_count(db->pager);
    out->wal_size_bytes = db->wal ? mica_wal_size(db->wal) : 0;
    out->wal_records = db->wal ? db->wal->records : 0;
    out->changes_pending = change_count;
    out->last_change_seq = change_seq;
    out->txns_committed = db->s_committed;
    out->txns_rolled_back = db->s_rolled_back;
    out->queries = atomic_load_explicit(&db->s_queries, memory_order_relaxed);
    out->index_scans = atomic_load_explicit(&db->s_index_scans, memory_order_relaxed);
    out->full_scans = atomic_load_explicit(&db->s_full_scans, memory_order_relaxed);
    out->docs_examined = atomic_load_explicit(&db->s_docs_examined, memory_order_relaxed);
    out->results_returned = atomic_load_explicit(&db->s_results, memory_order_relaxed);
    out->bytes_read = db->pager->bytes_read;
    out->bytes_written = db->pager->bytes_written;
    out->memory_bytes = mica_mem_used();
    out->cache_limit_bytes = db->cfg.cache_bytes;
    mica_db_unlock(db);
    return MICA_OK;
}

int mica_get_wal_info(mica_db *db, mica_wal_info *out, mica_err *err) {
    if (!db || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    return mica_wal_inspect(db->path, db->pager->page_size, out, err);
}

int mica_read_file_info(const char *path, mica_file_info *out, mica_err *err) {
    if (!path || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    memset(out, 0, sizeof(*out));
    mica_config cfg;
    mica_config_default(&cfg);
    cfg.read_only = 1;
    cfg.create_if_missing = 0;
    mica_pager *p = NULL;
    int rc = mica_pager_open(path, &cfg, &p, err);
    if (rc != MICA_OK) return rc;
    rc = mica_pager_load(p, err);
    if (rc == MICA_OK) {
        uint64_t size = 0;
        mica_os_fsize(p->fd, &size, err);
        out->format_version = MICA_FORMAT_VERSION;
        out->page_size = p->page_size;
        out->file_size = size;
        mica_page *pg = NULL;
        if (mica_pager_get(p, 0, MICA_VIEW_COMMITTED, &pg, err) == MICA_OK) {
            out->page_count = mica_rd64(pg->data + MICA_HDR_PAGECOUNT);
            out->free_pages = mica_rd64(pg->data + MICA_HDR_FREECOUNT);
            out->catalog_root = mica_rd64(pg->data + MICA_HDR_CATROOT);
            out->change_seq = mica_rd64(pg->data + MICA_HDR_CHANGESEQ);
            mica_pager_put(p, pg);
        } else {
            rc = err ? err->code : MICA_ERR_CORRUPT;
        }
    }
    mica_pager_close(p, NULL);
    return rc;
}

/* =========================================================================
 * Change feed reader
 * ====================================================================== */

int mica_changes_read(mica_db *db, uint64_t after_seq, size_t max, mica_change **changes,
                      size_t *count, mica_err *err) {
    if (!db || !changes || !count)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *changes = NULL;
    *count = 0;
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    int view = mica_db_view(db);
    uint64_t root = 0;
    rc = mica_db_hdr_get(db, view, MICA_HDR_CHANGEROOT, &root, err);
    if (rc != MICA_OK || root == 0 || max == 0 || after_seq == UINT64_MAX) {
        mica_db_unlock(db);
        return rc;
    }
    mica_btree t = {db->pager, view, root};
    mica_bt_cursor c;
    rc = mica_bt_cursor_open(&t, &c, err);
    if (rc != MICA_OK) {
        mica_db_unlock(db);
        return rc;
    }
    uint8_t start[8];
    be64(after_seq + 1, start);
    int step = mica_bt_cursor_seek_ge(&c, start, sizeof(start), err);
    mica_change *list = NULL;
    size_t n = 0, cap = 0;
    while (step == MICA_OK && n < max) {
        mica_buf val;
        mica_buf_init(&val);
        step = mica_bt_cursor_value(&c, &val, err);
        if (step != MICA_OK) {
            mica_buf_free(&val);
            break;
        }
        /* value: u8 op | u64 ts | u32 clen | coll | u32 klen | key | u32 dlen | doc */
        size_t pos = 0;
        int bad = 0;
        if (val.len < 1 + 8 + 4) bad = 1;
        uint8_t op = bad ? 0 : val.data[0];
        uint64_t ts = bad ? 0 : mica_rd64(val.data + 1);
        pos = 9;
        uint32_t clen = 0, klen = 0, dlen = 0;
        if (!bad) {
            if (val.len - pos < 4) bad = 1;
            else {
                clen = mica_rd32(val.data + pos);
                pos += 4;
                if (clen > val.len - pos) bad = 1;
            }
        }
        const uint8_t *cptr = bad ? NULL : val.data + pos;
        if (!bad) pos += clen;
        if (!bad) {
            if (val.len - pos < 4) bad = 1;
            else {
                klen = mica_rd32(val.data + pos);
                pos += 4;
                if (klen > val.len - pos) bad = 1;
            }
        }
        const uint8_t *kptr = bad ? NULL : val.data + pos;
        if (!bad) pos += klen;
        if (!bad) {
            if (val.len - pos < 4) bad = 1;
            else {
                dlen = mica_rd32(val.data + pos);
                pos += 4;
                if (dlen > val.len - pos) bad = 1;
            }
        }
        const uint8_t *dptr = bad ? NULL : val.data + pos;
        if (bad) {
            mica_buf_free(&val);
            step = mica_err_set(err, MICA_ERR_CORRUPT, "corrupt change record");
            break;
        }
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            mica_change *nl = (mica_change *)mica_realloc(list, ncap * sizeof(mica_change));
            if (!nl) {
                mica_buf_free(&val);
                step = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                break;
            }
            list = nl;
            cap = ncap;
        }
        mica_change *ch = &list[n];
        memset(ch, 0, sizeof(*ch));
        const void *keyp = NULL;
        size_t keyl = 0;
        step = mica_bt_cursor_key(&c, &keyp, &keyl, err);
        if (step != MICA_OK || keyl != 8) {
            mica_buf_free(&val);
            if (step == MICA_OK) step = mica_err_set(err, MICA_ERR_CORRUPT, "bad change key");
            break;
        }
        uint64_t seq = 0;
        for (int i = 0; i < 8; i++) seq = (seq << 8) | ((const uint8_t *)keyp)[i];
        ch->seq = seq;
        ch->op = op;
        ch->timestamp_ms = (int64_t)ts;
        ch->collection = mica_strndup((const char *)cptr, clen);
        ch->key = mica_malloc(klen ? klen : 1);
        ch->key_len = klen;
        ch->doc = dlen ? mica_malloc(dlen) : NULL;
        ch->doc_len = dlen;
        if (!ch->collection || !ch->key || (dlen && !ch->doc)) {
            mica_mfree(ch->collection);
            mica_mfree(ch->key);
            mica_mfree(ch->doc);
            mica_buf_free(&val);
            step = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            break;
        }
        if (klen) memcpy(ch->key, kptr, klen);
        if (dlen) memcpy(ch->doc, dptr, dlen);
        n++;
        mica_buf_free(&val);
        step = mica_bt_cursor_next(&c, err);
    }
    mica_bt_cursor_close(&c);
    mica_db_unlock(db);
    if (step == MICA_DONE) step = MICA_OK;
    if (step != MICA_OK) {
        mica_changes_free(list, n);
        return step;
    }
    *changes = list;
    *count = n;
    return MICA_OK;
}

void mica_changes_free(mica_change *changes, size_t count) {
    if (!changes) return;
    for (size_t i = 0; i < count; i++) {
        mica_mfree(changes[i].collection);
        mica_mfree(changes[i].key);
        mica_mfree(changes[i].doc);
    }
    mica_mfree(changes);
}

int mica_changes_last_seq(mica_db *db, uint64_t *seq, mica_err *err) {
    if (!db || !seq) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *seq = 0;
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_hdr_get(db, mica_db_view(db), MICA_HDR_CHANGESEQ, seq, err);
    mica_db_unlock(db);
    return rc;
}

int mica_changes_set_max(mica_db *db, size_t max, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_db_write_begin(db, err);
    if (rc == MICA_OK) {
        db->cfg.changefeed_max = max;
        /* An explicit retention change applies immediately; the commit
         * path only trims lazily. */
        rc = mica_db_change_trim(db, 1, err);
        rc = finish_write(db, rc, err);
    }
    mica_db_unlock(db);
    return rc;
}
