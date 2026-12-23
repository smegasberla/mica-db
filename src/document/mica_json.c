/*
 * mica_json.c - JSON parser and serialiser, written from scratch.
 *
 * JSON is an interchange format here, never the storage format: documents
 * are parsed into the native binary representation and stored as such.
 *
 * Conventions used to round-trip types JSON cannot express:
 *   binary     {"$binary": "<base64>"}
 *   timestamp  {"$date": <milliseconds>}
 * Integers are written as plain JSON numbers and read back as int64, uint64
 * or double depending on magnitude, so a round trip preserves the exact
 * value for every integer that fits in 64 bits.
 */
#include "mica_internal.h"

#include <errno.h>
#include <stdlib.h>

/* =========================================================================
 * Base64
 * ====================================================================== */

static const char b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_encode(const uint8_t *data, size_t len, mica_buf *out) {
    size_t i = 0;
    while (i + 2 < len) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) | data[i + 2];
        char q[4] = {b64_alphabet[(v >> 18) & 63], b64_alphabet[(v >> 12) & 63],
                     b64_alphabet[(v >> 6) & 63], b64_alphabet[v & 63]};
        if (mica_buf_append(out, q, 4) != MICA_OK) return MICA_ERR_NOMEM;
        i += 3;
    }
    if (i + 1 == len) {
        uint32_t v = (uint32_t)data[i] << 16;
        char q[4] = {b64_alphabet[(v >> 18) & 63], b64_alphabet[(v >> 12) & 63], '=', '='};
        if (mica_buf_append(out, q, 4) != MICA_OK) return MICA_ERR_NOMEM;
    } else if (i + 2 == len) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8);
        char q[4] = {b64_alphabet[(v >> 18) & 63], b64_alphabet[(v >> 12) & 63],
                     b64_alphabet[(v >> 6) & 63], '='};
        if (mica_buf_append(out, q, 4) != MICA_OK) return MICA_ERR_NOMEM;
    }
    return MICA_OK;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int b64_decode(const char *s, size_t len, mica_buf *out) {
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        int v = b64_value(c);
        if (v < 0) return MICA_ERR_CORRUPT;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            uint8_t byte = (uint8_t)((acc >> bits) & 0xff);
            if (mica_buf_append_u8(out, byte) != MICA_OK) return MICA_ERR_NOMEM;
        }
    }
    return MICA_OK;
}

/* =========================================================================
 * Parser
 * ====================================================================== */

typedef struct jparser {
    const char *p;
    size_t      len;
    size_t      pos;
    int         depth;
    mica_err   *err;
} jparser;

static int jp_fail(jparser *jp, const char *msg) {
    return mica_err_set(jp->err, MICA_ERR_INVALID_ARG, "JSON error at byte %zu: %s",
                        jp->pos, msg);
}

static void jp_skip_ws(jparser *jp) {
    while (jp->pos < jp->len) {
        char c = jp->p[jp->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            jp->pos++;
        else
            break;
    }
}

static int jp_peek(jparser *jp, char *c) {
    if (jp->pos >= jp->len) return MICA_ERR_INVALID_ARG;
    *c = jp->p[jp->pos];
    return MICA_OK;
}

static int jp_expect(jparser *jp, char want) {
    jp_skip_ws(jp);
    if (jp->pos >= jp->len || jp->p[jp->pos] != want) {
        char msg[32];
        snprintf(msg, sizeof(msg), "expected '%c'", want);
        return jp_fail(jp, msg);
    }
    jp->pos++;
    return MICA_OK;
}

static int jp_hex4(jparser *jp, uint32_t *out) {
    if (jp->pos + 4 > jp->len) return jp_fail(jp, "truncated \\u escape");
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = jp->p[jp->pos + (size_t)i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return jp_fail(jp, "bad \\u escape");
    }
    jp->pos += 4;
    *out = v;
    return MICA_OK;
}

static int utf8_append(mica_buf *b, uint32_t cp) {
    if (cp < 0x80) return mica_buf_append_u8(b, (uint8_t)cp);
    if (cp < 0x800) {
        uint8_t t[2] = {(uint8_t)(0xC0 | (cp >> 6)), (uint8_t)(0x80 | (cp & 0x3F))};
        return mica_buf_append(b, t, 2);
    }
    if (cp < 0x10000) {
        uint8_t t[3] = {(uint8_t)(0xE0 | (cp >> 12)), (uint8_t)(0x80 | ((cp >> 6) & 0x3F)),
                        (uint8_t)(0x80 | (cp & 0x3F))};
        return mica_buf_append(b, t, 3);
    }
    uint8_t t[4] = {(uint8_t)(0xF0 | (cp >> 18)), (uint8_t)(0x80 | ((cp >> 12) & 0x3F)),
                    (uint8_t)(0x80 | ((cp >> 6) & 0x3F)), (uint8_t)(0x80 | (cp & 0x3F))};
    return mica_buf_append(b, t, 4);
}

/* Parse a JSON string into `out` (raw bytes plus a NUL terminator). */
static int jp_string(jparser *jp, mica_buf *out) {
    if (jp_expect(jp, '"') != MICA_OK) return MICA_ERR_INVALID_ARG;
    for (;;) {
        if (jp->pos >= jp->len) return jp_fail(jp, "unterminated string");
        unsigned char c = (unsigned char)jp->p[jp->pos];
        if (c == '"') {
            jp->pos++;
            if (mica_buf_append_u8(out, 0) != MICA_OK)
                return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
            out->len--; /* keep the terminator out of the length */
            return MICA_OK;
        }
        if (c < 0x20) return jp_fail(jp, "control character in string");
        if (c != '\\') {
            if (mica_buf_append_u8(out, c) != MICA_OK)
                return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
            jp->pos++;
            continue;
        }
        jp->pos++;
        if (jp->pos >= jp->len) return jp_fail(jp, "truncated escape");
        char e = jp->p[jp->pos++];
        char decoded = 0;
        switch (e) {
            case '"':  decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case '/':  decoded = '/'; break;
            case 'b':  decoded = '\b'; break;
            case 'f':  decoded = '\f'; break;
            case 'n':  decoded = '\n'; break;
            case 'r':  decoded = '\r'; break;
            case 't':  decoded = '\t'; break;
            case 'u': {
                uint32_t cp = 0;
                if (jp_hex4(jp, &cp) != MICA_OK) return MICA_ERR_INVALID_ARG;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    /* surrogate pair */
                    if (jp->pos + 2 <= jp->len && jp->p[jp->pos] == '\\' &&
                        jp->p[jp->pos + 1] == 'u') {
                        jp->pos += 2;
                        uint32_t lo = 0;
                        if (jp_hex4(jp, &lo) != MICA_OK) return MICA_ERR_INVALID_ARG;
                        if (lo < 0xDC00 || lo > 0xDFFF) return jp_fail(jp, "bad surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else {
                        return jp_fail(jp, "unpaired surrogate");
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return jp_fail(jp, "unpaired surrogate");
                }
                if (utf8_append(out, cp) != MICA_OK)
                    return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
                continue;
            }
            default:
                return jp_fail(jp, "unknown escape");
        }
        if (mica_buf_append_u8(out, (uint8_t)decoded) != MICA_OK)
            return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
    }
}

static int jp_number(jparser *jp, mica_value *out) {
    size_t start = jp->pos;
    int is_float = 0;
    if (jp->pos < jp->len && jp->p[jp->pos] == '-') jp->pos++;
    size_t int_start = jp->pos;
    while (jp->pos < jp->len && jp->p[jp->pos] >= '0' && jp->p[jp->pos] <= '9') jp->pos++;
    size_t int_digits = jp->pos - int_start;
    if (int_digits == 0) return jp_fail(jp, "number without digits");
    if (int_digits > 1 && jp->p[int_start] == '0')
        return jp_fail(jp, "leading zero in number");
    if (jp->pos < jp->len && jp->p[jp->pos] == '.') {
        is_float = 1;
        jp->pos++;
        size_t fs = jp->pos;
        while (jp->pos < jp->len && jp->p[jp->pos] >= '0' && jp->p[jp->pos] <= '9') jp->pos++;
        if (jp->pos == fs) return jp_fail(jp, "number with an empty fraction");
    }
    if (jp->pos < jp->len && (jp->p[jp->pos] == 'e' || jp->p[jp->pos] == 'E')) {
        is_float = 1;
        jp->pos++;
        if (jp->pos < jp->len && (jp->p[jp->pos] == '+' || jp->p[jp->pos] == '-')) jp->pos++;
        size_t es = jp->pos;
        while (jp->pos < jp->len && jp->p[jp->pos] >= '0' && jp->p[jp->pos] <= '9') jp->pos++;
        if (jp->pos == es) return jp_fail(jp, "number with an empty exponent");
    }
    size_t nlen = jp->pos - start;
    char tmp[64];
    if (nlen >= sizeof(tmp)) {
        /* Very long literal: fall back to a double via strtod on a copy. */
        char *heap = mica_strndup(jp->p + start, nlen);
        if (!heap) return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
        double d = strtod(heap, NULL);
        mica_mfree(heap);
        *out = mica_value_double(d);
        return MICA_OK;
    }
    memcpy(tmp, jp->p + start, nlen);
    tmp[nlen] = '\0';

    if (!is_float) {
        errno = 0;
        char *endp = NULL;
        if (tmp[0] == '-') {
            long long v = strtoll(tmp, &endp, 10);
            if (errno == 0 && endp && *endp == '\0') {
                *out = mica_value_int((int64_t)v);
                return MICA_OK;
            }
        } else {
            unsigned long long v = strtoull(tmp, &endp, 10);
            if (errno == 0 && endp && *endp == '\0') {
                if (v <= (unsigned long long)INT64_MAX)
                    *out = mica_value_int((int64_t)v);
                else
                    *out = mica_value_uint((uint64_t)v);
                return MICA_OK;
            }
        }
    }
    *out = mica_value_double(strtod(tmp, NULL));
    return MICA_OK;
}

static int jp_value(jparser *jp, mica_value *out);

static int jp_array(jparser *jp, mica_value *out) {
    if (jp_expect(jp, '[') != MICA_OK) return MICA_ERR_INVALID_ARG;
    mica_value arr = mica_value_array(0);
    jp_skip_ws(jp);
    char c;
    if (jp_peek(jp, &c) == MICA_OK && c == ']') {
        jp->pos++;
        *out = arr;
        return MICA_OK;
    }
    for (;;) {
        mica_value item;
        memset(&item, 0, sizeof(item));
        int rc = jp_value(jp, &item);
        if (rc != MICA_OK) {
            mica_value_free(&arr);
            return rc;
        }
        rc = mica_value_array_append(&arr, &item);
        mica_value_free(&item);
        if (rc != MICA_OK) {
            mica_value_free(&arr);
            return mica_err_set(jp->err, rc, "out of memory");
        }
        jp_skip_ws(jp);
        if (jp_peek(jp, &c) != MICA_OK) {
            mica_value_free(&arr);
            return jp_fail(jp, "unterminated array");
        }
        if (c == ',') {
            jp->pos++;
            continue;
        }
        if (c == ']') {
            jp->pos++;
            *out = arr;
            return MICA_OK;
        }
        mica_value_free(&arr);
        return jp_fail(jp, "expected ',' or ']'");
    }
}

static int jp_object(jparser *jp, mica_value *out) {
    if (jp_expect(jp, '{') != MICA_OK) return MICA_ERR_INVALID_ARG;
    mica_value obj = mica_value_object();
    jp_skip_ws(jp);
    char c;
    if (jp_peek(jp, &c) == MICA_OK && c == '}') {
        jp->pos++;
        *out = obj;
        return MICA_OK;
    }
    for (;;) {
        jp_skip_ws(jp);
        mica_buf key;
        mica_buf_init(&key);
        int rc = jp_string(jp, &key);
        if (rc != MICA_OK) {
            mica_buf_free(&key);
            mica_value_free(&obj);
            return rc;
        }
        if (key.len == 0 || key.len > MICA_MAX_FIELD_NAME ||
            memchr(key.data, '\0', key.len)) {
            mica_buf_free(&key);
            mica_value_free(&obj);
            return jp_fail(jp, "invalid field name");
        }
        rc = jp_expect(jp, ':');
        if (rc != MICA_OK) {
            mica_buf_free(&key);
            mica_value_free(&obj);
            return rc;
        }
        mica_value val;
        memset(&val, 0, sizeof(val));
        rc = jp_value(jp, &val);
        if (rc != MICA_OK) {
            mica_buf_free(&key);
            mica_value_free(&obj);
            return rc;
        }
        /* Duplicate keys: the last one wins, like most JSON consumers. */
        int replaced = 0;
        for (size_t i = 0; i < obj.v.object.count; i++) {
            mica_field *f = &obj.v.object.fields[i];
            if (f->key_len == key.len && memcmp(f->key, key.data, key.len) == 0) {
                mica_value_free(&f->value);
                f->value = val;
                replaced = 1;
                break;
            }
        }
        if (!replaced) {
            char *kname = mica_strndup((const char *)key.data, key.len);
            if (!kname) {
                mica_buf_free(&key);
                mica_value_free(&val);
                mica_value_free(&obj);
                return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
            }
            /* Append by hand so the parsed value is moved, not copied. */
            size_t n = obj.v.object.count;
            mica_field *fields =
                (mica_field *)mica_realloc(obj.v.object.fields, (n + 1) * sizeof(mica_field));
            if (!fields) {
                mica_mfree(kname);
                mica_buf_free(&key);
                mica_value_free(&val);
                mica_value_free(&obj);
                return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
            }
            obj.v.object.fields = fields;
            fields[n].key = kname;
            fields[n].key_len = key.len;
            fields[n].value = val;
            obj.v.object.count = n + 1;
        }
        mica_buf_free(&key);
        jp_skip_ws(jp);
        if (jp_peek(jp, &c) != MICA_OK) {
            mica_value_free(&obj);
            return jp_fail(jp, "unterminated object");
        }
        if (c == ',') {
            jp->pos++;
            continue;
        }
        if (c == '}') {
            jp->pos++;
            *out = obj;
            return MICA_OK;
        }
        mica_value_free(&obj);
        return jp_fail(jp, "expected ',' or '}'");
    }
}

/* Recognise the {"$binary": ...} and {"$date": ...} wrappers. */
static int jp_special(jparser *jp, mica_value *out) {
    size_t save = jp->pos;
    if (jp_expect(jp, '{') != MICA_OK) {
        jp->pos = save;
        return MICA_ERR_INVALID_ARG;
    }
    jp_skip_ws(jp);
    mica_buf key;
    mica_buf_init(&key);
    int rc = jp_string(jp, &key);
    if (rc != MICA_OK) {
        mica_buf_free(&key);
        jp->pos = save;
        return MICA_ERR_INVALID_ARG;
    }
    if (jp_expect(jp, ':') != MICA_OK) {
        mica_buf_free(&key);
        jp->pos = save;
        return MICA_ERR_INVALID_ARG;
    }
    int is_binary = (key.len == 7 && memcmp(key.data, "$binary", 7) == 0);
    int is_date = (key.len == 5 && memcmp(key.data, "$date", 5) == 0);
    mica_buf_free(&key);
    if (!is_binary && !is_date) {
        jp->pos = save;
        return MICA_ERR_INVALID_ARG;
    }
    mica_value inner;
    memset(&inner, 0, sizeof(inner));
    rc = jp_value(jp, &inner);
    if (rc != MICA_OK) {
        jp->pos = save;
        return rc;
    }
    jp_skip_ws(jp);
    char c;
    if (jp_peek(jp, &c) != MICA_OK || c != '}') {
        mica_value_free(&inner);
        jp->pos = save;
        return MICA_ERR_INVALID_ARG;
    }
    jp->pos++;
    if (is_binary) {
        if (inner.type != MICA_TYPE_STRING) {
            mica_value_free(&inner);
            jp->pos = save;
            return MICA_ERR_INVALID_ARG;
        }
        mica_buf raw;
        mica_buf_init(&raw);
        rc = b64_decode(inner.v.bytes.ptr, inner.v.bytes.len, &raw);
        mica_value_free(&inner);
        if (rc != MICA_OK) {
            mica_buf_free(&raw);
            jp->pos = save;
            return jp_fail(jp, "invalid base64 in $binary");
        }
        *out = mica_value_binary(raw.data, raw.len);
        mica_buf_free(&raw);
        return MICA_OK;
    }
    /* $date */
    int64_t ms = 0;
    if (inner.type == MICA_TYPE_INT || inner.type == MICA_TYPE_TIMESTAMP)
        ms = inner.v.i64;
    else if (inner.type == MICA_TYPE_UINT)
        ms = (int64_t)inner.v.u64;
    else if (inner.type == MICA_TYPE_DOUBLE)
        ms = (int64_t)inner.v.f64;
    else {
        mica_value_free(&inner);
        jp->pos = save;
        return MICA_ERR_INVALID_ARG;
    }
    mica_value_free(&inner);
    *out = mica_value_timestamp(ms);
    return MICA_OK;
}

static int jp_value(jparser *jp, mica_value *out) {
    if (jp->depth > MICA_MAX_DEPTH)
        return jp_fail(jp, "JSON nesting too deep");
    jp_skip_ws(jp);
    if (jp->pos >= jp->len) return jp_fail(jp, "unexpected end of input");
    char c = jp->p[jp->pos];
    memset(out, 0, sizeof(*out));
    switch (c) {
        case '{': {
            mica_value special;
            memset(&special, 0, sizeof(special));
            if (jp_special(jp, &special) == MICA_OK) {
                *out = special;
                return MICA_OK;
            }
            jp->depth++;
            int rc = jp_object(jp, out);
            jp->depth--;
            return rc;
        }
        case '[':
            jp->depth++;
            {
                int rc = jp_array(jp, out);
                jp->depth--;
                return rc;
            }
        case '"': {
            mica_buf s;
            mica_buf_init(&s);
            int rc = jp_string(jp, &s);
            if (rc != MICA_OK) {
                mica_buf_free(&s);
                return rc;
            }
            *out = mica_value_string_n((const char *)s.data, s.len);
            mica_buf_free(&s);
            if (out->type == MICA_TYPE_NULL && s.len != 0)
                return mica_err_set(jp->err, MICA_ERR_NOMEM, "out of memory");
            return MICA_OK;
        }
        case 't':
            if (jp->len - jp->pos >= 4 && memcmp(jp->p + jp->pos, "true", 4) == 0) {
                jp->pos += 4;
                *out = mica_value_bool(1);
                return MICA_OK;
            }
            return jp_fail(jp, "invalid literal");
        case 'f':
            if (jp->len - jp->pos >= 5 && memcmp(jp->p + jp->pos, "false", 5) == 0) {
                jp->pos += 5;
                *out = mica_value_bool(0);
                return MICA_OK;
            }
            return jp_fail(jp, "invalid literal");
        case 'n':
            if (jp->len - jp->pos >= 4 && memcmp(jp->p + jp->pos, "null", 4) == 0) {
                jp->pos += 4;
                *out = mica_value_null();
                return MICA_OK;
            }
            return jp_fail(jp, "invalid literal");
        default:
            if (c == '-' || (c >= '0' && c <= '9')) return jp_number(jp, out);
            return jp_fail(jp, "unexpected character");
    }
}

int mica_json_parse_doc(const char *text, size_t len, mica_doc **out, mica_err *err) {
    if (!text || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    *out = NULL;
    jparser jp = {text, len, 0, 0, err};
    jp_skip_ws(&jp);
    char c;
    if (jp_peek(&jp, &c) != MICA_OK || c != '{')
        return mica_err_set(err, MICA_ERR_INVALID_ARG,
                            "a document must be a JSON object");
    mica_value v;
    memset(&v, 0, sizeof(v));
    int rc = jp_value(&jp, &v);
    if (rc != MICA_OK) {
        mica_value_free(&v);
        return rc;
    }
    jp_skip_ws(&jp);
    if (jp.pos != jp.len) {
        mica_value_free(&v);
        return mica_err_set(err, MICA_ERR_INVALID_ARG,
                            "trailing data after the JSON document");
    }
    if (v.type != MICA_TYPE_OBJECT) {
        mica_value_free(&v);
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "a document must be a JSON object");
    }
    mica_doc *doc = mica_doc_new();
    if (!doc) {
        mica_value_free(&v);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    doc->fields = v.v.object.fields;
    doc->count = v.v.object.count;
    doc->cap = v.v.object.count;
    *out = doc;
    return MICA_OK;
}

int mica_doc_from_json(const char *json, size_t len, mica_doc **out, mica_err *err) {
    return mica_json_parse_doc(json, len, out, err);
}

/* =========================================================================
 * Serialiser
 * ====================================================================== */

static int write_string(const char *s, size_t len, mica_buf *out) {
    if (mica_buf_append_u8(out, '"') != MICA_OK) return MICA_ERR_NOMEM;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  if (mica_buf_append(out, "\\\"", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            case '\\': if (mica_buf_append(out, "\\\\", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            case '\b': if (mica_buf_append(out, "\\b", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            case '\f': if (mica_buf_append(out, "\\f", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            case '\n': if (mica_buf_append(out, "\\n", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            case '\r': if (mica_buf_append(out, "\\r", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            case '\t': if (mica_buf_append(out, "\\t", 2) != MICA_OK) return MICA_ERR_NOMEM; break;
            default:
                if (c < 0x20) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", c);
                    if (mica_buf_append(out, esc, 6) != MICA_OK) return MICA_ERR_NOMEM;
                } else {
                    if (mica_buf_append_u8(out, c) != MICA_OK) return MICA_ERR_NOMEM;
                }
        }
    }
    if (mica_buf_append_u8(out, '"') != MICA_OK) return MICA_ERR_NOMEM;
    return MICA_OK;
}

/* Shortest representation that reads back as the same double. */
static int write_double(double d, mica_buf *out) {
    char tmp[40];
    for (int prec = 15; prec <= 17; prec++) {
        snprintf(tmp, sizeof(tmp), "%.*g", prec, d);
        if (strtod(tmp, NULL) == d) break;
    }
    return mica_buf_append_str(out, tmp);
}

int mica_json_write_value(const mica_value *v, mica_buf *out, mica_err *err) {
    if (!v) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null value");
    char tmp[32];
    switch (v->type) {
        case MICA_TYPE_NULL:
            return mica_buf_append(out, "null", 4);
        case MICA_TYPE_BOOL:
            return v->v.boolean ? mica_buf_append(out, "true", 4)
                                : mica_buf_append(out, "false", 5);
        case MICA_TYPE_INT:
            snprintf(tmp, sizeof(tmp), "%lld", (long long)v->v.i64);
            return mica_buf_append_str(out, tmp);
        case MICA_TYPE_UINT:
            snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v->v.u64);
            return mica_buf_append_str(out, tmp);
        case MICA_TYPE_DOUBLE:
            return write_double(v->v.f64, out);
        case MICA_TYPE_STRING:
            return write_string(v->v.bytes.ptr, v->v.bytes.len, out);
        case MICA_TYPE_BINARY: {
            if (mica_buf_append(out, "{\"$binary\":\"", sizeof("{\"$binary\":\"") - 1) != MICA_OK)
                goto oom;
            if (b64_encode((const uint8_t *)v->v.bytes.ptr, v->v.bytes.len, out) != MICA_OK)
                goto oom;
            return mica_buf_append(out, "\"}", 2);
        }
        case MICA_TYPE_TIMESTAMP:
            snprintf(tmp, sizeof(tmp), "{\"$date\":%lld}", (long long)v->v.i64);
            return mica_buf_append_str(out, tmp);
        case MICA_TYPE_ARRAY: {
            if (mica_buf_append_u8(out, '[') != MICA_OK) goto oom;
            for (size_t i = 0; i < v->v.array.count; i++) {
                if (i && mica_buf_append_u8(out, ',') != MICA_OK) goto oom;
                int rc = mica_json_write_value(&v->v.array.items[i], out, err);
                if (rc != MICA_OK) return rc;
            }
            return mica_buf_append_u8(out, ']');
        }
        case MICA_TYPE_OBJECT: {
            if (mica_buf_append_u8(out, '{') != MICA_OK) goto oom;
            for (size_t i = 0; i < v->v.object.count; i++) {
                const mica_field *f = &v->v.object.fields[i];
                if (i && mica_buf_append_u8(out, ',') != MICA_OK) goto oom;
                if (write_string(f->key, f->key_len, out) != MICA_OK) goto oom;
                if (mica_buf_append_u8(out, ':') != MICA_OK) goto oom;
                int rc = mica_json_write_value(&f->value, out, err);
                if (rc != MICA_OK) return rc;
            }
            return mica_buf_append_u8(out, '}');
        }
        default:
            return mica_err_set(err, MICA_ERR_INVALID_ARG, "unknown value type");
    }
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory writing JSON");
}

int mica_json_write_doc(const mica_doc *doc, mica_buf *out, mica_err *err) {
    if (!doc || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (mica_buf_append_u8(out, '{') != MICA_OK) goto oom;
    for (size_t i = 0; i < doc->count; i++) {
        const mica_field *f = &doc->fields[i];
        if (i && mica_buf_append_u8(out, ',') != MICA_OK) goto oom;
        if (write_string(f->key, f->key_len, out) != MICA_OK) goto oom;
        if (mica_buf_append_u8(out, ':') != MICA_OK) goto oom;
        int rc = mica_json_write_value(&f->value, out, err);
        if (rc != MICA_OK) return rc;
    }
    if (mica_buf_append_u8(out, '}') != MICA_OK) goto oom;
    return MICA_OK;
oom:
    return mica_err_set(err, MICA_ERR_NOMEM, "out of memory writing JSON");
}

int mica_doc_to_json(const mica_doc *doc, char **out, size_t *len, mica_err *err) {
    if (!doc || !out) return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    mica_buf buf;
    mica_buf_init(&buf);
    int rc = mica_json_write_doc(doc, &buf, err);
    if (rc == MICA_OK && mica_buf_append_u8(&buf, 0) != MICA_OK)
        rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    if (rc != MICA_OK) {
        mica_buf_free(&buf);
        return rc;
    }
    void *data = NULL;
    size_t dlen = 0;
    mica_buf_detach(&buf, &data, &dlen);
    *out = (char *)data;
    if (len) *len = dlen - 1; /* without the terminator */
    return MICA_OK;
}

/* =========================================================================
 * Import and export
 * ====================================================================== */

/* Is this byte string printable UTF-8?  Used to decide whether a primary
 * key can be written as a JSON string. */
static int looks_like_text(const uint8_t *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c < 0x20) return 0;
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t need;
        uint32_t cp;
        if ((c & 0xE0) == 0xC0) { need = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { need = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; cp = c & 0x07; }
        else return 0;
        if (i + need >= len) return 0; /* continuation bytes are missing */
        for (size_t k = 1; k <= need; k++) {
            uint8_t cc = s[i + k];
            if ((cc & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (cp > 0x10FFFF) return 0;
        i += need + 1;
    }
    return 1;
}

int mica_export_json(mica_db *db, const char *collection, const char *path,
                     mica_err *err) {
    if (!db || !collection || !path)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    mica_cursor *cur = NULL;
    int rc = mica_scan(db, collection, &cur, err);
    if (rc != MICA_OK) return rc;

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        mica_cursor_close(cur);
        return mica_err_set(err, MICA_ERR_IO, "cannot create '%s'", path);
    }
    mica_key key;
    mica_doc *doc = NULL;
    while ((rc = mica_cursor_next(cur, &key, &doc, err)) == MICA_OK) {
        mica_doc *out = mica_doc_clone(doc);
        mica_doc_free(doc);
        if (!out) {
            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            break;
        }
        /* The primary key travels in "_id" so the export round-trips. */
        mica_value idv;
        if (looks_like_text((const uint8_t *)key.ptr, key.len)) {
            idv = mica_value_string_n((const char *)key.ptr, key.len);
        } else {
            idv = mica_value_binary(key.ptr, key.len);
        }
        if (mica_doc_set(out, "_id", &idv) != MICA_OK) {
            mica_value_free(&idv);
            mica_doc_free(out);
            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
            break;
        }
        mica_value_free(&idv);
        mica_buf line;
        mica_buf_init(&line);
        rc = mica_json_write_doc(out, &line, err);
        mica_doc_free(out);
        if (rc == MICA_OK) rc = mica_buf_append_u8(&line, '\n');
        if (rc == MICA_OK && fwrite(line.data, 1, line.len, fp) != line.len)
            rc = mica_err_set(err, MICA_ERR_IO, "write to '%s' failed", path);
        mica_buf_free(&line);
        if (rc != MICA_OK) break;
    }
    mica_cursor_close(cur);
    if (rc == MICA_DONE) rc = MICA_OK;
    if (fclose(fp) != 0 && rc == MICA_OK)
        rc = mica_err_set(err, MICA_ERR_IO, "cannot flush '%s'", path);
    return rc;
}

/* Turn a parsed "_id" value into a key.  Returns 0 when the value cannot
 * be used as a key. */
static int id_to_key(const mica_value *v, mica_buf *key) {
    char tmp[48];
    int n = 0;
    switch (v->type) {
        case MICA_TYPE_STRING:
        case MICA_TYPE_BINARY:
            return mica_buf_append(key, v->v.bytes.ptr, v->v.bytes.len) == MICA_OK;
        case MICA_TYPE_INT:
        case MICA_TYPE_TIMESTAMP:
            n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v->v.i64);
            return mica_buf_append(key, tmp, (size_t)n) == MICA_OK;
        case MICA_TYPE_UINT:
            n = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v->v.u64);
            return mica_buf_append(key, tmp, (size_t)n) == MICA_OK;
        case MICA_TYPE_DOUBLE:
            n = snprintf(tmp, sizeof(tmp), "%.17g", v->v.f64);
            return mica_buf_append(key, tmp, (size_t)n) == MICA_OK;
        default:
            return 0;
    }
}

int mica_import_json(mica_db *db, const char *collection, const char *path,
                     size_t *imported, mica_err *err) {
    if (!db || !collection || !path)
        return mica_err_set(err, MICA_ERR_INVALID_ARG, "null argument");
    if (imported) *imported = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return mica_err_set(err, MICA_ERR_IO, "cannot open '%s'", path);
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return mica_err_set(err, MICA_ERR_IO, "cannot read '%s'", path);
    }
    long fsize = ftell(fp);
    if (fsize < 0) {
        fclose(fp);
        return mica_err_set(err, MICA_ERR_IO, "cannot read '%s'", path);
    }
    rewind(fp);
    char *text = (char *)mica_malloc((size_t)fsize + 1);
    if (!text) {
        fclose(fp);
        return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    }
    size_t got = fread(text, 1, (size_t)fsize, fp);
    fclose(fp);
    text[got] = '\0';

    /* Decide between a JSON array and JSON Lines by the first token. */
    size_t i = 0;
    while (i < got && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' ||
                       text[i] == '\r'))
        i++;
    int is_array = (i < got && text[i] == '[');

    int rc = mica_db_lock_write(db, err);
    if (rc != MICA_OK) {
        mica_mfree(text);
        return rc;
    }
    rc = mica_db_write_begin(db, err);
    size_t count = 0;
    if (rc == MICA_OK) {
        mica_coll_meta *m = mica_db_coll_writable(db, collection, strlen(collection), err);
        if (!m) {
            rc = mica_err_set(err, MICA_ERR_NOT_FOUND, "collection '%s' does not exist",
                              collection);
        } else if (is_array) {
            jparser jp = {text + i, got - i, 0, 0, err};
            rc = jp_expect(&jp, '[');
            jp_skip_ws(&jp);
            char c;
            if (rc == MICA_OK && jp_peek(&jp, &c) == MICA_OK && c == ']') {
                jp.pos++;
            } else {
                while (rc == MICA_OK) {
                    mica_value item;
                    memset(&item, 0, sizeof(item));
                    rc = jp_value(&jp, &item);
                    if (rc != MICA_OK) break;
                    if (item.type != MICA_TYPE_OBJECT) {
                        mica_value_free(&item);
                        rc = mica_err_set(err, MICA_ERR_INVALID_ARG,
                                          "import expects JSON objects");
                        break;
                    }
                    /* Take ownership of the parsed object's fields. */
                    mica_doc *doc = mica_doc_new();
                    if (!doc) {
                        mica_value_free(&item);
                        rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                        break;
                    }
                    doc->fields = item.v.object.fields;
                    doc->count = item.v.object.count;
                    doc->cap = item.v.object.count;
                    memset(&item, 0, sizeof(item));
                    mica_buf key;
                    mica_buf_init(&key);
                    const mica_value *idv = mica_doc_lookup(doc, "_id", 3);
                    if (idv) {
                        if (!id_to_key(idv, &key))
                            rc = mica_err_set(err, MICA_ERR_INVALID_ARG,
                                              "_id cannot be used as a key");
                    } else {
                        uint8_t rnd[16];
                        mica_random_bytes(rnd, sizeof(rnd));
                        if (mica_buf_append(&key, rnd, sizeof(rnd)) != MICA_OK)
                            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                    }
                    if (rc == MICA_OK) {
                        mica_buf enc;
                        mica_buf_init(&enc);
                        rc = mica_codec_encode_doc(doc, &enc, err);
                        if (rc == MICA_OK)
                            rc = mica_db_record_put(db, m, key.data, key.len, enc.data,
                                                    enc.len, NULL, 0, MICA_WRITE_UPSERT,
                                                    err);
                        mica_buf_free(&enc);
                    }
                    mica_buf_free(&key);
                    mica_doc_free(doc);
                    if (rc != MICA_OK) break;
                    count++;
                    jp_skip_ws(&jp);
                    if (jp_peek(&jp, &c) != MICA_OK) {
                        rc = mica_err_set(err, MICA_ERR_INVALID_ARG, "unterminated array");
                        break;
                    }
                    if (c == ',') {
                        jp.pos++;
                        continue;
                    }
                    if (c == ']') {
                        jp.pos++;
                        break;
                    }
                    rc = mica_err_set(err, MICA_ERR_INVALID_ARG, "expected ',' or ']'");
                }
            }
        } else {
            /* JSON Lines: one object per non-empty line. */
            size_t pos = 0;
            while (rc == MICA_OK && pos < got) {
                size_t end = pos;
                while (end < got && text[end] != '\n') end++;
                size_t linelen = end - pos;
                size_t s = pos;
                while (s < pos + linelen && (text[s] == ' ' || text[s] == '\t' ||
                                             text[s] == '\r'))
                    s++;
                if (linelen > 0 && s < pos + linelen) {
                    mica_doc *doc = NULL;
                    rc = mica_json_parse_doc(text + s, pos + linelen - s, &doc, err);
                    if (rc != MICA_OK) break;
                    mica_buf key;
                    mica_buf_init(&key);
                    const mica_value *idv = mica_doc_lookup(doc, "_id", 3);
                    if (idv) {
                        if (!id_to_key(idv, &key))
                            rc = mica_err_set(err, MICA_ERR_INVALID_ARG,
                                              "_id cannot be used as a key");
                    } else {
                        uint8_t rnd[16];
                        mica_random_bytes(rnd, sizeof(rnd));
                        if (mica_buf_append(&key, rnd, sizeof(rnd)) != MICA_OK)
                            rc = mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
                    }
                    if (rc == MICA_OK) {
                        mica_buf enc;
                        mica_buf_init(&enc);
                        rc = mica_codec_encode_doc(doc, &enc, err);
                        if (rc == MICA_OK)
                            rc = mica_db_record_put(db, m, key.data, key.len, enc.data,
                                                    enc.len, NULL, 0, MICA_WRITE_UPSERT,
                                                    err);
                        mica_buf_free(&enc);
                    }
                    mica_buf_free(&key);
                    mica_doc_free(doc);
                    if (rc != MICA_OK) break;
                    count++;
                }
                pos = end + 1;
            }
        }
        if (rc == MICA_OK) {
            rc = mica_db_commit_internal(db, err);
        } else {
            /* Nothing is written unless the whole import succeeds. */
            mica_db_rollback_internal(db);
        }
    }
    mica_db_unlock(db);
    mica_mfree(text);
    if (rc == MICA_OK && imported) *imported = count;
    return rc;
}
