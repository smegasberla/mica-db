/*
 * mica_bench.c - measured workloads for MicaDB.
 *
 * Every workload reports throughput, mean / median / p99 latency, the size of
 * the database file, the library heap usage and the page cache counters, so
 * the numbers can be compared against other engines or against a later
 * build of this one.
 *
 * usage: mica_bench [workload] [operations] [page_size] [cache_kib] [durability]
 *   durability 0 = full (default), 1 = normal, 2 = off
 *
 *   workload   all (default) | insert | batch | get | seq | update | delete |
 *              mixed | query_index | query_scan | large | reopen
 *   operations records per workload (default 50000)
 *
 * The database lives in a fresh temporary directory that is removed on exit.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ utils */

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint64_t rng_next(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static char g_dir[512];

static void die(const char *what, int rc, const mica_err *err) {
    fprintf(stderr, "bench: %s: %s", what, mica_strerror(rc));
    if (err && err->msg[0]) fprintf(stderr, " (%s)", err->msg);
    fprintf(stderr, "\n");
    exit(1);
}

static void check(int rc, const char *what, const mica_err *err) {
    if (rc != MICA_OK) die(what, rc, err);
}

static uint64_t file_size(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (uint64_t)st.st_size;
}

/* --------------------------------------------------------------- documents */

static mica_doc *make_doc(int i, size_t blob) {
    mica_doc *d = mica_doc_new();
    if (!d) return NULL;
    char name[32];
    snprintf(name, sizeof(name), "user-%06d", i);
    mica_value v = mica_value_string(name);
    mica_doc_set(d, "name", &v);
    mica_value_free(&v);
    v = mica_value_int(i % 1000);
    mica_doc_set(d, "age", &v);
    mica_value_free(&v);
    v = mica_value_string(i % 3 == 0 ? "Rome" : (i % 3 == 1 ? "Milan" : "Turin"));
    mica_doc_set_path(d, "profile.city", &v);
    mica_value_free(&v);
    v = mica_value_bool(i & 1);
    mica_doc_set(d, "active", &v);
    mica_value_free(&v);
    if (blob) {
        char *buf = (char *)malloc(blob);
        if (buf) {
            for (size_t k = 0; k < blob; k++) buf[k] = (char)(k * 7 + i);
            v = mica_value_binary(buf, blob);
            mica_doc_set(d, "payload", &v);
            mica_value_free(&v);
            free(buf);
        }
    }
    return d;
}

static void key_for(char *out, size_t cap, int i) {
    snprintf(out, cap, "key%08d", i);
}

/* ----------------------------------------------------------------- results */

typedef struct result {
    const char *name;
    uint64_t    ops;
    uint64_t    total_ns;
    uint64_t    p50_ns;
    uint64_t    p99_ns;
    uint64_t    max_ns;
    uint64_t    db_bytes;
    uint64_t    mem_bytes;
    uint64_t    cache_pages;
    uint64_t    cache_bytes;
    uint64_t    cache_limit;
    uint64_t    cache_hits;
    uint64_t    cache_misses;
    uint64_t    wal_bytes;
} result;

static void finish(result *r, const char *name, uint64_t *samples, uint64_t ops,
                   uint64_t total_ns, mica_db *db, const char *path) {
    memset(r, 0, sizeof(*r));
    r->name = name;
    r->ops = ops;
    r->total_ns = total_ns;
    if (ops && samples) {
        qsort(samples, ops, sizeof(uint64_t), cmp_u64);
        r->p50_ns = samples[ops / 2];
        r->p99_ns = samples[ops - ops / 100 - 1 < ops ? ops - ops / 100 - 1 : ops - 1];
        r->max_ns = samples[ops - 1];
    }
    r->db_bytes = file_size(path);
    r->mem_bytes = mica_memory_usage();
    if (db) {
        mica_stats st;
        mica_err err;
        mica_err_clear(&err);
        if (mica_get_stats(db, &st, &err) == MICA_OK) {
            r->cache_pages = st.cache_pages;
            r->cache_bytes = st.cache_bytes;
            r->cache_limit = st.cache_limit_bytes;
            r->cache_hits = st.cache_hits;
            r->cache_misses = st.cache_misses;
            r->wal_bytes = st.wal_size_bytes;
        }
    }
}

static void print_header(void) {
    printf("%-14s %10s %12s %10s %10s %10s %12s %10s %10s\n", "workload", "ops",
           "ops/sec", "avg us", "p50 us", "p99 us", "db bytes", "heap kB", "cache kB");
    printf("-------------- ---------- ------------ ---------- ---------- ---------- "
           "------------ ---------- ----------\n");
}

static void print_result(const result *r) {
    double secs = (double)r->total_ns / 1e9;
    double ops_sec = secs > 0 ? (double)r->ops / secs : 0;
    double avg_us = r->ops ? (double)r->total_ns / (double)r->ops / 1000.0 : 0;
    printf("%-14s %10llu %12.0f %10.2f %10.2f %10.2f %12llu %10llu %10llu\n", r->name,
           (unsigned long long)r->ops, ops_sec, avg_us, (double)r->p50_ns / 1000.0,
           (double)r->p99_ns / 1000.0, (unsigned long long)r->db_bytes,
           (unsigned long long)(r->mem_bytes / 1024), (unsigned long long)(r->cache_bytes / 1024));
}

/* --------------------------------------------------------------- workloads */

typedef struct bench_cfg {
    size_t page_size;
    size_t cache_bytes;
    int    durability;
} bench_cfg;

/* Remove the database and its log so every workload starts from scratch. */
static void fresh_db(const char *path) {
    char wal[700];
    unlink(path);
    snprintf(wal, sizeof(wal), "%s-wal", path);
    unlink(wal);
    snprintf(wal, sizeof(wal), "%s-tmp", path);
    unlink(wal);
}

static mica_db *open_bench(const char *path, const bench_cfg *bc, int create) {
    mica_config cfg;
    mica_config_default(&cfg);
    cfg.page_size = bc->page_size;
    cfg.cache_bytes = bc->cache_bytes;
    cfg.durability = bc->durability;
    cfg.create_if_missing = create;
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    int rc = mica_open(path, &cfg, &db, &err);
    if (rc != MICA_OK) die("open", rc, &err);
    return db;
}

static void bench_insert(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (n ? n : 1));
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    for (uint64_t i = 0; i < n; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        uint64_t t0 = now_ns();
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        samples[i] = now_ns() - t0;
        mica_doc_free(d);
        if (rc != MICA_OK) die("put", rc, &err);
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "insert", samples, n, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_batch(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    const size_t batch = 1000;
    size_t batches = (size_t)((n + batch - 1) / batch);
    if (batches == 0) batches = 1;
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * batches);
    mica_record *recs = (mica_record *)malloc(sizeof(mica_record) * batch);
    mica_doc **docs = (mica_doc **)malloc(sizeof(mica_doc *) * batch);
    char (*keys)[32] = malloc(sizeof(char[32]) * batch);
    if (!samples || !recs || !docs || !keys) die("malloc", MICA_ERR_NOMEM, NULL);

    uint64_t start = now_ns();
    uint64_t done = 0;
    for (size_t b = 0; b < batches; b++) {
        size_t cnt = (size_t)(n - done < batch ? n - done : batch);
        for (size_t i = 0; i < cnt; i++) {
            key_for(keys[i], sizeof(keys[i]), (int)(done + i));
            docs[i] = make_doc((int)(done + i), 0);
            recs[i].key.ptr = keys[i];
            recs[i].key.len = strlen(keys[i]);
            recs[i].doc = docs[i];
        }
        uint64_t t0 = now_ns();
        int rc = mica_put_many(db, "b", recs, cnt, &err);
        samples[b] = now_ns() - t0;
        for (size_t i = 0; i < cnt; i++) mica_doc_free(docs[i]);
        if (rc != MICA_OK) die("put_many", rc, &err);
        done += cnt;
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "batch", samples, batches, total, db, path);
    r.ops = done;
    print_result(&r);
    free(samples);
    free(recs);
    free(docs);
    free(keys);
    mica_close(db, NULL);
}

static void bench_get(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    uint64_t seed = n < 100000 ? n : 100000;
    for (uint64_t i = 0; i < seed; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (n ? n : 1));
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    for (uint64_t i = 0; i < n; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)(rng_next() % seed));
        mica_doc *got = NULL;
        uint64_t t0 = now_ns();
        int rc = mica_get(db, "b", key, strlen(key), &got, &err);
        samples[i] = now_ns() - t0;
        if (rc != MICA_OK) die("get", rc, &err);
        mica_doc_free(got);
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "get", samples, n, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_seq(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    for (uint64_t i = 0; i < n; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (n ? n : 1));
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    uint64_t seen = 0;
    mica_cursor *cur = NULL;
    check(mica_scan(db, "b", &cur, &err), "scan", &err);
    mica_key key;
    mica_doc *doc = NULL;
    for (;;) {
        uint64_t t0 = now_ns();
        int rc = mica_cursor_next(cur, &key, &doc, &err);
        samples[seen < n ? seen : n - 1] = now_ns() - t0;
        if (rc == MICA_DONE) break;
        if (rc != MICA_OK) die("cursor_next", rc, &err);
        seen++;
        mica_doc_free(doc);
    }
    mica_cursor_close(cur);
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "seq", samples, seen, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_update(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    uint64_t seed = n < 100000 ? n : 100000;
    for (uint64_t i = 0; i < seed; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (n ? n : 1));
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    for (uint64_t i = 0; i < n; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)(rng_next() % seed));
        mica_doc *d = make_doc((int)(i + 1000000), 0);
        uint64_t t0 = now_ns();
        int rc = mica_upsert(db, "b", key, strlen(key), d, &err);
        samples[i] = now_ns() - t0;
        mica_doc_free(d);
        if (rc != MICA_OK) die("upsert", rc, &err);
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "update", samples, n, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_delete(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    for (uint64_t i = 0; i < n; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (n ? n : 1));
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    for (uint64_t i = 0; i < n; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        uint64_t t0 = now_ns();
        int rc = mica_delete(db, "b", key, strlen(key), &err);
        samples[i] = now_ns() - t0;
        if (rc != MICA_OK) die("delete", rc, &err);
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "delete", samples, n, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_mixed(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    uint64_t seed = 50000;
    for (uint64_t i = 0; i < seed; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (n ? n : 1));
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    uint64_t inserted = seed;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t roll = rng_next() % 100;
        uint64_t t0 = now_ns();
        if (roll < 50) {
            char key[32];
            key_for(key, sizeof(key), (int)(rng_next() % inserted));
            mica_doc *got = NULL;
            int rc = mica_get(db, "b", key, strlen(key), &got, &err);
            if (rc != MICA_OK) die("get", rc, &err);
            mica_doc_free(got);
        } else if (roll < 90) {
            char key[32];
            key_for(key, sizeof(key), (int)(rng_next() % inserted));
            mica_doc *d = make_doc((int)i, 0);
            int rc = mica_upsert(db, "b", key, strlen(key), d, &err);
            mica_doc_free(d);
            if (rc != MICA_OK) die("upsert", rc, &err);
        } else {
            char key[32];
            key_for(key, sizeof(key), (int)inserted);
            mica_doc *d = make_doc((int)inserted, 0);
            int rc = mica_put(db, "b", key, strlen(key), d, &err);
            mica_doc_free(d);
            if (rc != MICA_OK) die("put", rc, &err);
            inserted++;
        }
        samples[i] = now_ns() - t0;
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "mixed", samples, n, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_query(const bench_cfg *bc, uint64_t n, const char *path, int indexed) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    if (indexed) {
        check(mica_index_create(db, "b", "by_age", "age", 0, &err), "index_create", &err);
        check(mica_index_create(db, "b", "by_city", "profile.city", 0, &err),
              "index_create", &err);
    }
    uint64_t records = 50000;
    for (uint64_t i = 0; i < records; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    uint64_t queries = n / 100 ? n / 100 : 1;
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * queries);
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t matched = 0;
    uint64_t start = now_ns();
    for (uint64_t q = 0; q < queries; q++) {
        mica_query *query = mica_query_new();
        mica_value v = mica_value_int((int64_t)(rng_next() % 1000));
        mica_cond *cond = mica_cond_eq("age", &v);
        mica_value city = mica_value_string("Rome");
        mica_cond *cond2 = mica_cond_eq("profile.city", &city);
        mica_query_set_filter(query, mica_cond_and(cond, cond2));
        mica_query_set_limit(query, 50);
        mica_cursor *cur = NULL;
        uint64_t t0 = now_ns();
        int rc = mica_find(db, "b", query, &cur, &err);
        if (rc != MICA_OK) die("find", rc, &err);
        mica_key key;
        mica_doc *doc = NULL;
        while (mica_cursor_next(cur, &key, &doc, &err) == MICA_OK) {
            matched++;
            mica_doc_free(doc);
        }
        mica_cursor_close(cur);
        samples[q] = now_ns() - t0;
        mica_query_free(query);
        mica_value_free(&city);
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, indexed ? "query_index" : "query_scan", samples, queries, total, db, path);
    print_result(&r);
    printf("               %.1f results per query over %llu records\n",
           queries ? (double)matched / (double)queries : 0.0,
           (unsigned long long)records);
    free(samples);
    mica_close(db, NULL);
}

static void bench_large(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    uint64_t count = n / 100 ? n / 100 : 1;
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * count);
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    for (uint64_t i = 0; i < count; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 64 * 1024);
        uint64_t t0 = now_ns();
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        samples[i] = now_ns() - t0;
        mica_doc_free(d);
        if (rc != MICA_OK) die("put large", rc, &err);
    }
    uint64_t total = now_ns() - start;
    result r;
    finish(&r, "large", samples, count, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

static void bench_reopen(const bench_cfg *bc, uint64_t n, const char *path) {
    fresh_db(path);
    mica_db *db = open_bench(path, bc, 1);
    mica_err err;
    mica_err_clear(&err);
    check(mica_collection_create(db, "b", &err), "collection_create", &err);
    uint64_t records = 50000;
    for (uint64_t i = 0; i < records; i++) {
        char key[32];
        key_for(key, sizeof(key), (int)i);
        mica_doc *d = make_doc((int)i, 0);
        int rc = mica_put(db, "b", key, strlen(key), d, &err);
        mica_doc_free(d);
        if (rc != MICA_OK) die("seed put", rc, &err);
    }
    mica_close(db, NULL);

    uint64_t cycles = n / 1000 ? n / 1000 : 1;
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * cycles);
    if (!samples) die("malloc", MICA_ERR_NOMEM, NULL);
    uint64_t start = now_ns();
    for (uint64_t c = 0; c < cycles; c++) {
        uint64_t t0 = now_ns();
        db = open_bench(path, bc, 0);
        uint64_t cnt = 0;
        int rc = mica_count(db, "b", &cnt, &err);
        if (rc != MICA_OK) die("count", rc, &err);
        mica_close(db, NULL);
        samples[c] = now_ns() - t0;
    }
    uint64_t total = now_ns() - start;
    db = open_bench(path, bc, 0);
    result r;
    finish(&r, "reopen", samples, cycles, total, db, path);
    print_result(&r);
    free(samples);
    mica_close(db, NULL);
}

/* ------------------------------------------------------------------- main */

int main(int argc, char **argv) {
    const char *workload = argc > 1 ? argv[1] : "all";
    uint64_t n = argc > 2 ? strtoull(argv[2], NULL, 10) : 50000;
    bench_cfg bc;
    bc.page_size = argc > 3 ? (size_t)strtoull(argv[3], NULL, 10) : 4096;
    bc.cache_bytes = (argc > 4 ? (size_t)strtoull(argv[4], NULL, 10) : 4096) * 1024;
    bc.durability = argc > 5 ? atoi(argv[5]) : MICA_DURABILITY_FULL;
    if (bc.durability < MICA_DURABILITY_FULL || bc.durability > MICA_DURABILITY_OFF)
        bc.durability = MICA_DURABILITY_FULL;

    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(g_dir, sizeof(g_dir), "%s/micadb-bench-XXXXXX", tmp);
    if (!mkdtemp(g_dir)) {
        fprintf(stderr, "bench: cannot create a scratch directory\n");
        return 1;
    }

    printf("MicaDB %s benchmark\n", mica_version());
    printf("operations   %llu per workload\n", (unsigned long long)n);
    printf("page size    %zu bytes\n", bc.page_size);
    printf("page cache   %zu bytes\n", bc.cache_bytes);
    printf("durability   %s\n",
           bc.durability == MICA_DURABILITY_FULL     ? "full (fsync per commit)"
           : bc.durability == MICA_DURABILITY_NORMAL ? "normal (fsync at checkpoint)"
                                                      : "off (no fsync)");
    printf("scratch dir  %s\n\n", g_dir);

    char path[600];
    snprintf(path, sizeof(path), "%s/bench.mica", g_dir);
    print_header();

    int all = strcmp(workload, "all") == 0;
    if (all || strcmp(workload, "insert") == 0) bench_insert(&bc, n, path);
    if (all || strcmp(workload, "batch") == 0) bench_batch(&bc, n, path);
    if (all || strcmp(workload, "get") == 0) bench_get(&bc, n, path);
    if (all || strcmp(workload, "seq") == 0) bench_seq(&bc, n, path);
    if (all || strcmp(workload, "update") == 0) bench_update(&bc, n, path);
    if (all || strcmp(workload, "delete") == 0) bench_delete(&bc, n, path);
    if (all || strcmp(workload, "mixed") == 0) bench_mixed(&bc, n, path);
    if (all || strcmp(workload, "query_index") == 0) bench_query(&bc, n, path, 1);
    if (all || strcmp(workload, "query_scan") == 0) bench_query(&bc, n, path, 0);
    if (all || strcmp(workload, "large") == 0) bench_large(&bc, n, path);
    if (all || strcmp(workload, "reopen") == 0) bench_reopen(&bc, n, path);

    /* Clean up the scratch directory. */
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    int ignored = system(cmd);
    (void)ignored;
    printf("\nlatency columns are per operation; db bytes is the database file "
           "after the workload,\nheap kB is the library allocator, cache kB is the "
           "page cache.\n");
    return 0;
}
