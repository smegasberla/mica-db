/* test_txn.c - transactions, WAL recovery, failure injection, concurrency. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

#include <pthread.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Fault injection hooks (src/platform/mica_platform.c, built into the test
 * library with -DMICA_FAULT_INJECTION). */
void mica_fi_reset(void);
void mica_fi_crash_after_writes(long n);
void mica_fi_fail_after_writes(long n);
long mica_fi_write_count(void);

static mica_db *open_db(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    if (mica_open(mica_test_path("test.mica"), &cfg, &db, &err) != MICA_OK) {
        mica_test_fail(__FILE__, __LINE__, "open: %s", err.msg);
        return NULL;
    }
    return db;
}

static void put_n(mica_db *db, const char *coll, int from, int to) {
    mica_err err;
    mica_err_clear(&err);
    for (int i = from; i < to; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%04d", i);
        mica_doc *d = mica_test_doc("user", i, 1);
        if (mica_put(db, coll, key, strlen(key), d, &err) != MICA_OK)
            mica_test_fail(__FILE__, __LINE__, "put %s: %s", key, err.msg);
        mica_doc_free(d);
    }
}

static void test_commit_and_rollback(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));

    /* rollback */
    T_OK(mica_txn_begin(db, &err));
    put_n(db, "c", 0, 50);
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 50); /* reads see the transaction's own writes */
    T_OK(mica_txn_rollback(db, &err));
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 0);
    mica_doc *got = NULL;
    T_ERR(mica_get(db, "c", "k0000", 5, &got, &err), MICA_ERR_NOT_FOUND);

    /* commit */
    T_OK(mica_txn_begin(db, &err));
    put_n(db, "c", 0, 50);
    T_OK(mica_txn_commit(db, &err));
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 50);

    /* a rolled back update leaves the original value */
    T_OK(mica_txn_begin(db, &err));
    mica_doc *d = mica_test_doc("changed", 999, 0);
    T_OK(mica_update(db, "c", "k0000", 5, d, &err));
    T_OK(mica_txn_rollback(db, &err));
    T_OK(mica_get(db, "c", "k0000", 5, &got, &err));
    if (got) {
        const mica_value *v = mica_doc_get(got, "name");
        T_ASSERT(v && strcmp(v->v.bytes.ptr, "user") == 0);
        mica_doc_free(got);
    }

    /* rollback also undoes index and collection changes */
    T_OK(mica_txn_begin(db, &err));
    T_OK(mica_index_create(db, "c", "by_age", "age", 0, &err));
    T_OK(mica_collection_create(db, "temp", &err));
    T_OK(mica_txn_rollback(db, &err));
    char **names = NULL;
    size_t cnt = 0;
    T_OK(mica_index_list(db, "c", &names, &cnt, &err));
    T_EQ(cnt, 0);
    mica_string_list_free(names, cnt);
    int exists = 0;
    T_OK(mica_collection_exists(db, "temp", &exists, &err));
    T_EQ(exists, 0);

    /* implicit transactions */
    put_n(db, "c", 100, 110);
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 60);

    /* state machine */
    T_ERR(mica_txn_commit(db, &err), MICA_ERR_NO_TXN);
    T_ERR(mica_txn_rollback(db, &err), MICA_ERR_NO_TXN);
    T_OK(mica_txn_begin(db, &err));
    T_ERR(mica_txn_begin(db, &err), MICA_ERR_TXN_ACTIVE);
    T_OK(mica_txn_rollback(db, &err));

    mica_doc_free(d);
    T_OK(mica_close(db, &err));
}

static void test_atomicity_of_failed_batch(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    T_OK(mica_index_create(db, "c", "by_age", "age", 1, &err));

    /* the batch fails half way through; nothing may be visible afterwards */
    char keys[5][32];
    mica_doc *docs[5];
    mica_record recs[5];
    for (int i = 0; i < 5; i++) {
        snprintf(keys[i], sizeof(keys[i]), "b%d", i);
        docs[i] = mica_test_doc("dup", 7, 1); /* same age: unique violation */
        recs[i].key.ptr = keys[i];
        recs[i].key.len = strlen(keys[i]);
        recs[i].doc = docs[i];
    }
    T_ERR(mica_put_many(db, "c", recs, 5, &err), MICA_ERR_UNIQUE_VIOLATION);
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 0);
    for (int i = 0; i < 5; i++) mica_doc_free(docs[i]);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_wal_recovery_without_close(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    put_n(db, "c", 0, 100);
    T_OK(mica_close(db, &err));

    /* A process that writes and then dies without closing must lose nothing:
     * the committed transactions are in the WAL. */
    pid_t pid = fork();
    T_ASSERT(pid >= 0);
    if (pid == 0) {
        mica_config cfg;
        mica_config_default(&cfg);
        mica_db *child = NULL;
        if (mica_open(mica_test_path("test.mica"), &cfg, &child, NULL) != MICA_OK) _exit(3);
        mica_err e2;
        mica_err_clear(&e2);
        for (int i = 100; i < 200; i++) {
            char key[16];
            snprintf(key, sizeof(key), "k%04d", i);
            mica_doc *d = mica_test_doc("user", i, 1);
            if (mica_put(child, "c", key, strlen(key), d, &e2) != MICA_OK) _exit(4);
            mica_doc_free(d);
        }
        _exit(0); /* no mica_close, no flush */
    }
    int status = 0;
    T_ASSERT(waitpid(pid, &status, 0) == pid);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    db = open_db();
    if (!db) return;
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 200);
    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "k0150", 5, &got, &err));
    T_ASSERT(got != NULL);
    mica_doc_free(got);
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

static void test_crash_during_write(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    put_n(db, "c", 0, 100);
    T_OK(mica_close(db, &err));

    /* The child dies in the middle of a write, leaving a torn WAL record. */
    pid_t pid = fork();
    T_ASSERT(pid >= 0);
    if (pid == 0) {
        mica_config cfg;
        mica_config_default(&cfg);
        mica_db *child = NULL;
        if (mica_open(mica_test_path("test.mica"), &cfg, &child, NULL) != MICA_OK) _exit(3);
        mica_fi_reset();
        mica_fi_crash_after_writes(14);
        mica_err e2;
        mica_err_clear(&e2);
        for (int i = 100; i < 400; i++) {
            char key[16];
            snprintf(key, sizeof(key), "k%04d", i);
            mica_doc *d = mica_test_doc("user", i, 1);
            mica_put(child, "c", key, strlen(key), d, &e2);
            mica_doc_free(d);
        }
        _exit(0);
    }
    int status = 0;
    T_ASSERT(waitpid(pid, &status, 0) == pid);

    db = open_db();
    if (!db) return;
    /* everything committed before the crash is intact ... */
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_ASSERT(n >= 100);
    T_ASSERT(n <= 400);
    for (int i = 0; i < 100; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%04d", i);
        mica_doc *got = NULL;
        if (mica_get(db, "c", key, strlen(key), &got, &err) != MICA_OK)
            mica_test_fail(__FILE__, __LINE__, "lost committed record %s", key);
        mica_doc_free(got);
    }
    /* ... and the database is structurally sound */
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    uint64_t live = rep.records_checked;
    mica_check_report_free(&rep);
    /* the WAL can be truncated and the database keeps working */
    T_OK(mica_flush(db, &err));
    put_n(db, "c", 1000, 1100);
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, live + 100);
    T_OK(mica_close(db, &err));

    /* reopening still works */
    db = open_db();
    if (!db) return;
    T_OK(mica_count(db, "c", &n, &err));
    T_ASSERT(n >= 200);
    T_OK(mica_close(db, &err));
}

static void test_io_error_injection(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    put_n(db, "c", 0, 20);

    /* Make the next write fail. */
    mica_fi_reset();
    mica_fi_fail_after_writes(2);
    mica_doc *d = mica_test_doc("doomed", 1, 1);
    int rc = mica_put(db, "c", "fail", 4, d, &err);
    mica_doc_free(d);
    T_ASSERT(rc != MICA_OK);
    mica_fi_reset();

    /* The failed operation left nothing behind and the handle still works. */
    int exists = 0;
    T_OK(mica_exists(db, "c", "fail", 4, &exists, &err));
    T_EQ(exists, 0);
    uint64_t n = 0;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 20);
    put_n(db, "c", 20, 40);
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 40);

    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));

    /* The WAL written around the failure is still recoverable. */
    db = open_db();
    if (!db) return;
    T_OK(mica_count(db, "c", &n, &err));
    T_EQ(n, 40);
    T_OK(mica_close(db, &err));
    mica_fi_reset();
}

typedef struct reader_ctx {
    mica_db *db;
    int      failures;
    int      reads;
} reader_ctx;

static void *reader_thread(void *arg) {
    reader_ctx *ctx = (reader_ctx *)arg;
    for (int i = 0; i < 4000; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%04d", i % 300);
        mica_doc *d = NULL;
        mica_err err;
        mica_err_clear(&err);
        if (mica_get(ctx->db, "c", key, strlen(key), &d, &err) != MICA_OK || !d) {
            ctx->failures++;
        } else {
            const mica_value *v = mica_doc_get(d, "name");
            if (!v || v->type != MICA_TYPE_STRING) ctx->failures++;
            mica_doc_free(d);
        }
        ctx->reads++;
    }
    return NULL;
}

static void *writer_thread(void *arg) {
    mica_db *db = (mica_db *)arg;
    for (int i = 0; i < 600; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%04d", i % 300);
        mica_doc *d = mica_test_doc("updated", i, 1);
        mica_err err;
        mica_err_clear(&err);
        if (mica_upsert(db, "c", key, strlen(key), d, &err) != MICA_OK) return (void *)1;
        mica_doc_free(d);
    }
    return NULL;
}

static void test_concurrent_readers_and_writer(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));
    put_n(db, "c", 0, 300);

    pthread_t readers[4];
    reader_ctx ctx[4];
    pthread_t writer;
    for (int i = 0; i < 4; i++) {
        ctx[i].db = db;
        ctx[i].failures = 0;
        ctx[i].reads = 0;
        T_ASSERT(pthread_create(&readers[i], NULL, reader_thread, &ctx[i]) == 0);
    }
    T_ASSERT(pthread_create(&writer, NULL, writer_thread, db) == 0);

    void *wres = NULL;
    pthread_join(writer, &wres);
    T_ASSERT(wres == NULL);
    for (int i = 0; i < 4; i++) {
        pthread_join(readers[i], NULL);
        T_EQ(ctx[i].failures, 0);
        T_EQ(ctx[i].reads, 4000);
    }
    mica_check_report rep;
    T_OK(mica_check(db, &rep, &err));
    T_ASSERT(rep.ok);
    mica_check_report_free(&rep);
    T_OK(mica_close(db, &err));
}

typedef struct busy_ctx {
    mica_db *db;
    int      rc;
} busy_ctx;

static void *busy_writer(void *arg) {
    busy_ctx *ctx = (busy_ctx *)arg;
    mica_doc *d = mica_test_doc("x", 1, 1);
    mica_err err;
    mica_err_clear(&err);
    ctx->rc = mica_put(ctx->db, "c", "other", 5, d, &err);
    mica_doc_free(d);
    return NULL;
}

static void test_single_writer(void) {
    mica_db *db = open_db();
    if (!db) return;
    mica_err err;
    mica_err_clear(&err);
    T_OK(mica_collection_create(db, "c", &err));

    /* while a transaction is open another thread may read but not write */
    T_OK(mica_txn_begin(db, &err));
    busy_ctx ctx = {db, 0};
    pthread_t th;
    T_ASSERT(pthread_create(&th, NULL, busy_writer, &ctx) == 0);
    pthread_join(th, NULL);
    T_ERR(ctx.rc, MICA_ERR_BUSY);
    T_OK(mica_txn_rollback(db, &err));

    /* with no transaction open the other thread wins */
    T_ASSERT(pthread_create(&th, NULL, busy_writer, &ctx) == 0);
    pthread_join(th, NULL);
    T_OK(ctx.rc);
    T_OK(mica_close(db, &err));
}

void mica_tests_txn(void) {
    mica_test_register("txn.commit_and_rollback", test_commit_and_rollback);
    mica_test_register("txn.atomicity_of_failed_batch", test_atomicity_of_failed_batch);
    mica_test_register("txn.wal_recovery_without_close", test_wal_recovery_without_close);
    mica_test_register("txn.crash_during_write", test_crash_during_write);
    mica_test_register("txn.io_error_injection", test_io_error_injection);
    mica_test_register("txn.concurrent_readers_and_writer",
                       test_concurrent_readers_and_writer);
    mica_test_register("txn.single_writer", test_single_writer);
}
