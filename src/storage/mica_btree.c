/*
 * mica_btree.c - B+ tree over the pager.
 *
 * Structure
 * ---------
 *  - Keys are byte strings compared with mica_keycmp(); keys are unique.
 *  - Internal pages hold (separator key, right child) cells plus a leftmost
 *    child stored in the page header.
 *  - Leaf pages hold (key, value) cells and are linked into a doubly linked
 *    list so ordered scans never re-descend the tree.
 *  - Values larger than a quarter of a page live in a chain of overflow
 *    pages; the leaf cell then stores the chain head and the total length.
 *
 * Splitting uses the classic "rebuild both halves" approach: all cells plus
 * the new one are collected, a split point is chosen by byte count, and both
 * pages are rewritten.  When the new cell sorts after every existing cell
 * (the pattern of a sorted bulk load) the split keeps the left page full and
 * puts only the new cell on the right, which packs appended data densely.
 *
 * Deleting removes the cell; when a page becomes completely empty it is
 * unlinked from its parent and freed, cascading upwards.  Non-empty but
 * sparse pages are left alone: the tree stays correct and every leaf stays
 * at the same depth, and mica_compact() rebuilds the trees densely when the
 * space matters.
 */
#include "mica_internal.h"

#include <stdlib.h>

/* =========================================================================
 * Cell access
 * ====================================================================== */

typedef struct cell_info {
    const uint8_t *key;
    uint32_t       klen;
    const uint8_t *val;        /* NULL when the value is in overflow pages */
    uint32_t       vlen;
    uint64_t       ovf_head;
    uint32_t       ovf_total;
    uint64_t       child;
} cell_info;

static uint32_t page_ncell(const mica_page *pg) {
    return mica_rd32(pg->data + MICA_PH_NCELL);
}
static uint32_t page_cellstart(const mica_page *pg) {
    return mica_rd32(pg->data + MICA_PH_CELLSTART);
}
static uint64_t page_leftmost(const mica_page *pg) {
    return mica_rd64(pg->data + MICA_PH_NEXT);
}

static size_t page_free_space(const mica_page *pg) {
    uint32_t ncell = page_ncell(pg);
    uint32_t cellstart = page_cellstart(pg);
    size_t used = (size_t)MICA_PH_SIZE + (size_t)ncell * 2u;
    if (cellstart < used) return 0;
    return (size_t)cellstart - used;
}

/* Read and validate one cell.  Every offset comes from disk, so nothing is
 * trusted: lengths are checked against the page bounds. */
static int cell_read(mica_pager *p, const mica_page *pg, uint32_t slot, cell_info *ci,
                     mica_err *err) {
    uint32_t ncell = page_ncell(pg);
    if (slot >= ncell)
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: cell %u of %u",
                            (unsigned long long)pg->pgno, slot, ncell);
    const uint8_t *base = pg->data;
    size_t ps = p->page_size;
    uint16_t off = mica_rd16(base + MICA_PH_SIZE + (size_t)slot * 2u);
    size_t ptr_end = (size_t)MICA_PH_SIZE + (size_t)ncell * 2u;
    if (off < ptr_end || (size_t)off + 4 > ps)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu: cell %u offset %u out of bounds",
                            (unsigned long long)pg->pgno, slot, off);

    uint16_t type = mica_rd16(base + MICA_PH_TYPE);
    memset(ci, 0, sizeof(*ci));
    if (type == MICA_PT_INTERNAL) {
        if ((size_t)off + MICA_INT_CELL_HDR > ps)
            return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: truncated internal cell",
                                (unsigned long long)pg->pgno);
        ci->klen = mica_rd32(base + off);
        ci->child = mica_rd64(base + off + 4);
        if ((size_t)off + MICA_INT_CELL_HDR + ci->klen > ps)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: internal key runs past the page",
                                (unsigned long long)pg->pgno);
        ci->key = base + off + MICA_INT_CELL_HDR;
        return MICA_OK;
    }
    if (type != MICA_PT_LEAF)
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: cell on a non-tree page",
                            (unsigned long long)pg->pgno);
    if ((size_t)off + MICA_LEAF_HDR > ps)
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: truncated leaf cell",
                            (unsigned long long)pg->pgno);
    ci->klen = mica_rd32(base + off);
    ci->vlen = mica_rd32(base + off + 4);
    if (ci->vlen == MICA_OVF_MAX) {
        if ((size_t)off + MICA_LEAF_OVF_HDR > ps)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: truncated overflow cell header",
                                (unsigned long long)pg->pgno);
        ci->ovf_head = mica_rd64(base + off + 8);
        ci->ovf_total = mica_rd32(base + off + 16);
        if ((size_t)off + MICA_LEAF_OVF_HDR + ci->klen > ps)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: overflow cell key runs past the page",
                                (unsigned long long)pg->pgno);
        ci->key = base + off + MICA_LEAF_OVF_HDR;
        ci->val = NULL;
    } else {
        size_t need = (size_t)off + MICA_LEAF_HDR + (size_t)ci->klen + (size_t)ci->vlen;
        if (need > ps)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: leaf cell runs past the page",
                                (unsigned long long)pg->pgno);
        ci->key = base + off + MICA_LEAF_HDR;
        ci->val = base + off + MICA_LEAF_HDR + ci->klen;
    }
    return MICA_OK;
}

/* Binary search.  On a leaf returns the first slot whose key is >= target;
 * on an internal page the first slot whose key is > target. */
static int page_find(mica_pager *p, const mica_page *pg, const void *key, size_t klen,
                     uint32_t *pos, int *found, mica_err *err) {
    uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
    int leaf = (type == MICA_PT_LEAF);
    uint32_t lo = 0, hi = page_ncell(pg);
    *found = 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        cell_info ci;
        int rc = cell_read(p, pg, mid, &ci, err);
        if (rc != MICA_OK) return rc;
        int c = mica_keycmp(ci.key, ci.klen, key, klen);
        if (leaf) {
            if (c >= 0) hi = mid; else lo = mid + 1;
        } else {
            if (c > 0) hi = mid; else lo = mid + 1;
        }
    }
    *pos = lo;
    if (leaf && lo < page_ncell(pg)) {
        cell_info ci;
        int rc = cell_read(p, pg, lo, &ci, err);
        if (rc != MICA_OK) return rc;
        if (ci.klen == klen && memcmp(ci.key, key, klen) == 0) *found = 1;
    }
    return MICA_OK;
}

/* =========================================================================
 * Page mutation
 * ====================================================================== */

static void page_init_blank(mica_page *pg, uint16_t type, uint32_t page_size) {
    memset(pg->data, 0, page_size);
    mica_wr16(pg->data + MICA_PH_TYPE, type);
    mica_wr32(pg->data + MICA_PH_NCELL, 0);
    mica_wr32(pg->data + MICA_PH_CELLSTART, page_size);
    mica_wr64(pg->data + MICA_PH_PGNO, pg->pgno);
}

typedef struct cell_ref {
    const uint8_t *data;
    size_t         len;
} cell_ref;

/* Rewrite a page from a list of cells. */
static int page_rebuild(mica_pager *p, mica_page *pg, uint16_t type,
                        const cell_ref *cells, size_t n, uint64_t leftmost,
                        mica_err *err) {
    size_t need = 0;
    for (size_t i = 0; i < n; i++) need += cells[i].len + 2;
    if ((size_t)MICA_PH_SIZE + need > p->page_size)
        return mica_err_set(err, MICA_ERR_INTERNAL, "page rebuild does not fit");
    /* page_init_blank() clears the header, so the sibling link has to be
     * carried across the rewrite. */
    uint64_t prev = mica_rd64(pg->data + MICA_PH_PREV);
    page_init_blank(pg, type, p->page_size);
    mica_wr64(pg->data + MICA_PH_NEXT, leftmost);
    mica_wr64(pg->data + MICA_PH_PREV, prev);
    uint32_t cellstart = p->page_size;
    for (size_t i = 0; i < n; i++) {
        cellstart -= (uint32_t)cells[i].len;
        memcpy(pg->data + cellstart, cells[i].data, cells[i].len);
        mica_wr16(pg->data + MICA_PH_SIZE + i * 2u, (uint16_t)cellstart);
    }
    mica_wr32(pg->data + MICA_PH_NCELL, (uint32_t)n);
    mica_wr32(pg->data + MICA_PH_CELLSTART, cellstart);
    return MICA_OK;
}

static int page_insert_cell(mica_pager *p, mica_page *pg, uint32_t pos,
                            const uint8_t *cell, size_t len, mica_err *err) {
    uint32_t ncell = page_ncell(pg);
    uint32_t cellstart = page_cellstart(pg);
    size_t used = (size_t)MICA_PH_SIZE + (size_t)ncell * 2u;
    if (cellstart < used || (size_t)cellstart > p->page_size)
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: bad cell layout",
                            (unsigned long long)pg->pgno);
    if (len + 2u > page_free_space(pg)) return MICA_ERR_BUSY; /* needs a split */
    cellstart -= (uint32_t)len;
    memcpy(pg->data + cellstart, cell, len);
    uint8_t *ptrs = pg->data + MICA_PH_SIZE;
    if (pos < ncell)
        memmove(ptrs + (pos + 1) * 2u, ptrs + pos * 2u, (size_t)(ncell - pos) * 2u);
    mica_wr16(ptrs + pos * 2u, (uint16_t)cellstart);
    mica_wr32(pg->data + MICA_PH_NCELL, ncell + 1);
    mica_wr32(pg->data + MICA_PH_CELLSTART, cellstart);
    return MICA_OK;
}

/* Byte length of the cell described by `ci` on `pg`. */
static size_t cell_bytes(const mica_page *pg, const cell_info *ci) {
    if (mica_rd16(pg->data + MICA_PH_TYPE) == MICA_PT_INTERNAL)
        return (size_t)MICA_INT_CELL_HDR + ci->klen;
    return ci->val ? (size_t)MICA_LEAF_HDR + ci->klen + ci->vlen
                   : (size_t)MICA_LEAF_OVF_HDR + ci->klen;
}

/* Remove a cell and reclaim its bytes.
 *
 * The surviving cells are packed towards the end of the page.  Simply
 * dropping the slot would leave the content area full of dead bytes: a page
 * that is updated in place would then report itself as full long before it
 * really is, and split (or, once completely empty, become impossible to
 * insert into at all). */
static int page_remove_cell(mica_pager *p, mica_page *pg, uint32_t slot, mica_err *err) {
    uint32_t ncell = page_ncell(pg);
    if (slot >= ncell)
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: cell %u of %u",
                            (unsigned long long)pg->pgno, slot, ncell);
    size_t keep = (size_t)ncell - 1;
    uint8_t *mem = (uint8_t *)mica_malloc((size_t)p->page_size + (keep + 1) * sizeof(size_t));
    if (!mem) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory removing a cell");
    uint8_t *snap = mem;                       /* untouched copy of the page */
    size_t  *lens = (size_t *)(mem + p->page_size);
    memcpy(snap, pg->data, p->page_size);

    /* Pass 1: validate and measure every surviving cell. */
    size_t total = 0;
    for (uint32_t i = 0, j = 0; i < ncell; i++) {
        if (i == slot) continue;
        cell_info ci;
        int rc = cell_read(p, pg, i, &ci, err);
        if (rc != MICA_OK) {
            mica_mfree(mem);
            return rc;
        }
        lens[j++] = cell_bytes(pg, &ci);
        total += lens[j - 1];
    }
    if (total + (size_t)MICA_PH_SIZE + keep * 2u > (size_t)p->page_size) {
        mica_mfree(mem);
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: overlapping cells",
                            (unsigned long long)pg->pgno);
    }

    /* Pass 2: rewrite the content area and the slot array in place. */
    uint8_t *ptrs = pg->data + MICA_PH_SIZE;
    uint32_t cs = p->page_size;
    for (uint32_t i = 0, j = 0; i < ncell; i++) {
        if (i == slot) continue;
        uint16_t off = mica_rd16(snap + MICA_PH_SIZE + (size_t)i * 2u);
        cs -= (uint32_t)lens[j];
        memcpy(pg->data + cs, snap + off, lens[j]);
        mica_wr16(ptrs + (size_t)j * 2u, (uint16_t)cs);
        j++;
    }
    mica_wr32(pg->data + MICA_PH_NCELL, (uint32_t)keep);
    mica_wr32(pg->data + MICA_PH_CELLSTART, cs);
    mica_mfree(mem);
    return MICA_OK;
}

/* =========================================================================
 * Overflow chains
 * ====================================================================== */

static int ovf_read(mica_pager *p, int working, uint64_t head, uint32_t total,
                    mica_buf *out, mica_err *err) {
    uint64_t pgno = head;
    uint64_t got = 0;
    size_t per = p->page_size - MICA_PH_SIZE;
    while (pgno != 0) {
        mica_page *pg = NULL;
        int rc = mica_pager_get(p, pgno, working, &pg, err);
        if (rc != MICA_OK) return rc;
        if (mica_rd16(pg->data + MICA_PH_TYPE) != MICA_PT_OVERFLOW) {
            mica_pager_put(p, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: expected an overflow page",
                                (unsigned long long)pgno);
        }
        uint32_t used = mica_rd32(pg->data + MICA_PH_NCELL);
        if (used > per) {
            mica_pager_put(p, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: overflow payload of %u bytes does not fit",
                                (unsigned long long)pgno, used);
        }
        rc = mica_buf_append(out, pg->data + MICA_PH_SIZE, used);
        uint64_t next = mica_rd64(pg->data + MICA_PH_NEXT);
        mica_pager_put(p, pg);
        if (rc != MICA_OK) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        got += used;
        if (got > total)
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "overflow chain holds more than the declared %u bytes",
                                total);
        pgno = next;
    }
    if (got != total)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "overflow chain holds %llu bytes, expected %u",
                            (unsigned long long)got, total);
    return MICA_OK;
}

static int ovf_write(mica_pager *p, const void *val, size_t vlen, uint64_t *head_out,
                     uint32_t *total_out, mica_err *err) {
    size_t per = p->page_size - MICA_PH_SIZE;
    if (vlen == 0) {
        *head_out = 0;
        *total_out = 0;
        return MICA_OK;
    }
    mica_page *prev = NULL;
    uint64_t head = 0;
    size_t off = 0;
    while (off < vlen) {
        mica_page *pg = NULL;
        int rc = mica_pager_new_page(p, &pg, err);
        if (rc != MICA_OK) {
            if (prev) mica_pager_put(p, prev);
            return rc;
        }
        size_t chunk = vlen - off;
        if (chunk > per) chunk = per;
        page_init_blank(pg, MICA_PT_OVERFLOW, p->page_size);
        mica_wr32(pg->data + MICA_PH_NCELL, (uint32_t)chunk);
        memcpy(pg->data + MICA_PH_SIZE, (const uint8_t *)val + off, chunk);
        if (prev) {
            mica_wr64(prev->data + MICA_PH_NEXT, pg->pgno);
            mica_pager_put(p, prev);
        } else {
            head = pg->pgno;
        }
        prev = pg;
        off += chunk;
    }
    if (prev) mica_pager_put(p, prev);
    *head_out = head;
    *total_out = (uint32_t)vlen;
    return MICA_OK;
}

static int ovf_free(mica_pager *p, uint64_t head, mica_err *err) {
    uint64_t pgno = head;
    while (pgno != 0) {
        mica_page *pg = NULL;
        int rc = mica_pager_get_write(p, pgno, &pg, err);
        if (rc != MICA_OK) return rc;
        uint64_t next = mica_rd64(pg->data + MICA_PH_NEXT);
        rc = mica_pager_free_page(p, pg, err); /* also unpins */
        if (rc != MICA_OK) return rc;
        pgno = next;
    }
    return MICA_OK;
}

/* =========================================================================
 * Cell construction
 * ====================================================================== */

static int build_leaf_cell(mica_pager *p, const void *key, size_t klen, const void *val,
                           size_t vlen, mica_buf *cell, mica_err *err) {
    int inline_value = ((size_t)MICA_LEAF_HDR + klen + vlen <= MICA_MAX_CELL_FOR_PAGE(p->page_size));
    if (mica_buf_append_u32(cell, (uint32_t)klen) != MICA_OK) goto oom;
    if (inline_value) {
        if (mica_buf_append_u32(cell, (uint32_t)vlen) != MICA_OK) goto oom;
        if (mica_buf_append(cell, key, klen) != MICA_OK) goto oom;
        if (vlen && mica_buf_append(cell, val, vlen) != MICA_OK) goto oom;
        return MICA_OK;
    }
    uint64_t head = 0;
    uint32_t total = 0;
    int rc = ovf_write(p, val, vlen, &head, &total, err);
    if (rc != MICA_OK) return rc;
    if (mica_buf_append_u32(cell, MICA_OVF_MAX) != MICA_OK) goto oom;
    if (mica_buf_append_u64(cell, head) != MICA_OK) goto oom;
    if (mica_buf_append_u32(cell, total) != MICA_OK) goto oom;
    if (mica_buf_append(cell, key, klen) != MICA_OK) goto oom;
    return MICA_OK;
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory building a cell");
}

static int build_internal_cell(const void *key, size_t klen, uint64_t child, mica_buf *cell,
                               mica_err *err) {
    if (mica_buf_append_u32(cell, (uint32_t)klen) != MICA_OK) goto oom;
    if (mica_buf_append_u64(cell, child) != MICA_OK) goto oom;
    if (mica_buf_append(cell, key, klen) != MICA_OK) goto oom;
    return MICA_OK;
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory building a cell");
}

/* =========================================================================
 * Descent
 * ========================================================================= */

typedef struct bt_path {
    mica_page *pages[MICA_MAX_TREE_DEPTH];
    uint32_t   childidx[MICA_MAX_TREE_DEPTH]; /* 0 = leftmost, k = cell k-1 */
    int        depth;
} bt_path;

static void path_release(mica_pager *p, bt_path *path) {
    for (int i = 0; i < path->depth; i++) {
        if (path->pages[i]) mica_pager_put(p, path->pages[i]);
        path->pages[i] = NULL;
    }
    path->depth = 0;
}

/* Descend to the leaf that would contain `key`.  With `for_write` the pages
 * are fetched into the working set so they can be modified. */
static int bt_descend(mica_pager *p, int working, int for_write, uint64_t root,
                      const void *key, size_t klen, bt_path *path, mica_err *err) {
    memset(path, 0, sizeof(*path));
    uint64_t pgno = root;
    for (;;) {
        if (path->depth >= MICA_MAX_TREE_DEPTH) {
            path_release(p, path);
            return mica_err_set(err, MICA_ERR_LIMIT,
                                "B+ tree is deeper than %d levels", MICA_MAX_TREE_DEPTH);
        }
        mica_page *pg = NULL;
        int rc = for_write ? mica_pager_get_write(p, pgno, &pg, err)
                           : mica_pager_get(p, pgno, working, &pg, err);
        if (rc != MICA_OK) {
            path_release(p, path);
            return rc;
        }
        path->pages[path->depth] = pg;
        uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
        if (type == MICA_PT_LEAF) {
            path->depth++;
            return MICA_OK;
        }
        if (type != MICA_PT_INTERNAL) {
            path_release(p, path);
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: unexpected page type %u in a tree",
                                (unsigned long long)pgno, type);
        }
        uint32_t pos = 0;
        int found = 0;
        rc = page_find(p, pg, key, klen, &pos, &found, err);
        if (rc != MICA_OK) {
            path_release(p, path);
            return rc;
        }
        uint64_t child;
        if (pos == 0) {
            child = page_leftmost(pg);
        } else {
            cell_info ci;
            rc = cell_read(p, pg, pos - 1, &ci, err);
            if (rc != MICA_OK) {
                path_release(p, path);
                return rc;
            }
            child = ci.child;
        }
        path->childidx[path->depth] = pos;
        path->depth++;
        if (child == 0) {
            path_release(p, path);
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "page %llu: null child pointer",
                                (unsigned long long)pgno);
        }
        pgno = child;
    }
}

/* =========================================================================
 * Lookup
 * ====================================================================== */

static int cell_value_read(mica_pager *p, int working, const cell_info *ci, mica_buf *out,
                           mica_err *err) {
    if (ci->val) {
        if (ci->vlen && mica_buf_append(out, ci->val, ci->vlen) != MICA_OK)
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        return MICA_OK;
    }
    return ovf_read(p, working, ci->ovf_head, ci->ovf_total, out, err);
}

int mica_bt_get(mica_btree *t, const void *key, size_t klen, mica_buf *out, int *found,
                mica_err *err) {
    if (!t || !key || !found) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *found = 0;
    if (t->root == 0) return MICA_OK;
    bt_path path;
    int rc = bt_descend(t->pager, t->working, 0, t->root, key, klen, &path, err);
    if (rc != MICA_OK) return rc;
    mica_page *leaf = path.pages[path.depth - 1];
    uint32_t pos = 0;
    int hit = 0;
    rc = page_find(t->pager, leaf, key, klen, &pos, &hit, err);
    if (rc == MICA_OK && hit) {
        cell_info ci;
        rc = cell_read(t->pager, leaf, pos, &ci, err);
        if (rc == MICA_OK) {
            if (out) rc = cell_value_read(t->pager, t->working, &ci, out, err);
            if (rc == MICA_OK) *found = 1;
        }
    }
    path_release(t->pager, &path);
    return rc;
}

/* =========================================================================
 * Insert
 * ====================================================================== */

typedef struct split_info {
    uint8_t *key;      /* separator key, malloc'd; NULL when no split happened */
    size_t   klen;
    uint64_t right;    /* page number of the new right sibling */
} split_info;

static int insert_rec(mica_pager *p, uint64_t pgno, const void *key, size_t klen,
                      const uint8_t *cell, size_t cell_len, int depth, split_info *si,
                      mica_err *err);

/* Split a leaf that cannot take `cell` at `pos`. */
static int leaf_split(mica_pager *p, mica_page *leaf, uint32_t pos, const uint8_t *cell,
                      size_t cell_len, split_info *si, mica_err *err) {
    uint32_t n = page_ncell(leaf);
    if (n == 0)
        return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE,
                            "a %zu byte cell does not fit an empty %u byte page",
                            cell_len, p->page_size);
    if (pos > n) pos = n;
    cell_ref *refs = (cell_ref *)mica_malloc((size_t)(n + 1) * sizeof(cell_ref));
    if (!refs) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory splitting a leaf");
    uint8_t *copy = (uint8_t *)mica_malloc(p->page_size);
    if (!copy) {
        mica_mfree(refs);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory splitting a leaf");
    }
    /* Copy the existing cells out: rewriting the page invalidates them. */
    size_t used = 0;
    size_t total_bytes = cell_len + 2;
    for (uint32_t i = 0; i <= n; i++) {
        if (i == pos) {
            refs[i].data = cell;
            refs[i].len = cell_len;
        } else {
            uint32_t slot = i < pos ? i : i - 1;
            uint16_t off = mica_rd16(leaf->data + MICA_PH_SIZE + (size_t)slot * 2u);
            cell_info ci;
            int rc = cell_read(p, leaf, slot, &ci, err);
            if (rc != MICA_OK) {
                mica_mfree(refs);
                mica_mfree(copy);
                return rc;
            }
            size_t len = cell_bytes(leaf, &ci);
            if (used + len > (size_t)p->page_size) {
                mica_mfree(refs);
                mica_mfree(copy);
                return mica_err_set(err, MICA_ERR_CORRUPT,
                                    "page %llu: overlapping cells",
                                    (unsigned long long)leaf->pgno);
            }
            memcpy(copy + used, leaf->data + off, len);
            refs[i].data = copy + used;
            refs[i].len = len;
            used += len;
            total_bytes += len + 2;
        }
    }

    /* Choose the split point: the smallest prefix holding at least half of
     * the bytes, always leaving at least one cell on each side.  Appending
     * after every existing cell keeps the left page full, which is what
     * makes sorted bulk loads dense. */
    size_t split_at;
    if (pos == n && n > 0) {
        split_at = n;
    } else {
        size_t acc = 0;
        split_at = 1;
        for (size_t i = 0; i < n; i++) {
            acc += refs[i].len + 2;
            split_at = i + 1;
            if (acc * 2 >= total_bytes) break;
        }
    }
    if (split_at < 1) split_at = 1;
    if (split_at > (size_t)n) split_at = n;

    mica_page *right = NULL;
    int rc = mica_pager_new_page(p, &right, err);
    if (rc != MICA_OK) {
        mica_mfree(refs);
        mica_mfree(copy);
        return rc;
    }

    /* The separator is the first key of the right page. */
    const uint8_t *c = refs[split_at].data;
    uint32_t sep_len = mica_rd32(c);
    const uint8_t *sep_key =
        c + (mica_rd32(c + 4) == MICA_OVF_MAX ? MICA_LEAF_OVF_HDR : MICA_LEAF_HDR);
    si->key = (uint8_t *)mica_malloc(sep_len ? sep_len : 1);
    if (!si->key) {
        mica_pager_put(p, right);
        mica_mfree(refs);
        mica_mfree(copy);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory splitting a leaf");
    }
    if (sep_len) memcpy(si->key, sep_key, sep_len);
    si->klen = sep_len;
    si->right = right->pgno;

    uint64_t old_next = mica_rd64(leaf->data + MICA_PH_NEXT);
    rc = page_rebuild(p, right, MICA_PT_LEAF, refs + split_at, (size_t)(n + 1) - split_at,
                      old_next, err);
    if (rc == MICA_OK) {
        mica_wr64(right->data + MICA_PH_PREV, leaf->pgno);
        rc = page_rebuild(p, leaf, MICA_PT_LEAF, refs, split_at, right->pgno, err);
    }
    if (rc == MICA_OK && old_next != 0) {
        mica_page *nn = NULL;
        rc = mica_pager_get_write(p, old_next, &nn, err);
        if (rc == MICA_OK) {
            mica_wr64(nn->data + MICA_PH_PREV, right->pgno);
            mica_pager_put(p, nn);
        }
    }
    mica_pager_put(p, right);
    mica_mfree(refs);
    mica_mfree(copy);
    if (rc != MICA_OK) {
        mica_mfree(si->key);
        si->key = NULL;
        si->right = 0;
    }
    return rc;
}

static int internal_split(mica_pager *p, mica_page *node, uint32_t pos,
                          const uint8_t *cell, size_t cell_len, split_info *si,
                          mica_err *err) {
    uint32_t n = page_ncell(node);
    if (n == 0)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu: cannot split an internal node without separators",
                            (unsigned long long)node->pgno);
    if (pos > n) pos = n;
    cell_ref *refs = (cell_ref *)mica_malloc((size_t)(n + 1) * sizeof(cell_ref));
    if (!refs) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory splitting a node");
    uint8_t *copy = (uint8_t *)mica_malloc(p->page_size);
    if (!copy) {
        mica_mfree(refs);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory splitting a node");
    }
    size_t used = 0;
    for (uint32_t i = 0; i <= n; i++) {
        if (i == pos) {
            refs[i].data = cell;
            refs[i].len = cell_len;
        } else {
            uint32_t slot = i < pos ? i : i - 1;
            uint16_t off = mica_rd16(node->data + MICA_PH_SIZE + (size_t)slot * 2u);
            cell_info ci;
            int rc = cell_read(p, node, slot, &ci, err);
            if (rc != MICA_OK) {
                mica_mfree(refs);
                mica_mfree(copy);
                return rc;
            }
            size_t len = cell_bytes(node, &ci);
            if (used + len > (size_t)p->page_size) {
                mica_mfree(refs);
                mica_mfree(copy);
                return mica_err_set(err, MICA_ERR_CORRUPT,
                                    "page %llu: overlapping cells",
                                    (unsigned long long)node->pgno);
            }
            memcpy(copy + used, node->data + off, len);
            refs[i].data = copy + used;
            refs[i].len = len;
            used += len;
        }
    }

    /* refs[mid] moves up and becomes the separator of the new right page. */
    size_t mid = (size_t)(n + 1) / 2;
    if (mid > n) mid = n;
    uint32_t sep_len = mica_rd32(refs[mid].data);
    const uint8_t *sep_key = refs[mid].data + MICA_INT_CELL_HDR;
    uint64_t right_leftmost = mica_rd64(refs[mid].data + 4);

    si->key = (uint8_t *)mica_malloc(sep_len ? sep_len : 1);
    if (!si->key) {
        mica_mfree(refs);
        mica_mfree(copy);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory splitting a node");
    }
    if (sep_len) memcpy(si->key, sep_key, sep_len);
    si->klen = sep_len;

    mica_page *right = NULL;
    int rc = mica_pager_new_page(p, &right, err);
    if (rc != MICA_OK) {
        mica_mfree(si->key);
        si->key = NULL;
        mica_mfree(refs);
        mica_mfree(copy);
        return rc;
    }
    si->right = right->pgno;
    uint64_t leftmost = page_leftmost(node);
    rc = page_rebuild(p, right, MICA_PT_INTERNAL, refs + mid + 1, (size_t)(n + 1) - mid - 1,
                      right_leftmost, err);
    if (rc == MICA_OK)
        rc = page_rebuild(p, node, MICA_PT_INTERNAL, refs, mid, leftmost, err);
    mica_pager_put(p, right);
    mica_mfree(refs);
    mica_mfree(copy);
    if (rc != MICA_OK) {
        mica_mfree(si->key);
        si->key = NULL;
        si->right = 0;
    }
    return rc;
}

/* Recursive insert.  The path stays pinned so a split can propagate up
 * without re-descending; depth is bounded by MICA_MAX_TREE_DEPTH. */
static int insert_rec(mica_pager *p, uint64_t pgno, const void *key, size_t klen,
                      const uint8_t *cell, size_t cell_len, int depth, split_info *si,
                      mica_err *err) {
    if (depth > MICA_MAX_TREE_DEPTH)
        return mica_err_set(err, MICA_ERR_LIMIT, "B+ tree is deeper than %d levels",
                            MICA_MAX_TREE_DEPTH);
    mica_page *pg = NULL;
    int rc = mica_pager_get_write(p, pgno, &pg, err);
    if (rc != MICA_OK) return rc;
    uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);

    if (type == MICA_PT_LEAF) {
        uint32_t pos = 0;
        int found = 0;
        rc = page_find(p, pg, key, klen, &pos, &found, err);
        if (rc == MICA_OK && found) {
            /* Replace: drop the old cell and its overflow chain first. */
            cell_info ci;
            rc = cell_read(p, pg, pos, &ci, err);
            if (rc == MICA_OK && !ci.val && ci.ovf_head) rc = ovf_free(p, ci.ovf_head, err);
            if (rc == MICA_OK) {
                rc = page_remove_cell(p, pg, pos, err);
                if (rc == MICA_OK) rc = page_find(p, pg, key, klen, &pos, &found, err);
            }
        }
        if (rc == MICA_OK) rc = page_insert_cell(p, pg, pos, cell, cell_len, err);
        if (rc == MICA_ERR_BUSY) {
            si->key = NULL;
            rc = leaf_split(p, pg, pos, cell, cell_len, si, err);
            if (rc == MICA_OK && si->key == NULL)
                rc = mica_err_set(err, MICA_ERR_INTERNAL, "split produced no separator");
        }
        mica_pager_put(p, pg);
        return rc;
    }

    if (type != MICA_PT_INTERNAL) {
        mica_pager_put(p, pg);
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu: unexpected page type %u in a tree",
                            (unsigned long long)pgno, type);
    }

    uint32_t pos = 0;
    int found = 0;
    rc = page_find(p, pg, key, klen, &pos, &found, err);
    if (rc != MICA_OK) {
        mica_pager_put(p, pg);
        return rc;
    }
    uint64_t child;
    if (pos == 0) {
        child = page_leftmost(pg);
    } else {
        cell_info ci;
        rc = cell_read(p, pg, pos - 1, &ci, err);
        if (rc != MICA_OK) {
            mica_pager_put(p, pg);
            return rc;
        }
        child = ci.child;
    }
    if (child == 0) {
        mica_pager_put(p, pg);
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: null child pointer",
                            (unsigned long long)pgno);
    }

    split_info child_si = {NULL, 0, 0};
    rc = insert_rec(p, child, key, klen, cell, cell_len, depth + 1, &child_si, err);
    if (rc != MICA_OK) {
        mica_mfree(child_si.key);
        mica_pager_put(p, pg);
        return rc;
    }
    if (child_si.key == NULL) {
        mica_pager_put(p, pg);
        return MICA_OK;
    }

    /* The child split: insert its separator here, possibly splitting too. */
    uint32_t ipos = 0;
    int ifound = 0;
    rc = page_find(p, pg, child_si.key, child_si.klen, &ipos, &ifound, err);
    if (rc != MICA_OK) {
        mica_mfree(child_si.key);
        mica_pager_put(p, pg);
        return rc;
    }
    mica_buf icell;
    mica_buf_init(&icell);
    rc = build_internal_cell(child_si.key, child_si.klen, child_si.right, &icell, err);
    mica_mfree(child_si.key);
    if (rc != MICA_OK) {
        mica_buf_free(&icell);
        mica_pager_put(p, pg);
        return rc;
    }
    rc = page_insert_cell(p, pg, ipos, icell.data, icell.len, err);
    if (rc == MICA_ERR_BUSY) {
        si->key = NULL;
        rc = internal_split(p, pg, ipos, icell.data, icell.len, si, err);
        if (rc == MICA_OK && si->key == NULL)
            rc = mica_err_set(err, MICA_ERR_INTERNAL, "split produced no separator");
    }
    mica_buf_free(&icell);
    mica_pager_put(p, pg);
    return rc;
}

int mica_bt_put(mica_btree *t, const void *key, size_t klen, const void *val, size_t vlen,
                mica_err *err) {
    if (!t || (!key && klen) || (!val && vlen))
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (klen > MICA_MAX_KEY_FOR_PAGE(t->pager->page_size))
        return mica_err_set(err, MICA_ERR_KEY_TOO_LARGE,
                            "key of %zu bytes exceeds the %zu byte limit for a %u byte page",
                            klen, MICA_MAX_KEY_FOR_PAGE(t->pager->page_size),
                            t->pager->page_size);
    if (vlen > MICA_MAX_VALUE)
        return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE,
                            "value of %zu bytes is too large", vlen);

    mica_buf cell;
    mica_buf_init(&cell);
    int rc = build_leaf_cell(t->pager, key, klen, val, vlen, &cell, err);
    if (rc != MICA_OK) {
        mica_buf_free(&cell);
        return rc;
    }

    if (t->root == 0) {
        mica_page *root = NULL;
        rc = mica_pager_new_page(t->pager, &root, err);
        if (rc != MICA_OK) {
            mica_buf_free(&cell);
            return rc;
        }
        page_init_blank(root, MICA_PT_LEAF, t->pager->page_size);
        rc = page_insert_cell(t->pager, root, 0, cell.data, cell.len, err);
        if (rc == MICA_OK) t->root = root->pgno;
        mica_pager_put(t->pager, root);
        mica_buf_free(&cell);
        return rc;
    }

    split_info si = {NULL, 0, 0};
    rc = insert_rec(t->pager, t->root, key, klen, cell.data, cell.len, 0, &si, err);
    mica_buf_free(&cell);
    if (rc != MICA_OK) {
        mica_mfree(si.key);
        return rc;
    }
    if (si.key == NULL) return MICA_OK;

    /* The root split: grow the tree by one level. */
    mica_page *nroot = NULL;
    rc = mica_pager_new_page(t->pager, &nroot, err);
    if (rc == MICA_OK) {
        page_init_blank(nroot, MICA_PT_INTERNAL, t->pager->page_size);
        mica_wr64(nroot->data + MICA_PH_NEXT, t->root);
        mica_buf ncell;
        mica_buf_init(&ncell);
        rc = build_internal_cell(si.key, si.klen, si.right, &ncell, err);
        if (rc == MICA_OK)
            rc = page_insert_cell(t->pager, nroot, 0, ncell.data, ncell.len, err);
        mica_buf_free(&ncell);
        if (rc == MICA_OK) t->root = nroot->pgno;
        mica_pager_put(t->pager, nroot);
    }
    mica_mfree(si.key);
    return rc;
}


/* Is the subtree rooted at `node` completely empty?  Walks the leftmost
 * spine; every page on it must have no cells. */
static int subtree_is_empty(mica_pager *p, mica_page *node, int *empty, mica_err *err) {
    mica_page *cur = node;
    int owned = 0;
    *empty = 0;
    for (int d = 0; d < MICA_MAX_TREE_DEPTH; d++) {
        if (page_ncell(cur) != 0) break;
        uint16_t type = mica_rd16(cur->data + MICA_PH_TYPE);
        if (type == MICA_PT_LEAF) {
            *empty = 1;
            break;
        }
        if (type != MICA_PT_INTERNAL) break; /* corrupt: leave the tree alone */
        uint64_t child = page_leftmost(cur);
        if (child == 0) {
            *empty = 1;
            break;
        }
        mica_page *next = NULL;
        int rc = mica_pager_get(p, child, MICA_VIEW_WORKING, &next, err);
        if (rc != MICA_OK) break;
        if (owned) mica_pager_put(p, cur);
        cur = next;
        owned = 1;
    }
    if (owned) mica_pager_put(p, cur);
    return MICA_OK;
}

static int leaf_unlink(mica_pager *p, mica_page *leaf, mica_err *err) {
    uint64_t prev = mica_rd64(leaf->data + MICA_PH_PREV);
    uint64_t next = mica_rd64(leaf->data + MICA_PH_NEXT);
    if (prev != 0) {
        mica_page *pp = NULL;
        int rc = mica_pager_get_write(p, prev, &pp, err);
        if (rc != MICA_OK) return rc;
        mica_wr64(pp->data + MICA_PH_NEXT, next);
        mica_pager_put(p, pp);
    }
    if (next != 0) {
        mica_page *np = NULL;
        int rc = mica_pager_get_write(p, next, &np, err);
        if (rc != MICA_OK) return rc;
        mica_wr64(np->data + MICA_PH_PREV, prev);
        mica_pager_put(p, np);
    }
    return MICA_OK;
}

/* Free a subtree known to be empty: a leftmost chain of cell-less pages.
 * `node` is pinned by the caller and is unpinned here. */
static int free_empty_subtree(mica_pager *p, mica_page *node, mica_err *err) {
    /* On a leaf the header's `next` field is the right sibling, not a
     * child: an empty leaf is simply unlinked and freed. */
    if (mica_rd16(node->data + MICA_PH_TYPE) == MICA_PT_LEAF) {
        int lrc = leaf_unlink(p, node, err);
        if (lrc != MICA_OK) return lrc;
        return mica_pager_free_page(p, node, err);
    }
    mica_page *chain[MICA_MAX_TREE_DEPTH];
    int n = 0;
    chain[n++] = node;
    uint64_t next = page_leftmost(node);
    int rc = MICA_OK;
    while (next != 0 && n < MICA_MAX_TREE_DEPTH) {
        mica_page *pg = NULL;
        rc = mica_pager_get_write(p, next, &pg, err);
        if (rc != MICA_OK) break;
        chain[n++] = pg;
        if (mica_rd16(pg->data + MICA_PH_TYPE) == MICA_PT_LEAF) break;
        next = page_leftmost(pg);
    }
    if (rc != MICA_OK) {
        for (int i = n - 1; i >= 1; i--) mica_pager_put(p, chain[i]);
        return rc; /* the caller still owns `node` */
    }
    for (int i = n - 1; i >= 0; i--) {
        mica_page *pg = chain[i];
        if (mica_rd16(pg->data + MICA_PH_TYPE) == MICA_PT_LEAF) {
            rc = leaf_unlink(p, pg, err);
            if (rc != MICA_OK) {
                for (int j = i - 1; j >= 1; j--) mica_pager_put(p, chain[j]);
                return rc;
            }
        }
        rc = mica_pager_free_page(p, pg, err);
        if (rc != MICA_OK) {
            for (int j = i - 1; j >= 1; j--) mica_pager_put(p, chain[j]);
            return rc;
        }
    }
    return MICA_OK;
}

/* =========================================================================
 * Delete
 * ========================================================================= */

int mica_bt_del(mica_btree *t, const void *key, size_t klen, int *deleted, mica_err *err) {
    if (!t || (!key && klen) || !deleted)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *deleted = 0;
    if (t->root == 0) return MICA_OK;

    bt_path path;
    int rc = bt_descend(t->pager, t->working, 1, t->root, key, klen, &path, err);
    if (rc != MICA_OK) return rc;

    mica_page *leaf = path.pages[path.depth - 1];
    uint32_t pos = 0;
    int found = 0;
    rc = page_find(t->pager, leaf, key, klen, &pos, &found, err);
    if (rc != MICA_OK || !found) {
        path_release(t->pager, &path);
        return rc;
    }
    cell_info ci;
    rc = cell_read(t->pager, leaf, pos, &ci, err);
    if (rc == MICA_OK && !ci.val && ci.ovf_head) rc = ovf_free(t->pager, ci.ovf_head, err);
    if (rc != MICA_OK) {
        path_release(t->pager, &path);
        return rc;
    }
    rc = page_remove_cell(t->pager, leaf, pos, err);
    if (rc != MICA_OK) {
        path_release(t->pager, &path);
        return rc;
    }
    *deleted = 1;

    /* Unlink and free subtrees that became completely empty.  A node is
     * only removed when its whole subtree holds no keys: an internal page
     * with no separators but a non-empty leftmost child stays in place. */
    int level = path.depth - 1;
    while (level > 0) {
        mica_page *node = path.pages[level];
        if (page_ncell(node) != 0) break;
        int empty = 0;
        rc = subtree_is_empty(t->pager, node, &empty, err);
        if (rc != MICA_OK || !empty) break;

        mica_page *parent = path.pages[level - 1];
        /* childidx[d] records which child was chosen *at* page d, so the
         * slot this node occupies inside its parent is childidx[level-1]. */
        uint32_t idx = path.childidx[level - 1];
        if (idx == 0) {
            if (page_ncell(parent) > 0) {
                cell_info pci;
                rc = cell_read(t->pager, parent, 0, &pci, err);
                if (rc != MICA_OK) break;
                mica_wr64(parent->data + MICA_PH_NEXT, pci.child);
                rc = page_remove_cell(t->pager, parent, 0, err);
                if (rc != MICA_OK) break;
            } else {
                /* The parent had no other child: it is now childless. */
                mica_wr64(parent->data + MICA_PH_NEXT, 0);
            }
        } else {
            rc = page_remove_cell(t->pager, parent, idx - 1, err);
            if (rc != MICA_OK) break;
        }
        rc = free_empty_subtree(t->pager, node, err); /* unpins `node` on success */
        if (rc != MICA_OK) break;
        path.pages[level] = NULL;
        level--;
    }

    /* Collapse a root that lost all of its separators. */
    while (rc == MICA_OK && path.pages[0]) {
        mica_page *root = path.pages[0];
        if (mica_rd16(root->data + MICA_PH_TYPE) != MICA_PT_INTERNAL) break;
        if (page_ncell(root) != 0) break;
        uint64_t child = page_leftmost(root);
        uint64_t root_pgno = root->pgno;
        rc = mica_pager_free_page(t->pager, root, err);
        path.pages[0] = NULL;
        if (rc != MICA_OK) break;
        if (child == 0) {
            t->root = 0; /* the tree is empty */
            break;
        }
        t->root = child;
        mica_page *nr = NULL;
        rc = mica_pager_get_write(t->pager, child, &nr, err);
        if (rc != MICA_OK) break;
        path.pages[0] = nr;
        (void)root_pgno;
    }
    path_release(t->pager, &path);
    return rc;
}

/* =========================================================================
 * Cursor
 * ========================================================================= */

int mica_bt_cursor_open(mica_btree *t, mica_bt_cursor *c, mica_err *err) {
    if (!t || !c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    memset(c, 0, sizeof(*c));
    c->pager = t->pager;
    c->working = t->working;
    c->root = t->root;
    return MICA_OK;
}

void mica_bt_cursor_close(mica_bt_cursor *c) {
    if (!c) return;
    if (c->leaf) {
        mica_pager_put(c->pager, c->leaf);
        c->leaf = NULL;
    }
    c->valid = 0;
    c->started = 0;
}

/* Move to a sibling leaf. */
static int cursor_goto(mica_bt_cursor *c, uint64_t pgno, int forward, mica_err *err) {
    if (pgno == 0) {
        mica_bt_cursor_close(c);
        return MICA_DONE;
    }
    mica_page *leaf = NULL;
    int rc = mica_pager_get(c->pager, pgno, c->working, &leaf, err);
    if (rc != MICA_OK) return rc;
    if (mica_rd16(leaf->data + MICA_PH_TYPE) != MICA_PT_LEAF) {
        mica_pager_put(c->pager, leaf);
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu: leaf chain points at a non-leaf page",
                            (unsigned long long)pgno);
    }
    if (c->leaf) mica_pager_put(c->pager, c->leaf);
    c->leaf = leaf;
    uint32_t n = page_ncell(leaf);
    if (n == 0) {
        /* Empty leaves are removed by delete, but stay defensive. */
        uint64_t next = forward ? mica_rd64(leaf->data + MICA_PH_NEXT)
                                : mica_rd64(leaf->data + MICA_PH_PREV);
        return cursor_goto(c, next, forward, err);
    }
    c->slot = forward ? 0 : n - 1;
    c->valid = 1;
    c->started = 1;
    return MICA_OK;
}

static int cursor_seek(mica_bt_cursor *c, const void *key, size_t klen, int forward,
                       int inclusive, mica_err *err) {
    mica_bt_cursor_close(c);
    c->root = c->root; /* unchanged */
    if (c->root == 0) return MICA_DONE;
    bt_path path;
    int rc = bt_descend(c->pager, c->working, 0, c->root, key, klen, &path, err);
    if (rc != MICA_OK) return rc;
    mica_page *leaf = path.pages[path.depth - 1];
    uint32_t pos = 0;
    int found = 0;
    rc = page_find(c->pager, leaf, key, klen, &pos, &found, err);
    if (rc != MICA_OK) {
        path_release(c->pager, &path);
        return rc;
    }
    uint32_t n = page_ncell(leaf);
    uint64_t leaf_pgno = leaf->pgno;
    uint64_t next_pgno = mica_rd64(leaf->data + MICA_PH_NEXT);
    uint64_t prev_pgno = mica_rd64(leaf->data + MICA_PH_PREV);
    /* Take our own pin on the leaf and release the descent path. */
    c->leaf = leaf;
    path.pages[path.depth - 1] = NULL;
    path_release(c->pager, &path);

    if (forward) {
        /* first cell with key >= target (inclusive) or > target */
        uint32_t slot = pos;
        if (!inclusive && slot < n) {
            cell_info ci;
            rc = cell_read(c->pager, c->leaf, slot, &ci, err);
            if (rc != MICA_OK) return rc;
            if (ci.klen == klen && memcmp(ci.key, key, klen) == 0) slot++;
        }
        if (slot >= n) return cursor_goto(c, next_pgno, 1, err);
        c->slot = slot;
        c->valid = 1;
        c->started = 1;
        return MICA_OK;
    }
    /* backward: last cell with key <= target (inclusive) or < target */
    uint32_t slot = pos; /* first cell with key >= target */
    if (slot < n) {
        cell_info ci;
        rc = cell_read(c->pager, c->leaf, slot, &ci, err);
        if (rc != MICA_OK) return rc;
        if (ci.klen == klen && memcmp(ci.key, key, klen) == 0) {
            if (inclusive) {
                c->slot = slot;
                c->valid = 1;
                c->started = 1;
                return MICA_OK;
            }
            if (slot == 0) return cursor_goto(c, prev_pgno, 0, err);
            c->slot = slot - 1;
            c->valid = 1;
            c->started = 1;
            return MICA_OK;
        }
    }
    if (slot == 0) return cursor_goto(c, prev_pgno, 0, err);
    c->slot = slot - 1;
    c->valid = 1;
    c->started = 1;
    (void)leaf_pgno;
    return MICA_OK;
}

int mica_bt_cursor_seek_ge(mica_bt_cursor *c, const void *key, size_t klen,
                           mica_err *err) {
    if (!c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    return cursor_seek(c, key, klen, 1, 1, err);
}

int mica_bt_cursor_seek_le(mica_bt_cursor *c, const void *key, size_t klen,
                           mica_err *err) {
    if (!c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    return cursor_seek(c, key, klen, 0, 1, err);
}

int mica_bt_cursor_first(mica_bt_cursor *c, mica_err *err) {
    if (!c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    mica_bt_cursor_close(c);
    if (c->root == 0) return MICA_DONE;
    /* Walk down the leftmost spine. */
    uint64_t pgno = c->root;
    for (int d = 0; d < MICA_MAX_TREE_DEPTH; d++) {
        mica_page *pg = NULL;
        int rc = mica_pager_get(c->pager, pgno, c->working, &pg, err);
        if (rc != MICA_OK) return rc;
        uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
        if (type == MICA_PT_LEAF) {
            uint64_t next = mica_rd64(pg->data + MICA_PH_NEXT);
            c->leaf = pg;
            if (page_ncell(pg) == 0) return cursor_goto(c, next, 1, err);
            c->slot = 0;
            c->valid = 1;
            c->started = 1;
            return MICA_OK;
        }
        if (type != MICA_PT_INTERNAL) {
            mica_pager_put(c->pager, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: bad page type in tree",
                                (unsigned long long)pgno);
        }
        uint64_t child = page_leftmost(pg);
        mica_pager_put(c->pager, pg);
        if (child == 0)
            return mica_err_set(err, MICA_ERR_CORRUPT, "null leftmost child");
        pgno = child;
    }
    return mica_err_set(err, MICA_ERR_LIMIT, "tree is too deep");
}

int mica_bt_cursor_last(mica_bt_cursor *c, mica_err *err) {
    if (!c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    mica_bt_cursor_close(c);
    if (c->root == 0) return MICA_DONE;
    uint64_t pgno = c->root;
    for (int d = 0; d < MICA_MAX_TREE_DEPTH; d++) {
        mica_page *pg = NULL;
        int rc = mica_pager_get(c->pager, pgno, c->working, &pg, err);
        if (rc != MICA_OK) return rc;
        uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
        if (type == MICA_PT_LEAF) {
            uint64_t prev = mica_rd64(pg->data + MICA_PH_PREV);
            c->leaf = pg;
            uint32_t n = page_ncell(pg);
            if (n == 0) return cursor_goto(c, prev, 0, err);
            c->slot = n - 1;
            c->valid = 1;
            c->started = 1;
            return MICA_OK;
        }
        if (type != MICA_PT_INTERNAL) {
            mica_pager_put(c->pager, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: bad page type in tree",
                                (unsigned long long)pgno);
        }
        uint32_t n = page_ncell(pg);
        if (n == 0) {
            uint64_t child = page_leftmost(pg);
            mica_pager_put(c->pager, pg);
            if (child == 0)
                return mica_err_set(err, MICA_ERR_CORRUPT, "null leftmost child");
            pgno = child;
            continue;
        }
        cell_info ci;
        rc = cell_read(c->pager, pg, n - 1, &ci, err);
        if (rc != MICA_OK) {
            mica_pager_put(c->pager, pg);
            return rc;
        }
        uint64_t child = ci.child;
        mica_pager_put(c->pager, pg);
        if (child == 0) return mica_err_set(err, MICA_ERR_CORRUPT, "null child pointer");
        pgno = child;
    }
    return mica_err_set(err, MICA_ERR_LIMIT, "tree is too deep");
}

int mica_bt_cursor_next(mica_bt_cursor *c, mica_err *err) {
    if (!c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (!c->leaf) return MICA_DONE;
    c->slot++;
    if (c->slot < page_ncell(c->leaf)) return MICA_OK;
    uint64_t next = mica_rd64(c->leaf->data + MICA_PH_NEXT);
    return cursor_goto(c, next, 1, err);
}

int mica_bt_cursor_prev(mica_bt_cursor *c, mica_err *err) {
    if (!c) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (!c->leaf) return MICA_DONE;
    if (c->slot > 0) {
        c->slot--;
        return MICA_OK;
    }
    uint64_t prev = mica_rd64(c->leaf->data + MICA_PH_PREV);
    return cursor_goto(c, prev, 0, err);
}

int mica_bt_cursor_key(mica_bt_cursor *c, const void **key, size_t *klen, mica_err *err) {
    if (!c || !key || !klen) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (!c->leaf || !c->valid) return MICA_DONE;
    cell_info ci;
    int rc = cell_read(c->pager, c->leaf, c->slot, &ci, err);
    if (rc != MICA_OK) return rc;
    *key = ci.key;
    *klen = ci.klen;
    return MICA_OK;
}

int mica_bt_cursor_value(mica_bt_cursor *c, mica_buf *out, mica_err *err) {
    if (!c || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (!c->leaf || !c->valid)
        return MICA_DONE;
    cell_info ci;
    int rc = cell_read(c->pager, c->leaf, c->slot, &ci, err);
    if (rc != MICA_OK) return rc;
    return cell_value_read(c->pager, c->working, &ci, out, err);
}

/* =========================================================================
 * Verification
 * ====================================================================== */

typedef struct verify_ctx {
    mica_pager     *pager;
    int             working;
    mica_bt_visit_fn visit;
    void           *ctx;
    uint64_t        records;
    int             leaf_depth;
    int             has_prev_leaf;
    uint64_t        prev_leaf_pgno;
    uint64_t        prev_leaf_next;
    int             has_last_key;
    mica_buf        last_key;
    uint64_t        errors;
} verify_ctx;

static int verify_node(verify_ctx *v, uint64_t pgno, int depth, mica_err *err) {
    if (depth > MICA_MAX_TREE_DEPTH)
        return mica_err_set(err, MICA_ERR_LIMIT, "tree is deeper than %d levels",
                            MICA_MAX_TREE_DEPTH);
    mica_page *pg = NULL;
    int rc = mica_pager_get(v->pager, pgno, v->working, &pg, err);
    if (rc != MICA_OK) return rc;
    uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
    uint32_t n = page_ncell(pg);

    if (type == MICA_PT_LEAF) {
        if (v->leaf_depth < 0)
            v->leaf_depth = depth;
        else if (v->leaf_depth != depth) {
            mica_pager_put(v->pager, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "leaf page %llu sits at depth %d, expected %d",
                                (unsigned long long)pgno, depth, v->leaf_depth);
        }
        if (v->has_prev_leaf) {
            if (v->prev_leaf_next != pgno || mica_rd64(pg->data + MICA_PH_PREV) != v->prev_leaf_pgno) {
                mica_pager_put(v->pager, pg);
                return mica_err_set(err, MICA_ERR_CORRUPT,
                                    "leaf chain is broken at page %llu",
                                    (unsigned long long)pgno);
            }
        } else if (mica_rd64(pg->data + MICA_PH_PREV) != 0) {
            mica_pager_put(v->pager, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT,
                                "first leaf %llu has a previous sibling",
                                (unsigned long long)pgno);
        }
        v->has_prev_leaf = 1;
        v->prev_leaf_pgno = pgno;
        v->prev_leaf_next = mica_rd64(pg->data + MICA_PH_NEXT);

        for (uint32_t i = 0; i < n; i++) {
            cell_info ci;
            rc = cell_read(v->pager, pg, i, &ci, err);
            if (rc != MICA_OK) {
                mica_pager_put(v->pager, pg);
                return rc;
            }
            if (v->has_last_key &&
                mica_keycmp(v->last_key.data, v->last_key.len, ci.key, ci.klen) >= 0) {
                mica_pager_put(v->pager, pg);
                return mica_err_set(err, MICA_ERR_CORRUPT,
                                    "keys are out of order at page %llu cell %u",
                                    (unsigned long long)pgno, i);
            }
            mica_buf_reset(&v->last_key);
            if (mica_buf_append(&v->last_key, ci.key, ci.klen) != MICA_OK) {
                mica_pager_put(v->pager, pg);
                return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            }
            v->has_last_key = 1;

            mica_buf val;
            mica_buf_init(&val);
            rc = cell_value_read(v->pager, v->working, &ci, &val, err);
            if (rc == MICA_OK) {
                v->records++;
                if (v->visit) rc = v->visit(ci.key, ci.klen, val.data, val.len, v->ctx, err);
            }
            mica_buf_free(&val);
            if (rc != MICA_OK) {
                mica_pager_put(v->pager, pg);
                return rc;
            }
        }
        mica_pager_put(v->pager, pg);
        return MICA_OK;
    }

    if (type != MICA_PT_INTERNAL) {
        mica_pager_put(v->pager, pg);
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "page %llu: unexpected type %u inside a tree",
                            (unsigned long long)pgno, type);
    }

    /* Internal page: verify separator ordering, then recurse. */
    uint64_t leftmost = page_leftmost(pg);
    if (leftmost == 0) {
        mica_pager_put(v->pager, pg);
        return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: null leftmost child",
                            (unsigned long long)pgno);
    }
    /* Validate every separator and child pointer before descending. */
    for (uint32_t i = 0; i < n; i++) {
        cell_info ci;
        rc = cell_read(v->pager, pg, i, &ci, err);
        if (rc != MICA_OK) {
            mica_pager_put(v->pager, pg);
            return rc;
        }
        if (i > 0) {
            uint16_t off = mica_rd16(pg->data + MICA_PH_SIZE + (size_t)(i - 1) * 2u);
            uint32_t pklen = mica_rd32(pg->data + off);
            const uint8_t *pkey = pg->data + off + MICA_INT_CELL_HDR;
            if (mica_keycmp(pkey, pklen, ci.key, ci.klen) >= 0) {
                mica_pager_put(v->pager, pg);
                return mica_err_set(err, MICA_ERR_CORRUPT,
                                    "separators out of order at page %llu cell %u",
                                    (unsigned long long)pgno, i);
            }
        }
        if (ci.child == 0) {
            mica_pager_put(v->pager, pg);
            return mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: null child pointer",
                                (unsigned long long)pgno);
        }
    }

    /* Descend in key order, holding this page pinned so its cells stay
     * readable.  The number of children is unbounded, so they are visited
     * one at a time rather than collected. */
    rc = verify_node(v, leftmost, depth + 1, err);
    for (uint32_t i = 0; rc == MICA_OK && i < n; i++) {
        cell_info ci;
        rc = cell_read(v->pager, pg, i, &ci, err);
        if (rc != MICA_OK) break;
        rc = verify_node(v, ci.child, depth + 1, err);
    }
    mica_pager_put(v->pager, pg);
    return rc;
}

int mica_bt_verify(mica_btree *t, mica_bt_visit_fn visit, void *ctx, uint64_t *records,
                   mica_err *err) {
    if (!t) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (records) *records = 0;
    if (t->root == 0) return MICA_OK;
    verify_ctx v;
    memset(&v, 0, sizeof(v));
    v.pager = t->pager;
    v.working = t->working;
    v.visit = visit;
    v.ctx = ctx;
    v.leaf_depth = -1;
    mica_buf_init(&v.last_key);
    int rc = verify_node(&v, t->root, 0, err);
    if (rc == MICA_OK && v.has_prev_leaf && v.prev_leaf_next != 0)
        rc = mica_err_set(err, MICA_ERR_CORRUPT,
                          "the last leaf still points at page %llu",
                          (unsigned long long)v.prev_leaf_next);
    mica_buf_free(&v.last_key);
    if (records) *records = v.records;
    return rc;
}

/* =========================================================================
 * Releasing a whole tree
 * ====================================================================== */

typedef struct pgno_list {
    uint64_t *items;
    size_t    n;
    size_t    cap;
    int       oom;
} pgno_list;

static void pgno_list_add(pgno_list *l, uint64_t pgno) {
    if (l->oom || pgno == 0) return;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 32;
        uint64_t *n = (uint64_t *)mica_realloc(l->items, cap * sizeof(uint64_t));
        if (!n) {
            l->oom = 1;
            return;
        }
        l->items = n;
        l->cap = cap;
    }
    l->items[l->n++] = pgno;
}

/* Collect every page reachable from `pgno`: tree pages plus the overflow
 * chains hanging off leaf cells. */
static int collect_tree_pages(mica_pager *p, int working, uint64_t pgno, pgno_list *list,
                              int depth, mica_err *err) {
    if (pgno == 0) return MICA_OK;
    if (depth > MICA_MAX_TREE_DEPTH)
        return mica_err_set(err, MICA_ERR_LIMIT, "tree is deeper than %d levels",
                            MICA_MAX_TREE_DEPTH);
    mica_page *pg = NULL;
    int rc = mica_pager_get(p, pgno, working, &pg, err);
    if (rc != MICA_OK) return rc;
    pgno_list_add(list, pgno);
    uint16_t type = mica_rd16(pg->data + MICA_PH_TYPE);
    uint32_t n = page_ncell(pg);
    if (type == MICA_PT_INTERNAL) {
        uint64_t leftmost = page_leftmost(pg);
        rc = collect_tree_pages(p, working, leftmost, list, depth + 1, err);
        for (uint32_t i = 0; rc == MICA_OK && i < n; i++) {
            cell_info ci;
            rc = cell_read(p, pg, i, &ci, err);
            if (rc != MICA_OK) break;
            rc = collect_tree_pages(p, working, ci.child, list, depth + 1, err);
        }
    } else if (type == MICA_PT_LEAF) {
        for (uint32_t i = 0; rc == MICA_OK && i < n; i++) {
            cell_info ci;
            rc = cell_read(p, pg, i, &ci, err);
            if (rc != MICA_OK) break;
            if (!ci.val && ci.ovf_head) {
                uint64_t cur = ci.ovf_head;
                while (cur != 0 && rc == MICA_OK) {
                    pgno_list_add(list, cur);
                    mica_page *op = NULL;
                    rc = mica_pager_get(p, cur, working, &op, err);
                    if (rc != MICA_OK) break;
                    uint64_t next = mica_rd64(op->data + MICA_PH_NEXT);
                    mica_pager_put(p, op);
                    cur = next;
                }
            }
        }
    } else {
        rc = mica_err_set(err, MICA_ERR_CORRUPT, "page %llu: not a tree page",
                          (unsigned long long)pgno);
    }
    mica_pager_put(p, pg);
    return rc;
}

int mica_bt_free_tree(mica_btree *t, mica_err *err) {
    if (!t) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (t->root == 0) return MICA_OK;
    pgno_list list = {NULL, 0, 0, 0};
    int rc = collect_tree_pages(t->pager, t->working, t->root, &list, 0, err);
    if (rc == MICA_OK && list.oom) rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    for (size_t i = 0; rc == MICA_OK && i < list.n; i++) {
        mica_page *pg = NULL;
        rc = mica_pager_get_write(t->pager, list.items[i], &pg, err);
        if (rc != MICA_OK) break;
        rc = mica_pager_free_page(t->pager, pg, err);
    }
    mica_mfree(list.items);
    if (rc == MICA_OK) t->root = 0;
    return rc;
}
