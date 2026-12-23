/* test_index.c - secondary indexes. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

static mica_db *open_with(const char *coll) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    if (mica_open(mica_test_path("test.mica"), &cfg, &db, &err) != MICA_OK) {
        mica_test_fail(__FILE__, __LINE__, "open: %s", err.msg);
        return NULL;
    }
    if (mica_collection_create(db, coll, &err) != MICA_OK)
        mica_test_fail(__FILE__, __LINE__, "create: %s", err.msg);
    return db;
}

static void seed(mica_db *db, const char *coll, int n) {
    mica_err err;
    mica_err_clear(&err);
    for (int i = 0; i < n; i++) {
        char key[16];
        snprintf(key, sizeof(key), "u%03d", i);
        mica_doc *d = mica_test_doc("user", 20 + (i % 40), i % 2);
        mica_value v = mica_value_string(i % 3 == 0 ? "Rome" : (i % 3 == 1 ? "Milan" : "Turin"));
        mica_doc_set_path(d, "profile.city", &v);
        mica_value_free(&v);
        if (mica_put(db, coll, key, strlen(key), d, &err) != MICA_OK)
            mica_test_fail(__FILE__, __LINE__, "seed put: %s", err.msg);
        mica_doc_free(d);
    }
}

static void test_create_drop_list(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    T_ERR(mica_index_create(db, "c", "by_age", "age", 0, &err), MICA_ERR_EXISTS);
    T_OK(mica_index_create(db, "c", "by_city", "profile.city", 1, &err));
    T_ERR(mica_index_create(db, "nosuch", "x", "age", 0, &err), MICA_ERR_NOT_FOUND);

    char **names = NULL;
    size_t n = 0;
    T_OK(mica_index_list(db, "c", &names, &n, &err));
    T_EQ(n, 2);
    if (n == 2) {
        T_STR(names[0], "by_age");
        T_STR(names[1], "by_city");
    }
    mica_string_list_free(names, n);

    mica_index_info ii;
    T_OK(mica_get_index_info(db, "c", "by_city", &ii, &err));
    T_STR(ii.path, "profile.city");
    T_EQ(ii.unique, 1);
    T_ERR(mica_get_index_info(db, "c", "nope", &ii, &err), MICA_ERR_NOT_FOUND);

    T_OK(mica_index_drop(db, "c", "by_age", &err));
    T_ERR(mica_index_drop(db, "c", "by_age", &err), MICA_ERR_NOT_FOUND);
    T_OK(mica_index_list(db, "c", &names, &n, &err));
    T_EQ(n, 1);
    mica_string_list_free(names, n);
    T_OK(mica_close(db, &err));
}

static void test_unique_violation(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_index_create(db, "c", "by_name", "name", 1, &err));

    mica_doc *a = mica_test_doc("alice", 1, 1);
    mica_doc *b = mica_test_doc("alice", 2, 1);
    T_OK(mica_put(db, "c", "k1", 2, a, &err));
    T_ERR(mica_put(db, "c", "k2", 2, b, &err), MICA_ERR_UNIQUE_VIOLATION);
    /* the failed insert must leave nothing behind */
    int exists = 0;
    T_OK(mica_exists(db, "c", "k2", 2, &exists, &err));
    T_EQ(exists, 0);

    /* updating a record to a duplicate value is refused too */
    mica_doc *c = mica_test_doc("bob", 3, 1);
    T_OK(mica_put(db, "c", "k3", 2, c, &err));
    mica_doc *dup = mica_test_doc("alice", 4, 1);
    T_ERR(mica_update(db, "c", "k3", 2, dup, &err), MICA_ERR_UNIQUE_VIOLATION);
    mica_doc *still = NULL;
    T_OK(mica_get(db, "c", "k3", 2, &still, &err));
    if (still) {
        const mica_value *v = mica_doc_get(still, "name");
        T_ASSERT(v && strcmp(v->v.bytes.ptr, "bob") == 0);
        mica_doc_free(still);
    }

    /* a record may keep its own value */
    mica_doc *same = mica_test_doc("alice", 9, 0);
    T_OK(mica_update(db, "c", "k1", 2, same, &err));

    mica_doc_free(a);
    mica_doc_free(b);
    mica_doc_free(c);
    mica_doc_free(dup);
    mica_doc_free(same);
    T_OK(mica_close(db, &err));
}

static void test_sparse_unique(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_index_create(db, "c", "by_email", "email", 1, &err));
    /* any number of documents may omit the field or set it to null */
    for (int i = 0; i < 5; i++) {
        char key[32];
        snprintf(key, sizeof(key), "k%d", i);
        mica_doc *d = mica_doc_new();
        if (i == 4) {
            mica_value v = mica_value_null();
            mica_doc_set(d, "email", &v);
            mica_value_free(&v);
        }
        T_OK(mica_put(db, "c", key, strlen(key), d, &err));
        mica_doc_free(d);
    }
    mica_doc *d = mica_doc_new();
    mica_value v = mica_value_string("a@b");
    mica_doc_set(d, "email", &v);
    mica_value_free(&v);
    T_OK(mica_put(db, "c", "with", 4, d, &err));
    mica_doc_free(d);

    mica_doc *d2 = mica_doc_new();
    v = mica_value_string("a@b");
    mica_doc_set(d2, "email", &v);
    mica_value_free(&v);
    T_ERR(mica_put(db, "c", "dup", 3, d2, &err), MICA_ERR_UNIQUE_VIOLATION);
    mica_doc_free(d2);
    T_OK(mica_close(db, &err));
}

static void test_not_indexable(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_index_create(db, "c", "by_tags", "tags", 0, &err));
    mica_doc *d = mica_doc_new();
    mica_value v = mica_value_array(2);
    mica_doc_set(d, "tags", &v);
    mica_value_free(&v);
    T_ERR(mica_put(db, "c", "k", 1, d, &err), MICA_ERR_NOT_INDEXABLE);
    mica_doc_free(d);

    mica_doc *obj = mica_doc_new();
    v = mica_value_object();
    mica_doc_set(obj, "tags", &v);
    mica_value_free(&v);
    T_ERR(mica_put(db, "c", "k", 1, obj, &err), MICA_ERR_NOT_INDEXABLE);
    mica_doc_free(obj);

    /* creating an index over existing unindexable data is refused */
    T_OK(mica_collection_create(db, "d", &err));
    mica_doc *x = mica_doc_new();
    v = mica_value_array(1);
    mica_doc_set(x, "tags", &v);
    mica_value_free(&v);
    T_OK(mica_put(db, "d", "k", 1, x, &err));
    mica_doc_free(x);
    T_ERR(mica_index_create(db, "d", "by_tags", "tags", 0, &err), MICA_ERR_NOT_INDEXABLE);
    T_OK(mica_close(db, &err));
}

static void test_index_maintained_on_writes(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    seed(db, "c", 40);
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    T_OK(mica_index_create(db, "c", "by_city", "profile.city", 0, &err));

    mica_index_info ii;
    T_OK(mica_get_index_info(db, "c", "by_age", &ii, &err));
    T_EQ(ii.entries, 40);

    /* update: the old value's entry goes away, the new one appears */
    mica_doc *d = mica_test_doc("changed", 999, 1);
    T_OK(mica_update(db, "c", "u000", 4, d, &err));
    mica_doc_free(d);
    T_OK(mica_get_index_info(db, "c", "by_age", &ii, &err));
    T_EQ(ii.entries, 40);

    /* a query for the old value must no longer find the record */
    mica_query *q = mica_query_new();
    mica_value v = mica_value_int(20);
    mica_query_set_filter(q, mica_cond_eq("age", &v));
    mica_cursor *cur = NULL;
    T_OK(mica_find(db, "c", q, &cur, &err));
    int n = 0;
    mica_key key;
    mica_doc *got = NULL;
    while (mica_cursor_next(cur, &key, &got, &err) == MICA_OK) {
        if (key.len == 4 && memcmp(key.ptr, "u000", 4) == 0)
            mica_test_fail(__FILE__, __LINE__, "stale index entry for u000");
        n++;
        mica_doc_free(got);
    }
    mica_cursor_close(cur);
    mica_query_free(q);
    /* u000 was the only record with age 20 and it now holds 999. */
    T_EQ(n, 0);

    /* delete removes the entries */
    T_OK(mica_delete(db, "c", "u003", 4, &err));
    T_OK(mica_get_index_info(db, "c", "by_age", &ii, &err));
    T_EQ(ii.entries, 39);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_index_persists(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    seed(db, "c", 30);
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    T_OK(mica_index_create(db, "c", "by_city", "profile.city", 0, &err));
    T_OK(mica_close(db, &err));

    mica_config cfg;
    mica_config_default(&cfg);
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    char **names = NULL;
    size_t n = 0;
    T_OK(mica_index_list(db, "c", &names, &n, &err));
    T_EQ(n, 2);
    mica_string_list_free(names, n);
    mica_index_info ii;
    T_OK(mica_get_index_info(db, "c", "by_city", &ii, &err));
    T_EQ(ii.unique, 0);
    T_EQ(ii.entries, 30);

    /* the persisted index must still answer queries */
    mica_query *q = mica_query_new();
    mica_value v = mica_value_int(21);
    mica_query_set_filter(q, mica_cond_eq("age", &v));
    mica_cursor *cur = NULL;
    T_OK(mica_find(db, "c", q, &cur, &err));
    int found = 0;
    mica_key key;
    mica_doc *got = NULL;
    while (mica_cursor_next(cur, &key, &got, &err) == MICA_OK) {
        found++;
        mica_doc_free(got);
    }
    mica_cursor_close(cur);
    mica_query_free(q);
    T_ASSERT(found > 0);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_index_on_collection_drop(void) {
    mica_db *db = open_with("c");
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    seed(db, "c", 200);
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    mica_stats before, after;
    T_OK(mica_get_stats(db, &before, &err));
    T_OK(mica_collection_drop(db, "c", &err));
    T_OK(mica_get_stats(db, &after, &err));
    T_EQ(after.collections, 0);
    T_EQ(after.indexes, 0);
    T_EQ(after.records, 0);
    /* the pages of the collection and its index went back to the free list */
    T_ASSERT(after.free_pages > before.free_pages);
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

void mica_tests_index(void) {
    mica_test_register("index.create_drop_list", test_create_drop_list);
    mica_test_register("index.unique_violation", test_unique_violation);
    mica_test_register("index.sparse_unique", test_sparse_unique);
    mica_test_register("index.not_indexable", test_not_indexable);
    mica_test_register("index.maintained_on_writes", test_index_maintained_on_writes);
    mica_test_register("index.persists", test_index_persists);
    mica_test_register("index.on_collection_drop", test_index_on_collection_drop);
}
