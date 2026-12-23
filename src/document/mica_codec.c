/*
 * mica_codec.c - MicaDoc v1 binary document encoding.
 *
 * Layout (all integers little-endian):
 *
 *   document := u8 version(1) | u32 nfields | field*
 *   field    := u32 klen | key bytes | value
 *   value    := u8 type | payload
 *
 *   payload by type:
 *     NULL       -
 *     BOOL       u8 (0 or 1)
 *     INT        i64
 *     UINT       u64
 *     DOUBLE     u64 (IEEE-754 bit pattern)
 *     STRING     u32 len | bytes
 *     BINARY     u32 len | bytes
 *     ARRAY      u32 count | value*
 *     OBJECT     u32 count | field*
 *     TIMESTAMP  i64 (milliseconds since the Unix epoch)
 *
 * Decoding validates every length, every type tag, the nesting depth, the
 * field name rules and the absence of trailing bytes.  A document that
 * fails any check is reported as corrupt and never partially returned.
 */
#include "mica_internal.h"

#define MICA_DOC_VERSION 1

/* =========================================================================
 * Encoding
 * ====================================================================== */

static int encode_value(const mica_value *v, mica_buf *out, int depth, mica_err *err) {
    if (depth > MICA_MAX_DEPTH)
        return mica_err_set(err, MICA_ERR_LIMIT,
                            "document nesting exceeds %d levels", MICA_MAX_DEPTH);
    if (out->len > MICA_MAX_VALUE)
        return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE,
                            "encoded document exceeds %u bytes", MICA_MAX_VALUE);

    if (mica_buf_append_u8(out, (uint8_t)v->type) != MICA_OK)
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory encoding document");

    switch (v->type) {
        case MICA_TYPE_NULL:
            return MICA_OK;
        case MICA_TYPE_BOOL:
            if (mica_buf_append_u8(out, v->v.boolean ? 1 : 0) != MICA_OK) goto oom;
            return MICA_OK;
        case MICA_TYPE_INT:
        case MICA_TYPE_TIMESTAMP:
            if (mica_buf_append_u64(out, (uint64_t)v->v.i64) != MICA_OK) goto oom;
            return MICA_OK;
        case MICA_TYPE_UINT:
            if (mica_buf_append_u64(out, v->v.u64) != MICA_OK) goto oom;
            return MICA_OK;
        case MICA_TYPE_DOUBLE: {
            uint64_t bits;
            memcpy(&bits, &v->v.f64, sizeof(bits));
            if (mica_buf_append_u64(out, bits) != MICA_OK) goto oom;
            return MICA_OK;
        }
        case MICA_TYPE_STRING:
        case MICA_TYPE_BINARY:
            if (v->v.bytes.len > MICA_MAX_VALUE)
                return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE, "value too large");
            if (mica_buf_append_u32(out, (uint32_t)v->v.bytes.len) != MICA_OK) goto oom;
            if (mica_buf_append(out, v->v.bytes.ptr, v->v.bytes.len) != MICA_OK) goto oom;
            return MICA_OK;
        case MICA_TYPE_ARRAY: {
            if (v->v.array.count > MICA_MAX_VALUE)
                return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE, "array too large");
            if (mica_buf_append_u32(out, (uint32_t)v->v.array.count) != MICA_OK) goto oom;
            for (size_t i = 0; i < v->v.array.count; i++) {
                int rc = encode_value(&v->v.array.items[i], out, depth + 1, err);
                if (rc != MICA_OK) return rc;
            }
            return MICA_OK;
        }
        case MICA_TYPE_OBJECT: {
            if (v->v.object.count > MICA_MAX_VALUE)
                return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE, "object too large");
            if (mica_buf_append_u32(out, (uint32_t)v->v.object.count) != MICA_OK) goto oom;
            for (size_t i = 0; i < v->v.object.count; i++) {
                const mica_field *f = &v->v.object.fields[i];
                if (f->key_len == 0 || f->key_len > MICA_MAX_FIELD_NAME)
                    return mica_err_set(err, MICA_ERR_INVALID_ARG,
                                        "field name length %zu out of range", f->key_len);
                if (memchr(f->key, '\0', f->key_len))
                    return mica_err_set(err, MICA_ERR_INVALID_ARG,
                                        "field name contains a NUL byte");
                if (mica_buf_append_u32(out, (uint32_t)f->key_len) != MICA_OK) goto oom;
                if (mica_buf_append(out, f->key, f->key_len) != MICA_OK) goto oom;
                int rc = encode_value(&f->value, out, depth + 1, err);
                if (rc != MICA_OK) return rc;
            }
            return MICA_OK;
        }
        default:
            return mica_err_set(err, MICA_ERR_INVALID_ARG, "unknown value type %d",
                                (int)v->type);
    }
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory encoding document");
}

int mica_codec_encode_doc(const mica_doc *doc, mica_buf *out, mica_err *err) {
    if (!doc || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (doc->count > MICA_MAX_VALUE)
        return mica_err_set(err, MICA_ERR_VALUE_TOO_LARGE, "too many fields");
    if (mica_buf_append_u8(out, MICA_DOC_VERSION) != MICA_OK)
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    if (mica_buf_append_u32(out, (uint32_t)doc->count) != MICA_OK)
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    for (size_t i = 0; i < doc->count; i++) {
        const mica_field *f = &doc->fields[i];
        if (f->key_len == 0 || f->key_len > MICA_MAX_FIELD_NAME)
            return mica_err_set(err, MICA_ERR_INVALID_ARG,
                                "field name length %zu out of range", f->key_len);
        if (memchr(f->key, '\0', f->key_len))
            return mica_err_set(err, MICA_ERR_INVALID_ARG,
                                "field name contains a NUL byte");
        if (mica_buf_append_u32(out, (uint32_t)f->key_len) != MICA_OK)
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        if (mica_buf_append(out, f->key, f->key_len) != MICA_OK)
            return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
        int rc = encode_value(&f->value, out, 1, err);
        if (rc != MICA_OK) return rc;
    }
    return MICA_OK;
}

int mica_doc_encode(const mica_doc *doc, void **data, size_t *len, mica_err *err) {
    if (!doc || !data || !len)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    mica_buf buf;
    mica_buf_init(&buf);
    int rc = mica_codec_encode_doc(doc, &buf, err);
    if (rc != MICA_OK) {
        mica_buf_free(&buf);
        return rc;
    }
    if (buf.oom) {
        mica_buf_free(&buf);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    mica_buf_detach(&buf, data, len);
    return MICA_OK;
}

/* =========================================================================
 * Decoding
 * ====================================================================== */

typedef struct reader {
    const uint8_t *p;
    size_t         len;
    size_t         pos;
} reader;

static int rd_bytes(reader *r, const uint8_t **out, size_t n) {
    if (n > r->len - r->pos) return MICA_ERR_CORRUPT;
    *out = r->p + r->pos;
    r->pos += n;
    return MICA_OK;
}

static int rd_u8(reader *r, uint8_t *v) {
    const uint8_t *p;
    int rc = rd_bytes(r, &p, 1);
    if (rc != MICA_OK) return rc;
    *v = p[0];
    return MICA_OK;
}

static int rd_u32(reader *r, uint32_t *v) {
    const uint8_t *p;
    int rc = rd_bytes(r, &p, 4);
    if (rc != MICA_OK) return rc;
    *v = mica_rd32(p);
    return MICA_OK;
}

static int rd_u64(reader *r, uint64_t *v) {
    const uint8_t *p;
    int rc = rd_bytes(r, &p, 8);
    if (rc != MICA_OK) return rc;
    *v = mica_rd64(p);
    return MICA_OK;
}

static int decode_value(reader *r, mica_value *out, int depth, mica_err *err);

static int decode_object_fields(reader *r, mica_value *out, uint32_t count, int depth,
                                mica_err *err) {
    /* Every field needs at least 5 bytes (u32 length + type tag), so a
     * count larger than the remaining bytes cannot be honest.  This bound
     * keeps a corrupt count from causing a huge allocation. */
    if (count > (r->len - r->pos) / 5u)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "object field count %u exceeds the remaining %zu bytes",
                            count, r->len - r->pos);
    out->type = MICA_TYPE_OBJECT;
    if (count == 0) return MICA_OK;
    out->v.object.fields = (mica_field *)mica_calloc(count, sizeof(mica_field));
    if (!out->v.object.fields)
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory decoding object");
    /* Publish the full count up front: every slot is zeroed, so the
     * cleanup below can free the whole array even after a mid-way error. */
    out->v.object.count = count;

    int rc;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t klen;
        rc = rd_u32(r, &klen);
        if (rc != MICA_OK) {
            rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated field name length");
            goto fail;
        }
        if (klen == 0 || klen > MICA_MAX_FIELD_NAME) {
            rc = mica_err_set(err, MICA_ERR_CORRUPT, "field name length %u out of range",
                              klen);
            goto fail;
        }
        const uint8_t *kp;
        rc = rd_bytes(r, &kp, klen);
        if (rc != MICA_OK) {
            rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated field name");
            goto fail;
        }
        if (memchr(kp, '\0', klen)) {
            rc = mica_err_set(err, MICA_ERR_CORRUPT, "field name contains a NUL byte");
            goto fail;
        }
        /* Duplicate field names would make lookups ambiguous. */
        for (uint32_t j = 0; j < i; j++) {
            mica_field *prev = &out->v.object.fields[j];
            if (prev->key_len == klen && memcmp(prev->key, kp, klen) == 0) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT,
                                  "duplicate field name in object");
                goto fail;
            }
        }
        mica_field *f = &out->v.object.fields[i];
        f->key = mica_strndup((const char *)kp, klen);
        if (!f->key) {
            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            goto fail;
        }
        f->key_len = klen;
        rc = decode_value(r, &f->value, depth + 1, err);
        if (rc != MICA_OK) goto fail;
    }
    return MICA_OK;

fail:
    mica_value_free(out); /* releases every field decoded so far */
    return rc;
}

static int decode_value(reader *r, mica_value *out, int depth, mica_err *err) {
    if (depth > MICA_MAX_DEPTH)
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "document nesting exceeds %d levels", MICA_MAX_DEPTH);
    memset(out, 0, sizeof(*out));
    uint8_t tag;
    int rc = rd_u8(r, &tag);
    if (rc != MICA_OK) return mica_err_set(err, MICA_ERR_CORRUPT, "truncated value");
    if (tag > MICA_TYPE_TIMESTAMP)
        return mica_err_set(err, MICA_ERR_CORRUPT, "unknown value type %u", tag);
    out->type = (mica_type)tag;

    switch (tag) {
        case MICA_TYPE_NULL:
            return MICA_OK;
        case MICA_TYPE_BOOL: {
            uint8_t b;
            rc = rd_u8(r, &b);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated bool");
                goto fail;
            }
            if (b > 1) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "invalid bool byte %u", b);
                goto fail;
            }
            out->v.boolean = b;
            return MICA_OK;
        }
        case MICA_TYPE_INT:
        case MICA_TYPE_TIMESTAMP: {
            uint64_t raw;
            rc = rd_u64(r, &raw);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated int");
                goto fail;
            }
            out->v.i64 = (int64_t)raw;
            return MICA_OK;
        }
        case MICA_TYPE_UINT: {
            uint64_t raw;
            rc = rd_u64(r, &raw);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated uint");
                goto fail;
            }
            out->v.u64 = raw;
            return MICA_OK;
        }
        case MICA_TYPE_DOUBLE: {
            uint64_t bits;
            rc = rd_u64(r, &bits);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated double");
                goto fail;
            }
            memcpy(&out->v.f64, &bits, sizeof(bits));
            return MICA_OK;
        }
        case MICA_TYPE_STRING:
        case MICA_TYPE_BINARY: {
            uint32_t len;
            rc = rd_u32(r, &len);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated length");
                goto fail;
            }
            const uint8_t *p;
            rc = rd_bytes(r, &p, len);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated payload");
                goto fail;
            }
            out->v.bytes.ptr = (char *)mica_malloc((size_t)len + 1);
            if (!out->v.bytes.ptr) {
                rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                goto fail;
            }
            if (len) memcpy(out->v.bytes.ptr, p, len);
            out->v.bytes.ptr[len] = '\0';
            out->v.bytes.len = len;
            return MICA_OK;
        }
        case MICA_TYPE_ARRAY: {
            uint32_t count;
            rc = rd_u32(r, &count);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated array count");
                goto fail;
            }
            /* Each element needs at least one type byte. */
            if (count > r->len - r->pos) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT,
                                  "array count %u exceeds the remaining %zu bytes",
                                  count, r->len - r->pos);
                goto fail;
            }
            if (count) {
                out->v.array.items = (mica_value *)mica_calloc(count, sizeof(mica_value));
                if (!out->v.array.items) {
                    rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                    goto fail;
                }
            }
            out->v.array.count = count;
            for (uint32_t i = 0; i < count; i++) {
                rc = decode_value(r, &out->v.array.items[i], depth + 1, err);
                if (rc != MICA_OK) goto fail;
            }
            return MICA_OK;
        }
        case MICA_TYPE_OBJECT: {
            uint32_t count;
            rc = rd_u32(r, &count);
            if (rc != MICA_OK) {
                rc = mica_err_set(err, MICA_ERR_CORRUPT, "truncated object count");
                goto fail;
            }
            return decode_object_fields(r, out, count, depth, err);
        }
        default:
            rc = mica_err_set(err, MICA_ERR_CORRUPT, "unknown value type %u", tag);
            goto fail;
    }

fail:
    mica_value_free(out);
    return rc;
}

int mica_codec_decode_doc(const uint8_t *data, size_t len, mica_doc **out, mica_err *err) {
    if (!data || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    reader r = {data, len, 0};
    uint8_t version;
    int rc = rd_u8(&r, &version);
    if (rc != MICA_OK) return mica_err_set(err, MICA_ERR_CORRUPT, "empty document buffer");
    if (version != MICA_DOC_VERSION)
        return mica_err_set(err, MICA_ERR_VERSION,
                            "unsupported document encoding version %u", version);
    uint32_t count;
    rc = rd_u32(&r, &count);
    if (rc != MICA_OK) return mica_err_set(err, MICA_ERR_CORRUPT, "truncated field count");

    mica_doc *doc = mica_doc_new();
    if (!doc) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    /* Reuse the object decoder for the top level field list; it allocates
     * the field array itself. */
    mica_value tmp;
    memset(&tmp, 0, sizeof(tmp));
    rc = decode_object_fields(&r, &tmp, count, 0, err);
    if (rc != MICA_OK) {
        mica_doc_free(doc);
        return rc;
    }
    doc->fields = tmp.v.object.fields;
    doc->count = tmp.v.object.count;
    doc->cap = tmp.v.object.count;
    if (r.pos != r.len) {
        mica_doc_free(doc);
        return mica_err_set(err, MICA_ERR_CORRUPT,
                            "%zu trailing bytes after document", r.len - r.pos);
    }
    *out = doc;
    return MICA_OK;
}

int mica_doc_decode(const void *data, size_t len, mica_doc **out, mica_err *err) {
    return mica_codec_decode_doc((const uint8_t *)data, len, out, err);
}

int mica_codec_validate(const uint8_t *data, size_t len, mica_err *err) {
    mica_doc *doc = NULL;
    int rc = mica_codec_decode_doc(data, len, &doc, err);
    if (rc == MICA_OK) mica_doc_free(doc);
    return rc;
}
