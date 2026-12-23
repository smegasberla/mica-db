/* test_document.c - values, documents, ordering, codec, JSON. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

static void test_value_types(void) {
    mica_value v = mica_value_null();
    T_EQ(v.type, MICA_TYPE_NULL);
    v = mica_value_bool(1);
    T_EQ(v.type, MICA_TYPE_BOOL);
    T_EQ(v.v.boolean, 1);
    v = mica_value_int(-42);
    T_EQ(v.type, MICA_TYPE_INT);
    T_EQ(v.v.i64, -42);
    v = mica_value_uint(18446744073709551615ULL);
    T_EQ(v.type, MICA_TYPE_UINT);
    T_ASSERT(v.v.u64 == 18446744073709551615ULL);
    v = mica_value_double(1.5);
    T_EQ(v.type, MICA_TYPE_DOUBLE);
    T_ASSERT(v.v.f64 == 1.5);
    v = mica_value_timestamp(1700000000000LL);
    T_EQ(v.type, MICA_TYPE_TIMESTAMP);
    v = mica_value_string("hello");
    T_EQ(v.type, MICA_TYPE_STRING);
    T_EQ(v.v.bytes.len, 5);
    mica_value_free(&v);
    T_EQ(v.type, MICA_TYPE_NULL);
}

static void test_binary_values(void) {
    const unsigned char raw[] = {0, 1, 2, 0, 255, 0};
    mica_value v = mica_value_binary(raw, sizeof(raw));
    T_EQ(v.type, MICA_TYPE_BINARY);
    T_EQ(v.v.bytes.len, (long long)sizeof(raw));
    T_ASSERT(memcmp(v.v.bytes.ptr, raw, sizeof(raw)) == 0);
    mica_value_free(&v);

    mica_value empty = mica_value_binary(NULL, 0);
    T_EQ(empty.v.bytes.len, 0);
    mica_value_free(&empty);
}

static void test_containers(void) {
    mica_value arr = mica_value_array(3);
    T_EQ(arr.type, MICA_TYPE_ARRAY);
    T_EQ(arr.v.array.count, 3);
    mica_value one = mica_value_int(1);
    T_OK(mica_value_array_set(&arr, 0, &one));
    T_OK(mica_value_array_set(&arr, 2, &one));
    T_OK(mica_value_array_append(&arr, &one));
    T_EQ(arr.v.array.count, 4);
    T_ERR(mica_value_array_set(&arr, 99, &one), MICA_ERR_INVALID_ARG);
    mica_value_free(&one);

    mica_value obj = mica_value_object();
    mica_value s = mica_value_string("x");
    T_OK(mica_value_object_set(&obj, "k", &s));
    T_OK(mica_value_object_set(&obj, "k", &s)); /* replace in place */
    T_EQ(obj.v.object.count, 1);
    mica_value_free(&s);
    mica_value_free(&arr);
    mica_value_free(&obj);
}

static void test_document_basics(void) {
    mica_doc *d = mica_doc_new();
    T_ASSERT(d != NULL);
    T_EQ(mica_doc_count(d), 0);
    mica_value v = mica_value_string("alice");
    T_OK(mica_doc_set(d, "name", &v));
    mica_value_free(&v);
    v = mica_value_int(30);
    T_OK(mica_doc_set(d, "age", &v));
    mica_value_free(&v);
    T_EQ(mica_doc_count(d), 2);
    T_STR(mica_doc_key_at(d, 0), "name");
    T_STR(mica_doc_key_at(d, 1), "age");

    /* replacing keeps the position */
    v = mica_value_string("bob");
    T_OK(mica_doc_set(d, "name", &v));
    mica_value_free(&v);
    T_EQ(mica_doc_count(d), 2);
    T_STR(mica_doc_key_at(d, 0), "name");
    const mica_value *got = mica_doc_get(d, "name");
    T_ASSERT(got && strcmp(got->v.bytes.ptr, "bob") == 0);

    T_OK(mica_doc_remove(d, "age"));
    T_EQ(mica_doc_count(d), 1);
    T_ERR(mica_doc_remove(d, "age"), MICA_ERR_NOT_FOUND);
    T_ASSERT(mica_doc_get(d, "age") == NULL);

    mica_doc *clone = mica_doc_clone(d);
    T_ASSERT(clone != NULL);
    T_EQ(mica_doc_count(clone), 1);
    mica_doc_free(clone);
    mica_doc_free(d);
}

static void test_nested_paths(void) {
    mica_doc *d = mica_doc_new();
    mica_value v = mica_value_string("Rome");
    T_OK(mica_doc_set_path(d, "profile.address.city", &v));
    mica_value_free(&v);
    v = mica_value_int(7);
    T_OK(mica_doc_set_path(d, "profile.rank", &v));
    mica_value_free(&v);

    const mica_value *city = mica_doc_get_path(d, "profile.address.city");
    T_ASSERT(city && city->type == MICA_TYPE_STRING);
    T_STR(city->v.bytes.ptr, "Rome");
    const mica_value *rank = mica_doc_get_path(d, "profile.rank");
    T_ASSERT(rank && rank->v.i64 == 7);
    T_ASSERT(mica_doc_get_path(d, "profile.missing") == NULL);
    T_ASSERT(mica_doc_get_path(d, "missing.city") == NULL);

    /* arrays are addressed by index */
    mica_value arr = mica_value_array(2);
    mica_value a = mica_value_string("first");
    T_OK(mica_value_array_set(&arr, 0, &a));
    mica_value_free(&a);
    T_OK(mica_doc_set(d, "tags", &arr));
    mica_value_free(&arr);
    const mica_value *t0 = mica_doc_get_path(d, "tags.0");
    T_ASSERT(t0 && strcmp(t0->v.bytes.ptr, "first") == 0);
    T_ASSERT(mica_doc_get_path(d, "tags.5") == NULL);
    T_ASSERT(mica_doc_get_path(d, "tags.x") == NULL);
    mica_doc_free(d);
}

static void test_value_ordering(void) {
    mica_value null = mica_value_null(), t = mica_value_bool(1), f = mica_value_bool(0);
    mica_value i1 = mica_value_int(1), i2 = mica_value_int(2);
    mica_value d2 = mica_value_double(2.0), d15 = mica_value_double(1.5);
    mica_value s1 = mica_value_string("a"), s2 = mica_value_string("b");
    mica_value b = mica_value_binary("a", 1);

    T_ASSERT(mica_value_compare(&null, &f) < 0);
    T_ASSERT(mica_value_compare(&f, &t) < 0);
    T_ASSERT(mica_value_compare(&t, &i1) < 0);
    T_ASSERT(mica_value_compare(&i1, &i2) < 0);
    T_ASSERT(mica_value_compare(&i1, &d15) < 0);
    T_ASSERT(mica_value_compare(&i2, &d2) == 0); /* 2 == 2.0 */
    T_ASSERT(mica_value_compare(&i1, &s1) < 0);
    T_ASSERT(mica_value_compare(&s1, &s2) < 0);
    T_ASSERT(mica_value_compare(&s1, &b) < 0);

    /* integers keep full precision where doubles cannot */
    mica_value big1 = mica_value_int(9007199254740993LL);
    mica_value big2 = mica_value_int(9007199254740992LL);
    T_ASSERT(mica_value_compare(&big2, &big1) < 0);
    mica_value neg = mica_value_int(-5);
    T_ASSERT(mica_value_compare(&neg, &i1) < 0);

    /* extreme values */
    mica_value imin = mica_value_int(INT64_MIN), imax = mica_value_int(INT64_MAX);
    mica_value umax = mica_value_uint(UINT64_MAX);
    T_ASSERT(mica_value_compare(&imin, &imax) < 0);
    T_ASSERT(mica_value_compare(&imax, &umax) < 0);
    mica_value inf = mica_value_double(1.0 / 0.0);
    T_ASSERT(mica_value_compare(&umax, &inf) < 0);

    mica_value_free(&null); mica_value_free(&t); mica_value_free(&f);
    mica_value_free(&i1); mica_value_free(&i2); mica_value_free(&d2);
    mica_value_free(&d15); mica_value_free(&s1); mica_value_free(&s2);
    mica_value_free(&b); mica_value_free(&big1); mica_value_free(&big2);
    mica_value_free(&neg); mica_value_free(&imin); mica_value_free(&imax);
    mica_value_free(&umax); mica_value_free(&inf);
}

static void test_codec_roundtrip(void) {
    mica_doc *d = mica_doc_new();
    mica_value v = mica_value_string("x");
    mica_doc_set(d, "s", &v);
    mica_value_free(&v);
    v = mica_value_int(-7);
    mica_doc_set(d, "i", &v);
    mica_value_free(&v);
    v = mica_value_uint(12345678901234567890ULL);
    mica_doc_set(d, "u", &v);
    mica_value_free(&v);
    v = mica_value_double(0.125);
    mica_doc_set(d, "d", &v);
    mica_value_free(&v);
    v = mica_value_null();
    mica_doc_set(d, "n", &v);
    mica_value_free(&v);
    v = mica_value_bool(0);
    mica_doc_set(d, "b", &v);
    mica_value_free(&v);
    v = mica_value_binary("\0\1\2", 3);
    mica_doc_set(d, "bin", &v);
    mica_value_free(&v);
    v = mica_value_array(2);
    mica_value item = mica_value_string("in");
    mica_value_array_set(&v, 1, &item);
    mica_value_free(&item);
    mica_doc_set(d, "arr", &v);
    mica_value_free(&v);
    v = mica_value_object();
    item = mica_value_int(9);
    mica_value_object_set(&v, "deep", &item);
    mica_value_free(&item);
    mica_doc_set(d, "obj", &v);
    mica_value_free(&v);

    void *data = NULL;
    size_t len = 0;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_doc_encode(d, &data, &len, &err));
    T_ASSERT(data != NULL && len > 0);

    mica_doc *back = NULL;
    T_OK(mica_doc_decode(data, len, &back, &err));
    T_EQ(mica_doc_count(back), mica_doc_count(d));
    for (size_t i = 0; i < mica_doc_count(d); i++) {
        const char *k = mica_doc_key_at(d, i);
        const mica_value *a = mica_doc_value_at(d, i);
        const mica_value *b = mica_doc_get(back, k);
        T_ASSERT(b != NULL);
        if (b) T_EQ(mica_value_compare(a, b), 0);
    }
    /* field order survives */
    T_STR(mica_doc_key_at(back, 0), "s");
    T_STR(mica_doc_key_at(back, 8), "obj");

    mica_doc_free(back);
    mica_free(data);
    mica_doc_free(d);
}

static void test_codec_rejects_garbage(void) {
    mica_err err;
    mica_err_clear(&err);
    mica_doc *src = mica_test_doc("x", 1, 1);
    void *data = NULL;
    size_t len = 0;
    T_OK(mica_doc_encode(src, &data, &len, &err));
    T_ASSERT(data != NULL && len > 5);
    mica_doc *d = NULL;

    T_ERR(mica_doc_decode(NULL, 0, &d, &err), MICA_ERR_INVALID_ARG);
    T_ERR(mica_doc_decode(data, 0, &d, &err), MICA_ERR_CORRUPT);
    T_ASSERT(d == NULL);

    /* every proper prefix must be rejected, never read out of bounds */
    for (size_t cut = 1; cut < len; cut++) {
        d = NULL;
        int rc = mica_doc_decode(data, cut, &d, &err);
        if (rc == MICA_OK) {
            mica_test_fail(__FILE__, __LINE__, "accepted a buffer truncated to %zu", cut);
            mica_doc_free(d);
        }
    }

    /* trailing bytes */
    uint8_t *padded = (uint8_t *)malloc(len + 1);
    memcpy(padded, data, len);
    padded[len] = 0;
    d = NULL;
    T_ASSERT(mica_doc_decode(padded, len + 1, &d, &err) != MICA_OK);
    free(padded);

    /* an unsupported format version */
    uint8_t *ver = (uint8_t *)malloc(len);
    memcpy(ver, data, len);
    ver[0] = 99;
    d = NULL;
    T_ERR(mica_doc_decode(ver, len, &d, &err), MICA_ERR_VERSION);
    free(ver);

    /* an absurd field count with no fields behind it */
    uint8_t huge[5] = {1, 0xff, 0xff, 0xff, 0xff};
    d = NULL;
    T_ASSERT(mica_doc_decode(huge, sizeof(huge), &d, &err) != MICA_OK);

    /* flipping any single byte must never crash and must never produce a
     * document that claims more fields than the buffer can hold */
    for (size_t i = 0; i < len; i++) {
        uint8_t *copy = (uint8_t *)malloc(len);
        memcpy(copy, data, len);
        copy[i] ^= 0xff;
        d = NULL;
        if (mica_doc_decode(copy, len, &d, &err) == MICA_OK) {
            if (mica_doc_count(d) > 8)
                mica_test_fail(__FILE__, __LINE__, "byte %zu produced %zu fields", i,
                               mica_doc_count(d));
            mica_doc_free(d);
        }
        free(copy);
    }

    mica_free(data);
    mica_doc_free(src);
}

static void test_json_roundtrip(void) {
    const char *json = "{\"s\":\"hi\",\"i\":-3,\"d\":1.25,\"b\":true,\"n\":null,"
                       "\"arr\":[1,\"two\",null],\"obj\":{\"k\":[1,2]}}";
    mica_err err;
    mica_err_clear(&err);
    mica_doc *d = NULL;
    T_OK(mica_doc_from_json(json, strlen(json), &d, &err));
    T_EQ(mica_doc_count(d), 7);
    const mica_value *v = mica_doc_get(d, "arr");
    T_ASSERT(v && v->type == MICA_TYPE_ARRAY && v->v.array.count == 3);

    char *out = NULL;
    size_t len = 0;
    T_OK(mica_doc_to_json(d, &out, &len, &err));
    mica_doc *again = NULL;
    T_OK(mica_doc_from_json(out, len, &again, &err));
    T_EQ(mica_doc_count(again), 7);
    for (size_t i = 0; i < mica_doc_count(d); i++) {
        const mica_value *a = mica_doc_value_at(d, i);
        const mica_value *b = mica_doc_get(again, mica_doc_key_at(d, i));
        T_ASSERT(b != NULL);
        if (b) T_EQ(mica_value_compare(a, b), 0);
    }
    mica_free(out);
    mica_doc_free(again);
    mica_doc_free(d);
}

static void test_json_rejects_bad_input(void) {
    static const char *bad[] = {
        "",            "{",           "{\"a\"}",      "{\"a\":}",
        "{\"a\":1,}",  "{a:1}",       "{\"a\":01}",    "{\"a\":1} x",
        "[1,2]",       "{\"a\":tru}", "{\"a\":\"\\q\"}", "{\"a\":1,\"a\":2",
        NULL,
    };
    for (size_t i = 0; bad[i]; i++) {
        mica_err err;
        mica_err_clear(&err);
        mica_doc *d = NULL;
        int rc = mica_doc_from_json(bad[i], strlen(bad[i]), &d, &err);
        if (rc == MICA_OK) {
            mica_test_fail(__FILE__, __LINE__, "accepted bad JSON: %s", bad[i]);
            mica_doc_free(d);
        }
    }
}

static void test_json_binary_and_timestamp(void) {
    mica_doc *d = mica_doc_new();
    mica_value v = mica_value_binary("\x01\x02\x03", 3);
    mica_doc_set(d, "blob", &v);
    mica_value_free(&v);
    v = mica_value_timestamp(1700000000000LL);
    mica_doc_set(d, "when", &v);
    mica_value_free(&v);

    char *json = NULL;
    size_t len = 0;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_doc_to_json(d, &json, &len, &err));
    T_ASSERT(strstr(json, "$binary") != NULL);
    T_ASSERT(strstr(json, "$date") != NULL);

    mica_doc *back = NULL;
    T_OK(mica_doc_from_json(json, len, &back, &err));
    const mica_value *b = mica_doc_get(back, "blob");
    T_ASSERT(b && b->type == MICA_TYPE_BINARY && b->v.bytes.len == 3);
    const mica_value *w = mica_doc_get(back, "when");
    T_ASSERT(w && w->type == MICA_TYPE_TIMESTAMP && w->v.i64 == 1700000000000LL);
    mica_free(json);
    mica_doc_free(back);
    mica_doc_free(d);
}

void mica_tests_document(void) {
    mica_test_register("document.value_types", test_value_types);
    mica_test_register("document.binary_values", test_binary_values);
    mica_test_register("document.containers", test_containers);
    mica_test_register("document.document_basics", test_document_basics);
    mica_test_register("document.nested_paths", test_nested_paths);
    mica_test_register("document.value_ordering", test_value_ordering);
    mica_test_register("document.codec_roundtrip", test_codec_roundtrip);
    mica_test_register("document.codec_rejects_garbage", test_codec_rejects_garbage);
    mica_test_register("document.json_roundtrip", test_json_roundtrip);
    mica_test_register("document.json_rejects_bad_input", test_json_rejects_bad_input);
    mica_test_register("document.json_binary_and_timestamp", test_json_binary_and_timestamp);
}
