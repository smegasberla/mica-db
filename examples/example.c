/*
 * example.c - a guided tour of the MicaDB API.
 *
 * Build and run it with `make example`.  Every step prints what it does and
 * checks the result, so the output doubles as a small acceptance test.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_step = 0;

static void step(const char *title) {
    printf("\n=== %2d. %s ===\n", ++g_step, title);
}

static void ok(int rc, const char *what, const mica_err *err) {
    if (rc == MICA_OK) return;
    fprintf(stderr, "example: %s failed: %s", what, mica_strerror(rc));
    if (err && err->msg[0]) fprintf(stderr, " (%s)", err->msg);
    fprintf(stderr, "\n");
    exit(1);
}

static void expect(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "example: expectation failed: %s\n", what);
        exit(1);
    }
}

static void print_doc(const char *label, const mica_doc *doc) {
    char *json = NULL;
    size_t len = 0;
    mica_err err;
    mica_err_clear(&err);
    if (mica_doc_to_json(doc, &json, &len, &err) != MICA_OK) {
        printf("%s: <unprintable>\n", label);
        return;
    }
    printf("%s: %s\n", label, json);
    mica_free(json);
}

static mica_doc *user_doc(const char *name, int64_t age, const char *city, int active) {
    mica_doc *d = mica_doc_new();
    expect(d != NULL, "doc_new");
    mica_value v = mica_value_string(name);
    ok(mica_doc_set(d, "name", &v), "doc_set", NULL);
    mica_value_free(&v);
    v = mica_value_int(age);
    ok(mica_doc_set(d, "age", &v), "doc_set", NULL);
    mica_value_free(&v);
    v = mica_value_bool(active);
    ok(mica_doc_set(d, "active", &v), "doc_set", NULL);
    mica_value_free(&v);
    v = mica_value_string(city);
    ok(mica_doc_set_path(d, "profile.city", &v), "doc_set_path", NULL);
    mica_value_free(&v);
    return d;
}

int main(void) {
    const char *path = "example.mica";
    mica_err err;
    mica_err_clear(&err);

    /* Start from a clean slate so the tour is repeatable. */
    {
        char wal[64];
        unlink(path);
        snprintf(wal, sizeof(wal), "%s-wal", path);
        unlink(wal);
        unlink("example.jsonl");
        unlink("example.bak");
        unlink("example-restored.mica");
    }

    /* --------------------------------------------------------------- 1 */
    step("open (or create) a database");
    mica_config cfg;
    mica_config_default(&cfg);
    cfg.page_size = 4096;          /* 512 .. 65536, power of two */
    cfg.cache_bytes = 1u << 20;    /* bounded page cache: 1 MiB here */
    cfg.durability = MICA_DURABILITY_FULL;
    cfg.changefeed_max = 100;      /* keep the newest 100 changes */
    mica_db *db = NULL;
    ok(mica_open(path, &cfg, &db, &err), "open", &err);
    printf("opened %s (library %s, format %d)\n", path, mica_version(),
           MICA_FORMAT_VERSION);

    /* --------------------------------------------------------------- 2 */
    step("create a collection");
    ok(mica_collection_create(db, "users", &err), "collection_create", &err);
    int rc = mica_collection_create(db, "users", &err);
    printf("creating it twice reports: %s\n", mica_strerror(rc));
    expect(rc == MICA_ERR_EXISTS, "duplicate collection");

    /* --------------------------------------------------------------- 3 */
    step("insert documents (nested fields, typed values)");
    const char *names[] = {"alice", "bob", "carol", "dave", "erin"};
    const int64_t ages[] = {30, 17, 44, 22, 19};
    const char *cities[] = {"Rome", "Milan", "Rome", "Turin", "Milan"};
    for (int i = 0; i < 5; i++) {
        mica_doc *d = user_doc(names[i], ages[i], cities[i], i % 2 == 0);
        ok(mica_put(db, "users", names[i], strlen(names[i]), d, &err), "put", &err);
        mica_doc_free(d);
    }
    rc = mica_put(db, "users", "alice", 5, user_doc("dup", 1, "Rome", 1), &err);
    printf("inserting an existing key reports: %s\n", mica_strerror(rc));
    expect(rc == MICA_ERR_DUPLICATE_KEY, "duplicate key");
    uint64_t count = 0;
    ok(mica_count(db, "users", &count, &err), "count", &err);
    printf("records: %llu\n", (unsigned long long)count);

    /* --------------------------------------------------------------- 4 */
    step("read a document back");
    mica_doc *got = NULL;
    ok(mica_get(db, "users", "alice", 5, &got, &err), "get", &err);
    print_doc("alice", got);
    const mica_value *city = mica_doc_get_path(got, "profile.city");
    expect(city && city->type == MICA_TYPE_STRING, "nested path");
    printf("alice lives in %s\n", city->v.bytes.ptr);
    mica_doc_free(got);

    rc = mica_get(db, "users", "nobody", 6, &got, &err);
    printf("reading a missing key reports: %s\n", mica_strerror(rc));
    expect(rc == MICA_ERR_NOT_FOUND, "missing key");

    /* --------------------------------------------------------------- 5 */
    step("update, upsert and delete");
    mica_doc *d = user_doc("alice", 31, "Rome", 1);
    ok(mica_update(db, "users", "alice", 5, d, &err), "update", &err);
    mica_doc_free(d);
    d = user_doc("frank", 51, "Rome", 1);
    ok(mica_upsert(db, "users", "frank", 5, d, &err), "upsert", &err);
    mica_doc_free(d);
    ok(mica_delete(db, "users", "bob", 3, &err), "delete", &err);
    ok(mica_count(db, "users", &count, &err), "count", &err);
    printf("records after update/upsert/delete: %llu\n", (unsigned long long)count);

    /* --------------------------------------------------------------- 6 */
    step("secondary indexes");
    ok(mica_index_create(db, "users", "by_age", "age", 0, &err), "index_create", &err);
    ok(mica_index_create(db, "users", "by_name", "name", 1, &err), "index_create", &err);
    ok(mica_index_create(db, "users", "by_city", "profile.city", 0, &err),
       "index_create", &err);
    char **idx = NULL;
    size_t nidx = 0;
    ok(mica_index_list(db, "users", &idx, &nidx, &err), "index_list", &err);
    for (size_t i = 0; i < nidx; i++) {
        mica_index_info ii;
        ok(mica_get_index_info(db, "users", idx[i], &ii, &err), "index_info", &err);
        printf("index %-8s on %-14s %s (%llu entries)\n", ii.name, ii.path,
               ii.unique ? "unique" : "      ", (unsigned long long)ii.entries);
    }
    mica_string_list_free(idx, nidx);

    d = user_doc("alice", 33, "Turin", 1); /* the name is already taken */
    rc = mica_put(db, "users", "clash", 5, d, &err);
    mica_doc_free(d);
    printf("violating a unique index reports: %s\n", mica_strerror(rc));
    expect(rc == MICA_ERR_UNIQUE_VIOLATION, "unique violation");

    /* --------------------------------------------------------------- 7 */
    step("queries: conditions, sorting, limit, projection");
    mica_query *q = mica_query_new();
    mica_value v = mica_value_int(18);
    mica_cond *older = mica_cond_gt("age", &v);
    v = mica_value_bool(1);
    mica_cond *active = mica_cond_eq("active", &v);
    ok(mica_query_set_filter(q, mica_cond_and(older, active)), "set_filter", NULL);
    ok(mica_query_set_sort(q, "age", 0), "set_sort", NULL);
    ok(mica_query_set_limit(q, 3), "set_limit", NULL);
    const char *fields[] = {"name", "age"};
    ok(mica_query_set_projection(q, fields, 2), "set_projection", NULL);

    mica_cursor *cur = NULL;
    ok(mica_find(db, "users", q, &cur, &err), "find", &err);
    mica_key key;
    mica_doc *doc = NULL;
    printf("active users older than 18, oldest first (name, age only):\n");
    while (mica_cursor_next(cur, &key, &doc, &err) == MICA_OK) {
        printf("  %-6.*s ", (int)key.len, (const char *)key.ptr);
        print_doc("", doc);
        mica_doc_free(doc);
    }
    mica_cursor_close(cur);
    mica_query_free(q);

    mica_stats st;
    ok(mica_get_stats(db, &st, &err), "stats", &err);
    printf("planner: %llu indexed queries, %llu full scans, %llu documents examined\n",
           (unsigned long long)st.index_scans, (unsigned long long)st.full_scans,
           (unsigned long long)st.docs_examined);

    /* --------------------------------------------------------------- 8 */
    step("cursors over a primary key range");
    mica_key lo = {"alice", 5}, hi = {"dave", 4};
    ok(mica_scan_range(db, "users", &lo, &hi, MICA_RANGE_INCL_START | MICA_RANGE_INCL_END,
                       &cur, &err),
       "scan_range", &err);
    printf("keys in [alice, dave]:\n");
    while (mica_cursor_next(cur, &key, &doc, &err) == MICA_OK) {
        printf("  %.*s\n", (int)key.len, (const char *)key.ptr);
        mica_doc_free(doc);
    }
    mica_cursor_close(cur);

    /* --------------------------------------------------------------- 9 */
    step("bulk operations");
    mica_record recs[3];
    char keys[3][16];
    mica_doc *docs[3];
    for (int i = 0; i < 3; i++) {
        char nm[16];
        snprintf(keys[i], sizeof(keys[i]), "bulk%d", i);
        snprintf(nm, sizeof(nm), "bulk%d", i);
        docs[i] = user_doc(nm, 60 + i, "Turin", 1);
        recs[i].key.ptr = keys[i];
        recs[i].key.len = strlen(keys[i]);
        recs[i].doc = docs[i];
    }
    ok(mica_put_many(db, "users", recs, 3, &err), "put_many", &err);
    for (int i = 0; i < 3; i++) mica_doc_free(docs[i]);

    mica_key want[2];
    want[0].ptr = "bulk0";
    want[0].len = 5;
    want[1].ptr = "ghost";
    want[1].len = 5;
    mica_doc *found[2];
    int present[2];
    ok(mica_get_many(db, "users", want, 2, found, present, &err), "get_many", &err);
    printf("bulk0 present: %d, ghost present: %d\n", present[0], present[1]);
    for (int i = 0; i < 2; i++) mica_doc_free(found[i]);

    /* --------------------------------------------------------------- 10 */
    step("transactions: commit and rollback");
    ok(mica_txn_begin(db, &err), "begin", &err);
    d = user_doc("temp", 99, "Rome", 1);
    ok(mica_put(db, "users", "temp", 4, d, &err), "put in txn", &err);
    mica_doc_free(d);
    ok(mica_count(db, "users", &count, &err), "count in txn", &err);
    printf("inside the transaction the collection holds %llu records\n",
           (unsigned long long)count);
    ok(mica_txn_rollback(db, &err), "rollback", &err);
    ok(mica_count(db, "users", &count, &err), "count", &err);
    printf("after rollback it holds %llu again\n", (unsigned long long)count);

    ok(mica_txn_begin(db, &err), "begin", &err);
    d = user_doc("kept", 99, "Turin", 1);
    ok(mica_put(db, "users", "kept", 4, d, &err), "put in txn", &err);
    mica_doc_free(d);
    ok(mica_txn_commit(db, &err), "commit", &err);
    ok(mica_count(db, "users", &count, &err), "count", &err);
    printf("after commit it holds %llu\n", (unsigned long long)count);

    /* --------------------------------------------------------------- 11 */
    step("time to live");
    d = user_doc("ephemeral", 1, "Rome", 1);
    ok(mica_put_ttl(db, "users", "ephemeral", 9, d, 50, &err), "put_ttl", &err);
    mica_doc_free(d);
    int64_t expires = 0;
    ok(mica_get_expiry(db, "users", "ephemeral", 9, &expires, &err), "get_expiry", &err);
    printf("ephemeral expires at %lld ms\n", (long long)expires);
    usleep(120000);
    rc = mica_get(db, "users", "ephemeral", 9, &got, &err);
    printf("reading it after the deadline reports: %s\n", mica_strerror(rc));
    expect(rc == MICA_ERR_NOT_FOUND, "expired record");
    size_t removed = 0;
    ok(mica_expire(db, 0, &removed, &err), "expire", &err);
    printf("expire() removed %zu record(s)\n", removed);

    /* --------------------------------------------------------------- 12 */
    step("change feed");
    uint64_t seq = 0;
    ok(mica_changes_last_seq(db, &seq, &err), "changes_last_seq", &err);
    printf("newest change sequence: %llu\n", (unsigned long long)seq);
    mica_change *changes = NULL;
    size_t nchanges = 0;
    ok(mica_changes_read(db, seq > 3 ? seq - 3 : 0, 10, &changes, &nchanges, &err),
       "changes_read", &err);
    for (size_t i = 0; i < nchanges; i++) {
        const char *op = changes[i].op == MICA_CHANGE_INSERT   ? "insert"
                         : changes[i].op == MICA_CHANGE_UPDATE ? "update"
                                                               : "delete";
        printf("  seq %llu %-6s %s %.*s\n", (unsigned long long)changes[i].seq, op,
               changes[i].collection, (int)changes[i].key_len,
               (const char *)changes[i].key);
    }
    mica_changes_free(changes, nchanges);

    /* --------------------------------------------------------------- 13 */
    step("statistics, integrity check and compaction");
    ok(mica_get_stats(db, &st, &err), "stats", &err);
    printf("database %llu bytes, %llu pages, %llu free, cache %llu/%llu bytes\n",
           (unsigned long long)st.db_size_bytes, (unsigned long long)st.page_count,
           (unsigned long long)st.free_pages, (unsigned long long)st.cache_bytes,
           (unsigned long long)st.cache_limit_bytes);
    printf("transactions: %llu committed, %llu rolled back\n",
           (unsigned long long)st.txns_committed, (unsigned long long)st.txns_rolled_back);

    mica_check_report rep;
    ok(mica_check(db, &rep, &err), "check", &err);
    printf("integrity: %s (%llu pages, %llu records, %llu index entries)\n",
           rep.ok ? "ok" : "PROBLEMS FOUND", (unsigned long long)rep.pages_checked,
           (unsigned long long)rep.records_checked,
           (unsigned long long)rep.index_entries_checked);
    expect(rep.ok, "integrity check");
    mica_check_report_free(&rep);

    uint64_t before = st.db_size_bytes;
    ok(mica_compact(db, &err), "compact", &err);
    ok(mica_get_stats(db, &st, &err), "stats", &err);
    printf("compaction: %llu -> %llu bytes\n", (unsigned long long)before,
           (unsigned long long)st.db_size_bytes);

    /* --------------------------------------------------------------- 14 */
    step("JSON export and import");
    ok(mica_export_json(db, "users", "example.jsonl", &err), "export", &err);
    ok(mica_collection_create(db, "copy", &err), "collection_create", &err);
    size_t imported = 0;
    ok(mica_import_json(db, "copy", "example.jsonl", &imported, &err), "import", &err);
    printf("exported and re-imported %zu document(s)\n", imported);

    /* --------------------------------------------------------------- 15 */
    step("backup, close, restore and reopen");
    ok(mica_backup(db, "example.bak", &err), "backup", &err);
    ok(mica_close(db, &err), "close", &err);
    printf("database closed; reopening to prove durability\n");

    db = NULL;
    ok(mica_open(path, &cfg, &db, &err), "reopen", &err);
    ok(mica_count(db, "users", &count, &err), "count", &err);
    printf("records after reopening: %llu\n", (unsigned long long)count);

    unlink("example-restored.mica");
    ok(mica_restore("example.bak", "example-restored.mica", &err), "restore", &err);
    mica_db *restored = NULL;
    ok(mica_open("example-restored.mica", &cfg, &restored, &err), "open restored", &err);
    uint64_t restored_count = 0;
    ok(mica_count(restored, "users", &restored_count, &err), "count", &err);
    printf("restored database holds %llu records\n", (unsigned long long)restored_count);
    ok(mica_close(restored, &err), "close", &err);
    ok(mica_close(db, &err), "close", &err);

    unlink(path);
    unlink("example.jsonl");
    unlink("example.bak");
    unlink("example-restored.mica");
    {
        char wal[64];
        snprintf(wal, sizeof(wal), "%s-wal", path);
        unlink(wal);
    }

    printf("\nall %d steps completed successfully\n", g_step);
    return 0;
}
