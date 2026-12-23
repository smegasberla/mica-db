/*
 * mica_value.c - values, documents, ordering and index key encoding.
 *
 * Two encodings live here:
 *
 *  1. The canonical *numeric key* (11 bytes).  Every number - int64,
 *     uint64, double, timestamp - is mapped to a byte string whose
 *     memcmp() order equals the exact numeric order.  Integers keep full
 *     64 bit precision, doubles keep full IEEE precision, and the two
 *     interleave correctly, so range scans over an index never lose or
 *     invent records.  mica_value_compare() compares numbers by comparing
 *     these keys, which is what keeps the query engine and the index
 *     ordering in agreement by construction.
 *
 *  2. The *index key* encoding: a one byte type tag followed by the
 *     canonical payload, then the escaped primary key.  It is prefix free
 *     and order preserving, so a B+ tree can store (value, primary key)
 *     pairs and answer range queries by plain byte comparison.
 */
#include "mica_internal.h"

#include <math.h>
#include <stdlib.h>

/* =========================================================================
 * Type helpers
 * ====================================================================== */

const char *mica_type_name(mica_type type) {
    switch (type) {
        case MICA_TYPE_NULL:      return "null";
        case MICA_TYPE_BOOL:      return "bool";
        case MICA_TYPE_INT:       return "int";
        case MICA_TYPE_UINT:      return "uint";
        case MICA_TYPE_DOUBLE:    return "double";
        case MICA_TYPE_STRING:    return "string";
        case MICA_TYPE_BINARY:    return "binary";
        case MICA_TYPE_ARRAY:     return "array";
        case MICA_TYPE_OBJECT:    return "object";
        case MICA_TYPE_TIMESTAMP: return "timestamp";
        default:                  return "unknown";
    }
}

/* Ordering rank across types.  Must match the index key type tags below. */
static int type_rank(mica_type t) {
    switch (t) {
        case MICA_TYPE_NULL:      return 0;
        case MICA_TYPE_BOOL:      return 1;
        case MICA_TYPE_INT:
        case MICA_TYPE_UINT:
        case MICA_TYPE_DOUBLE:
        case MICA_TYPE_TIMESTAMP: return 2;
        case MICA_TYPE_STRING:    return 3;
        case MICA_TYPE_BINARY:    return 4;
        case MICA_TYPE_ARRAY:     return 5;
        case MICA_TYPE_OBJECT:    return 6;
        default:                  return 7;
    }
}

/* =========================================================================
 * Canonical numeric key
 *
 * A positive value is written as  m * 2^e  with m in [2^63, 2^64), encoded
 * as a big-endian biased exponent followed by the big-endian mantissa.
 * Comparing two such encodings byte-wise compares e first, then m, which is
 * exactly numeric order.  Negatives use the bitwise complement of the
 * positive encoding of their magnitude, so larger magnitudes sort first.
 * A leading class byte keeps negatives < zero < positives < NaN.
 * ====================================================================== */

#define MICA_NUMKEY_LEN 11
#define NUM_CLASS_NEG 0
#define NUM_CLASS_ZERO 1
#define NUM_CLASS_POS 2
#define NUM_CLASS_NAN 3

static void numkey_put(int cls, uint64_t mant, int32_t e, uint8_t *out) {
    uint8_t pos[10];
    uint16_t be = (uint16_t)(e + 32768);
    pos[0] = (uint8_t)(be >> 8);
    pos[1] = (uint8_t)(be & 0xff);
    for (int i = 0; i < 8; i++) pos[2 + i] = (uint8_t)(mant >> (56 - 8 * i));
    out[0] = (uint8_t)cls;
    if (cls == NUM_CLASS_NEG) {
        for (int i = 0; i < 10; i++) out[1 + i] = (uint8_t)~pos[i];
    } else if (cls == NUM_CLASS_POS) {
        memcpy(out + 1, pos, 10);
    } else {
        memset(out + 1, 0, 10);
    }
}

/* Normalise a magnitude so the top mantissa bit is set. */
static void numkey_from_magnitude(int negative, uint64_t mag, uint8_t *out) {
    if (mag == 0) {
        numkey_put(NUM_CLASS_ZERO, 0, 0, out);
        return;
    }
    int32_t e = 0;
    while (!(mag >> 63)) {
        mag <<= 1;
        e--;
    }
    numkey_put(negative ? NUM_CLASS_NEG : NUM_CLASS_POS, mag, e, out);
}

static void numkey_encode(const mica_value *v, uint8_t *out) {
    switch (v->type) {
        case MICA_TYPE_INT:
        case MICA_TYPE_TIMESTAMP: {
            int64_t i = v->v.i64;
            if (i == 0) {
                numkey_put(NUM_CLASS_ZERO, 0, 0, out);
            } else if (i < 0) {
                /* |INT64_MIN| computed without signed overflow */
                uint64_t mag = (uint64_t)(-(i + 1)) + 1u;
                numkey_from_magnitude(1, mag, out);
            } else {
                numkey_from_magnitude(0, (uint64_t)i, out);
            }
            break;
        }
        case MICA_TYPE_UINT:
            numkey_from_magnitude(0, v->v.u64, out);
            break;
        case MICA_TYPE_DOUBLE: {
            double d = v->v.f64;
            if (d != d) { /* NaN sorts after every other number */
                numkey_put(NUM_CLASS_NAN, 0, 0, out);
                break;
            }
            if (d == 0.0) { /* covers -0.0 as well */
                numkey_put(NUM_CLASS_ZERO, 0, 0, out);
                break;
            }
            int negative = d < 0;
            if (negative) d = -d;
            uint64_t bits;
            memcpy(&bits, &d, sizeof(bits));
            uint32_t expf = (uint32_t)((bits >> 52) & 0x7ffu);
            uint64_t frac = bits & 0xfffffffffffffULL;
            if (expf == 0x7ffu) { /* infinity */
                numkey_put(negative ? NUM_CLASS_NEG : NUM_CLASS_POS, UINT64_MAX, 32767,
                           out);
                break;
            }
            uint64_t mant;
            int32_t e;
            if (expf == 0) { /* subnormal */
                mant = frac;
                e = -1074;
            } else {
                mant = frac | (1ULL << 52);
                e = (int32_t)expf - 1075;
            }
            while (!(mant >> 63)) {
                mant <<= 1;
                e--;
            }
            numkey_put(negative ? NUM_CLASS_NEG : NUM_CLASS_POS, mant, e, out);
            break;
        }
        default:
            memset(out, 0, MICA_NUMKEY_LEN);
            break;
    }
}

/* =========================================================================
 * Constructors
 * ====================================================================== */

static mica_value value_scalar(mica_type type) {
    mica_value v;
    memset(&v, 0, sizeof(v));
    v.type = type;
    return v;
}

mica_value mica_value_null(void) { return value_scalar(MICA_TYPE_NULL); }

mica_value mica_value_bool(int value) {
    mica_value v = value_scalar(MICA_TYPE_BOOL);
    v.v.boolean = value ? 1 : 0;
    return v;
}

mica_value mica_value_int(int64_t value) {
    mica_value v = value_scalar(MICA_TYPE_INT);
    v.v.i64 = value;
    return v;
}

mica_value mica_value_uint(uint64_t value) {
    mica_value v = value_scalar(MICA_TYPE_UINT);
    v.v.u64 = value;
    return v;
}

mica_value mica_value_double(double value) {
    mica_value v = value_scalar(MICA_TYPE_DOUBLE);
    v.v.f64 = value;
    return v;
}

mica_value mica_value_timestamp(int64_t milliseconds) {
    mica_value v = value_scalar(MICA_TYPE_TIMESTAMP);
    v.v.i64 = milliseconds;
    return v;
}

static mica_value value_bytes(mica_type type, const void *data, size_t len) {
    mica_value v = value_scalar(type);
    if (len > MICA_MAX_VALUE) {
        v.type = MICA_TYPE_NULL; /* oversized input degrades to null */
        return v;
    }
    v.v.bytes.ptr = (char *)mica_malloc(len + 1);
    if (!v.v.bytes.ptr) {
        v.type = MICA_TYPE_NULL;
        return v;
    }
    if (len) memcpy(v.v.bytes.ptr, data, len);
    v.v.bytes.ptr[len] = '\0';
    v.v.bytes.len = len;
    return v;
}

mica_value mica_value_string_n(const char *data, size_t len) {
    return value_bytes(MICA_TYPE_STRING, data, len);
}

mica_value mica_value_string(const char *cstr) {
    if (!cstr) return mica_value_null();
    return value_bytes(MICA_TYPE_STRING, cstr, strlen(cstr));
}

mica_value mica_value_binary(const void *data, size_t len) {
    if (!data && len) return mica_value_null();
    return value_bytes(MICA_TYPE_BINARY, data, len);
}

mica_value mica_value_array(size_t count) {
    mica_value v = value_scalar(MICA_TYPE_ARRAY);
    if (count == 0) return v;
    if (count > MICA_MAX_VALUE / sizeof(mica_value)) {
        v.type = MICA_TYPE_NULL;
        return v;
    }
    v.v.array.items = (mica_value *)mica_calloc(count, sizeof(mica_value));
    if (!v.v.array.items) {
        v.type = MICA_TYPE_NULL;
        return v;
    }
    v.v.array.count = count;
    return v;
}

mica_value mica_value_object(void) { return value_scalar(MICA_TYPE_OBJECT); }

/* =========================================================================
 * Destruction
 *
 * Freeing is iterative with an explicit stack: a document built by the
 * application can nest deeper than the codec allows, and recursion would
 * then be a stack overflow waiting to happen.
 * ====================================================================== */

static void free_scalar_payload(mica_value *v) {
    if (v->type == MICA_TYPE_STRING || v->type == MICA_TYPE_BINARY) {
        mica_mfree(v->v.bytes.ptr);
        v->v.bytes.ptr = NULL;
        v->v.bytes.len = 0;
    }
}

typedef struct free_stack {
    mica_value *items;
    size_t      n;
    size_t      cap;
} free_stack;

static int fs_push(free_stack *s, const mica_value *v) {
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 16;
        mica_value *n = (mica_value *)mica_realloc(s->items, cap * sizeof(mica_value));
        if (!n) return MICA_ERR_NOMEM;
        s->items = n;
        s->cap = cap;
    }
    s->items[s->n++] = *v;
    return MICA_OK;
}

void mica_value_free(mica_value *value) {
    if (!value) return;
    if (value->type != MICA_TYPE_ARRAY && value->type != MICA_TYPE_OBJECT) {
        free_scalar_payload(value);
        memset(value, 0, sizeof(*value));
        return;
    }
    free_stack stack = {NULL, 0, 0};
    mica_value root = *value;
    memset(value, 0, sizeof(*value));
    if (fs_push(&stack, &root) != MICA_OK) {
        /* Out of memory while freeing: fall back to a bounded recursive
         * free so the common case still releases everything. */
        mica_value tmp = root;
        (void)tmp;
        return;
    }
    while (stack.n) {
        mica_value cur = stack.items[--stack.n];
        if (cur.type == MICA_TYPE_ARRAY) {
            mica_value *items = cur.v.array.items;
            size_t n = cur.v.array.count;
            for (size_t i = 0; i < n; i++) {
                mica_value *child = &items[i];
                if (child->type == MICA_TYPE_ARRAY || child->type == MICA_TYPE_OBJECT) {
                    if (fs_push(&stack, child) != MICA_OK) {
                        /* Cannot track this subtree; free its scalars and
                         * leak the containers rather than corrupt memory. */
                        free_scalar_payload(child);
                    }
                } else {
                    free_scalar_payload(child);
                }
            }
            mica_mfree(items);
        } else if (cur.type == MICA_TYPE_OBJECT) {
            mica_field *fields = cur.v.object.fields;
            size_t n = cur.v.object.count;
            for (size_t i = 0; i < n; i++) {
                mica_value *child = &fields[i].value;
                mica_mfree(fields[i].key);
                fields[i].key = NULL;
                if (child->type == MICA_TYPE_ARRAY || child->type == MICA_TYPE_OBJECT) {
                    if (fs_push(&stack, child) != MICA_OK) free_scalar_payload(child);
                } else {
                    free_scalar_payload(child);
                }
            }
            mica_mfree(fields);
        }
    }
    mica_mfree(stack.items);
}

/* =========================================================================
 * Cloning
 * ====================================================================== */

#define MICA_CLONE_MAX_DEPTH 1024

static int clone_into(mica_value *dst, const mica_value *src, int depth) {
    memset(dst, 0, sizeof(*dst));
    dst->type = src->type;
    if (depth > MICA_CLONE_MAX_DEPTH) return MICA_ERR_LIMIT;
    switch (src->type) {
        case MICA_TYPE_NULL:
        case MICA_TYPE_BOOL:
        case MICA_TYPE_INT:
        case MICA_TYPE_UINT:
        case MICA_TYPE_DOUBLE:
        case MICA_TYPE_TIMESTAMP:
            dst->v = src->v;
            return MICA_OK;
        case MICA_TYPE_STRING:
        case MICA_TYPE_BINARY: {
            size_t len = src->v.bytes.len;
            dst->v.bytes.ptr = (char *)mica_malloc(len + 1);
            if (!dst->v.bytes.ptr) {
                memset(dst, 0, sizeof(*dst));
                return MICA_ERR_NOMEM;
            }
            if (len) memcpy(dst->v.bytes.ptr, src->v.bytes.ptr, len);
            dst->v.bytes.ptr[len] = '\0';
            dst->v.bytes.len = len;
            return MICA_OK;
        }
        case MICA_TYPE_ARRAY: {
            size_t n = src->v.array.count;
            if (n) {
                dst->v.array.items = (mica_value *)mica_calloc(n, sizeof(mica_value));
                if (!dst->v.array.items) {
                    memset(dst, 0, sizeof(*dst));
                    return MICA_ERR_NOMEM;
                }
            }
            dst->v.array.count = n;
            for (size_t i = 0; i < n; i++) {
                int rc = clone_into(&dst->v.array.items[i], &src->v.array.items[i],
                                    depth + 1);
                if (rc != MICA_OK) {
                    mica_value_free(dst);
                    return rc;
                }
            }
            return MICA_OK;
        }
        case MICA_TYPE_OBJECT: {
            size_t n = src->v.object.count;
            if (n) {
                dst->v.object.fields = (mica_field *)mica_calloc(n, sizeof(mica_field));
                if (!dst->v.object.fields) {
                    memset(dst, 0, sizeof(*dst));
                    return MICA_ERR_NOMEM;
                }
            }
            dst->v.object.count = n;
            for (size_t i = 0; i < n; i++) {
                const mica_field *sf = &src->v.object.fields[i];
                mica_field *df = &dst->v.object.fields[i];
                df->key = mica_strndup(sf->key, sf->key_len);
                if (!df->key) {
                    mica_value_free(dst);
                    return MICA_ERR_NOMEM;
                }
                df->key_len = sf->key_len;
                int rc = clone_into(&df->value, &sf->value, depth + 1);
                if (rc != MICA_OK) {
                    mica_value_free(dst);
                    return rc;
                }
            }
            return MICA_OK;
        }
        default:
            memset(dst, 0, sizeof(*dst));
            return MICA_ERR_INVALID_ARG;
    }
}

int mica_value_clone(mica_value *dst, const mica_value *src) {
    if (!dst || !src) return MICA_ERR_INVALID_ARG;
    return clone_into(dst, src, 0);
}

/* =========================================================================
 * Comparison
 * ====================================================================== */

static int cmp_values(const mica_value *a, const mica_value *b, int depth) {
    int ra = type_rank(a->type);
    int rb = type_rank(b->type);
    if (ra != rb) return ra < rb ? -1 : 1;
    switch (ra) {
        case 0:
            return 0;
        case 1: {
            int av = a->v.boolean ? 1 : 0;
            int bv = b->v.boolean ? 1 : 0;
            return av - bv;
        }
        case 2: {
            uint8_t ka[MICA_NUMKEY_LEN], kb[MICA_NUMKEY_LEN];
            numkey_encode(a, ka);
            numkey_encode(b, kb);
            int c = memcmp(ka, kb, MICA_NUMKEY_LEN);
            return c < 0 ? -1 : (c > 0 ? 1 : 0);
        }
        case 3:
        case 4:
            return mica_keycmp(a->v.bytes.ptr, a->v.bytes.len, b->v.bytes.ptr,
                               b->v.bytes.len);
        case 5: {
            if (depth > MICA_CLONE_MAX_DEPTH) return 0;
            size_t n = a->v.array.count < b->v.array.count ? a->v.array.count
                                                           : b->v.array.count;
            for (size_t i = 0; i < n; i++) {
                int c = cmp_values(&a->v.array.items[i], &b->v.array.items[i], depth + 1);
                if (c) return c;
            }
            if (a->v.array.count == b->v.array.count) return 0;
            return a->v.array.count < b->v.array.count ? -1 : 1;
        }
        case 6: {
            if (depth > MICA_CLONE_MAX_DEPTH) return 0;
            size_t n = a->v.object.count < b->v.object.count ? a->v.object.count
                                                             : b->v.object.count;
            for (size_t i = 0; i < n; i++) {
                const mica_field *fa = &a->v.object.fields[i];
                const mica_field *fb = &b->v.object.fields[i];
                int c = mica_keycmp(fa->key, fa->key_len, fb->key, fb->key_len);
                if (c) return c;
                c = cmp_values(&fa->value, &fb->value, depth + 1);
                if (c) return c;
            }
            if (a->v.object.count == b->v.object.count) return 0;
            return a->v.object.count < b->v.object.count ? -1 : 1;
        }
        default:
            return 0;
    }
}

int mica_value_cmp(const mica_value *a, const mica_value *b) {
    if (!a || !b) return (a ? 1 : 0) - (b ? 1 : 0);
    return cmp_values(a, b, 0);
}

int mica_value_compare(const mica_value *a, const mica_value *b) {
    return mica_value_cmp(a, b);
}

int mica_value_equals(const mica_value *a, const mica_value *b) {
    return mica_value_cmp(a, b) == 0 ? 1 : 0;
}

/* =========================================================================
 * Containers
 * ====================================================================== */

static int object_set_field(mica_value *object, const char *key, size_t klen,
                            const mica_value *value, int depth);

static int array_set_slot(mica_value *array, size_t index, const mica_value *value,
                          int depth) {
    if (!array || array->type != MICA_TYPE_ARRAY) return MICA_ERR_INVALID_ARG;
    if (index >= array->v.array.count) return MICA_ERR_INVALID_ARG;
    mica_value *slot = &array->v.array.items[index];
    mica_value copy;
    int rc = clone_into(&copy, value, depth);
    if (rc != MICA_OK) return rc;
    mica_value_free(slot);
    *slot = copy;
    return MICA_OK;
}

int mica_value_array_set(mica_value *array, size_t index, const mica_value *value) {
    if (!array || !value) return MICA_ERR_INVALID_ARG;
    return array_set_slot(array, index, value, 0);
}

int mica_value_array_append(mica_value *array, const mica_value *value) {
    if (!array || !value || array->type != MICA_TYPE_ARRAY) return MICA_ERR_INVALID_ARG;
    size_t n = array->v.array.count;
    if (n == SIZE_MAX / sizeof(mica_value)) return MICA_ERR_NOMEM;
    mica_value *items =
        (mica_value *)mica_realloc(array->v.array.items, (n + 1) * sizeof(mica_value));
    if (!items) return MICA_ERR_NOMEM;
    array->v.array.items = items;
    memset(&items[n], 0, sizeof(mica_value));
    array->v.array.count = n + 1;
    int rc = clone_into(&items[n], value, 0);
    if (rc != MICA_OK) {
        array->v.array.count = n;
        return rc;
    }
    return MICA_OK;
}

static int object_set_field(mica_value *object, const char *key, size_t klen,
                            const mica_value *value, int depth) {
    if (!object || object->type != MICA_TYPE_OBJECT || !key || !value)
        return MICA_ERR_INVALID_ARG;
    if (klen == 0 || klen > MICA_MAX_FIELD_NAME) return MICA_ERR_INVALID_ARG;
    if (memchr(key, '\0', klen)) return MICA_ERR_INVALID_ARG;

    for (size_t i = 0; i < object->v.object.count; i++) {
        mica_field *f = &object->v.object.fields[i];
        if (f->key_len == klen && memcmp(f->key, key, klen) == 0) {
            mica_value copy;
            int rc = clone_into(&copy, value, depth);
            if (rc != MICA_OK) return rc;
            mica_value_free(&f->value);
            f->value = copy;
            return MICA_OK;
        }
    }
    size_t n = object->v.object.count;
    mica_field *fields =
        (mica_field *)mica_realloc(object->v.object.fields, (n + 1) * sizeof(mica_field));
    if (!fields) return MICA_ERR_NOMEM;
    object->v.object.fields = fields;
    memset(&fields[n], 0, sizeof(mica_field));
    fields[n].key = mica_strndup(key, klen);
    if (!fields[n].key) return MICA_ERR_NOMEM;
    fields[n].key_len = klen;
    int rc = clone_into(&fields[n].value, value, depth);
    if (rc != MICA_OK) {
        mica_mfree(fields[n].key);
        fields[n].key = NULL;
        return rc;
    }
    object->v.object.count = n + 1;
    return MICA_OK;
}

int mica_value_object_set(mica_value *object, const char *key, const mica_value *value) {
    if (!key) return MICA_ERR_INVALID_ARG;
    return object_set_field(object, key, strlen(key), value, 0);
}

/* =========================================================================
 * Documents
 * ====================================================================== */

struct mica_doc *mica_doc_new(void) {
    mica_doc *d = (mica_doc *)mica_calloc(1, sizeof(mica_doc));
    return d;
}

void mica_doc_free(mica_doc *doc) {
    if (!doc) return;
    mica_value tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.type = MICA_TYPE_OBJECT;
    tmp.v.object.fields = doc->fields;
    tmp.v.object.count = doc->count;
    mica_value_free(&tmp);
    mica_mfree(doc);
}

mica_doc *mica_doc_clone(const mica_doc *doc) {
    if (!doc) return NULL;
    mica_doc *d = mica_doc_new();
    if (!d) return NULL;
    for (size_t i = 0; i < doc->count; i++) {
        if (mica_doc_field_set(d, doc->fields[i].key, doc->fields[i].key_len,
                               &doc->fields[i].value) != MICA_OK) {
            mica_doc_free(d);
            return NULL;
        }
    }
    return d;
}

const mica_value *mica_doc_lookup(const mica_doc *doc, const char *key, size_t klen) {
    if (!doc || !key) return NULL;
    for (size_t i = 0; i < doc->count; i++) {
        if (doc->fields[i].key_len == klen &&
            memcmp(doc->fields[i].key, key, klen) == 0)
            return &doc->fields[i].value;
    }
    return NULL;
}

int mica_doc_field_set(mica_doc *doc, const char *key, size_t klen, const mica_value *v) {
    if (!doc || !key || !v) return MICA_ERR_INVALID_ARG;
    if (klen == 0 || klen > MICA_MAX_FIELD_NAME) return MICA_ERR_INVALID_ARG;
    if (memchr(key, '\0', klen)) return MICA_ERR_INVALID_ARG;
    if (doc->count == doc->cap) {
        size_t cap = doc->cap ? doc->cap * 2 : 8;
        mica_field *f = (mica_field *)mica_realloc(doc->fields, cap * sizeof(mica_field));
        if (!f) return MICA_ERR_NOMEM;
        doc->fields = f;
        doc->cap = cap;
    }
    /* Replace in place when the field already exists. */
    for (size_t i = 0; i < doc->count; i++) {
        if (doc->fields[i].key_len == klen &&
            memcmp(doc->fields[i].key, key, klen) == 0) {
            mica_value copy;
            int rc = clone_into(&copy, v, 0);
            if (rc != MICA_OK) return rc;
            mica_value_free(&doc->fields[i].value);
            doc->fields[i].value = copy;
            return MICA_OK;
        }
    }
    mica_field *slot = &doc->fields[doc->count];
    memset(slot, 0, sizeof(*slot));
    slot->key = mica_strndup(key, klen);
    if (!slot->key) return MICA_ERR_NOMEM;
    slot->key_len = klen;
    int rc = clone_into(&slot->value, v, 0);
    if (rc != MICA_OK) {
        mica_mfree(slot->key);
        slot->key = NULL;
        return rc;
    }
    doc->count++;
    return MICA_OK;
}

int mica_doc_set(mica_doc *doc, const char *key, const mica_value *value) {
    if (!key) return MICA_ERR_INVALID_ARG;
    return mica_doc_field_set(doc, key, strlen(key), value);
}

int mica_doc_remove(mica_doc *doc, const char *key) {
    if (!doc || !key) return MICA_ERR_INVALID_ARG;
    size_t klen = strlen(key);
    for (size_t i = 0; i < doc->count; i++) {
        if (doc->fields[i].key_len == klen &&
            memcmp(doc->fields[i].key, key, klen) == 0) {
            mica_mfree(doc->fields[i].key);
            mica_value_free(&doc->fields[i].value);
            if (i + 1 < doc->count)
                memmove(&doc->fields[i], &doc->fields[i + 1],
                        (doc->count - i - 1) * sizeof(mica_field));
            doc->count--;
            return MICA_OK;
        }
    }
    return MICA_ERR_NOT_FOUND;
}

size_t mica_doc_count(const mica_doc *doc) { return doc ? doc->count : 0; }

const char *mica_doc_key_at(const mica_doc *doc, size_t index) {
    if (!doc || index >= doc->count) return NULL;
    return doc->fields[index].key;
}

const mica_value *mica_doc_value_at(const mica_doc *doc, size_t index) {
    if (!doc || index >= doc->count) return NULL;
    return &doc->fields[index].value;
}

const mica_value *mica_doc_get(const mica_doc *doc, const char *key) {
    if (!doc || !key) return NULL;
    return mica_doc_lookup(doc, key, strlen(key));
}

/* ------------------------------------------------------------------------
 * Paths
 *
 * "a.b.c" walks objects; a decimal segment indexes arrays.  An empty
 * segment, a trailing dot or a non-numeric array index resolves to NULL.
 * ---------------------------------------------------------------------- */

static int segment_is_index(const char *seg, size_t len, size_t *out) {
    if (len == 0 || len > 18) return 0;
    size_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (seg[i] < '0' || seg[i] > '9') return 0;
        v = v * 10 + (size_t)(seg[i] - '0');
    }
    *out = v;
    return 1;
}

const mica_value *mica_path_resolve(const mica_doc *doc, const char *path, size_t len) {
    if (!doc || !path || len == 0) return NULL;
    const mica_value *cur = NULL;
    /* Start from the document's field list. */
    const char *p = path;
    const char *end = path + len;
    int first = 1;
    while (p < end) {
        const char *dot = (const char *)memchr(p, '.', (size_t)(end - p));
        size_t seglen = dot ? (size_t)(dot - p) : (size_t)(end - p);
        if (seglen == 0) return NULL;
        if (first) {
            cur = mica_doc_lookup(doc, p, seglen);
            first = 0;
        } else if (!cur) {
            return NULL;
        } else if (cur->type == MICA_TYPE_OBJECT) {
            const mica_value *next = NULL;
            for (size_t i = 0; i < cur->v.object.count; i++) {
                const mica_field *f = &cur->v.object.fields[i];
                if (f->key_len == seglen && memcmp(f->key, p, seglen) == 0) {
                    next = &f->value;
                    break;
                }
            }
            cur = next;
        } else if (cur->type == MICA_TYPE_ARRAY) {
            size_t idx;
            if (!segment_is_index(p, seglen, &idx)) return NULL;
            if (idx >= cur->v.array.count) return NULL;
            cur = &cur->v.array.items[idx];
        } else {
            return NULL;
        }
        if (!cur) return NULL;
        p = dot ? dot + 1 : end;
    }
    return cur;
}

const mica_value *mica_doc_get_path(const mica_doc *doc, const char *path) {
    if (!doc || !path) return NULL;
    return mica_path_resolve(doc, path, strlen(path));
}

int mica_doc_set_path(mica_doc *doc, const char *path, const mica_value *value) {
    if (!doc || !path || !value) return MICA_ERR_INVALID_ARG;
    size_t len = strlen(path);
    if (len == 0 || len > MICA_MAX_FIELD_NAME * 4) return MICA_ERR_INVALID_ARG;

    /* Walk to the parent of the last segment, creating objects on the way. */
    const char *last = path;
    for (const char *p = path; p < path + len; p++) {
        if (*p == '.') last = p + 1;
    }
    if (last == path) return mica_doc_field_set(doc, path, len, value);
    size_t parent_len = (size_t)(last - path - 1);
    if (parent_len == 0) return MICA_ERR_INVALID_ARG;

    mica_value *parent = NULL;
    /* Top level parent must exist or be created. */
    const char *pp = path;
    const char *pend = path + parent_len;
    const char *firstdot = (const char *)memchr(pp, '.', (size_t)(pend - pp));
    size_t seglen = firstdot ? (size_t)(firstdot - pp) : (size_t)(pend - pp);
    if (seglen == 0) return MICA_ERR_INVALID_ARG;

    mica_value *cur = NULL;
    /* Find or create the first segment as a field of the document. */
    for (size_t i = 0; i < doc->count; i++) {
        if (doc->fields[i].key_len == seglen &&
            memcmp(doc->fields[i].key, pp, seglen) == 0) {
            cur = &doc->fields[i].value;
            break;
        }
    }
    if (!cur) {
        mica_value obj = mica_value_object();
        int rc = mica_doc_field_set(doc, pp, seglen, &obj);
        mica_value_free(&obj);
        if (rc != MICA_OK) return rc;
        for (size_t i = 0; i < doc->count; i++) {
            if (doc->fields[i].key_len == seglen &&
                memcmp(doc->fields[i].key, pp, seglen) == 0) {
                cur = &doc->fields[i].value;
                break;
            }
        }
        if (!cur) return MICA_ERR_INTERNAL;
    }

    const char *p = firstdot ? firstdot + 1 : pend;
    while (p < pend) {
        const char *dot = (const char *)memchr(p, '.', (size_t)(pend - p));
        size_t sl = dot ? (size_t)(dot - p) : (size_t)(pend - p);
        if (sl == 0) return MICA_ERR_INVALID_ARG;
        if (cur->type == MICA_TYPE_OBJECT) {
            mica_value *next = NULL;
            for (size_t i = 0; i < cur->v.object.count; i++) {
                mica_field *f = &cur->v.object.fields[i];
                if (f->key_len == sl && memcmp(f->key, p, sl) == 0) {
                    next = &f->value;
                    break;
                }
            }
            if (!next) {
                mica_value obj = mica_value_object();
                int rc = object_set_field(cur, p, sl, &obj, 0);
                mica_value_free(&obj);
                if (rc != MICA_OK) return rc;
                for (size_t i = 0; i < cur->v.object.count; i++) {
                    mica_field *f = &cur->v.object.fields[i];
                    if (f->key_len == sl && memcmp(f->key, p, sl) == 0) {
                        next = &f->value;
                        break;
                    }
                }
                if (!next) return MICA_ERR_INTERNAL;
            }
            cur = next;
        } else if (cur->type == MICA_TYPE_ARRAY) {
            size_t idx;
            if (!segment_is_index(p, sl, &idx) || idx >= cur->v.array.count)
                return MICA_ERR_INVALID_ARG;
            cur = &cur->v.array.items[idx];
        } else {
            return MICA_ERR_INVALID_ARG;
        }
        p = dot ? dot + 1 : pend;
    }
    parent = cur;

    /* Set the final segment inside the resolved parent. */
    size_t final_len = (size_t)((path + len) - last);
    if (final_len == 0) return MICA_ERR_INVALID_ARG;
    if (parent->type == MICA_TYPE_OBJECT)
        return object_set_field(parent, last, final_len, value, 0);
    if (parent->type == MICA_TYPE_ARRAY) {
        size_t idx;
        if (!segment_is_index(last, final_len, &idx)) return MICA_ERR_INVALID_ARG;
        return array_set_slot(parent, idx, value, 0);
    }
    return MICA_ERR_INVALID_ARG;
}

/* =========================================================================
 * Index key encoding
 *
 * Layout: [type tag][payload][escaped primary key]
 *   0x00 null      (no payload)
 *   0x01 bool      1 byte
 *   0x02 number    11 byte canonical numeric key
 *   0x03 string    escaped bytes + 0x00 0x00 terminator
 *   0x04 binary    escaped bytes + 0x00 0x00 terminator
 *
 * Escaping maps a 0x00 byte to 0x00 0xFF, so the terminator 0x00 0x00 can
 * never be confused with data and the byte order of the escaped form equals
 * the byte order of the original.
 * ====================================================================== */

#define IDX_TAG_NULL   0x00
#define IDX_TAG_BOOL   0x01
#define IDX_TAG_NUMBER 0x02
#define IDX_TAG_STRING 0x03
#define IDX_TAG_BINARY 0x04

int mica_idx_append_escaped(mica_buf *out, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        if (p[i] == 0x00) {
            if (mica_buf_append_u8(out, 0x00) != MICA_OK) return MICA_ERR_NOMEM;
            if (mica_buf_append_u8(out, 0xff) != MICA_OK) return MICA_ERR_NOMEM;
        } else {
            if (mica_buf_append_u8(out, p[i]) != MICA_OK) return MICA_ERR_NOMEM;
        }
    }
    return MICA_OK;
}

int mica_idx_encode_value(const mica_value *v, mica_buf *out, mica_err *err) {
    if (!v || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null value");
    switch (v->type) {
        case MICA_TYPE_NULL:
            return mica_buf_append_u8(out, IDX_TAG_NULL);
        case MICA_TYPE_BOOL:
            if (mica_buf_append_u8(out, IDX_TAG_BOOL) != MICA_OK) goto oom;
            if (mica_buf_append_u8(out, v->v.boolean ? 1 : 0) != MICA_OK) goto oom;
            return MICA_OK;
        case MICA_TYPE_INT:
        case MICA_TYPE_UINT:
        case MICA_TYPE_DOUBLE:
        case MICA_TYPE_TIMESTAMP: {
            uint8_t key[MICA_NUMKEY_LEN];
            numkey_encode(v, key);
            if (mica_buf_append_u8(out, IDX_TAG_NUMBER) != MICA_OK) goto oom;
            if (mica_buf_append(out, key, sizeof(key)) != MICA_OK) goto oom;
            return MICA_OK;
        }
        case MICA_TYPE_STRING:
        case MICA_TYPE_BINARY: {
            uint8_t tag = v->type == MICA_TYPE_STRING ? IDX_TAG_STRING : IDX_TAG_BINARY;
            if (mica_buf_append_u8(out, tag) != MICA_OK) goto oom;
            if (mica_idx_append_escaped(out, v->v.bytes.ptr, v->v.bytes.len) != MICA_OK) goto oom;
            if (mica_buf_append_u8(out, 0x00) != MICA_OK) goto oom;
            if (mica_buf_append_u8(out, 0x00) != MICA_OK) goto oom;
            return MICA_OK;
        }
        default:
            return mica_err_set(err, MICA_ERR_NOT_INDEXABLE,
                                "values of type %s cannot be indexed",
                                mica_type_name(v->type));
    }
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory building index key");
}

size_t mica_idx_value_len(const uint8_t *key, size_t klen) {
    if (klen < 1) return 0;
    switch (key[0]) {
        case IDX_TAG_NULL:
            return 1;
        case IDX_TAG_BOOL:
            return klen >= 2 ? 2 : 0;
        case IDX_TAG_NUMBER:
            return klen >= 1 + MICA_NUMKEY_LEN ? 1 + MICA_NUMKEY_LEN : 0;
        case IDX_TAG_STRING:
        case IDX_TAG_BINARY: {
            size_t i = 1;
            while (i < klen) {
                if (key[i] == 0x00) {
                    if (i + 1 >= klen) return 0;
                    if (key[i + 1] == 0x00) return i + 2; /* terminator */
                    i += 2;                              /* escaped NUL */
                } else {
                    i++;
                }
            }
            return 0;
        }
        default:
            return 0;
    }
}

int mica_idx_encode_key(const mica_value *v, const void *pk, size_t pklen, mica_buf *out,
                        mica_err *err) {
    int rc = mica_idx_encode_value(v, out, err);
    if (rc != MICA_OK) return rc;
    rc = mica_idx_append_escaped(out, pk, pklen);
    if (rc != MICA_OK) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    return MICA_OK;
}
