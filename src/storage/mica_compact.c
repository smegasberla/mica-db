/*
 * mica_compact.c - rewrite the database into a densely packed file.
 *
 * Compaction streams every live record, in primary key order, into a brand
 * new file: trees are rebuilt by appending sorted keys, so leaves end up
 * almost full, dropped data and expired records disappear, and the file
 * shrinks to what the live data needs.  Memory use stays bounded by the page
 * cache - nothing is loaded into RAM wholesale.
 *
 * The new file is built next to the old one (<db>-tmp), synced, and then
 * renamed over it, so a crash at any point leaves either the old database
 * or the new one, never a mixture.
 */
#include "mica_internal.h"

#include <stdlib.h>

typedef struct rec_parts {
    int64_t        expire_at;
    const uint8_t *doc;
    size_t         doc_len;
} rec_parts;

static int record_split(const uint8_t *rec, size_t len, rec_parts *out) {
    if (len < 1) return MICA_ERR_CORRUPT;
    uint8_t flags = rec[0];
    if (flags & ~MICA_REC_FLAG_EXPIRE) return MICA_ERR_CORRUPT;
    if (flags & MICA_REC_FLAG_EXPIRE) {
        if (len < 9) return MICA_ERR_CORRUPT;
        out->expire_at = (int64_t)mica_rd64(rec + 1);
        out->doc = rec + 9;
        out->doc_len = len - 9;
    } else {
        out->expire_at = 0;
        out->doc = rec + 1;
        out->doc_len = len - 1;
    }
    return MICA_OK;
}

static int dst_hdr_get(mica_pager *p, int view, size_t off, uint64_t *v, mica_err *err) {
    mica_page *pg = NULL;
    int rc = mica_pager_get(p, 0, view, &pg, err);
    if (rc != MICA_OK) return rc;
    *v = mica_rd64(pg->data + off);
    mica_pager_put(p, pg);
    return MICA_OK;
}

static int dst_hdr_set(mica_pager *p, size_t off, uint64_t v, mica_err *err) {
    mica_page *pg = NULL;
    int rc = mica_pager_get_write(p, 0, &pg, err);
    if (rc != MICA_OK) return rc;
    mica_wr64(pg->data + off, v);
    mica_pager_put(p, pg);
    return MICA_OK;
}

static int ttl_key_build(int64_t expire_at, const void *pk, size_t pklen, mica_buf *out) {
    uint64_t u = (uint64_t)expire_at;
    for (int i = 0; i < 8; i++) {
        if (mica_buf_append_u8(out, (uint8_t)(u >> (56 - 8 * i))) != MICA_OK)
            return MICA_ERR_NOMEM;
    }
    if (mica_buf_append_u32(out, (uint32_t)pklen) != MICA_OK) return MICA_ERR_NOMEM;
    if (mica_buf_append(out, pk, pklen) != MICA_OK) return MICA_ERR_NOMEM;
    return MICA_OK;
}

/* Rebuild one collection in the destination pager. */
static int compact_collection(mica_db *db, mica_pager *dst, mica_coll_meta *src,
                              mica_coll_meta *nm, mica_err *err) {
    mica_btree src_tree = {db->pager, MICA_VIEW_COMMITTED, src->primary_root};
    mica_btree dprimary = {dst, MICA_VIEW_WORKING, 0};
    mica_btree dttl = {dst, MICA_VIEW_WORKING, 0};
    mica_btree *didx = NULL;
    if (nm->nindexes) {
        didx = (mica_btree *)mica_calloc(nm->nindexes, sizeof(mica_btree));
        if (!didx) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        for (size_t i = 0; i < nm->nindexes; i++) {
            didx[i].pager = dst;
            didx[i].working = MICA_VIEW_WORKING;
            didx[i].root = 0;
        }
    }

    mica_bt_cursor c;
    int rc = mica_bt_cursor_open(&src_tree, &c, err);
    if (rc != MICA_OK) {
        mica_mfree(didx);
        return rc;
    }
    int step = mica_bt_cursor_first(&c, err);
    int64_t now = mica_now_ms();
    while (step == MICA_OK) {
        const void *key = NULL;
        size_t klen = 0;
        step = mica_bt_cursor_key(&c, &key, &klen, err);
        if (step != MICA_OK) break;
        mica_buf rec;
        mica_buf_init(&rec);
        step = mica_bt_cursor_value(&c, &rec, err);
        if (step == MICA_OK) {
            rec_parts rp;
            if (record_split(rec.data, rec.len, &rp) != MICA_OK) {
                mica_buf_free(&rec);
                step = mica_err_set(err, MICA_ERR_CORRUPT, "corrupt record during compaction");
                break;
            }
            if (rp.expire_at > 0 && rp.expire_at <= now) {
                /* Expired records are dropped: compaction is the cheapest
                 * moment to reclaim them. */
                mica_buf_free(&rec);
                step = mica_bt_cursor_next(&c, err);
                continue;
            }
            rc = mica_bt_put(&dprimary, key, klen, rec.data, rec.len, err);
            if (rc == MICA_OK) nm->doc_count++;
            if (rc == MICA_OK && rp.expire_at > 0) {
                mica_buf tk;
                mica_buf_init(&tk);
                rc = ttl_key_build(rp.expire_at, key, klen, &tk);
                if (rc == MICA_OK) rc = mica_bt_put(&dttl, tk.data, tk.len, "", 0, err);
                mica_buf_free(&tk);
                if (rc == MICA_OK) nm->ttl_entries++;
            }
            if (rc == MICA_OK && nm->nindexes) {
                mica_doc *doc = NULL;
                rc = mica_codec_decode_doc(rp.doc, rp.doc_len, &doc, err);
                if (rc == MICA_OK) {
                    for (size_t i = 0; rc == MICA_OK && i < nm->nindexes; i++) {
                        mica_buf ikey;
                        mica_buf_init(&ikey);
                        int has = 0;
                        rc = mica_db_index_key_for(&nm->indexes[i], doc, key, klen, &ikey,
                                                   &has, err);
                        if (rc == MICA_OK && has) {
                            rc = mica_bt_put(&didx[i], ikey.data, ikey.len, "", 0, err);
                            if (rc == MICA_OK) nm->indexes[i].entries++;
                        }
                        mica_buf_free(&ikey);
                    }
                }
                mica_doc_free(doc);
            }
        }
        mica_buf_free(&rec);
        if (step != MICA_OK || rc != MICA_OK) break;
        step = mica_bt_cursor_next(&c, err);
    }
    mica_bt_cursor_close(&c);
    if (step == MICA_DONE) step = MICA_OK;
    if (rc == MICA_OK && step != MICA_OK) rc = step;
    if (rc == MICA_OK) {
        nm->primary_root = dprimary.root;
        nm->ttl_root = dttl.root;
        for (size_t i = 0; i < nm->nindexes; i++) nm->indexes[i].root = didx[i].root;
    }
    mica_mfree(didx);
    return rc;
}

int mica_compact_locked(mica_db *db, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    if (db->read_only)
        return mica_err_set(err, MICA_ERR_READONLY, "cannot compact a read-only database");
    if (db->txn_active)
        return mica_err_set(err, MICA_ERR_TXN_ACTIVE,
                            "commit or roll back the open transaction before compacting");

    /* Start from a checkpointed file so the log cannot outlive the swap. */
    int rc = mica_pager_flush(db->pager, err);
    if (rc == MICA_OK && db->wal) rc = mica_wal_truncate(db->wal, err);
    if (rc != MICA_OK) return rc;

    size_t plen = strlen(db->path);
    char *tmp = (char *)mica_malloc(plen + 8);
    if (!tmp) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    memcpy(tmp, db->path, plen);
    memcpy(tmp + plen, MICA_TMP_EXTENSION, strlen(MICA_TMP_EXTENSION) + 1);
    mica_os_unlink(tmp);
    /* A leftover log next to the temporary file would be mistaken for its
     * own; the temporary file gets a fresh id anyway. */
    {
        char *twal = mica_wal_path(tmp);
        if (twal) {
            mica_os_unlink(twal);
            mica_mfree(twal);
        }
    }

    mica_config cfg = db->cfg;
    cfg.read_only = 0;
    cfg.create_if_missing = 1;
    cfg.page_size = db->pager->page_size;

    mica_pager *dst = NULL;
    rc = mica_pager_open(tmp, &cfg, &dst, err);
    if (rc == MICA_OK) rc = mica_pager_create(dst, err);
    if (rc == MICA_OK) mica_pager_working_begin(dst, 1);
    if (rc != MICA_OK) {
        if (dst) mica_pager_close(dst, NULL);
        mica_os_unlink(tmp);
        mica_mfree(tmp);
        return rc;
    }

    uint64_t cat_root = 0;
    rc = dst_hdr_get(dst, MICA_VIEW_WORKING, MICA_HDR_CATROOT, &cat_root, err);
    mica_btree dcat = {dst, MICA_VIEW_WORKING, cat_root};

    /* Rebuild every collection, then write the catalog entries. */
    for (size_t b = 0; rc == MICA_OK && b < db->cat.nbuckets; b++) {
        for (mica_coll_meta *src = db->cat.buckets[b]; rc == MICA_OK && src;
             src = src->next) {
            mica_coll_meta *nm = mica_coll_meta_clone(src);
            if (!nm) {
                rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                break;
            }
            nm->primary_root = 0;
            nm->ttl_root = 0;
            nm->doc_count = 0;
            nm->ttl_entries = 0;
            for (size_t i = 0; i < nm->nindexes; i++) {
                nm->indexes[i].root = 0;
                nm->indexes[i].entries = 0;
            }
            rc = compact_collection(db, dst, src, nm, err);
            if (rc == MICA_OK) {
                mica_buf enc;
                mica_buf_init(&enc);
                rc = mica_cat_encode(nm, &enc, err);
                if (rc == MICA_OK)
                    rc = mica_bt_put(&dcat, nm->name, nm->name_len, enc.data, enc.len, err);
                mica_buf_free(&enc);
            }
            mica_coll_meta_free(nm);
        }
    }
    if (rc == MICA_OK && dcat.root != cat_root)
        rc = dst_hdr_set(dst, MICA_HDR_CATROOT, dcat.root, err);

    /* Carry the change log over unchanged. */
    if (rc == MICA_OK) {
        uint64_t src_change = 0, seq = 0, count = 0;
        rc = mica_db_hdr_get(db, MICA_VIEW_COMMITTED, MICA_HDR_CHANGEROOT, &src_change, err);
        if (rc == MICA_OK)
            rc = mica_db_hdr_get(db, MICA_VIEW_COMMITTED, MICA_HDR_CHANGESEQ, &seq, err);
        if (rc == MICA_OK)
            rc = mica_db_hdr_get(db, MICA_VIEW_COMMITTED, MICA_HDR_CHANGECOUNT, &count, err);
        if (rc == MICA_OK && src_change != 0) {
            mica_btree schange = {db->pager, MICA_VIEW_COMMITTED, src_change};
            mica_btree dchange = {dst, MICA_VIEW_WORKING, 0};
            mica_bt_cursor c;
            rc = mica_bt_cursor_open(&schange, &c, err);
            if (rc == MICA_OK) {
                int step = mica_bt_cursor_first(&c, err);
                while (step == MICA_OK) {
                    const void *k = NULL;
                    size_t kl = 0;
                    step = mica_bt_cursor_key(&c, &k, &kl, err);
                    if (step != MICA_OK) break;
                    mica_buf v;
                    mica_buf_init(&v);
                    step = mica_bt_cursor_value(&c, &v, err);
                    if (step == MICA_OK) rc = mica_bt_put(&dchange, k, kl, v.data, v.len, err);
                    mica_buf_free(&v);
                    if (step != MICA_OK || rc != MICA_OK) break;
                    step = mica_bt_cursor_next(&c, err);
                }
                mica_bt_cursor_close(&c);
                if (step == MICA_DONE) step = MICA_OK;
                if (rc == MICA_OK && step != MICA_OK) rc = step;
            }
            if (rc == MICA_OK) rc = dst_hdr_set(dst, MICA_HDR_CHANGEROOT, dchange.root, err);
        }
        if (rc == MICA_OK) rc = dst_hdr_set(dst, MICA_HDR_CHANGESEQ, seq, err);
        if (rc == MICA_OK) rc = dst_hdr_set(dst, MICA_HDR_CHANGECOUNT, count, err);
    }

    if (rc == MICA_OK) rc = mica_pager_working_writeout(dst, err);
    if (rc == MICA_OK) rc = mica_pager_close(dst, err);
    else mica_pager_close(dst, NULL);
    if (rc == MICA_OK) rc = mica_os_rename(tmp, db->path, err);
    if (rc == MICA_OK) rc = mica_os_sync_dir(db->path, err);
    if (rc != MICA_OK) {
        mica_os_unlink(tmp);
        mica_mfree(tmp);
        return rc;
    }
    mica_mfree(tmp);

    /* The handle still points at the unlinked old file: swap in a pager on
     * the new one and reload the catalog. */
    mica_pager *old = db->pager;
    mica_wal *oldwal = db->wal;
    mica_pager *np = NULL;
    rc = mica_pager_open(db->path, &db->cfg, &np, err);
    if (rc != MICA_OK) return rc;
    mica_wal *nw = NULL;
    rc = mica_wal_open(db->path, np->page_size, np->db_id, 1, &nw, err);
    if (rc == MICA_OK) {
        np->wal = nw;
        rc = mica_pager_load(np, err);
    }
    if (rc != MICA_OK) {
        np->wal = NULL;
        mica_wal_close(nw);
        mica_pager_close(np, NULL);
        return rc;
    }
    mica_cat_table newcat;
    mica_cat_table_init(&newcat);
    uint64_t newroot = 0;
    /* The reopened pager has no working set yet, so its header is read
     * from the committed view. */
    rc = dst_hdr_get(np, MICA_VIEW_COMMITTED, MICA_HDR_CATROOT, &newroot, err);
    if (rc == MICA_OK && newroot != 0) {
        mica_btree ct = {np, MICA_VIEW_COMMITTED, newroot};
        rc = mica_cat_load(&ct, &newcat, err);
    }
    if (rc != MICA_OK) {
        mica_cat_table_free(&newcat);
        np->wal = NULL;
        mica_wal_close(nw);
        mica_pager_close(np, NULL);
        return rc;
    }
    mica_cat_table_free(&db->cat);
    db->cat = newcat;
    db->cat_root = newroot;
    db->wcat_root = newroot;
    old->wal = NULL;
    mica_pager_close(old, NULL);
    mica_wal_close(oldwal);
    db->pager = np;
    db->wal = nw;
    db->commit_version++;
    db->working_version++;
    return MICA_OK;
}

int mica_compact(mica_db *db, mica_err *err) {
    if (!db) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null database");
    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_compact_locked(db, err);
    mica_db_unlock(db);
    return rc;
}
