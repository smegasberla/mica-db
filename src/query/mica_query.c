/*
 * mica_query.c - conditions, planner and cursors.
 *
 * A query is a filter tree plus optional sort, limit, offset and
 * projection.  The planner looks at the top level AND conjuncts of the
 * filter and picks a secondary index when one of them restricts an indexed
 * field; otherwise it scans the primary tree.  A sort on an indexed field
 * is answered by walking that index in order, which avoids materialising
 * and sorting the result set.
 *
 * Cursors never hold a lock between calls.  Each step takes the shared lock,
 * looks at the view version, and re-seeks by key when the tree changed
 * underneath it - so a cursor keeps working while another thread writes,
 * and it never follows a stale page pointer.
 */
#include "mica_internal.h"

#include <stdlib.h>

/* =========================================================================
 * Conditions
 * ====================================================================== */

static mica_cond *cond_new(int kind) {
    mica_cond *c = (mica_cond *)mica_calloc(1, sizeof(mica_cond));
    if (c) c->kind = kind;
    return c;
}

mica_cond *mica_cond_cmp(mica_cmp_op op, const char *path, const mica_value *value) {
    if (!path || !value) return NULL;
    if (op < MICA_OP_EQ || op > MICA_OP_LTE) return NULL;
    size_t plen = strlen(path);
    if (plen == 0 || plen > MICA_MAX_FIELD_NAME) return NULL;
    mica_cond *c = cond_new(MICA_COND_CMP);
    if (!c) return NULL;
    c->op = (int)op;
    c->path = mica_strndup(path, plen);
    c->path_len = plen;
    if (!c->path || mica_value_clone(&c->value, value) != MICA_OK) {
        mica_cond_free(c);
        return NULL;
    }
    return c;
}

#define COND_WRAPPER(fn, op)                                                     \
    mica_cond *fn(const char *path, const mica_value *value) {                   \
        return mica_cond_cmp(op, path, value);                                   \
    }
COND_WRAPPER(mica_cond_eq, MICA_OP_EQ)
COND_WRAPPER(mica_cond_ne, MICA_OP_NE)
COND_WRAPPER(mica_cond_gt, MICA_OP_GT)
COND_WRAPPER(mica_cond_lt, MICA_OP_LT)
COND_WRAPPER(mica_cond_gte, MICA_OP_GTE)
COND_WRAPPER(mica_cond_lte, MICA_OP_LTE)

mica_cond *mica_cond_exists(const char *path, int exists) {
    if (!path) return NULL;
    size_t plen = strlen(path);
    if (plen == 0 || plen > MICA_MAX_FIELD_NAME) return NULL;
    mica_cond *c = cond_new(MICA_COND_EXISTS);
    if (!c) return NULL;
    c->path = mica_strndup(path, plen);
    c->path_len = plen;
    c->exists = exists ? 1 : 0;
    if (!c->path) {
        mica_cond_free(c);
        return NULL;
    }
    return c;
}

mica_cond *mica_cond_and(mica_cond *a, mica_cond *b) {
    if (!a || !b) {
        mica_cond_free(a);
        mica_cond_free(b);
        return NULL;
    }
    mica_cond *c = cond_new(MICA_COND_AND);
    if (!c) {
        mica_cond_free(a);
        mica_cond_free(b);
        return NULL;
    }
    c->a = a;
    c->b = b;
    return c;
}

mica_cond *mica_cond_or(mica_cond *a, mica_cond *b) {
    if (!a || !b) {
        mica_cond_free(a);
        mica_cond_free(b);
        return NULL;
    }
    mica_cond *c = cond_new(MICA_COND_OR);
    if (!c) {
        mica_cond_free(a);
        mica_cond_free(b);
        return NULL;
    }
    c->a = a;
    c->b = b;
    return c;
}

mica_cond *mica_cond_not(mica_cond *a) {
    if (!a) return NULL;
    mica_cond *c = cond_new(MICA_COND_NOT);
    if (!c) {
        mica_cond_free(a);
        return NULL;
    }
    c->a = a;
    return c;
}

void mica_cond_free(mica_cond *cond) {
    if (!cond) return;
    mica_mfree(cond->path);
    mica_value_free(&cond->value);
    mica_cond_free(cond->a);
    mica_cond_free(cond->b);
    mica_mfree(cond);
}

/* Deep copy, used when a cursor takes ownership of a query's filter. */
static mica_cond *cond_clone(const mica_cond *src) {
    if (!src) return NULL;
    mica_cond *c = cond_new(src->kind);
    if (!c) return NULL;
    c->op = src->op;
    c->exists = src->exists;
    c->path_len = src->path_len;
    if (src->path) {
        c->path = mica_strndup(src->path, src->path_len);
        if (!c->path) goto fail;
    }
    if (mica_value_clone(&c->value, &src->value) != MICA_OK) goto fail;
    if (src->a) {
        c->a = cond_clone(src->a);
        if (!c->a) goto fail;
    }
    if (src->b) {
        c->b = cond_clone(src->b);
        if (!c->b) goto fail;
    }
    return c;
fail:
    mica_cond_free(c);
    return NULL;
}

/* Evaluate a condition against a decoded document. */
static int cond_eval(const mica_cond *c, const mica_doc *doc) {
    if (!c) return 1;
    switch (c->kind) {
        case MICA_COND_AND:
            return cond_eval(c->a, doc) && cond_eval(c->b, doc);
        case MICA_COND_OR:
            return cond_eval(c->a, doc) || cond_eval(c->b, doc);
        case MICA_COND_NOT:
            return !cond_eval(c->a, doc);
        case MICA_COND_EXISTS:
            return (mica_path_resolve(doc, c->path, c->path_len) != NULL) ==
                   (c->exists ? 1 : 0);
        case MICA_COND_CMP: {
            const mica_value *v = mica_path_resolve(doc, c->path, c->path_len);
            if (!v) {
                /* A missing field is not equal to anything, but it does
                 * satisfy "not equal". */
                return c->op == MICA_OP_NE;
            }
            int cmp = mica_value_cmp(v, &c->value);
            switch (c->op) {
                case MICA_OP_EQ:  return cmp == 0;
                case MICA_OP_NE:  return cmp != 0;
                case MICA_OP_GT:  return cmp > 0;
                case MICA_OP_LT:  return cmp < 0;
                case MICA_OP_GTE: return cmp >= 0;
                case MICA_OP_LTE: return cmp <= 0;
                default:          return 0;
            }
        }
        default:
            return 0;
    }
}

/* =========================================================================
 * Query builder
 * ====================================================================== */

mica_query *mica_query_new(void) {
    return (mica_query *)mica_calloc(1, sizeof(mica_query));
}

void mica_query_free(mica_query *q) {
    if (!q) return;
    mica_cond_free(q->filter);
    mica_mfree(q->sort_path);
    for (size_t i = 0; i < q->nproj; i++) mica_mfree(q->proj[i]);
    mica_mfree(q->proj);
    mica_mfree(q->proj_len);
    mica_mfree(q);
}

int mica_query_set_filter(mica_query *q, mica_cond *cond) {
    if (!q) {
        mica_cond_free(cond);
        return MICA_ERR_INVALID_ARG;
    }
    mica_cond_free(q->filter);
    q->filter = cond; /* ownership transferred */
    return MICA_OK;
}

int mica_query_set_sort(mica_query *q, const char *path, int descending) {
    if (!q) return MICA_ERR_INVALID_ARG;
    mica_mfree(q->sort_path);
    q->sort_path = NULL;
    q->sort_len = 0;
    q->descending = 0;
    if (!path) return MICA_OK;
    size_t len = strlen(path);
    if (len == 0 || len > MICA_MAX_FIELD_NAME) return MICA_ERR_INVALID_ARG;
    q->sort_path = mica_strndup(path, len);
    if (!q->sort_path) return MICA_ERR_NOMEM;
    q->sort_len = len;
    q->descending = descending ? 1 : 0;
    return MICA_OK;
}

int mica_query_set_limit(mica_query *q, size_t limit) {
    if (!q) return MICA_ERR_INVALID_ARG;
    q->limit = limit;
    return MICA_OK;
}

int mica_query_set_offset(mica_query *q, size_t offset) {
    if (!q) return MICA_ERR_INVALID_ARG;
    q->offset = offset;
    return MICA_OK;
}

int mica_query_set_projection(mica_query *q, const char *const *paths, size_t count) {
    if (!q || (!paths && count)) return MICA_ERR_INVALID_ARG;
    for (size_t i = 0; i < q->nproj; i++) mica_mfree(q->proj[i]);
    mica_mfree(q->proj);
    mica_mfree(q->proj_len);
    q->proj = NULL;
    q->proj_len = NULL;
    q->nproj = 0;
    if (count == 0) return MICA_OK;
    q->proj = (char **)mica_calloc(count, sizeof(char *));
    q->proj_len = (size_t *)mica_calloc(count, sizeof(size_t));
    if (!q->proj || !q->proj_len) {
        mica_mfree(q->proj);
        mica_mfree(q->proj_len);
        q->proj = NULL;
        q->proj_len = NULL;
        return MICA_ERR_NOMEM;
    }
    for (size_t i = 0; i < count; i++) {
        size_t len = strlen(paths[i]);
        if (len == 0 || len > MICA_MAX_FIELD_NAME) {
            for (size_t j = 0; j < i; j++) mica_mfree(q->proj[j]);
            mica_mfree(q->proj);
            mica_mfree(q->proj_len);
            q->proj = NULL;
            q->proj_len = NULL;
            return MICA_ERR_INVALID_ARG;
        }
        q->proj[i] = mica_strndup(paths[i], len);
        if (!q->proj[i]) {
            for (size_t j = 0; j < i; j++) mica_mfree(q->proj[j]);
            mica_mfree(q->proj);
            mica_mfree(q->proj_len);
            q->proj = NULL;
            q->proj_len = NULL;
            return MICA_ERR_NOMEM;
        }
        q->proj_len[i] = len;
    }
    q->nproj = count;
    return MICA_OK;
}

/* =========================================================================
 * Cursor plumbing
 * ====================================================================== */

static void cursor_free_fields(mica_cursor *c) {
    mica_cond_free(c->filter);
    mica_mfree(c->coll);
    for (size_t i = 0; i < c->nproj; i++) mica_mfree(c->proj[i]);
    mica_mfree(c->proj);
    mica_mfree(c->proj_len);
    mica_mfree(c->sort_path);
    mica_mfree(c->lo_key);
    mica_mfree(c->hi_key);
    mica_mfree(c->last_key);
    mica_buf_free(&c->pk_scratch);
    mica_buf_free(&c->rec_scratch);
    mica_buf_free(&c->key_scratch);
    for (size_t i = 0; i < c->nents; i++) {
        mica_mfree(c->ents[i].sort_key);
        mica_mfree(c->ents[i].pk);
        mica_mfree(c->ents[i].doc);
    }
    mica_mfree(c->ents);
    if (c->tc_open) mica_bt_cursor_close(&c->tc);
}

void mica_cursor_close(mica_cursor *c) {
    if (!c) return;
    cursor_free_fields(c);
    mica_mfree(c);
}

static int cursor_set_bytes(uint8_t **dst, size_t *dlen, const void *src, size_t len) {
    mica_mfree(*dst);
    *dst = NULL;
    *dlen = 0;
    if (!src) return MICA_OK;
    *dst = (uint8_t *)mica_malloc(len ? len : 1);
    if (!*dst) return MICA_ERR_NOMEM;
    if (len) memcpy(*dst, src, len);
    *dlen = len;
    return MICA_OK;
}

static int cursor_set_lo(mica_cursor *c, const void *k, size_t len, int incl) {
    int rc = cursor_set_bytes(&c->lo_key, &c->lo_len, k, len);
    if (rc == MICA_OK) {
        c->has_lo = k ? 1 : 0;
        c->lo_incl = incl;
    }
    return rc;
}

static int cursor_set_hi(mica_cursor *c, const void *k, size_t len, int incl) {
    int rc = cursor_set_bytes(&c->hi_key, &c->hi_len, k, len);
    if (rc == MICA_OK) {
        c->has_hi = k ? 1 : 0;
        c->hi_incl = incl;
    }
    return rc;
}

static int cursor_copy_query(mica_cursor *c, const mica_query *q) {
    if (!q) return MICA_OK;
    c->limit = q->limit;
    c->offset = q->offset;
    c->descending = q->descending;
    if (q->filter) {
        c->filter = cond_clone(q->filter);
        if (!c->filter) return MICA_ERR_NOMEM;
    }
    if (q->sort_path) {
        c->sort_path = mica_strndup(q->sort_path, q->sort_len);
        if (!c->sort_path) return MICA_ERR_NOMEM;
        c->sort_len = q->sort_len;
    }
    if (q->nproj) {
        c->proj = (char **)mica_calloc(q->nproj, sizeof(char *));
        c->proj_len = (size_t *)mica_calloc(q->nproj, sizeof(size_t));
        if (!c->proj || !c->proj_len) return MICA_ERR_NOMEM;
        c->nproj = q->nproj;
        for (size_t i = 0; i < q->nproj; i++) {
            c->proj[i] = mica_strndup(q->proj[i], q->proj_len[i]);
            if (!c->proj[i]) return MICA_ERR_NOMEM;
            c->proj_len[i] = q->proj_len[i];
        }
    }
    return MICA_OK;
}

/* The view version changes when the tree a cursor walks may have moved. */
static uint64_t cursor_view_version(mica_db *db, int working) {
    return working ? db->working_version : db->commit_version;
}

/* =========================================================================
 * Bounds
 * ====================================================================== */

/* Compare the part of a tree key that the bound applies to. */
static int bound_part_cmp(const mica_cursor *c, const uint8_t *key, size_t klen,
                          const uint8_t *bound, size_t blen) {
    if (c->source_index) {
        size_t vlen = mica_idx_value_len(key, klen);
        if (vlen == 0 || vlen > klen) return 0; /* corrupt: treat as in range */
        return mica_keycmp(key, vlen, bound, blen);
    }
    return mica_keycmp(key, klen, bound, blen);
}

/* -1: still below the lower bound (skip), 0: inside, 1: past the upper
 * bound (stop in ascending order). */
static int bound_state(const mica_cursor *c, const uint8_t *key, size_t klen) {
    if (c->has_lo) {
        int cmp = bound_part_cmp(c, key, klen, c->lo_key, c->lo_len);
        if (cmp < 0) return -1;
        if (cmp == 0 && !c->lo_incl) return -1;
    }
    if (c->has_hi) {
        int cmp = bound_part_cmp(c, key, klen, c->hi_key, c->hi_len);
        if (cmp > 0) return 1;
        if (cmp == 0 && !c->hi_incl) return 1;
    }
    return 0;
}

/* =========================================================================
 * Index keys
 * ====================================================================== */

/* Split an index key into its value part and the (unescaped) primary key. */
static int index_key_pk(mica_cursor *c, const uint8_t *key, size_t klen,
                        const uint8_t **pk, size_t *pklen, mica_err *err) {
    size_t vlen = mica_idx_value_len(key, klen);
    if (vlen == 0 || vlen > klen)
        return mica_err_set(err, MICA_ERR_CORRUPT, "malformed index key");
    mica_buf_reset(&c->pk_scratch);
    for (size_t i = vlen; i < klen; i++) {
        if (key[i] == 0x00) {
            if (i + 1 >= klen || key[i + 1] != 0xff)
                return mica_err_set(err, MICA_ERR_CORRUPT, "malformed index key");
            if (mica_buf_append_u8(&c->pk_scratch, 0x00) != MICA_OK)
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            i++;
        } else {
            if (mica_buf_append_u8(&c->pk_scratch, key[i]) != MICA_OK)
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        }
    }
    *pk = c->pk_scratch.data;
    *pklen = c->pk_scratch.len;
    return MICA_OK;
}

/* =========================================================================
 * Record fetching
 * ====================================================================== */

typedef struct rec_parts {
    int64_t        expire_at;
    const uint8_t *doc;
    size_t         doc_len;
} rec_parts;

static int record_split(const uint8_t *rec, size_t len, rec_parts *out, mica_err *err) {
    if (len < 1) return mica_err_set(err, MICA_ERR_CORRUPT, "empty record");
    uint8_t flags = rec[0];
    if (flags & ~MICA_REC_FLAG_EXPIRE)
        return mica_err_set(err, MICA_ERR_CORRUPT, "unknown record flags");
    if (flags & MICA_REC_FLAG_EXPIRE) {
        if (len < 9) return mica_err_set(err, MICA_ERR_CORRUPT, "truncated record");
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

/* =========================================================================
 * Projection
 * ====================================================================== */

static mica_doc *project_doc(const mica_cursor *c, const mica_doc *src) {
    if (c->nproj == 0) return mica_doc_clone(src);
    mica_doc *out = mica_doc_new();
    if (!out) return NULL;
    for (size_t i = 0; i < c->nproj; i++) {
        const mica_value *v = mica_path_resolve(src, c->proj[i], c->proj_len[i]);
        if (!v) continue;
        if (mica_doc_set_path(out, c->proj[i], v) != MICA_OK) {
            mica_doc_free(out);
            return NULL;
        }
    }
    return out;
}

/* =========================================================================
 * Planning
 * ====================================================================== */

typedef struct plan {
    int      use_index;
    uint64_t index_root;
    int      index_is_unique;
    char     index_path[MICA_MAX_FIELD_NAME + 1];
    size_t   index_path_len;
    int      has_lo, has_hi;
    mica_buf lo, hi;
    int      lo_incl, hi_incl;
    int      sort_uses_index;
} plan;

#define PLAN_MAX_CONJUNCTS 32

static void plan_init(plan *p) {
    memset(p, 0, sizeof(*p));
    mica_buf_init(&p->lo);
    mica_buf_init(&p->hi);
}

static void plan_free(plan *p) {
    mica_buf_free(&p->lo);
    mica_buf_free(&p->hi);
}

static void collect_conjuncts(const mica_cond *c, const mica_cond **out, size_t *n) {
    if (!c || *n >= PLAN_MAX_CONJUNCTS) return;
    if (c->kind == MICA_COND_AND) {
        collect_conjuncts(c->a, out, n);
        collect_conjuncts(c->b, out, n);
        return;
    }
    out[(*n)++] = c;
}

static mica_index_meta *find_index_on_path(mica_coll_meta *m, const char *path, size_t len) {
    for (size_t i = 0; i < m->nindexes; i++) {
        if (m->indexes[i].path_len == len && memcmp(m->indexes[i].path, path, len) == 0)
            return &m->indexes[i];
    }
    return NULL;
}

/* Encode a query literal the way index keys encode values. */
static int encode_bound(const mica_value *v, mica_buf *out, mica_err *err) {
    return mica_idx_encode_value(v, out, err);
}

static int build_plan(mica_coll_meta *m, const mica_query *q, plan *p, mica_err *err) {
    plan_init(p);
    const mica_cond *conj[PLAN_MAX_CONJUNCTS];
    size_t nconj = 0;
    if (q && q->filter) collect_conjuncts(q->filter, conj, &nconj);

    /* Pick the most selective indexed restriction. */
    mica_index_meta *best = NULL;
    int best_score = 0;
    size_t best_idx = 0;
    for (size_t i = 0; i < nconj; i++) {
        const mica_cond *c = conj[i];
        if (c->kind != MICA_COND_CMP) continue;
        if (c->op == MICA_OP_NE) continue; /* a negation cannot narrow a range */
        mica_index_meta *ix = find_index_on_path(m, c->path, c->path_len);
        if (!ix) continue;
        int score = (c->op == MICA_OP_EQ) ? 3 : 2;
        /* A unique index stores no null entries, so "== null" cannot use it. */
        if (ix->unique && c->value.type == MICA_TYPE_NULL) continue;
        if (score > best_score) {
            best_score = score;
            best = ix;
            best_idx = i;
        }
    }

    if (best) {
        p->use_index = 1;
        p->index_root = best->root;
        p->index_is_unique = best->unique;
        snprintf(p->index_path, sizeof(p->index_path), "%s", best->path);
        p->index_path_len = best->path_len;
        /* Gather every bound that applies to this index's path. */
        for (size_t i = 0; i < nconj; i++) {
            const mica_cond *c = conj[i];
            if (c->kind != MICA_COND_CMP) continue;
            if (c->path_len != p->index_path_len ||
                memcmp(c->path, p->index_path, c->path_len) != 0)
                continue;
            switch (c->op) {
                case MICA_OP_EQ: {
                    mica_buf_reset(&p->lo);
                    mica_buf_reset(&p->hi);
                    int rc = encode_bound(&c->value, &p->lo, err);
                    if (rc != MICA_OK) return rc;
                    rc = encode_bound(&c->value, &p->hi, err);
                    if (rc != MICA_OK) return rc;
                    p->has_lo = p->has_hi = 1;
                    p->lo_incl = p->hi_incl = 1;
                    break;
                }
                case MICA_OP_GT:
                case MICA_OP_GTE: {
                    mica_buf tmp;
                    mica_buf_init(&tmp);
                    int rc = encode_bound(&c->value, &tmp, err);
                    if (rc != MICA_OK) {
                        mica_buf_free(&tmp);
                        return rc;
                    }
                    if (!p->has_lo || tmp.len > p->lo.len ||
                        memcmp(tmp.data, p->lo.data, p->lo.len) > 0) {
                        mica_buf_reset(&p->lo);
                        if (mica_buf_append(&p->lo, tmp.data, tmp.len) != MICA_OK) {
                            mica_buf_free(&tmp);
                            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                        }
                        p->has_lo = 1;
                        p->lo_incl = (c->op == MICA_OP_GTE);
                    }
                    mica_buf_free(&tmp);
                    break;
                }
                case MICA_OP_LT:
                case MICA_OP_LTE: {
                    mica_buf tmp;
                    mica_buf_init(&tmp);
                    int rc = encode_bound(&c->value, &tmp, err);
                    if (rc != MICA_OK) {
                        mica_buf_free(&tmp);
                        return rc;
                    }
                    if (!p->has_hi || tmp.len < p->hi.len ||
                        memcmp(tmp.data, p->hi.data, p->hi.len) < 0) {
                        mica_buf_reset(&p->hi);
                        if (mica_buf_append(&p->hi, tmp.data, tmp.len) != MICA_OK) {
                            mica_buf_free(&tmp);
                            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                        }
                        p->has_hi = 1;
                        p->hi_incl = (c->op == MICA_OP_LTE);
                    }
                    mica_buf_free(&tmp);
                    break;
                }
                default:
                    break;
            }
        }
        (void)best_idx;
    }

    /* Sorting can ride on an index over the sort field. */
    if (q && q->sort_path) {
        mica_index_meta *six = find_index_on_path(m, q->sort_path, q->sort_len);
        if (six && (!p->use_index ||
                    (six->path_len == p->index_path_len &&
                     memcmp(six->path, p->index_path, six->path_len) == 0))) {
            p->sort_uses_index = 1;
            if (!p->use_index) {
                p->use_index = 1;
                p->index_root = six->root;
                p->index_is_unique = six->unique;
                snprintf(p->index_path, sizeof(p->index_path), "%s", six->path);
                p->index_path_len = six->path_len;
            }
        }
    }
    return MICA_OK;
}

/* =========================================================================
 * Materialised results
 * ====================================================================== */

static int ent_cmp(const mica_sortent *a, const mica_sortent *b, int desc) {
    int c = mica_keycmp(a->sort_key, a->sort_len, b->sort_key, b->sort_len);
    if (c == 0) c = mica_keycmp(a->pk, a->pk_len, b->pk, b->pk_len);
    return desc ? -c : c;
}

static int ent_qsort_cmp(const void *a, const void *b) {
    return ent_cmp((const mica_sortent *)a, (const mica_sortent *)b, 0);
}

static int ent_qsort_cmp_desc(const void *a, const void *b) {
    return ent_cmp((const mica_sortent *)a, (const mica_sortent *)b, 1);
}

static void heap_sift_down(mica_sortent *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, r = 2 * i + 2, largest = i;
        if (l < n && ent_cmp(&h[l], &h[largest], 0) > 0) largest = l;
        if (r < n && ent_cmp(&h[r], &h[largest], 0) > 0) largest = r;
        if (largest == i) break;
        mica_sortent tmp = h[i];
        h[i] = h[largest];
        h[largest] = tmp;
        i = largest;
    }
}

static void heap_sift_up(mica_sortent *h, size_t i) {
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (ent_cmp(&h[i], &h[parent], 0) <= 0) break;
        mica_sortent tmp = h[i];
        h[i] = h[parent];
        h[parent] = tmp;
        i = parent;
    }
}

static void sortent_free(mica_sortent *e) {
    mica_mfree(e->sort_key);
    mica_mfree(e->pk);
    mica_mfree(e->doc);
}

static int ents_push(mica_cursor *c, const uint8_t *sort_key, size_t sort_len,
                     const uint8_t *pk, size_t pk_len, const uint8_t *doc, size_t doc_len,
                     int64_t expire_at, size_t keep, mica_err *err) {
    mica_sortent e;
    memset(&e, 0, sizeof(e));
    e.sort_len = sort_len;
    e.sort_key = (uint8_t *)mica_malloc(sort_len ? sort_len : 1);
    e.pk_len = pk_len;
    e.pk = (uint8_t *)mica_malloc(pk_len ? pk_len : 1);
    e.doc_len = doc_len;
    e.doc = (uint8_t *)mica_malloc(doc_len ? doc_len : 1);
    e.expire_at = expire_at;
    if (!e.sort_key || !e.pk || !e.doc) {
        sortent_free(&e);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory collecting results");
    }
    if (sort_len) memcpy(e.sort_key, sort_key, sort_len);
    if (pk_len) memcpy(e.pk, pk, pk_len);
    if (doc_len) memcpy(e.doc, doc, doc_len);

    if (keep == 0) { /* unbounded: just append */
        if (c->nents == c->cap) {
            size_t cap = c->cap ? c->cap * 2 : 32;
            mica_sortent *n =
                (mica_sortent *)mica_realloc(c->ents, cap * sizeof(mica_sortent));
            if (!n) {
                sortent_free(&e);
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            }
            c->ents = n;
            c->cap = cap;
        }
        c->ents[c->nents++] = e;
        return MICA_OK;
    }

    /* Bounded: keep only the `keep` smallest entries in a max-heap. */
    if (c->nents < keep) {
        if (c->nents == c->cap) {
            size_t cap = c->cap ? c->cap * 2 : 32;
            if (cap > keep) cap = keep;
            mica_sortent *n =
                (mica_sortent *)mica_realloc(c->ents, cap * sizeof(mica_sortent));
            if (!n) {
                sortent_free(&e);
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            }
            c->ents = n;
            c->cap = cap;
        }
        c->ents[c->nents] = e;
        heap_sift_up(c->ents, c->nents);
        c->nents++;
        return MICA_OK;
    }
    if (ent_cmp(&e, &c->ents[0], 0) < 0) {
        sortent_free(&c->ents[0]);
        c->ents[0] = e;
        heap_sift_down(c->ents, c->nents, 0);
    } else {
        sortent_free(&e);
    }
    return MICA_OK;
}

/* =========================================================================
 * Tree iteration
 * ====================================================================== */

static int cursor_start_scan(mica_cursor *c, mica_err *err) {
    mica_btree t = {c->db->pager, c->view_working, c->tree_root};
    if (c->tc_open) {
        mica_bt_cursor_close(&c->tc);
        c->tc_open = 0;
    }
    int rc = mica_bt_cursor_open(&t, &c->tc, err);
    if (rc != MICA_OK) return rc;
    c->tc_open = 1;
    if (c->descending) {
        if (c->has_hi)
            rc = mica_bt_cursor_seek_le(&c->tc, c->hi_key, c->hi_len, err);
        else
            rc = mica_bt_cursor_last(&c->tc, err);
    } else {
        if (c->has_lo)
            rc = mica_bt_cursor_seek_ge(&c->tc, c->lo_key, c->lo_len, err);
        else
            rc = mica_bt_cursor_first(&c->tc, err);
    }
    if (rc == MICA_DONE) rc = MICA_OK;
    return rc;
}

/* After the tree changed under us, continue just past the last key. */
static int cursor_reposition(mica_cursor *c, mica_err *err) {
    int rc = cursor_start_scan(c, err);
    if (rc != MICA_OK) return rc;
    if (!c->has_last) return MICA_OK;
    /* cursor_start_scan positioned at the lower bound; walk forward until we
     * pass the key we already handed out. */
    for (;;) {
        const void *k = NULL;
        size_t kl = 0;
        rc = mica_bt_cursor_key(&c->tc, &k, &kl, err);
        if (rc == MICA_DONE) return MICA_OK;
        if (rc != MICA_OK) return rc;
        int cmp = mica_keycmp(k, kl, c->last_key, c->last_key_len);
        if (cmp > 0) return MICA_OK;
        rc = mica_bt_cursor_next(&c->tc, err);
        if (rc == MICA_DONE) return MICA_OK;
        if (rc != MICA_OK) return rc;
    }
}

static int cursor_advance(mica_cursor *c, mica_err *err) {
    int rc = c->descending ? mica_bt_cursor_prev(&c->tc, err)
                           : mica_bt_cursor_next(&c->tc, err);
    if (rc == MICA_DONE) return MICA_DONE;
    return rc;
}

/* Fetch the record the cursor currently points at.  Returns MICA_OK with
 * *found = 0 when the record is gone or expired. */
static int cursor_fetch(mica_cursor *c, const uint8_t **pk, size_t *pk_len,
                        const uint8_t **doc, size_t *doc_len, int *found, mica_err *err) {
    mica_buf_reset(&c->rec_scratch);
    const void *tk = NULL;
    size_t tkl = 0;
    int rc = mica_bt_cursor_key(&c->tc, &tk, &tkl, err);
    if (rc != MICA_OK) return rc;
    if (c->source_index) {
        const uint8_t *keyp = NULL;
        size_t keylen = 0;
        rc = index_key_pk(c, (const uint8_t *)tk, tkl, &keyp, &keylen, err);
        if (rc != MICA_OK) return rc;
        /* Look the record up by primary key. */
        mica_coll_meta *m = mica_db_coll_find(c->db, c->view_working, c->coll, c->coll_len);
        if (!m) return mica_err_set(err, MICA_ERR_NOT_FOUND, "collection disappeared");
        mica_btree pt = {c->db->pager, c->view_working, m->primary_root};
        mica_buf rec;
        mica_buf_init(&rec);
        int hit = 0;
        rc = mica_bt_get(&pt, keyp, keylen, &rec, &hit, err);
        if (rc == MICA_OK && hit) {
            if (mica_buf_append(&c->rec_scratch, rec.data, rec.len) != MICA_OK)
                rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        }
        mica_buf_free(&rec);
        if (rc != MICA_OK) return rc;
        if (!hit) {
            *found = 0;
            return MICA_OK;
        }
        *pk = c->pk_scratch.data;
        *pk_len = c->pk_scratch.len;
    } else {
        rc = mica_bt_cursor_value(&c->tc, &c->rec_scratch, err);
        if (rc != MICA_OK) return rc;
        *pk = (const uint8_t *)tk;
        *pk_len = tkl;
    }
    rec_parts rp;
    memset(&rp, 0, sizeof(rp));
    rc = record_split(c->rec_scratch.data, c->rec_scratch.len, &rp, err);
    if (rc != MICA_OK) return rc;
    if (rp.expire_at > 0 && rp.expire_at <= mica_now_ms()) {
        *found = 0;
        return MICA_OK;
    }
    *doc = rp.doc;
    *doc_len = rp.doc_len;
    *found = 1;
    return MICA_OK;
}

/* Collect everything into the materialised array (sorted queries). */
static int cursor_materialize(mica_cursor *c, mica_err *err) {
    size_t keep = 0;
    if (c->limit > 0) {
        keep = c->limit;
        if (c->offset > SIZE_MAX - keep) keep = 0;
        else keep += c->offset;
    }
    int rc = cursor_start_scan(c, err);
    if (rc != MICA_OK) return rc;
    for (;;) {
        if (!c->tc.valid) break;
        const void *tk = NULL;
        size_t tkl = 0;
        rc = mica_bt_cursor_key(&c->tc, &tk, &tkl, err);
        if (rc == MICA_DONE) break;
        if (rc != MICA_OK) return rc;
        int st = bound_state(c, (const uint8_t *)tk, tkl);
        if (st > 0 && !c->descending) break;
        if (st < 0 && c->descending) break;
        if (st == 0) {
            const uint8_t *pk = NULL, *doc = NULL;
            size_t pk_len = 0, doc_len = 0;
            int found = 0;
            rc = cursor_fetch(c, &pk, &pk_len, &doc, &doc_len, &found, err);
            if (rc != MICA_OK) return rc;
            if (found) {
                mica_doc *d = NULL;
                rc = mica_codec_decode_doc(doc, doc_len, &d, err);
                if (rc != MICA_OK) return rc;
                atomic_fetch_add_explicit(&c->db->s_docs_examined, 1, memory_order_relaxed);
                if (cond_eval(c->filter, d)) {
                    mica_buf sk;
                    mica_buf_init(&sk);
                    const mica_value *sv =
                        c->sort_path ? mica_path_resolve(d, c->sort_path, c->sort_len) : NULL;
                    mica_value nullv = mica_value_null();
                    rc = mica_idx_encode_value(sv ? sv : &nullv, &sk, err);
                    if (rc == MICA_OK)
                        rc = ents_push(c, sk.data, sk.len, pk, pk_len, doc, doc_len, 0, keep,
                                       err);
                    mica_buf_free(&sk);
                }
                mica_doc_free(d);
                if (rc != MICA_OK) return rc;
            }
        }
        rc = cursor_advance(c, err);
        if (rc == MICA_DONE) break;
        if (rc != MICA_OK) return rc;
    }
    if (c->nents > 1)
        qsort(c->ents, c->nents, sizeof(mica_sortent),
              c->descending ? ent_qsort_cmp_desc : ent_qsort_cmp);
    c->mode = MICA_CUR_SORT;
    c->pos = 0;
    return MICA_OK;
}

/* =========================================================================
 * Public entry points
 * ====================================================================== */

static int cursor_new(mica_db *db, const char *collection, mica_cursor **out,
                      mica_err *err) {
    mica_cursor *c = (mica_cursor *)mica_calloc(1, sizeof(mica_cursor));
    if (!c) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    c->db = db;
    c->coll_len = strlen(collection);
    c->coll = mica_strndup(collection, c->coll_len);
    mica_buf_init(&c->pk_scratch);
    mica_buf_init(&c->rec_scratch);
    mica_buf_init(&c->key_scratch);
    if (!c->coll) {
        mica_mfree(c);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    *out = c;
    return MICA_OK;
}

int mica_find(mica_db *db, const char *collection, const mica_query *query,
              mica_cursor **out, mica_err *err) {
    if (!db || !collection || !out)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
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
    atomic_fetch_add_explicit(&db->s_queries, 1, memory_order_relaxed);

    plan p;
    rc = build_plan(m, query, &p, err);
    if (rc != MICA_OK) {
        plan_free(&p);
        mica_db_unlock(db);
        return rc;
    }

    mica_cursor *c = NULL;
    rc = cursor_new(db, collection, &c, err);
    if (rc != MICA_OK) {
        plan_free(&p);
        mica_db_unlock(db);
        return rc;
    }
    rc = cursor_copy_query(c, query);
    if (rc != MICA_OK) {
        plan_free(&p);
        mica_cursor_close(c);
        mica_db_unlock(db);
        return rc;
    }
    c->view_working = view;
    c->view_version = cursor_view_version(db, view);
    c->source_index = p.use_index;
    c->tree_root = p.use_index ? p.index_root : m->primary_root;
    if (p.has_lo) {
        rc = cursor_set_lo(c, p.lo.data, p.lo.len, p.lo_incl);
        if (rc != MICA_OK) goto fail;
    }
    if (p.has_hi) {
        rc = cursor_set_hi(c, p.hi.data, p.hi.len, p.hi_incl);
        if (rc != MICA_OK) goto fail;
    }
    /* An ordered walk is only possible when the index order matches the
     * requested sort. */
    int needs_sort = (query && query->sort_path) && !p.sort_uses_index;
    if (p.use_index && query && query->sort_path && !p.sort_uses_index) needs_sort = 1;
    if (query && query->sort_path && !p.use_index) needs_sort = 1;
    if (query && query->sort_path && p.sort_uses_index) needs_sort = 0;
    c->mode = needs_sort ? MICA_CUR_SORT : MICA_CUR_TREE;
    c->descending = (query && query->sort_path) ? (query->descending ? 1 : 0) : 0;

    if (p.use_index)
        atomic_fetch_add_explicit(&db->s_index_scans, 1, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&db->s_full_scans, 1, memory_order_relaxed);

    plan_free(&p);
    mica_db_unlock(db);

    if (c->mode == MICA_CUR_SORT) {
        rc = mica_db_lock_read(db, err);
        if (rc != MICA_OK) {
            mica_cursor_close(c);
            return rc;
        }
        rc = cursor_materialize(c, err);
        mica_db_unlock(db);
        if (rc != MICA_OK) {
            mica_cursor_close(c);
            return rc;
        }
    }
    *out = c;
    return MICA_OK;

fail:
    plan_free(&p);
    mica_cursor_close(c);
    mica_db_unlock(db);
    return rc;
}

int mica_cursor_open_scan(mica_db *db, const char *collection, const mica_key *start,
                          const mica_key *end, unsigned flags, mica_cursor **out,
                          mica_err *err) {
    if (!db || !collection || !out)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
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
    mica_cursor *c = NULL;
    rc = cursor_new(db, collection, &c, err);
    if (rc != MICA_OK) {
        mica_db_unlock(db);
        return rc;
    }
    c->view_working = view;
    c->view_version = cursor_view_version(db, view);
    c->source_index = 0;
    c->tree_root = m->primary_root;
    c->mode = MICA_CUR_TREE;
    if (start) {
        rc = cursor_set_lo(c, start->ptr, start->len, (flags & MICA_RANGE_INCL_START) ? 1 : 0);
        if (rc != MICA_OK) {
            mica_cursor_close(c);
            mica_db_unlock(db);
            return rc;
        }
    }
    if (end) {
        rc = cursor_set_hi(c, end->ptr, end->len, (flags & MICA_RANGE_INCL_END) ? 1 : 0);
        if (rc != MICA_OK) {
            mica_cursor_close(c);
            mica_db_unlock(db);
            return rc;
        }
    }
    mica_db_unlock(db);
    *out = c;
    return MICA_OK;
}

int mica_scan(mica_db *db, const char *collection, mica_cursor **out, mica_err *err) {
    return mica_cursor_open_scan(db, collection, NULL, NULL, 0, out, err);
}

int mica_scan_range(mica_db *db, const char *collection, const mica_key *start,
                    const mica_key *end, unsigned flags, mica_cursor **out,
                    mica_err *err) {
    return mica_cursor_open_scan(db, collection, start, end, flags, out, err);
}

int mica_cursor_next(mica_cursor *c, mica_key *key, mica_doc **doc, mica_err *err) {
    if (!c || !doc) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *doc = NULL;
    if (c->eof) return MICA_DONE;

    /* ---- materialised results ---- */
    if (c->mode == MICA_CUR_SORT) {
        while (c->pos < c->nents) {
            mica_sortent *e = &c->ents[c->pos++];
            if (c->skipped < c->offset) {
                c->skipped++;
                continue;
            }
            mica_doc *d = NULL;
            int rc = mica_codec_decode_doc(e->doc, e->doc_len, &d, err);
            if (rc != MICA_OK) return rc;
            mica_doc *out = project_doc(c, d);
            mica_doc_free(d);
            if (!out) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory projecting");
            if (key) {
                key->ptr = e->pk;
                key->len = e->pk_len;
            }
            *doc = out;
            c->emitted++;
            atomic_fetch_add_explicit(&c->db->s_results, 1, memory_order_relaxed);
            if (c->limit && c->emitted >= c->limit) c->eof = 1;
            return MICA_OK;
        }
        c->eof = 1;
        return MICA_DONE;
    }

    /* ---- tree iteration ---- */
    int rc = mica_db_lock_read(c->db, err);
    if (rc != MICA_OK) return rc;
    for (;;) {
        if (c->limit && c->emitted >= c->limit) {
            c->eof = 1;
            mica_db_unlock(c->db);
            return MICA_DONE;
        }
        if (!c->started) {
            rc = cursor_start_scan(c, err);
            if (rc != MICA_OK) break;
            c->started = 1;
        } else if (cursor_view_version(c->db, c->view_working) != c->view_version) {
            /* The tree changed: continue from the last key we handed out. */
            c->view_version = cursor_view_version(c->db, c->view_working);
            rc = cursor_reposition(c, err);
            if (rc != MICA_OK) break;
        }
        if (!c->tc.valid) {
            c->eof = 1;
            rc = MICA_DONE;
            break;
        }
        const void *tk = NULL;
        size_t tkl = 0;
        rc = mica_bt_cursor_key(&c->tc, &tk, &tkl, err);
        if (rc == MICA_DONE) {
            c->eof = 1;
            break;
        }
        if (rc != MICA_OK) break;

        int st = bound_state(c, (const uint8_t *)tk, tkl);
        if (st > 0 && !c->descending) {
            c->eof = 1;
            rc = MICA_DONE;
            break;
        }
        if (st < 0 && c->descending) {
            c->eof = 1;
            rc = MICA_DONE;
            break;
        }
        if (st != 0) { /* outside the bounds but not past the end yet */
            rc = cursor_advance(c, err);
            if (rc == MICA_DONE) {
                c->eof = 1;
                break;
            }
            if (rc != MICA_OK) break;
            continue;
        }

        const uint8_t *pk = NULL, *docb = NULL;
        size_t pk_len = 0, doc_len = 0;
        int found = 0;
        rc = cursor_fetch(c, &pk, &pk_len, &docb, &doc_len, &found, err);
        if (rc != MICA_OK) break;
        int emitted = 0;
        if (found) {
            mica_doc *d = NULL;
            rc = mica_codec_decode_doc(docb, doc_len, &d, err);
            if (rc != MICA_OK) break;
            atomic_fetch_add_explicit(&c->db->s_docs_examined, 1, memory_order_relaxed);
            int keep = cond_eval(c->filter, d);
            if (keep) {
                if (c->skipped < c->offset) {
                    c->skipped++;
                } else {
                    mica_doc *out = project_doc(c, d);
                    if (!out) {
                        mica_doc_free(d);
                        rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory projecting");
                        break;
                    }
                    /* Remember the tree key so a later step can re-seek. */
                    rc = cursor_set_bytes(&c->last_key, &c->last_key_len, tk, tkl);
                    if (rc != MICA_OK) {
                        mica_doc_free(out);
                        mica_doc_free(d);
                        break;
                    }
                    c->has_last = 1;
                    /* The key is borrowed by the caller and must stay valid
                     * until the next call, so it is copied out before the
                     * tree cursor moves on (which may unpin the page it came
                     * from). */
                    if (key) {
                        mica_buf_reset(&c->key_scratch);
                        if (mica_buf_append(&c->key_scratch, pk, pk_len) != MICA_OK) {
                            mica_doc_free(out);
                            mica_doc_free(d);
                            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                            break;
                        }
                        key->ptr = c->key_scratch.data;
                        key->len = pk_len;
                    }
                    *doc = out;
                    c->emitted++;
                    emitted = 1;
                    atomic_fetch_add_explicit(&c->db->s_results, 1,
                                              memory_order_relaxed);
                }
            }
            mica_doc_free(d);
        }
        if (emitted) {
            /* Advance before returning so the next call starts on the
             * following entry. */
            int arc = cursor_advance(c, err);
            if (arc == MICA_DONE) c->eof = 1;
            else if (arc != MICA_OK) {
                mica_doc_free(*doc);
                *doc = NULL;
                rc = arc;
                break;
            }
            rc = MICA_OK;
            break;
        }
        rc = cursor_advance(c, err);
        if (rc == MICA_DONE) {
            c->eof = 1;
            break;
        }
        if (rc != MICA_OK) break;
    }
    mica_db_unlock(c->db);
    if (rc == MICA_OK && !*doc) rc = MICA_DONE;
    return rc;
}
