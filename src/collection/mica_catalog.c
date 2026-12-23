/*
 * mica_catalog.c - collection and index metadata.
 *
 * The catalog is a B+ tree keyed by collection name.  Each value carries
 * everything the engine needs to reopen a collection: its primary tree
 * root, its expiry index root, live counters, the default time to live and
 * the list of secondary indexes (name, field path, root, uniqueness).
 *
 * A copy of the catalog is kept in memory (a chained hash table) so that
 * CRUD operations never touch the catalog tree.  A transaction keeps its
 * uncommitted changes in a second, overlaid table which is merged into the
 * committed one at commit time and thrown away on rollback.
 */
#include "mica_internal.h"

#define MICA_CAT_VERSION 1

/* =========================================================================
 * Hash table
 * ====================================================================== */

static uint32_t hash_name(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h;
}

void mica_cat_table_init(mica_cat_table *t) {
    t->buckets = NULL;
    t->nbuckets = 0;
    t->count = 0;
}

void mica_cat_table_free(mica_cat_table *t) {
    if (!t) return;
    for (size_t b = 0; b < t->nbuckets; b++) {
        mica_coll_meta *m = t->buckets[b];
        while (m) {
            mica_coll_meta *next = m->next;
            mica_coll_meta_free(m);
            m = next;
        }
    }
    mica_mfree(t->buckets);
    mica_cat_table_init(t);
}

mica_coll_meta *mica_cat_table_find(mica_cat_table *t, const char *name, size_t len) {
    if (!t->nbuckets || !name) return NULL;
    mica_coll_meta *m = t->buckets[hash_name(name, len) % t->nbuckets];
    while (m) {
        if (m->name_len == len && memcmp(m->name, name, len) == 0) return m;
        m = m->next;
    }
    return NULL;
}

static int cat_table_grow(mica_cat_table *t, mica_err *err) {
    size_t nsize = t->nbuckets ? t->nbuckets * 2 : 16;
    mica_coll_meta **nb =
        (mica_coll_meta **)mica_calloc(nsize, sizeof(mica_coll_meta *));
    if (!nb) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    for (size_t b = 0; b < t->nbuckets; b++) {
        mica_coll_meta *m = t->buckets[b];
        while (m) {
            mica_coll_meta *next = m->next;
            uint32_t h = hash_name(m->name, m->name_len) % (uint32_t)nsize;
            m->next = nb[h];
            nb[h] = m;
            m = next;
        }
    }
    mica_mfree(t->buckets);
    t->buckets = nb;
    t->nbuckets = nsize;
    return MICA_OK;
}

int mica_cat_table_insert(mica_cat_table *t, mica_coll_meta *m, mica_err *err) {
    if (!t || !m) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (t->nbuckets == 0 || (t->count + 1) * 2 > t->nbuckets) {
        int rc = cat_table_grow(t, err);
        if (rc != MICA_OK) return rc;
    }
    uint32_t h = hash_name(m->name, m->name_len) % (uint32_t)t->nbuckets;
    m->next = t->buckets[h];
    t->buckets[h] = m;
    t->count++;
    return MICA_OK;
}

mica_coll_meta *mica_cat_table_remove(mica_cat_table *t, const char *name, size_t len) {
    if (!t->nbuckets || !name) return NULL;
    mica_coll_meta **pp = &t->buckets[hash_name(name, len) % t->nbuckets];
    while (*pp) {
        mica_coll_meta *m = *pp;
        if (m->name_len == len && memcmp(m->name, name, len) == 0) {
            *pp = m->next;
            m->next = NULL;
            t->count--;
            return m;
        }
        pp = &m->next;
    }
    return NULL;
}

/* =========================================================================
 * Metadata objects
 * ====================================================================== */

void mica_coll_meta_free(mica_coll_meta *m) {
    if (!m) return;
    for (size_t i = 0; i < m->nindexes; i++) {
        mica_mfree(m->indexes[i].name);
        mica_mfree(m->indexes[i].path);
    }
    mica_mfree(m->indexes);
    mica_mfree(m->name);
    mica_mfree(m);
}

mica_coll_meta *mica_coll_meta_clone(const mica_coll_meta *src) {
    if (!src) return NULL;
    mica_coll_meta *m = (mica_coll_meta *)mica_calloc(1, sizeof(mica_coll_meta));
    if (!m) return NULL;
    m->name = mica_strndup(src->name, src->name_len);
    if (!m->name) goto fail;
    m->name_len = src->name_len;
    m->primary_root = src->primary_root;
    m->ttl_root = src->ttl_root;
    m->doc_count = src->doc_count;
    m->ttl_entries = src->ttl_entries;
    m->default_ttl_ms = src->default_ttl_ms;
    m->flags = src->flags;
    m->dropped = src->dropped;
    if (src->nindexes) {
        m->indexes = (mica_index_meta *)mica_calloc(src->nindexes, sizeof(mica_index_meta));
        if (!m->indexes) goto fail;
        m->nindexes = src->nindexes;
        for (size_t i = 0; i < src->nindexes; i++) {
            m->indexes[i].name = mica_strndup(src->indexes[i].name, src->indexes[i].name_len);
            m->indexes[i].path = mica_strndup(src->indexes[i].path, src->indexes[i].path_len);
            if (!m->indexes[i].name || !m->indexes[i].path) goto fail;
            m->indexes[i].name_len = src->indexes[i].name_len;
            m->indexes[i].path_len = src->indexes[i].path_len;
            m->indexes[i].root = src->indexes[i].root;
            m->indexes[i].entries = src->indexes[i].entries;
            m->indexes[i].unique = src->indexes[i].unique;
            m->indexes[i].kind = src->indexes[i].kind;
        }
    }
    return m;
fail:
    mica_coll_meta_free(m);
    return NULL;
}

mica_index_meta *mica_coll_find_index(mica_coll_meta *m, const char *name, size_t len) {
    if (!m || !name) return NULL;
    for (size_t i = 0; i < m->nindexes; i++) {
        if (m->indexes[i].name_len == len && memcmp(m->indexes[i].name, name, len) == 0)
            return &m->indexes[i];
    }
    return NULL;
}

/* =========================================================================
 * Encoding
 * ====================================================================== */

int mica_cat_encode(const mica_coll_meta *m, mica_buf *out, mica_err *err) {
    if (mica_buf_append_u32(out, MICA_CAT_VERSION) != MICA_OK) goto oom;
    if (mica_buf_append_u64(out, m->primary_root) != MICA_OK) goto oom;
    if (mica_buf_append_u64(out, m->ttl_root) != MICA_OK) goto oom;
    if (mica_buf_append_u64(out, m->doc_count) != MICA_OK) goto oom;
    if (mica_buf_append_u64(out, m->ttl_entries) != MICA_OK) goto oom;
    if (mica_buf_append_u64(out, m->default_ttl_ms) != MICA_OK) goto oom;
    if (mica_buf_append_u32(out, m->flags) != MICA_OK) goto oom;
    if (mica_buf_append_u32(out, (uint32_t)m->nindexes) != MICA_OK) goto oom;
    for (size_t i = 0; i < m->nindexes; i++) {
        const mica_index_meta *ix = &m->indexes[i];
        if (mica_buf_append_u32(out, (uint32_t)ix->name_len) != MICA_OK) goto oom;
        if (mica_buf_append(out, ix->name, ix->name_len) != MICA_OK) goto oom;
        if (mica_buf_append_u32(out, (uint32_t)ix->path_len) != MICA_OK) goto oom;
        if (mica_buf_append(out, ix->path, ix->path_len) != MICA_OK) goto oom;
        if (mica_buf_append_u64(out, ix->root) != MICA_OK) goto oom;
        if (mica_buf_append_u64(out, ix->entries) != MICA_OK) goto oom;
        if (mica_buf_append_u32(out, ix->unique) != MICA_OK) goto oom;
        if (mica_buf_append_u32(out, ix->kind) != MICA_OK) goto oom;
    }
    return MICA_OK;
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory encoding the catalog");
}

typedef struct cat_reader {
    const uint8_t *p;
    size_t         len;
    size_t         pos;
    int            bad;
} cat_reader;

static uint32_t cr_u32(cat_reader *r) {
    if (r->bad || r->len - r->pos < 4) {
        r->bad = 1;
        return 0;
    }
    uint32_t v = mica_rd32(r->p + r->pos);
    r->pos += 4;
    return v;
}

static uint64_t cr_u64(cat_reader *r) {
    if (r->bad || r->len - r->pos < 8) {
        r->bad = 1;
        return 0;
    }
    uint64_t v = mica_rd64(r->p + r->pos);
    r->pos += 8;
    return v;
}

static const uint8_t *cr_bytes(cat_reader *r, size_t n) {
    if (r->bad || n > r->len - r->pos) {
        r->bad = 1;
        return NULL;
    }
    const uint8_t *p = r->p + r->pos;
    r->pos += n;
    return p;
}

int mica_cat_decode(const uint8_t *data, size_t len, mica_coll_meta **out, mica_err *err) {
    if (!data || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    cat_reader r = {data, len, 0, 0};
    uint32_t version = cr_u32(&r);
    if (r.bad) return mica_err_set(err, MICA_ERR_CORRUPT, "truncated catalog entry");
    if (version != MICA_CAT_VERSION)
        return mica_err_set(err, MICA_ERR_VERSION, "unsupported catalog entry version %u",
                            version);

    mica_coll_meta *m = (mica_coll_meta *)mica_calloc(1, sizeof(mica_coll_meta));
    if (!m) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    m->primary_root = cr_u64(&r);
    m->ttl_root = cr_u64(&r);
    m->doc_count = cr_u64(&r);
    m->ttl_entries = cr_u64(&r);
    m->default_ttl_ms = cr_u64(&r);
    m->flags = cr_u32(&r);
    uint32_t nindexes = cr_u32(&r);
    if (r.bad || nindexes > (len - r.pos) / 20u) {
        mica_coll_meta_free(m);
        return mica_err_set(err, MICA_ERR_CORRUPT, "corrupt catalog entry");
    }
    if (nindexes) {
        m->indexes = (mica_index_meta *)mica_calloc(nindexes, sizeof(mica_index_meta));
        if (!m->indexes) {
            mica_coll_meta_free(m);
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        }
        m->nindexes = nindexes;
    }
    for (uint32_t i = 0; i < nindexes; i++) {
        mica_index_meta *ix = &m->indexes[i];
        uint32_t nlen = cr_u32(&r);
        const uint8_t *np = cr_bytes(&r, nlen);
        if (r.bad || nlen == 0 || nlen > MICA_MAX_NAME || memchr(np, '\0', nlen)) {
            mica_coll_meta_free(m);
            return mica_err_set(err, MICA_ERR_CORRUPT, "corrupt index name in catalog");
        }
        ix->name = mica_strndup((const char *)np, nlen);
        ix->name_len = nlen;
        uint32_t plen = cr_u32(&r);
        const uint8_t *pp = cr_bytes(&r, plen);
        if (r.bad || plen == 0 || plen > MICA_MAX_FIELD_NAME) {
            mica_coll_meta_free(m);
            return mica_err_set(err, MICA_ERR_CORRUPT, "corrupt index path in catalog");
        }
        ix->path = mica_strndup((const char *)pp, plen);
        ix->path_len = plen;
        ix->root = cr_u64(&r);
        ix->entries = cr_u64(&r);
        ix->unique = cr_u32(&r);
        ix->kind = cr_u32(&r);
        if (r.bad || !ix->name || !ix->path) {
            mica_coll_meta_free(m);
            return mica_err_set(err, MICA_ERR_CORRUPT, "truncated catalog entry");
        }
        if (ix->kind != MICA_INDEX_ORDERED) {
            mica_coll_meta_free(m);
            return mica_err_set(err, MICA_ERR_VERSION, "unsupported index kind %u", ix->kind);
        }
    }
    if (r.bad || r.pos != r.len) {
        mica_coll_meta_free(m);
        return mica_err_set(err, MICA_ERR_CORRUPT, "trailing bytes in catalog entry");
    }
    *out = m;
    return MICA_OK;
}

/* =========================================================================
 * Loading
 * ====================================================================== */

int mica_cat_load(mica_btree *cat_tree, mica_cat_table *table, mica_err *err) {
    mica_bt_cursor c;
    int rc = mica_bt_cursor_open(cat_tree, &c, err);
    if (rc != MICA_OK) return rc;
    rc = mica_bt_cursor_first(&c, err);
    while (rc == MICA_OK) {
        const void *key = NULL;
        size_t klen = 0;
        rc = mica_bt_cursor_key(&c, &key, &klen, err);
        if (rc != MICA_OK) break;
        mica_buf val;
        mica_buf_init(&val);
        rc = mica_bt_cursor_value(&c, &val, err);
        if (rc != MICA_OK) {
            mica_buf_free(&val);
            break;
        }
        mica_coll_meta *m = NULL;
        rc = mica_cat_decode(val.data, val.len, &m, err);
        mica_buf_free(&val);
        if (rc != MICA_OK) break;
        if (klen == 0 || klen > MICA_MAX_NAME || memchr(key, '\0', klen)) {
            mica_coll_meta_free(m);
            rc = mica_err_set(err, MICA_ERR_CORRUPT, "invalid collection name in catalog");
            break;
        }
        m->name = mica_strndup((const char *)key, klen);
        if (!m->name) {
            mica_coll_meta_free(m);
            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            break;
        }
        m->name_len = klen;
        rc = mica_cat_table_insert(table, m, err);
        if (rc != MICA_OK) {
            mica_coll_meta_free(m);
            break;
        }
        rc = mica_bt_cursor_next(&c, err);
    }
    mica_bt_cursor_close(&c);
    if (rc == MICA_DONE) rc = MICA_OK;
    return rc;
}
