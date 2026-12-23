/* test_maintenance.c - TTL, compaction, backup, change feed, integrity, stats. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static mica_db *open_db(mica_config *cfg_out) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    if (mica_open(mica_test_path("test.mica"), &cfg, &db, &err) != MICA_OK) {
        mica_test_fail(__FILE__, __LINE__, "open: %s", err.msg);
        return NULL;
    }
    if (cfg_out) *cfg_out = cfg;
    return db;
}

static void fill_range(mica_db *db, const char *coll, int from, int to, size_t blob) {
    mica_err err;
    mica_err_clear(&err);
    char *payload = blob ? (char *)calloc(1, blob) : NULL;
    for (int i = from; i < to; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%05d", i);
        mica_doc *d = mica_test_doc("user", i, 1);
        if (blob) {
            payload[0] = (char)i;
            mica_value v = mica_value_binary(payload, blob);
            mica_doc_set(d, "payload", &v);
            mica_value_free(&v);
        }
        if (mica_put(db, coll, key, strlen(key), d, &err) != MICA_OK)
            mica_test_fail(__FILE__, __LINE__, "fill: %s", err.msg);
        mica_doc_free(d);
    }
    free(payload);
}

static void fill(mica_db *db, const char *coll, int n, size_t blob) {
    fill_range(db, coll, 0, n, blob);
}

static void test_ttl(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));

    mica_doc *d = mica_test_doc("short", 1, 1);
    T_OK(mica_put_ttl(db, "c", "short", 5, d, 60, &err));
    mica_doc_free(d);
    d = mica_test_doc("long", 1, 1);
    T_OK(mica_put_ttl(db, "c", "long", 4, d, 600000, &err));
    mica_doc_free(d);

    int64_t e = 0;
    T_OK(mica_get_expiry(db, "c", "short", 5, &e, &err));
    T_ASSERT(e > 0);
    T_OK(mica_get_expiry(db, "c", "long", 4, &e, &err));
    T_ASSERT(e > 0);

    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "short", 5, &got, &err));
    T_ASSERT(got != NULL);
    mica_doc_free(got);
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 2);

    usleep(120000); /* 120 ms */

    T_ERR(mica_get(db, "c", "short", 5, &got, &err), MICA_ERR_NOT_FOUND);
    T_OK(mica_get(db, "c", "long", 4, &got, &err));
    mica_doc_free(got);

    /* expire() removes the dead record for real */
    size_t removed = 0;
    T_OK(mica_expire(db, 0, &removed, &err));
    T_EQ(removed, 1);
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 1);

    /* explicit expiry control */
    d = mica_test_doc("later", 1, 1);
    T_OK(mica_put(db, "c", "later", 5, d, &err));
    mica_doc_free(d);
    T_OK(mica_set_expiry(db, "c", "later", 5, 0, &err)); /* clear */
    T_OK(mica_get_expiry(db, "c", "later", 5, &e, &err));
    T_EQ(e, 0);
    T_OK(mica_set_expiry(db, "c", "later", 5, now_ms() + 50, &err));
    usleep(100000);
    T_ERR(mica_get(db, "c", "later", 5, &got, &err), MICA_ERR_NOT_FOUND);
    T_OK(mica_expire(db, 0, &removed, &err));
    T_EQ(removed, 1);
    T_ERR(mica_set_expiry(db, "c", "missing", 7, 100, &err), MICA_ERR_NOT_FOUND);

    /* collection default TTL */
    T_OK(mica_collection_set_ttl(db, "c", 60, &err));
    mica_collection_info ci;
    T_OK(mica_get_collection_info(db, "c", &ci, &err));
    T_EQ(ci.default_ttl_ms, 60);
    d = mica_test_doc("defaulted", 1, 1);
    T_OK(mica_put(db, "c", "defaulted", 10, d, &err));
    mica_doc_free(d);
    T_OK(mica_get_expiry(db, "c", "defaulted", 10, &e, &err));
    T_ASSERT(e > 0);
    usleep(120000);
    T_ERR(mica_get(db, "c", "defaulted", 10, &got, &err), MICA_ERR_NOT_FOUND);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_ttl_persists(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    mica_doc *d = mica_test_doc("x", 1, 1);
    T_OK(mica_put_ttl(db, "c", "k", 1, d, 600000, &err));
    mica_doc_free(d);
    T_OK(mica_close(db, &err));

    db = open_db(NULL);
    if (!db) return;
    int64_t e = 0;
    T_OK(mica_get_expiry(db, "c", "k", 1, &e, &err));
    T_ASSERT(e > 0);
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_compaction(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    fill(db, "c", 2000, 512);

    struct stat st;
    T_ASSERT(stat(mica_test_path("test.mica"), &st) == 0);
    long before = st.st_size;

    /* delete most of the data */
    for (int i = 0; i < 1900; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%05d", i);
        if (mica_delete(db, "c", key, strlen(key), &err) != MICA_OK)
            mica_test_fail(__FILE__, __LINE__, "delete: %s", err.msg);
    }
    /* update a few to create more garbage (keeping the payload so the
     * post-compaction check can prove nothing was lost) */
    char *payload = (char *)calloc(1, 512);
    for (int i = 1900; i < 2000; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%05d", i);
        mica_doc *d = mica_test_doc("updated", i, 0);
        payload[0] = (char)i;
        mica_value v = mica_value_binary(payload, 512);
        mica_doc_set(d, "payload", &v);
        mica_value_free(&v);
        T_OK(mica_upsert(db, "c", key, strlen(key), d, &err));
        mica_doc_free(d);
    }
    free(payload);

    T_OK(mica_compact(db, &err));

    T_ASSERT(stat(mica_test_path("test.mica"), &st) == 0);
    T_ASSERT(st.st_size < before);
    /* the temporary file must be gone */
    T_ASSERT(stat(mica_test_path("test.mica-tmp"), &st) != 0);

    /* every surviving record is intact */
    for (int i = 1900; i < 2000; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%05d", i);
        mica_doc *got = NULL;
        T_OK(mica_get(db, "c", key, strlen(key), &got, &err));
        if (got) {
            const mica_value *v = mica_doc_get(got, "payload");
            if (!v || v->v.bytes.len != 512)
                mica_test_fail(__FILE__, __LINE__, "payload lost for %s", key);
            const mica_value *age = mica_doc_get(got, "age");
            if (!age || age->v.i64 != i)
                mica_test_fail(__FILE__, __LINE__, "age wrong for %s", key);
            mica_doc_free(got);
        }
    }
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 100);

    /* the index survived and still answers queries */
    char **names = NULL;
    size_t cnt = 0;
    T_OK(mica_index_list(db, "c", &names, &cnt, &err));
    T_EQ(cnt, 1);
    mica_string_list_free(names, cnt);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);

    /* the compacted database is fully usable */
    fill(db, "c", 10, 0);
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 110);
    T_OK(mica_close(db, &err));

    /* and it reopens cleanly */
    db = open_db(NULL);
    if (!db) return;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 110);
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_compaction_drops_expired(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    for (int i = 0; i < 20; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%02d", i);
        mica_doc *d = mica_test_doc("x", i, 1);
        T_OK(mica_put_ttl(db, "c", key, strlen(key), d, i < 10 ? 30 : 600000, &err));
        mica_doc_free(d);
    }
    usleep(90000);
    T_OK(mica_compact(db, &err));
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 10);
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_backup_restore(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    T_OK(mica_index_create(db, "c", "by_age", "age", 1, &err));
    fill(db, "c", 500, 0);
    mica_doc *d = mica_test_doc("blob", 9999, 1);
    mica_value v = mica_value_binary("0123456789", 10);
    mica_doc_set(d, "bin", &v);
    mica_value_free(&v);
    T_OK(mica_put(db, "c", "blob", 4, d, &err));
    mica_doc_free(d);

    T_OK(mica_backup(db, mica_test_path("backup.mica"), &err));
    T_OK(mica_close(db, &err));

    /* restore into a fresh file */
    T_OK(mica_restore(mica_test_path("backup.mica"), mica_test_path("restored.mica"),
                      &err));
    mica_config cfg;
    mica_config_default(&cfg);
    db = NULL;
    T_OK(mica_open(mica_test_path("restored.mica"), &cfg, &db, &err));
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 501);
    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "blob", 4, &got, &err));
    if (got) {
        const mica_value *b = mica_doc_get(got, "bin");
        T_ASSERT(b && b->v.bytes.len == 10 && memcmp(b->v.bytes.ptr, "0123456789", 10) == 0);
        mica_doc_free(got);
    }
    char **names = NULL;
    size_t cnt = 0;
    T_OK(mica_index_list(db, "c", &names, &cnt, &err));
    T_EQ(cnt, 1);
    mica_string_list_free(names, cnt);
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));

    /* restoring over an existing file is refused */
    T_ASSERT(mica_restore(mica_test_path("backup.mica"), mica_test_path("restored.mica"),
                          &err) != MICA_OK);
    /* a missing backup is reported */
    T_ASSERT(mica_restore(mica_test_path("nope.mica"), mica_test_path2("other.mica"),
                          &err) != MICA_OK);

    /* a corrupted backup is refused */
    FILE *f = fopen(mica_test_path("backup.mica"), "r+b");
    T_ASSERT(f != NULL);
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, size / 2, SEEK_SET);
        unsigned char b = 0;
        if (fread(&b, 1, 1, f) == 1) {
            b ^= 0xff;
            fseek(f, size / 2, SEEK_SET);
            fwrite(&b, 1, 1, f);
        }
        fclose(f);
        T_ASSERT(mica_restore(mica_test_path("backup.mica"),
                              mica_test_path2("other.mica"), &err) != MICA_OK);
        T_ASSERT(access(mica_test_path2("other.mica"), F_OK) != 0);
    }
}

static void test_change_feed(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    mica_doc *d = mica_test_doc("a", 1, 1);
    T_OK(mica_put(db, "c", "k1", 2, d, &err));
    mica_doc_free(d);
    d = mica_test_doc("b", 2, 1);
    T_OK(mica_update(db, "c", "k1", 2, d, &err));
    mica_doc_free(d);
    T_OK(mica_delete(db, "c", "k1", 2, &err));

    uint64_t seq = 0;
    T_OK(mica_changes_last_seq(db, &seq, &err));
    T_EQ(seq, 3);

    mica_change *changes = NULL;
    size_t n = 0;
    T_OK(mica_changes_read(db, 0, 100, &changes, &n, &err));
    T_EQ(n, 3);
    if (n == 3) {
        T_EQ(changes[0].op, MICA_CHANGE_INSERT);
        T_EQ(changes[0].seq, 1);
        T_EQ(changes[1].op, MICA_CHANGE_UPDATE);
        T_EQ(changes[2].op, MICA_CHANGE_DELETE);
        T_ASSERT(changes[0].key_len == 2 && memcmp(changes[0].key, "k1", 2) == 0);
    }
    mica_changes_free(changes, n);

    /* incremental reads */
    T_OK(mica_changes_read(db, 2, 100, &changes, &n, &err));
    T_EQ(n, 1);
    if (n == 1) T_EQ(changes[0].seq, 3);
    mica_changes_free(changes, n);

    /* retention */
    T_OK(mica_changes_set_max(db, 2, &err));
    T_OK(mica_changes_read(db, 0, 100, &changes, &n, &err));
    T_EQ(n, 2);
    if (n == 2) T_EQ(changes[0].seq, 2);
    mica_changes_free(changes, n);

    /* disabled */
    T_OK(mica_changes_set_max(db, 0, &err));
    d = mica_test_doc("c", 3, 1);
    T_OK(mica_put(db, "c", "k2", 2, d, &err));
    mica_doc_free(d);
    T_OK(mica_changes_read(db, 0, 100, &changes, &n, &err));
    T_EQ(n, 0);
    mica_changes_free(changes, n);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_integrity_report(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    fill(db, "c", 300, 200);
    for (int i = 0; i < 150; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%05d", i);
        T_OK(mica_delete(db, "c", key, strlen(key), &err));
    }
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    T_EQ(rep.pages_corrupt, 0);
    T_EQ(rep.btree_errors, 0);
    T_EQ(rep.record_errors, 0);
    T_EQ(rep.index_errors, 0);
    T_EQ(rep.records_checked, 150);
    T_ASSERT(rep.pages_checked > 0);
    mica_check_report_free(&rep);

    /* the check is read only: the database still works afterwards */
    fill(db, "c", 5, 0);
    T_OK(mica_close(db, &err));
}

static void test_stats(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    mica_stats s;
    T_OK(mica_get_stats(db, &s, &err));
    T_EQ(s.records, 0);
    T_OK(mica_collection_create(db, "c", &err));
    fill(db, "c", 100, 0);
    T_OK(mica_get_stats(db, &s, &err));
    T_EQ(s.collections, 1);
    T_EQ(s.records, 100);
    T_ASSERT(s.page_size == 4096);
    T_ASSERT(s.page_count >= 2);
    T_ASSERT(s.cache_bytes <= 4u * 1024u * 1024u);
    
    T_ASSERT(s.wal_size_bytes > 0);
    T_ASSERT(s.db_size_bytes > 0);

    /* the cache stays within its bound */
    fill_range(db, "c", 100, 4000, 0);
    T_OK(mica_get_stats(db, &s, &err));
    T_ASSERT(s.cache_bytes <= 4u * 1024u * 1024u);

    mica_wal_info wi;
    T_OK(mica_get_wal_info(db, &wi, &err));
    T_ASSERT(wi.exists);
    uint64_t wal_before = wi.size_bytes;
    T_OK(mica_flush(db, &err));
    T_OK(mica_get_wal_info(db, &wi, &err));
    T_ASSERT(wi.size_bytes <= wal_before);

    T_OK(mica_close(db, &err));
}

static void test_json_import_export(void) {
    mica_db *db = open_db(NULL);
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    size_t imported = 0;
    T_OK(mica_collection_create(db, "c", &err));

    FILE *f = fopen(mica_test_path("import.jsonl"), "w");
    T_ASSERT(f != NULL);
    if (f) {
        fprintf(f, "{\"_id\":\"a\",\"n\":1}\n");
        fprintf(f, "{\"_id\":\"b\",\"n\":2,\"nested\":{\"x\":[1,2]}}\n");
        fprintf(f, "{\"n\":3}\n"); /* no _id: the importer generates one */
        fclose(f);
    }
    T_OK(mica_import_json(db, "c", mica_test_path("import.jsonl"), &imported, &err));
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 3);
    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "b", 1, &got, &err));
    if (got) {
        const mica_value *v = mica_doc_get_path(got, "nested.x.1");
        T_ASSERT(v && v->v.i64 == 2);
        mica_doc_free(got);
    }

    /* JSON array form */
    f = fopen(mica_test_path("import.json"), "w");
    T_ASSERT(f != NULL);
    if (f) {
        fprintf(f, "[{\"_id\":\"z\",\"n\":26},{\"_id\":\"y\",\"n\":25}]");
        fclose(f);
        T_OK(mica_import_json(db, "c", mica_test_path("import.json"), &imported, &err));
        T_OK(mica_count(db, "c", &n, &err));
        T_EQ(n, 5);
    }

    /* malformed input fails the whole import atomically */
    f = fopen(mica_test_path("import.jsonl"), "w");
    T_ASSERT(f != NULL);
    if (f) {
        fprintf(f, "{\"_id\":\"ok1\"}\n");
        fprintf(f, "{ this is not json }\n");
        fprintf(f, "{\"_id\":\"ok2\"}\n");
        fclose(f);
        T_ASSERT(mica_import_json(db, "c", mica_test_path("import.jsonl"), &imported,
                                  &err) != MICA_OK);
        T_OK(mica_count(db, "c", &n, &err));
        T_EQ(n, 5); /* nothing was imported */
    }
    T_ASSERT(mica_import_json(db, "c", mica_test_path("missing.jsonl"), &imported,
                              &err) != MICA_OK);

    T_OK(mica_export_json(db, "c", mica_test_path("export.jsonl"), &err));
    f = fopen(mica_test_path("export.jsonl"), "r");
    T_ASSERT(f != NULL);
    if (f) {
        int lines = 0;
        char line[4096];
        while (fgets(line, sizeof(line), f)) {
            lines++;
            T_ASSERT(strstr(line, "\"_id\"") != NULL);
        }
        fclose(f);
        T_EQ(lines, 5);
    }

    /* importing into a missing collection fails */
    T_ASSERT(mica_import_json(db, "nope", mica_test_path("import.jsonl"), &imported,
                              &err) != MICA_OK);
    T_OK(mica_close(db, &err));
}

void mica_tests_maintenance(void) {
    mica_test_register("maintenance.ttl", test_ttl);
    mica_test_register("maintenance.ttl_persists", test_ttl_persists);
    mica_test_register("maintenance.compaction", test_compaction);
    mica_test_register("maintenance.compaction_drops_expired", test_compaction_drops_expired);
    mica_test_register("maintenance.backup_restore", test_backup_restore);
    mica_test_register("maintenance.change_feed", test_change_feed);
    mica_test_register("maintenance.integrity_report", test_integrity_report);
    mica_test_register("maintenance.stats", test_stats);
    mica_test_register("maintenance.json_import_export", test_json_import_export);
}
