/*
 * mica_integrity.c - read-only verification of a whole database.
 *
 * The check walks every page and every structure and reports what it
 * finds.  It never repairs anything: a corrupted database is left exactly
 * as it is so that an operator can decide what to do.
 *
 * What is verified
 *   - page 0: signature, version, page size, counters, checksum
 *   - every page: checksum, self reference, type, cell directory bounds
 *   - the free list: no cycles, correct length, every entry marked free
 *   - the catalog: structure, entry decoding, index metadata
 *   - every B+ tree: key order, depth uniformity, leaf chain, cell bounds,
 *     overflow chains
 *   - every record: header flags, document decoding
 *   - every index entry: the record exists and the indexed value matches
 *   - every record: the entries its indexes should hold are present
 *   - every expiry entry: the record exists and carries that expiry
 *   - page ownership: pages that belong to nothing are reported as leaked
 */
#include "mica_internal.h"

#include <stdarg.h>
#include <stdlib.h>

#define MICA_CHECK_MAX_MESSAGES 64

int mica_report_add(mica_check_report *r, const char *fmt, ...) {
    if (!r) return MICA_ERR_INVALID_ARG;
    if (r->message_count >= MICA_CHECK_MAX_MESSAGES) return MICA_OK;
    char **nm = (char **)mica_realloc(r->messages, (r->message_count + 1) * sizeof(char *));
    if (!nm) return MICA_ERR_NOMEM;
    r->messages = nm;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    r->messages[r->message_count] = mica_strdup(buf);
    if (!r->messages[r->message_count]) return MICA_ERR_NOMEM;
    r->message_count++;
    return MICA_OK;
}

void mica_check_report_free(mica_check_report *report) {
    if (!report) return;
    for (size_t i = 0; i < report->message_count; i++) mica_mfree(report->messages[i]);
    mica_mfree(report->messages);
    memset(report, 0, sizeof(*report));
}

/* ------------------------------------------------------------------------
 * Bitmap of visited pages
 * ---------------------------------------------------------------------- */

typedef struct pagemap {
    uint8_t *bits;
    uint64_t nbits;
} pagemap;

static int pagemap_alloc(pagemap *m, uint64_t nbits) {
    m->nbits = nbits;
    size_t bytes = (size_t)((nbits + 7) / 8);
    m->bits = (uint8_t *)mica_calloc(bytes ? bytes : 1, 1);
    return m->bits ? MICA_OK : MICA_ERR_NOMEM;
}

static void pagemap_free(pagemap *m) { mica_mfree(m->bits); m->bits = NULL; }

static int pagemap_test(const pagemap *m, uint64_t i) {
    if (i >= m->nbits) return 0;
    return (m->bits[i / 8] >> (i % 8)) & 1;
}

static void pagemap_set(pagemap *m, uint64_t i) {
    if (i < m->nbits) m->bits[i / 8] |= (uint8_t)(1u << (i % 8));
}

/* ------------------------------------------------------------------------
 * Visitor contexts
 * ---------------------------------------------------------------------- */

typedef struct check_ctx {
    mica_db           *db;
    mica_check_report *rep;
    mica_coll_meta    *coll;
    mica_index_meta   *ix;
    uint64_t           records;
    uint64_t           index_entries;
    uint64_t           ttl_entries;
    int                view;
} check_ctx;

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

/* Visitor for a collection's primary tree. */
static int visit_record(const void *key, size_t klen, const void *val, size_t vlen,
                        void *ctx, mica_err *err) {
    (void)err;
    check_ctx *c = (check_ctx *)ctx;
    mica_check_report *rep = c->rep;
    c->records++;

    rec_parts rp;
    if (record_split((const uint8_t *)val, vlen, &rp) != MICA_OK) {
        rep->record_errors++;
        mica_report_add(rep, "record with a corrupt header (key of %zu bytes)", klen);
        return MICA_OK;
    }
    mica_doc *doc = NULL;
    mica_err local;
    mica_err_clear(&local);
    if (mica_codec_decode_doc(rp.doc, rp.doc_len, &doc, &local) != MICA_OK) {
        rep->record_errors++;
        mica_report_add(rep, "record does not decode: %s", local.msg);
        return MICA_OK;
    }

    /* Every index must hold an entry for this record. */
    for (size_t i = 0; i < c->coll->nindexes; i++) {
        mica_index_meta *ix = &c->coll->indexes[i];
        const mica_value *v = mica_path_resolve(doc, ix->path, ix->path_len);
        if ((!v || v->type == MICA_TYPE_NULL) && ix->unique) continue; /* sparse */
        if (v && (v->type == MICA_TYPE_ARRAY || v->type == MICA_TYPE_OBJECT)) {
            rep->index_errors++;
            mica_report_add(rep, "index '%s' holds an entry for a value that cannot be "
                                 "indexed", ix->name);
            continue;
        }
        mica_buf ikey;
        mica_buf_init(&ikey);
        mica_value nullv = mica_value_null();
        int rc = mica_idx_encode_key(v ? v : &nullv, key, klen, &ikey, &local);
        if (rc == MICA_OK) {
            mica_btree it = {c->db->pager, c->view, ix->root};
            mica_buf tmp;
            mica_buf_init(&tmp);
            int found = 0;
            if (mica_bt_get(&it, ikey.data, ikey.len, &tmp, &found, &local) == MICA_OK &&
                !found) {
                rep->index_errors++;
                mica_report_add(rep, "index '%s' is missing an entry for a record",
                                ix->name);
            }
            mica_buf_free(&tmp);
        }
        mica_buf_free(&ikey);
    }

    /* An expiry entry must exist if and only if the record expires. */
    if (rp.expire_at > 0) {
        mica_buf tk;
        mica_buf_init(&tk);
        uint64_t u = (uint64_t)rp.expire_at;
        for (int b = 0; b < 8; b++) mica_buf_append_u8(&tk, (uint8_t)(u >> (56 - 8 * b)));
        mica_buf_append_u32(&tk, (uint32_t)klen);
        mica_buf_append(&tk, key, klen);
        mica_btree tt = {c->db->pager, c->view, c->coll->ttl_root};
        mica_buf tmp;
        mica_buf_init(&tmp);
        int found = 0;
        if (mica_bt_get(&tt, tk.data, tk.len, &tmp, &found, &local) == MICA_OK && !found) {
            rep->record_errors++;
            mica_report_add(rep, "a record with an expiry has no expiry index entry");
        }
        mica_buf_free(&tmp);
        mica_buf_free(&tk);
    }
    mica_doc_free(doc);
    return MICA_OK;
}

/* Visitor for a secondary index tree. */
static int visit_index_entry(const void *key, size_t klen, const void *val, size_t vlen,
                             void *ctx, mica_err *err) {
    (void)val;
    (void)vlen;
    (void)err;
    check_ctx *c = (check_ctx *)ctx;
    mica_check_report *rep = c->rep;
    c->index_entries++;

    const uint8_t *k = (const uint8_t *)key;
    size_t vlen_part = mica_idx_value_len(k, klen);
    if (vlen_part == 0 || vlen_part > klen) {
        rep->index_errors++;
        mica_report_add(rep, "index '%s' holds a malformed key", c->ix->name);
        return MICA_OK;
    }
    /* Unescape the primary key suffix. */
    mica_buf pk;
    mica_buf_init(&pk);
    for (size_t i = vlen_part; i < klen; i++) {
        if (k[i] == 0x00) {
            if (i + 1 >= klen || k[i + 1] != 0xff) {
                rep->index_errors++;
                mica_report_add(rep, "index '%s' holds a malformed key", c->ix->name);
                mica_buf_free(&pk);
                return MICA_OK;
            }
            mica_buf_append_u8(&pk, 0x00);
            i++;
        } else {
            mica_buf_append_u8(&pk, k[i]);
        }
    }

    mica_btree pt = {c->db->pager, c->view, c->coll->primary_root};
    mica_buf rec;
    mica_buf_init(&rec);
    int found = 0;
    mica_err local;
    mica_err_clear(&local);
    int rc = mica_bt_get(&pt, pk.data, pk.len, &rec, &found, &local);
    if (rc != MICA_OK || !found) {
        rep->index_errors++;
        mica_report_add(rep, "index '%s' points at a record that does not exist",
                        c->ix->name);
        mica_buf_free(&rec);
        mica_buf_free(&pk);
        return MICA_OK;
    }
    rec_parts rp;
    if (record_split(rec.data, rec.len, &rp) != MICA_OK) {
        rep->index_errors++;
        mica_report_add(rep, "index '%s' points at a corrupt record", c->ix->name);
        mica_buf_free(&rec);
        mica_buf_free(&pk);
        return MICA_OK;
    }
    mica_doc *doc = NULL;
    if (mica_codec_decode_doc(rp.doc, rp.doc_len, &doc, &local) != MICA_OK) {
        rep->index_errors++;
        mica_report_add(rep, "index '%s' points at a record that does not decode",
                        c->ix->name);
        mica_buf_free(&rec);
        mica_buf_free(&pk);
        return MICA_OK;
    }
    const mica_value *v = mica_path_resolve(doc, c->ix->path, c->ix->path_len);
    mica_buf expect;
    mica_buf_init(&expect);
    mica_value nullv = mica_value_null();
    int ok = 1;
    if (mica_idx_encode_value(v ? v : &nullv, &expect, &local) != MICA_OK) {
        ok = 0;
    } else if (expect.len != vlen_part || memcmp(expect.data, k, vlen_part) != 0) {
        ok = 0;
    }
    if (!ok) {
        rep->index_errors++;
        mica_report_add(rep, "index '%s' holds a stale value for a record", c->ix->name);
    }
    mica_buf_free(&expect);
    mica_doc_free(doc);
    mica_buf_free(&rec);
    mica_buf_free(&pk);
    return MICA_OK;
}

/* Visitor for a collection's expiry index. */
static int visit_ttl_entry(const void *key, size_t klen, const void *val, size_t vlen,
                           void *ctx, mica_err *err) {
    (void)val;
    (void)vlen;
    (void)err;
    check_ctx *c = (check_ctx *)ctx;
    mica_check_report *rep = c->rep;
    c->ttl_entries++;
    const uint8_t *k = (const uint8_t *)key;
    if (klen < 12) {
        rep->record_errors++;
        mica_report_add(rep, "malformed expiry index entry");
        return MICA_OK;
    }
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) u = (u << 8) | k[i];
    int64_t expire_at = (int64_t)u;
    uint32_t pklen = mica_rd32(k + 8);
    if ((size_t)pklen != klen - 12) {
        rep->record_errors++;
        mica_report_add(rep, "malformed expiry index entry");
        return MICA_OK;
    }
    mica_btree pt = {c->db->pager, c->view, c->coll->primary_root};
    mica_buf rec;
    mica_buf_init(&rec);
    int found = 0;
    mica_err local;
    mica_err_clear(&local);
    int rc = mica_bt_get(&pt, k + 12, pklen, &rec, &found, &local);
    if (rc != MICA_OK || !found) {
        rep->record_errors++;
        mica_report_add(rep, "expiry index points at a record that does not exist");
        mica_buf_free(&rec);
        return MICA_OK;
    }
    rec_parts rp;
    if (record_split(rec.data, rec.len, &rp) != MICA_OK || rp.expire_at != expire_at) {
        rep->record_errors++;
        mica_report_add(rep, "expiry index disagrees with the record it points at");
    }
    mica_buf_free(&rec);
    return MICA_OK;
}

/* Mark every page reachable from a tree root, including overflow chains. */
static void mark_tree_pages(mica_pager *p, int view, uint64_t pgno, pagemap *m,
                            int depth) {
    if (pgno == 0 || depth > MICA_MAX_TREE_DEPTH) return;
    mica_page *pg = NULL;
    if (mica_pager_get(p, pgno, view, &pg, NULL) != MICA_OK) return;
    pagemap_set(m, pgno);
    uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
    uint32_t n = mica_rd32(pg->data + MICA_PH_NCELL);
    if (type == MICA_PT_INTERNAL) {
        uint64_t children[64];
        size_t nchildren = 0;
        children[nchildren++] = mica_rd64(pg->data + MICA_PH_NEXT);
        for (uint32_t i = 0; i < n && nchildren < 64; i++) {
            uint16_t off = mica_rd16(pg->data + MICA_PH_SIZE + (size_t)i * 2u);
            if ((size_t)off + MICA_INT_CELL_HDR > p->page_size) break;
            children[nchildren++] = mica_rd64(pg->data + off + 4);
        }
        mica_pager_put(p, pg);
        for (size_t i = 0; i < nchildren; i++)
            mark_tree_pages(p, view, children[i], m, depth + 1);
        return;
    }
    if (type == MICA_PT_LEAF) {
        uint64_t chains[64];
        size_t nchains = 0;
        for (uint32_t i = 0; i < n && nchains < 64; i++) {
            uint16_t off = mica_rd16(pg->data + MICA_PH_SIZE + (size_t)i * 2u);
            if ((size_t)off + MICA_LEAF_HDR > p->page_size) break;
            uint32_t vlen = mica_rd32(pg->data + off + 4);
            if (vlen == MICA_OVF_MAX && (size_t)off + MICA_LEAF_OVF_HDR <= p->page_size)
                chains[nchains++] = mica_rd64(pg->data + off + 8);
        }
        mica_pager_put(p, pg);
        for (size_t i = 0; i < nchains; i++) {
            uint64_t cur = chains[i];
            int guard = 0;
            while (cur != 0 && guard++ < 1000000) {
                pagemap_set(m, cur);
                mica_page *op = NULL;
                if (mica_pager_get(p, cur, view, &op, NULL) != MICA_OK) break;
                uint64_t next = mica_rd64(op->data + MICA_PH_NEXT);
                mica_pager_put(p, op);
                cur = next;
            }
        }
        return;
    }
    mica_pager_put(p, pg);
}

/* ------------------------------------------------------------------------
 * The check itself
 * ---------------------------------------------------------------------- */

static int check_tree(mica_db *db, int view, uint64_t root, mica_bt_visit_fn visit,
                      void *ctx, uint64_t *records, const char *what,
                      mica_check_report *rep) {
    if (root == 0) {
        if (records) *records = 0;
        return MICA_OK;
    }
    mica_btree t = {db->pager, view, root};
    mica_err local;
    mica_err_clear(&local);
    int rc = mica_bt_verify(&t, visit, ctx, records, &local);
    if (rc != MICA_OK) {
        rep->btree_errors++;
        mica_report_add(rep, "%s: %s", what, local.msg);
        return MICA_OK; /* keep checking the rest */
    }
    return MICA_OK;
}

int mica_check_locked(mica_db *db, mica_check_report *report, mica_err *err) {
    mica_check_report *rep = report;
    memset(rep, 0, sizeof(*rep));
    rep->ok = 1;
    int view = MICA_VIEW_COMMITTED;

    uint64_t page_count = 0, free_head = 0, free_count = 0, cat_root = 0, change_root = 0;
    int rc = mica_db_hdr_get(db, view, MICA_HDR_PAGECOUNT, &page_count, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, view, MICA_HDR_FREEHEAD, &free_head, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, view, MICA_HDR_FREECOUNT, &free_count, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, view, MICA_HDR_CATROOT, &cat_root, err);
    if (rc == MICA_OK) rc = mica_db_hdr_get(db, view, MICA_HDR_CHANGEROOT, &change_root, err);
    if (rc != MICA_OK) return rc;

    if (page_count < 2) {
        rep->meta_errors++;
        mica_report_add(rep, "header declares only %llu pages",
                        (unsigned long long)page_count);
        rep->ok = 0;
        return MICA_OK;
    }

    pagemap seen;
    if (pagemap_alloc(&seen, page_count) != MICA_OK)
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory in integrity check");

    /* ---- 1. every page must check out ---- */
    for (uint64_t i = 0; i < page_count; i++) {
        mica_page *pg = NULL;
        mica_err local;
        mica_err_clear(&local);
        int prc = mica_pager_get(db->pager, i, view, &pg, &local);
        if (prc != MICA_OK) {
            rep->pages_corrupt++;
            mica_report_add(rep, "page %llu: %s", (unsigned long long)i, local.msg);
            continue;
        }
        rep->pages_checked++;
        pagemap_set(&seen, i);
        mica_pager_put(db->pager, pg);
    }

    /* ---- 2. free list ---- */
    {
        uint64_t walked = 0;
        uint64_t cur = free_head;
        while (cur != 0 && walked <= page_count) {
            if (cur >= page_count) {
                rep->meta_errors++;
                mica_report_add(rep, "free list points at page %llu, past the end",
                                (unsigned long long)cur);
                break;
            }
            mica_page *pg = NULL;
            mica_err local;
            mica_err_clear(&local);
            if (mica_pager_get(db->pager, cur, view, &pg, &local) != MICA_OK) {
                rep->meta_errors++;
                mica_report_add(rep, "free list page %llu is unreadable",
                                (unsigned long long)cur);
                break;
            }
            if (mica_rd16(pg->data + MICA_PH_TYPE) != MICA_PT_FREE) {
                rep->meta_errors++;
                mica_report_add(rep, "page %llu is on the free list but is not marked free",
                                (unsigned long long)cur);
            }
            uint64_t next = mica_rd64(pg->data + MICA_PH_NEXT);
            mica_pager_put(db->pager, pg);
            walked++;
            cur = next;
        }
        if (walked != free_count) {
            rep->meta_errors++;
            mica_report_add(rep, "free list holds %llu pages but the header says %llu",
                            (unsigned long long)walked, (unsigned long long)free_count);
        }
    }

    /* ---- 3. catalog ---- */
    mica_cat_table table;
    mica_cat_table_init(&table);
    if (cat_root != 0) {
        mica_btree ct = {db->pager, view, cat_root};
        mica_err local;
        mica_err_clear(&local);
        if (mica_cat_load(&ct, &table, &local) != MICA_OK) {
            rep->meta_errors++;
            mica_report_add(rep, "catalog: %s", local.msg);
        }
    }

    /* ---- 4. collections, records, indexes ---- */
    for (size_t b = 0; b < table.nbuckets; b++) {
        for (mica_coll_meta *m = table.buckets[b]; m; m = m->next) {
            rep->collections_checked++;
            check_ctx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.db = db;
            ctx.rep = rep;
            ctx.coll = m;
            ctx.view = view;

            uint64_t records = 0;
            check_tree(db, view, m->primary_root, visit_record, &ctx, &records,
                       "primary tree", rep);
            rep->records_checked += records;
            if (records != m->doc_count) {
                rep->meta_errors++;
                mica_report_add(rep, "collection '%s' holds %llu records but its counter "
                                     "says %llu",
                                m->name, (unsigned long long)records,
                                (unsigned long long)m->doc_count);
            }

            if (m->ttl_root != 0) {
                check_ctx tctx = ctx;
                uint64_t ttl = 0;
                check_tree(db, view, m->ttl_root, visit_ttl_entry, &tctx, &ttl,
                           "expiry index", rep);
                if (ttl != m->ttl_entries) {
                    rep->meta_errors++;
                    mica_report_add(rep, "collection '%s' has %llu expiry entries but its "
                                         "counter says %llu",
                                    m->name, (unsigned long long)ttl,
                                    (unsigned long long)m->ttl_entries);
                }
            } else if (m->ttl_entries != 0) {
                rep->meta_errors++;
                mica_report_add(rep, "collection '%s' claims expiry entries but has no "
                                     "expiry index",
                                m->name);
            }

            for (size_t i = 0; i < m->nindexes; i++) {
                check_ctx ictx = ctx;
                ictx.ix = &m->indexes[i];
                uint64_t entries = 0;
                check_tree(db, view, m->indexes[i].root, visit_index_entry, &ictx, &entries,
                           "secondary index", rep);
                rep->index_entries_checked += entries;
                if (entries != m->indexes[i].entries) {
                    rep->index_errors++;
                    mica_report_add(rep, "index '%s' holds %llu entries but its counter "
                                         "says %llu",
                                    m->indexes[i].name, (unsigned long long)entries,
                                    (unsigned long long)m->indexes[i].entries);
                }
            }
        }
    }

    /* ---- 5. change log ---- */
    if (change_root != 0) {
        mica_btree ct = {db->pager, view, change_root};
        uint64_t entries = 0;
        mica_err local;
        mica_err_clear(&local);
        if (mica_bt_verify(&ct, NULL, NULL, &entries, &local) != MICA_OK) {
            rep->btree_errors++;
            mica_report_add(rep, "change log: %s", local.msg);
        }
    }

    /* ---- 6. page ownership ---- */
    {
        pagemap owned;
        if (pagemap_alloc(&owned, page_count) == MICA_OK) {
            pagemap_set(&owned, 0);
            uint64_t cur = free_head;
            uint64_t guard = 0;
            while (cur != 0 && guard <= page_count) {
                pagemap_set(&owned, cur);
                mica_page *pg = NULL;
                if (mica_pager_get(db->pager, cur, view, &pg, NULL) != MICA_OK) break;
                uint64_t next = mica_rd64(pg->data + MICA_PH_NEXT);
                mica_pager_put(db->pager, pg);
                guard++;
                cur = next;
            }
            mark_tree_pages(db->pager, view, cat_root, &owned, 0);
            mark_tree_pages(db->pager, view, change_root, &owned, 0);
            for (size_t b = 0; b < table.nbuckets; b++) {
                for (mica_coll_meta *m = table.buckets[b]; m; m = m->next) {
                    mark_tree_pages(db->pager, view, m->primary_root, &owned, 0);
                    mark_tree_pages(db->pager, view, m->ttl_root, &owned, 0);
                    for (size_t i = 0; i < m->nindexes; i++)
                        mark_tree_pages(db->pager, view, m->indexes[i].root, &owned, 0);
                }
            }
            for (uint64_t i = 1; i < page_count; i++) {
                if (!pagemap_test(&owned, i)) {
                    rep->leaked_pages++;
                    if (rep->leaked_pages <= 4)
                        mica_report_add(rep, "page %llu belongs to no structure",
                                        (unsigned long long)i);
                }
            }
            pagemap_free(&owned);
        }
    }
    mica_cat_table_free(&table);

    rep->ok = (rep->pages_corrupt == 0 && rep->btree_errors == 0 &&
               rep->record_errors == 0 && rep->index_errors == 0 &&
               rep->meta_errors == 0);

    /* A committed log that has not been checkpointed is not corruption. */
    {
        mica_wal_info wi;
        if (mica_wal_inspect(db->path, db->pager->page_size, &wi, NULL) == MICA_OK)
            rep->wal_pending = wi.recovery_pending;
    }

    pagemap_free(&seen);
    return MICA_OK;
}

int mica_check(mica_db *db, mica_check_report *report, mica_err *err) {
    if (!db || !report) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    int rc = mica_db_lock_read(db, err);
    if (rc != MICA_OK) return rc;
    rc = mica_check_locked(db, report, err);
    mica_db_unlock(db);
    return rc;
}
