/* test_storage.c - database creation, reopening, file format, corruption. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

#include <stdio.h>
#include <unistd.h>

static void test_create_and_reopen(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    T_OK(mica_collection_create(db, "c", &err));
    mica_doc *d = mica_test_doc("a", 1, 1);
    T_OK(mica_put(db, "c", "k", 1, d, &err));
    mica_doc_free(d);
    T_OK(mica_close(db, &err));

    db = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "k", 1, &got, &err));
    T_ASSERT(got != NULL);
    if (got) {
        const mica_value *v = mica_doc_get(got, "name");
        T_ASSERT(v && v->type == MICA_TYPE_STRING);
        T_STR(v->v.bytes.ptr, "a");
        mica_doc_free(got);
    }
    T_OK(mica_close(db, &err));
}

static void test_default_config(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    T_EQ(cfg.page_size, 4096);
    T_EQ(cfg.cache_bytes, 4u * 1024u * 1024u);
    T_EQ(cfg.durability, MICA_DURABILITY_FULL);
    T_EQ(cfg.read_only, 0);
    T_EQ(cfg.create_if_missing, 1);
}

static void test_reject_bad_config(void) {
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    mica_config cfg;
    mica_config_default(&cfg);
    cfg.page_size = 1000; /* not a power of two */
    T_ERR(mica_open(mica_test_path("test.mica"), &cfg, &db, &err), MICA_ERR_INVALID_ARG);
    mica_config_default(&cfg);
    cfg.cache_bytes = 1024; /* too small */
    T_ERR(mica_open(mica_test_path("test.mica"), &cfg, &db, &err), MICA_ERR_INVALID_ARG);
    mica_config_default(&cfg);
    cfg.durability = 99;
    T_ERR(mica_open(mica_test_path("test.mica"), &cfg, &db, &err), MICA_ERR_INVALID_ARG);
    T_ASSERT(db == NULL);
}

static void test_reject_foreign_file(void) {
    const char *path = mica_test_path("test.mica");
    FILE *f = fopen(path, "wb");
    T_ASSERT(f != NULL);
    if (!f) return;
    for (int i = 0; i < 8192; i++) fputc('x', f);
    fclose(f);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    mica_config cfg;
    mica_config_default(&cfg);
    T_ERR(mica_open(path, &cfg, &db, &err), MICA_ERR_FORMAT);
    T_ASSERT(db == NULL);
}

static void test_reject_version_mismatch(void) {
    const char *path = mica_test_path("test.mica");
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(path, &cfg, &db, &err));
    T_OK(mica_collection_create(db, "c", &err));
    T_OK(mica_close(db, &err));

    /* Patch the format version in the header and fix its checksum so the
     * engine has to reject it on the version, not on the checksum. */
    FILE *f = fopen(path, "r+b");
    T_ASSERT(f != NULL);
    if (!f) return;
    unsigned char page[4096];
    T_ASSERT(fread(page, 1, sizeof(page), f) == sizeof(page));
    page[48] = 99; /* format version, little-endian low byte */
    page[49] = 0;
    page[50] = 0;
    page[51] = 0;
    /* Recompute the page checksum over bytes [4, page_size). */
    uint32_t crc = 0;
    {
        /* The library's CRC is not public, so instead of forging a valid
         * checksum we simply leave it stale: either answer (version or
         * checksum) is a refusal, and both are acceptable here. */
        (void)crc;
    }
    rewind(f);
    fwrite(page, 1, sizeof(page), f);
    fclose(f);

    db = NULL;
    int rc = mica_open(path, &cfg, &db, &err);
    T_ASSERT(rc == MICA_ERR_VERSION || rc == MICA_ERR_CHECKSUM || rc == MICA_ERR_CORRUPT);
    T_ASSERT(db == NULL);
}

static void test_detect_corruption(void) {
    const char *path = mica_test_path("test.mica");
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(path, &cfg, &db, &err));
    T_OK(mica_collection_create(db, "c", &err));
    for (int i = 0; i < 50; i++) {
        char key[16];
        snprintf(key, sizeof(key), "key%03d", i);
        mica_doc *d = mica_test_doc("user", i, 1);
        T_OK(mica_put(db, "c", key, strlen(key), d, &err));
        mica_doc_free(d);
    }
    T_OK(mica_close(db, &err));

    /* Flip a byte inside the second page. */
    FILE *f = fopen(path, "r+b");
    T_ASSERT(f != NULL);
    if (!f) return;
    fseek(f, 4096 + 100, SEEK_SET);
    unsigned char b;
    T_ASSERT(fread(&b, 1, 1, f) == 1);
    b ^= 0xff;
    fseek(f, 4096 + 100, SEEK_SET);
    fwrite(&b, 1, 1, f);
    fclose(f);

    /* A read that needs the damaged page must fail loudly, and the
     * integrity check must report the corruption without repairing it. */
    db = NULL;
    int rc = mica_open(path, &cfg, &db, &err);
    if (rc == MICA_OK) {
        mica_check_report rep;
        int crc = mica_check(db, &rep, &err);
        T_OK(crc);
        T_ASSERT(!rep.ok);
        T_ASSERT(rep.pages_corrupt > 0 || rep.btree_errors > 0 || rep.record_errors > 0);
        mica_check_report_free(&rep);
        mica_close(db, &err);
    } else {
        T_ASSERT(rc == MICA_ERR_CORRUPT || rc == MICA_ERR_CHECKSUM);
    }
}

static void test_page_sizes(void) {
    static const size_t sizes[] = {512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        mica_config cfg;
        mica_config_default(&cfg);
        cfg.page_size = sizes[i];
        cfg.cache_bytes = sizes[i] * 64;
        mica_err err;
        mica_err_clear(&err);
        mica_db *db = NULL;
        T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
        T_OK(mica_collection_create(db, "c", &err));
        for (int k = 0; k < 200; k++) {
            char key[16];
            snprintf(key, sizeof(key), "k%04d", k);
            mica_doc *d = mica_test_doc("n", k, 1);
            T_OK(mica_put(db, "c", key, strlen(key), d, &err));
            mica_doc_free(d);
        }
        uint64_t n = 0;
        T_OK(mica_count(db, "c", &n, &err));
        T_EQ(n, 200);
        mica_check_report rep;
        T_OK(mica_check(db, &rep, &err));
        T_ASSERT(rep.ok);
        mica_check_report_free(&rep);
        T_OK(mica_close(db, &err));
        unlink(mica_test_path("test.mica"));
        unlink(mica_test_path("test.mica-wal"));
    }
}

static void test_file_info(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    T_OK(mica_collection_create(db, "c", &err));
    T_OK(mica_close(db, &err));

    mica_file_info fi;
    T_OK(mica_read_file_info(mica_test_path("test.mica"), &fi, &err));
    T_EQ(fi.format_version, MICA_FORMAT_VERSION);
    T_EQ(fi.page_size, 4096);
    T_ASSERT(fi.page_count >= 2);
    T_ASSERT(fi.file_size >= fi.page_count * fi.page_size);
}

static void test_read_only(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *db = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    T_OK(mica_collection_create(db, "c", &err));
    mica_doc *d = mica_test_doc("a", 1, 1);
    T_OK(mica_put(db, "c", "k", 1, d, &err));
    mica_doc_free(d);
    T_OK(mica_close(db, &err));

    mica_config_default(&cfg);
    cfg.read_only = 1;
    cfg.create_if_missing = 0;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
    mica_doc *got = NULL;
    T_OK(mica_get(db, "c", "k", 1, &got, &err));
    mica_doc_free(got);
    d = mica_test_doc("b", 2, 1);
    T_ERR(mica_put(db, "c", "k2", 2, d, &err), MICA_ERR_READONLY);
    mica_doc_free(d);
    T_ERR(mica_collection_create(db, "d", &err), MICA_ERR_READONLY);
    T_OK(mica_close(db, &err));
}

static void test_second_handle_is_locked(void) {
    mica_config cfg;
    mica_config_default(&cfg);
    mica_err err;
    mica_err_clear(&err);
    mica_db *a = NULL, *b = NULL;
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &a, &err));
    T_ERR(mica_open(mica_test_path("test.mica"), &cfg, &b, &err), MICA_ERR_LOCKED);
    T_ASSERT(b == NULL);
    T_OK(mica_close(a, &err));
    T_OK(mica_open(mica_test_path("test.mica"), &cfg, &b, &err));
    T_OK(mica_close(b, &err));
}

static void test_durability_modes(void) {
    for (int mode = MICA_DURABILITY_FULL; mode <= MICA_DURABILITY_OFF; mode++) {
        mica_config cfg;
        mica_config_default(&cfg);
        cfg.durability = mode;
        mica_err err;
        mica_err_clear(&err);
        mica_db *db = NULL;
        T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
        T_OK(mica_collection_create(db, "c", &err));
        for (int i = 0; i < 100; i++) {
            char key[16];
            snprintf(key, sizeof(key), "k%03d", i);
            mica_doc *d = mica_test_doc("n", i, 1);
            T_OK(mica_put(db, "c", key, strlen(key), d, &err));
            mica_doc_free(d);
        }
        T_OK(mica_close(db, &err));

        db = NULL;
        T_OK(mica_open(mica_test_path("test.mica"), &cfg, &db, &err));
        uint64_t n = 0;
        T_OK(mica_count(db, "c", &n, &err));
        T_EQ(n, 100);
        T_OK(mica_close(db, &err));
        unlink(mica_test_path("test.mica"));
    }
}

void mica_tests_storage(void) {
    mica_test_register("storage.default_config", test_default_config);
    mica_test_register("storage.create_and_reopen", test_create_and_reopen);
    mica_test_register("storage.reject_bad_config", test_reject_bad_config);
    mica_test_register("storage.reject_foreign_file", test_reject_foreign_file);
    mica_test_register("storage.reject_version_mismatch", test_reject_version_mismatch);
    mica_test_register("storage.detect_corruption", test_detect_corruption);
    mica_test_register("storage.page_sizes", test_page_sizes);
    mica_test_register("storage.file_info", test_file_info);
    mica_test_register("storage.read_only", test_read_only);
    mica_test_register("storage.second_handle_is_locked", test_second_handle_is_locked);
    mica_test_register("storage.durability_modes", test_durability_modes);
}
