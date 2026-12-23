/* test_crud.c - key/value and document operations. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

static mica_db *open_fresh(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    if (mica_open(mica_test_path("test.mica"), &cfg, &db, &err) != MICA_OK) {
        mica_test_fail(__FILE__, __LINE__, "open failed: %s", err.msg);
        return NULL;
    }
    if (mica_collection_create(db, "c", &err) != MICA_OK)
        mica_test_fail(__FILE__, __LINE__, "create failed: %s", err.msg);
    return db;
}

static void test_insert_get_update_delete(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_doc *d = mica_test_doc("alice", 30, 1);
    T_OK(mica_put(db, "c", "k1", 2, d, &err));
    T_ERR(mica_put(db, "c", "k1", 2, d, &err), MICA_ERR_DUPLICATE_KEY);

    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "k1", 2, &got, &err));
    T_ASSERT(got != NULL);
    if (got) {
        const mica_value *v = mica_doc_get(got, "age");
        T_ASSERT(v && v->v.i64 == 30);
        mica_doc_free(got);
    }

    mica_doc *d2 = mica_test_doc("alice2", 31, 0);
    T_OK(mica_update(db, "c", "k1", 2, d2, &err));
    T_ERR(mica_update(db, "c", "nope", 4, d2, &err), MICA_ERR_NOT_FOUND);
    T_OK(mica_get(db, "c", "k1", 2, &got, &err));
    if (got) {
        const mica_value *v = mica_doc_get(got, "name");
        T_ASSERT(v && strcmp(v->v.bytes.ptr, "alice2") == 0);
        mica_doc_free(got);
    }

    T_OK(mica_upsert(db, "c", "k2", 2, d2, &err));
    T_OK(mica_upsert(db, "c", "k2", 2, d, &err));

    T_OK(mica_delete(db, "c", "k1", 2, &err));
    T_ERR(mica_delete(db, "c", "k1", 2, &err), MICA_ERR_NOT_FOUND);
    T_ERR(mica_get(db, "c", "k1", 2, &got, &err), MICA_ERR_NOT_FOUND);
    T_ASSERT(got == NULL);

    int exists = 0;
    T_OK(mica_exists(db, "c", "k2", 2, &exists, &err));
    T_EQ(exists, 1);
    T_OK(mica_exists(db, "c", "k1", 2, &exists, &err));
    T_EQ(exists, 0);

    mica_doc_free(d);
    mica_doc_free(d2);
    T_OK(mica_close(db, &err));
}

static void test_binary_safe_keys(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    const unsigned char k1[] = {0, 1, 2, 0, 3};
    const unsigned char k2[] = {0, 1, 2, 0, 4};
    mica_doc *d = mica_test_doc("x", 1, 1);
    T_OK(mica_put(db, "c", k1, sizeof(k1), d, &err));
    T_OK(mica_put(db, "c", k2, sizeof(k2), d, &err));
    T_OK(mica_put(db, "c", "", 0, d, &err)); /* the empty key is a key */

    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", k1, sizeof(k1), &got, &err));
    T_ASSERT(got != NULL);
    mica_doc_free(got);
    T_OK(mica_get(db, "c", k2, sizeof(k2), &got, &err));
    T_ASSERT(got != NULL);
    mica_doc_free(got);
    T_OK(mica_get(db, "c", "", 0, &got, &err));
    T_ASSERT(got != NULL);
    mica_doc_free(got);

    /* a prefix key must not match a longer one */
    T_ERR(mica_get(db, "c", k1, 3, &got, &err), MICA_ERR_NOT_FOUND);
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 3);
    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_large_values(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    size_t sizes[] = {4000, 40000, 400000, 2000000};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        size_t n = sizes[i];
        char *buf = (char *)malloc(n);
        T_ASSERT(buf != NULL);
        if (!buf) continue;
        for (size_t j = 0; j < n; j++) buf[j] = (char)((j * 31 + i) & 0xff);
        mica_doc *d = mica_doc_new();
        mica_value v = mica_value_binary(buf, n);
        mica_doc_set(d, "blob", &v);
        mica_value_free(&v);
        char key[16];
        snprintf(key, sizeof(key), "big%zu", i);
        T_OK(mica_put(db, "c", key, strlen(key), d, &err));
        mica_doc_free(d);

        mica_doc *got = NULL;
        T_OK(mica_get(db, "c", key, strlen(key), &got, &err));
        T_ASSERT(got != NULL);
        if (got) {
            const mica_value *b = mica_doc_get(got, "blob");
            T_ASSERT(b && b->type == MICA_TYPE_BINARY);
            T_EQ(b->v.bytes.len, (long long)n);
            T_ASSERT(memcmp(b->v.bytes.ptr, buf, n) == 0);
            mica_doc_free(got);
        }
        free(buf);
    }
    /* overwriting a large value must release the old overflow chain */
    mica_doc *small = mica_test_doc("small", 1, 1);
    T_OK(mica_upsert(db, "c", "big0", 4, small, &err));
    T_OK(mica_upsert(db, "c", "big0", 4, small, &err));
    mica_doc_free(small);
    T_OK(mica_close(db, &err));
}

static void test_empty_and_missing_fields(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_doc *d = mica_doc_new();
    mica_value v = mica_value_string("");
    mica_doc_set(d, "empty_string", &v);
    mica_value_free(&v);
    v = mica_value_binary(NULL, 0);
    mica_doc_set(d, "empty_binary", &v);
    mica_value_free(&v);
    v = mica_value_array(0);
    mica_doc_set(d, "empty_array", &v);
    mica_value_free(&v);
    v = mica_value_object();
    mica_doc_set(d, "empty_object", &v);
    mica_value_free(&v);
    T_OK(mica_put(db, "c", "k", 1, d, &err));

    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "k", 1, &got, &err));
    T_ASSERT(got != NULL);
    if (got) {
        const mica_value *s = mica_doc_get(got, "empty_string");
        T_ASSERT(s && s->type == MICA_TYPE_STRING && s->v.bytes.len == 0);
        const mica_value *b = mica_doc_get(got, "empty_binary");
        T_ASSERT(b && b->type == MICA_TYPE_BINARY && b->v.bytes.len == 0);
        const mica_value *a = mica_doc_get(got, "empty_array");
        T_ASSERT(a && a->type == MICA_TYPE_ARRAY && a->v.array.count == 0);
        const mica_value *o = mica_doc_get(got, "empty_object");
        T_ASSERT(o && o->type == MICA_TYPE_OBJECT && o->v.object.count == 0);
        T_ASSERT(mica_doc_get(got, "absent") == NULL);
        mica_doc_free(got);
    }
    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_multiple_collections(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    T_OK(mica_collection_create(db, "users", &err));
    T_OK(mica_collection_create(db, "products", &err));
    T_OK(mica_collection_create(db, "sessions", &err));
    T_ERR(mica_collection_create(db, "users", &err), MICA_ERR_EXISTS);

    mica_doc *d = mica_test_doc("x", 1, 1);
    T_OK(mica_put(db, "users", "same", 4, d, &err));
    T_OK(mica_put(db, "products", "same", 4, d, &err));
    T_ERR(mica_put(db, "nosuch", "same", 4, d, &err), MICA_ERR_NOT_FOUND);
    mica_doc *missing = NULL;
    T_ERR(mica_get(db, "nosuch", "same", 4, &missing, &err), MICA_ERR_NOT_FOUND);
    T_ASSERT(missing == NULL);

    char **names = NULL;
    size_t n = 0;
    T_OK(mica_collection_list(db, &names, &n, &err));
    T_EQ(n, 3);
    if (n == 3) {
        T_STR(names[0], "products");
        T_STR(names[1], "sessions");
        T_STR(names[2], "users");
    }
    mica_string_list_free(names, n);

    int exists = 0;
    T_OK(mica_collection_exists(db, "users", &exists, &err));
    T_EQ(exists, 1);
    T_OK(mica_collection_exists(db, "nope", &exists, &err));
    T_EQ(exists, 0);

    /* dropping one collection leaves the others alone */
    T_OK(mica_collection_drop(db, "sessions", &err));
    T_ERR(mica_collection_drop(db, "sessions", &err), MICA_ERR_NOT_FOUND);
    mica_doc *got = NULL;
    T_OK(mica_get(db, "users", "same", 4, &got, &err));
    T_ASSERT(got != NULL);
    mica_doc_free(got);

    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_batch_operations(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);

    mica_doc *docs[10];
    mica_record recs[10];
    char keys[10][32];
    for (int i = 0; i < 10; i++) {
        snprintf(keys[i], sizeof(keys[i]), "b%d", i);
        docs[i] = mica_test_doc(keys[i], 20 + i, 1);
        recs[i].key.ptr = keys[i];
        recs[i].key.len = strlen(keys[i]);
        recs[i].doc = docs[i];
    }
    T_OK(mica_put_many(db, "c", recs, 10, &err));
    /* a duplicate inside the batch must abort the whole batch */
    T_ERR(mica_put_many(db, "c", recs, 10, &err), MICA_ERR_DUPLICATE_KEY);
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 10);

    for (int i = 0; i < 10; i++) {
        mica_doc_free(docs[i]);
        docs[i] = mica_test_doc(keys[i], 40 + i, 0);
        recs[i].doc = docs[i];
    }
    T_OK(mica_upsert_many(db, "c", recs, 10, &err));
    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "b3", 2, &got, &err));
    if (got) {
        const mica_value *v = mica_doc_get(got, "age");
        T_ASSERT(v && v->v.i64 == 43);
        mica_doc_free(got);
    }

    mica_key k[3];
    k[0].ptr = "b1"; k[0].len = 2;
    k[1].ptr = "b2"; k[1].len = 2;
    k[2].ptr = "zz"; k[2].len = 2; /* missing: skipped silently */
    mica_doc *out[3];
    int found[3];
    T_OK(mica_get_many(db, "c", k, 3, out, found, &err));
    T_EQ(found[0], 1);
    T_EQ(found[1], 1);
    T_EQ(found[2], 0);
    T_ASSERT(out[0] != NULL && out[1] != NULL && out[2] == NULL);
    for (int i = 0; i < 3; i++) mica_doc_free(out[i]);

    T_OK(mica_delete_many(db, "c", k, 3, &err));
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 8);

    for (int i = 0; i < 10; i++) mica_doc_free(docs[i]);
    T_OK(mica_close(db, &err));
}

static void test_raw_record_api(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_doc *d = mica_test_doc("raw", 5, 1);
    void *data = NULL;
    size_t len = 0;
    T_OK(mica_doc_encode(d, &data, &len, &err));
    T_OK(mica_put_raw(db, "c", "r1", 2, data, len, 0, &err));

    void *back = NULL;
    size_t blen = 0;
    int64_t exp = -1;
    T_OK(mica_get_raw(db, "c", "r1", 2, &back, &blen, &exp, &err));
    T_EQ(blen, (long long)len);
    T_EQ(exp, 0);
    T_ASSERT(memcmp(back, data, len) == 0);
    mica_free(back);

    /* garbage is rejected before it reaches the database */
    const uint8_t junk[] = {1, 2, 3};
    T_ASSERT(mica_put_raw(db, "c", "r2", 2, junk, sizeof(junk), 0, &err) != MICA_OK);
    int exists = 0;
    T_OK(mica_exists(db, "c", "r2", 2, &exists, &err));
    T_EQ(exists, 0);

    mica_free(data);
    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_key_limits(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    size_t max = 4096 / 4 - 32;
    char *key = (char *)malloc(max + 64);
    memset(key, 'k', max + 64);
    mica_doc *d = mica_test_doc("x", 1, 1);
    T_OK(mica_put(db, "c", key, max, d, &err));
    T_ERR(mica_put(db, "c", key, max + 1, d, &err), MICA_ERR_KEY_TOO_LARGE);
    free(key);
    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_invalid_arguments(void) {
    mica_db *db = open_fresh();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_doc *d = mica_test_doc("x", 1, 1);
    T_ERR(mica_put(db, NULL, "k", 1, d, &err), MICA_ERR_INVALID_ARG);
    T_ERR(mica_put(db, "c", NULL, 1, d, &err), MICA_ERR_INVALID_ARG);
    T_ERR(mica_put(db, "c", "k", 1, NULL, &err), MICA_ERR_INVALID_ARG);
    T_ERR(mica_collection_create(db, "", &err), MICA_ERR_INVALID_ARG);
    T_ERR(mica_collection_create(db, "a/b", &err), MICA_ERR_INVALID_ARG);
    char toolong[MICA_MAX_NAME + 8];
    memset(toolong, 'x', sizeof(toolong) - 1);
    toolong[sizeof(toolong) - 1] = '\0';
    T_ERR(mica_collection_create(db, toolong, &err), MICA_ERR_INVALID_ARG);
    T_ERR(mica_get(db, "c", "k", 1, NULL, &err), MICA_ERR_INVALID_ARG);
    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_persistence_of_many_records(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    T_OK(mica_collection_create(db, "c", &err));
    for (int i = 0; i < 2000; i++) {
        char key[16];
        snprintf(key, sizeof(key), "key%05d", i);
        mica_doc *d = mica_test_doc("user", i, i % 2);
        T_OK(mica_put(db, "c", key, strlen(key), d, &err));
        mica_doc_free(d);
    }
    T_OK(mica_close(db, &err));

    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    for (int i = 0; i < 2000; i++) {
        char key[16];
        snprintf(key, sizeof(key), "key%05d", i);
        mica_doc *got = NULL;
        T_OK(mica_get(db, "c", key, strlen(key), &got, &err));
        if (got) {
            const mica_value *v = mica_doc_get(got, "age");
            if (!v || v->v.i64 != i)
                mica_test_fail(__FILE__, __LINE__, "record %d came back wrong", i);
            mica_doc_free(got);
        }
    }
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 2000);
    T_OK(mica_close(db, &err));
}

void mica_tests_crud(void) {
    mica_test_register("crud.insert_get_update_delete", test_insert_get_update_delete);
    mica_test_register("crud.binary_safe_keys", test_binary_safe_keys);
    mica_test_register("crud.large_values", test_large_values);
    mica_test_register("crud.empty_and_missing_fields", test_empty_and_missing_fields);
    mica_test_register("crud.multiple_collections", test_multiple_collections);
    mica_test_register("crud.batch_operations", test_batch_operations);
    mica_test_register("crud.raw_record_api", test_raw_record_api);
    mica_test_register("crud.key_limits", test_key_limits);
    mica_test_register("crud.invalid_arguments", test_invalid_arguments);
    mica_test_register("crud.persistence_of_many_records", test_persistence_of_many_records);
}
