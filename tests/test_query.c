/* test_query.c - conditions, planning, sorting, projection, cursors. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

typedef struct fixture {
    const char *name;
    long long   age;
    int         active;
    const char *city;
} fixture;

static int keycmp(const void *a, size_t alen, const void *b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    int c = n ? memcmp(a, b, n) : 0;
    if (c) return c;
    return alen < blen ? -1 : (alen > blen ? 1 : 0);
}

static const fixture k_rows[] = {
    {"alice", 30, 1, "Rome"},  {"bob", 17, 0, "Milan"},  {"carol", 44, 1, "Rome"},
    {"dave", 22, 1, "Turin"},  {"erin", 19, 0, "Milan"}, {"frank", 51, 1, "Rome"},
    {"gina", 17, 1, "Turin"},  {"hank", 65, 0, "Milan"},
};
#define NROWS ((int)(sizeof(k_rows) / sizeof(k_rows[0])))

static mica_db *seeded(int with_index) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    if (mica_open(mica_test_path("test.mica"), &cfg, &db, &err) != MICA_OK) {
        mica_test_fail(__FILE__, __LINE__, "open: %s", err.msg);
        return NULL;
    }
    mica_collection_create(db, "users", &err);
    for (int i = 0; i < NROWS; i++) {
        char key[32];
        snprintf(key, sizeof(key), "u%d", i);
        mica_doc *d = mica_test_doc(k_rows[i].name, k_rows[i].age, k_rows[i].active);
        mica_value v = mica_value_string(k_rows[i].city);
        mica_doc_set_path(d, "profile.city", &v);
        mica_value_free(&v);
        mica_put(db, "users", key, strlen(key), d, &err);
        mica_doc_free(d);
    }
    if (with_index) {
        mica_index_create(db, "users", "by_age", "age", 0, &err);
        mica_index_create(db, "users", "by_city", "profile.city", 0, &err);
    }
    return db;
}

/* Run a query and return the number of results; names (optional) receives
 * the "name" field of each result in order. */
static int run(mica_db *db, mica_query *q, char names[][32], int max) {
    mica_err err;
    mica_err_clear(&err);
    mica_cursor *c = NULL;
    int rc = mica_find(db, "users", q, &c, &err);
    if (rc != MICA_OK) {
        mica_test_fail(__FILE__, __LINE__, "find: %s", err.msg);
        return -1;
    }
    int n = 0;
    mica_key key;
    mica_doc *d = NULL;
    while ((rc = mica_cursor_next(c, &key, &d, &err)) == MICA_OK) {
        if (names && n < max) {
            const mica_value *v = mica_doc_get(d, "name");
            snprintf(names[n], 32, "%s",
                     v && v->type == MICA_TYPE_STRING ? v->v.bytes.ptr : "?");
        }
        n++;
        mica_doc_free(d);
    }
    mica_cursor_close(c);
    if (rc != MICA_DONE) mica_test_fail(__FILE__, __LINE__, "cursor: %s", err.msg);
    return n;
}

static void test_operators(void) {
    mica_db *db = seeded(0);
    if (!db) return;
    char names[16][32];
    mica_value v;
    mica_query *q;

    q = mica_query_new();
    v = mica_value_int(30);
    mica_query_set_filter(q, mica_cond_eq("age", &v));
    T_EQ(run(db, q, names, 16), 1);
    T_STR(names[0], "alice");
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_int(17);
    mica_query_set_filter(q, mica_cond_ne("age", &v));
    T_EQ(run(db, q, names, 16), 6);
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_int(30);
    mica_query_set_filter(q, mica_cond_gt("age", &v));
    T_EQ(run(db, q, names, 16), 3);
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_int(30);
    mica_query_set_filter(q, mica_cond_gte("age", &v));
    T_EQ(run(db, q, names, 16), 4);
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_int(30);
    mica_query_set_filter(q, mica_cond_lt("age", &v));
    T_EQ(run(db, q, names, 16), 4);
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_int(30);
    mica_query_set_filter(q, mica_cond_lte("age", &v));
    T_EQ(run(db, q, names, 16), 5);
    mica_query_free(q);

    /* AND / OR / NOT */
    q = mica_query_new();
    v = mica_value_int(18);
    mica_cond *a = mica_cond_gt("age", &v);
    v = mica_value_bool(1);
    mica_cond *b = mica_cond_eq("active", &v);
    mica_query_set_filter(q, mica_cond_and(a, b));
    T_EQ(run(db, q, names, 16), 4);
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_int(17);
    a = mica_cond_eq("age", &v);
    v = mica_value_int(65);
    b = mica_cond_eq("age", &v);
    mica_query_set_filter(q, mica_cond_or(a, b));
    T_EQ(run(db, q, names, 16), 3);
    mica_query_free(q);

    q = mica_query_new();
    v = mica_value_bool(1);
    a = mica_cond_eq("active", &v);
    mica_query_set_filter(q, mica_cond_not(a));
    T_EQ(run(db, q, names, 16), 3);
    mica_query_free(q);

    /* exists */
    q = mica_query_new();
    mica_query_set_filter(q, mica_cond_exists("profile.city", 1));
    T_EQ(run(db, q, NULL, 0), NROWS);
    mica_query_free(q);
    q = mica_query_new();
    mica_query_set_filter(q, mica_cond_exists("nope", 0));
    T_EQ(run(db, q, NULL, 0), NROWS);
    mica_query_free(q);
    q = mica_query_new();
    mica_query_set_filter(q, mica_cond_exists("nope", 1));
    T_EQ(run(db, q, NULL, 0), 0);
    mica_query_free(q);

    /* nested path */
    q = mica_query_new();
    v = mica_value_string("Rome");
    mica_query_set_filter(q, mica_cond_eq("profile.city", &v));
    T_EQ(run(db, q, names, 16), 3);
    mica_value_free(&v);
    mica_query_free(q);

    /* missing field semantics */
    q = mica_query_new();
    v = mica_value_null();
    mica_query_set_filter(q, mica_cond_eq("absent", &v));
    T_EQ(run(db, q, NULL, 0), 0); /* missing is not equal to null */
    mica_query_free(q);
    q = mica_query_new();
    v = mica_value_null();
    mica_query_set_filter(q, mica_cond_ne("absent", &v));
    T_EQ(run(db, q, NULL, 0), NROWS); /* but it is "not equal" */
    mica_query_free(q);

    /* string comparison */
    q = mica_query_new();
    v = mica_value_string("carol");
    mica_query_set_filter(q, mica_cond_gt("name", &v));
    T_EQ(run(db, q, names, 16), 5);
    mica_value_free(&v);
    mica_query_free(q);

    mica_close(db, NULL);
}

static void test_sorting_and_paging(void) {
    mica_db *db = seeded(0);
    if (!db) return;
    char names[16][32];
    mica_query *q = mica_query_new();
    mica_query_set_sort(q, "age", 0);
    T_EQ(run(db, q, names, 16), NROWS);
    T_STR(names[0], "bob");
    T_STR(names[1], "gina");
    T_STR(names[NROWS - 1], "hank");
    mica_query_free(q);

    q = mica_query_new();
    mica_query_set_sort(q, "age", 1);
    T_EQ(run(db, q, names, 16), NROWS);
    T_STR(names[0], "hank");
    T_STR(names[NROWS - 1], "bob");
    mica_query_free(q);

    q = mica_query_new();
    mica_query_set_sort(q, "name", 0);
    T_EQ(run(db, q, names, 16), NROWS);
    T_STR(names[0], "alice");
    T_STR(names[NROWS - 1], "hank");
    mica_query_free(q);

    q = mica_query_new();
    mica_query_set_sort(q, "age", 0);
    mica_query_set_limit(q, 3);
    T_EQ(run(db, q, names, 16), 3);
    T_STR(names[2], "erin");
    mica_query_free(q);

    q = mica_query_new();
    mica_query_set_sort(q, "age", 0);
    mica_query_set_limit(q, 3);
    mica_query_set_offset(q, 2);
    T_EQ(run(db, q, names, 16), 3);
    T_STR(names[0], "erin");
    mica_query_free(q);

    q = mica_query_new();
    mica_query_set_offset(q, 100);
    T_EQ(run(db, q, NULL, 0), 0);
    mica_query_free(q);

    /* limit without sort */
    q = mica_query_new();
    mica_query_set_limit(q, 2);
    T_EQ(run(db, q, NULL, 0), 2);
    mica_query_free(q);

    mica_close(db, NULL);
}

static void test_projection(void) {
    mica_db *db = seeded(0);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_query *q = mica_query_new();
    const char *paths[] = {"name", "profile.city"};
    T_OK(mica_query_set_projection(q, paths, 2));
    mica_cursor *c = NULL;
    T_OK(mica_find(db, "users", q, &c, &err));
    mica_key key;
    mica_doc *d = NULL;
    int rc = mica_cursor_next(c, &key, &d, &err);
    T_ASSERT(rc == MICA_OK);
    if (rc == MICA_OK) {
        T_EQ(mica_doc_count(d), 2);
        T_ASSERT(mica_doc_get(d, "name") != NULL);
        T_ASSERT(mica_doc_get(d, "age") == NULL);
        T_ASSERT(mica_doc_get_path(d, "profile.city") != NULL);
        T_ASSERT(mica_doc_get(d, "profile") != NULL); /* the parent object */
        mica_doc_free(d);
    }
    mica_cursor_close(c);
    mica_query_free(q);
    mica_close(db, NULL);
}

static void test_index_assisted(void) {
    mica_db *db = seeded(1);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    char names[16][32];
    mica_stats s0, s1;
    T_OK(mica_get_stats(db, &s0, &err));

    mica_query *q = mica_query_new();
    mica_value v = mica_value_int(18);
    mica_query_set_filter(q, mica_cond_gt("age", &v));
    T_EQ(run(db, q, names, 16), 6);
    mica_query_free(q);
    T_OK(mica_get_stats(db, &s1, &err));
    T_ASSERT(s1.index_scans > s0.index_scans);
    /* only the matching range was examined, not the whole collection */
    T_ASSERT(s1.docs_examined - s0.docs_examined <= 6);

    /* a range with both ends on the same index */
    q = mica_query_new();
    v = mica_value_int(18);
    mica_cond *a = mica_cond_gte("age", &v);
    v = mica_value_int(45);
    mica_cond *b = mica_cond_lt("age", &v);
    mica_query_set_filter(q, mica_cond_and(a, b));
    T_EQ(run(db, q, names, 16), 4);
    mica_query_free(q);

    /* equality plus a residual condition on another field */
    q = mica_query_new();
    v = mica_value_int(17);
    a = mica_cond_eq("age", &v);
    v = mica_value_bool(1);
    b = mica_cond_eq("active", &v);
    mica_query_set_filter(q, mica_cond_and(a, b));
    T_EQ(run(db, q, names, 16), 1);
    T_STR(names[0], "gina");
    mica_query_free(q);

    /* an index on a nested path */
    q = mica_query_new();
    v = mica_value_string("Milan");
    mica_query_set_filter(q, mica_cond_eq("profile.city", &v));
    T_EQ(run(db, q, names, 16), 3);
    mica_value_free(&v);
    mica_query_free(q);

    /* sorting by an indexed field keeps the index order */
    q = mica_query_new();
    mica_query_set_sort(q, "age", 0);
    mica_query_set_limit(q, 2);
    T_EQ(run(db, q, names, 16), 2);
    T_STR(names[0], "bob");
    mica_query_free(q);

    /* an unindexed field still scans */
    T_OK(mica_get_stats(db, &s0, &err));
    q = mica_query_new();
    v = mica_value_bool(1);
    mica_query_set_filter(q, mica_cond_eq("active", &v));
    T_EQ(run(db, q, NULL, 0), 5);
    mica_query_free(q);
    T_OK(mica_get_stats(db, &s1, &err));
    T_ASSERT(s1.full_scans > s0.full_scans);

    mica_close(db, NULL);
}

static void test_scan_and_ranges(void) {
    mica_db *db = seeded(0);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_cursor *c = NULL;
    T_OK(mica_scan(db, "users", &c, &err));
    int n = 0;
    mica_key key;
    mica_doc *d = NULL;
    int rc;
    char prev[32];
    size_t prevlen = 0;
    int first = 1;
    while ((rc = mica_cursor_next(c, &key, &d, &err)) == MICA_OK) {
        if (!first && keycmp(prev, prevlen, key.ptr, key.len) >= 0)
            mica_test_fail(__FILE__, __LINE__, "scan is not in key order");
        memcpy(prev, key.ptr, key.len);
        prevlen = key.len;
        first = 0;
        n++;
        mica_doc_free(d);
    }
    T_ASSERT(rc == MICA_DONE);
    T_EQ(n, NROWS);
    mica_cursor_close(c);

    mica_key lo = {"u2", 2}, hi = {"u5", 2};
    T_OK(mica_scan_range(db, "users", &lo, &hi,
                         MICA_RANGE_INCL_START | MICA_RANGE_INCL_END, &c, &err));
    n = 0;
    while ((rc = mica_cursor_next(c, &key, &d, &err)) == MICA_OK) {
        n++;
        mica_doc_free(d);
    }
    T_EQ(n, 4);
    mica_cursor_close(c);

    /* exclusive bounds */
    T_OK(mica_scan_range(db, "users", &lo, &hi, 0, &c, &err));
    n = 0;
    while ((rc = mica_cursor_next(c, &key, &d, &err)) == MICA_OK) {
        n++;
        mica_doc_free(d);
    }
    T_EQ(n, 2);
    mica_cursor_close(c);

    /* an empty range */
    mica_key b = {"u9", 2};
    T_OK(mica_scan_range(db, "users", &b, &b, MICA_RANGE_INCL_START, &c, &err));
    rc = mica_cursor_next(c, &key, &d, &err);
    T_ASSERT(rc == MICA_DONE);
    mica_cursor_close(c);

    T_ERR(mica_scan(db, "nosuch", &c, &err), MICA_ERR_NOT_FOUND);
    mica_close(db, NULL);
}

static void test_cursor_survives_writes(void) {
    mica_db *db = seeded(0);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_cursor *c = NULL;
    T_OK(mica_scan(db, "users", &c, &err));
    mica_key key;
    mica_doc *d = NULL;
    T_OK(mica_cursor_next(c, &key, &d, &err));
    mica_doc_free(d);

    /* write while the cursor is open */
    for (int i = 0; i < 20; i++) {
        char k[32];
        snprintf(k, sizeof(k), "z%02d", i);
        mica_doc *nd = mica_test_doc("extra", 100 + i, 1);
        T_OK(mica_put(db, "users", k, strlen(k), nd, &err));
        mica_doc_free(nd);
    }
    int n = 0;
    int rc;
    while ((rc = mica_cursor_next(c, &key, &d, &err)) == MICA_OK) {
        n++;
        mica_doc_free(d);
    }
    T_ASSERT(rc == MICA_DONE);
    T_ASSERT(n >= NROWS - 1);
    mica_cursor_close(c);

    /* deleting every record while iterating must not crash or corrupt */
    T_OK(mica_scan(db, "users", &c, &err));
    int deleted = 0;
    while (mica_cursor_next(c, &key, &d, &err) == MICA_OK) {
        char kbuf[16];
        memcpy(kbuf, key.ptr, key.len);
        mica_doc_free(d);
        if (mica_delete(db, "users", kbuf, key.len, &err) == MICA_OK) deleted++;
    }
    mica_cursor_close(c);
    T_ASSERT(deleted > 0);
    uint64_t left = 0;
    T_OK(mica_count(db, "users", &left, &err));
    T_EQ(left, 0);
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    mica_close(db, NULL);
}

static void test_query_arguments(void) {
    mica_db *db = seeded(0);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_cursor *c = NULL;
    T_ERR(mica_find(db, "nosuch", NULL, &c, &err), MICA_ERR_NOT_FOUND);
    T_ERR(mica_find(db, "users", NULL, NULL, &err), MICA_ERR_INVALID_ARG);

    /* conditions reject bad arguments */
    mica_value v = mica_value_int(1);
    T_ASSERT(mica_cond_eq(NULL, &v) == NULL);
    T_ASSERT(mica_cond_eq("path", NULL) == NULL);
    T_ASSERT(mica_cond_cmp((mica_cmp_op)99, "path", &v) == NULL);
    T_ASSERT(mica_cond_exists("", 1) == NULL);

    /* combinators free their operands even on failure */
    mica_cond *a = mica_cond_eq("age", &v);
    T_ASSERT(mica_cond_and(a, NULL) == NULL);
    mica_close(db, NULL);
}

void mica_tests_query(void) {
    mica_test_register("query.operators", test_operators);
    mica_test_register("query.sorting_and_paging", test_sorting_and_paging);
    mica_test_register("query.projection", test_projection);
    mica_test_register("query.index_assisted", test_index_assisted);
    mica_test_register("query.scan_and_ranges", test_scan_and_ranges);
    mica_test_register("query.cursor_survives_writes", test_cursor_survives_writes);
    mica_test_register("query.arguments", test_query_arguments);
}
