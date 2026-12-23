/*
 * mica_cli.c - the `mica` management and diagnostic tool.
 *
 * The CLI is a thin wrapper over the public API.  It exists to inspect and
 * maintain databases, not to replace the library.
 */
#include "mica.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int usage(void) {
    fprintf(stderr,
            "mica %s - MicaDB management tool\n"
            "\n"
            "usage: mica <command> [arguments]\n"
            "\n"
            "  create <db>                     create an empty database\n"
            "  info <db>                       show header and size information\n"
            "  stats <db>                      show engine statistics\n"
            "  collections <db>                list collections\n"
            "  mkcoll <db> <collection>        create a collection\n"
            "  dropcoll <db> <collection>      drop a collection and its data\n"
            "  collstat <db> <collection>      show one collection\n"
            "  count <db> <collection>         number of live records\n"
            "  ttl <db> <collection> <ms>      set the collection default TTL\n"
            "  expire <db>                     delete expired records\n"
            "  indexes <db> <collection>       list the indexes of a collection\n"
            "  mkindex <db> <collection> <name> <path> [unique]\n"
            "                                   create a secondary index\n"
            "  dropindex <db> <collection> <name>\n"
            "                                   drop a secondary index\n"
            "  check <db>                      run a full integrity check\n"
            "  walinfo <db>                    show write-ahead log state\n"
            "  compact <db>                    rewrite the database compactly\n"
            "  backup <db> <file>              write a consistent backup\n"
            "  restore <backup> <db>           restore a backup into a new file\n"
            "  get <db> <collection> <key>     print one record as JSON\n"
            "  put <db> <collection> <key> <json>\n"
            "                                   insert or replace a record\n"
            "  del <db> <collection> <key>     delete a record\n"
            "  dump <db> <collection> [limit]  print records as JSON lines\n"
            "  export <db> <collection> <file> export to JSON lines\n"
            "  import <db> <collection> <file> import JSON lines or an array\n"
            "  version                         print the library version\n",
            mica_version());
    return 2;
}

static int fail(const char *what, int rc, const mica_err *err) {
    fprintf(stderr, "mica: %s: %s", what, mica_strerror(rc));
    if (err && err->msg[0]) fprintf(stderr, " (%s)", err->msg);
    fprintf(stderr, "\n");
    return 1;
}

static int open_db(const char *path, int readonly, mica_db **out) {
    mica_config cfg;
    mica_config_default(&cfg);
    cfg.read_only = readonly;
    cfg.create_if_missing = readonly ? 0 : 1;
    mica_err err;
    mica_err_clear(&err);
    int rc = mica_open(path, &cfg, out, &err);
    if (rc != MICA_OK) return fail(path, rc, &err);
    return 0;
}

static int cmd_create(const char *path) {
    int exists = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        fclose(f);
        exists = 1;
    }
    if (exists) {
        fprintf(stderr, "mica: '%s' already exists\n", path);
        return 1;
    }
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    int crc = mica_close(db, &err);
    if (crc != MICA_OK) return fail("close", crc, &err);
    printf("created %s\n", path);
    return 0;
}

static int cmd_info(const char *path) {
    mica_file_info fi;
    mica_err err;
    mica_err_clear(&err);
    int rc = mica_read_file_info(path, &fi, &err);
    if (rc != MICA_OK) return fail(path, rc, &err);
    printf("file            %s\n", path);
    printf("format version  %u\n", fi.format_version);
    printf("page size       %u bytes\n", fi.page_size);
    printf("pages           %llu\n", (unsigned long long)fi.page_count);
    printf("free pages      %llu\n", (unsigned long long)fi.free_pages);
    printf("logical size    %llu bytes\n",
           (unsigned long long)(fi.page_count * fi.page_size));
    printf("file size       %llu bytes\n", (unsigned long long)fi.file_size);
    printf("catalog root    page %llu\n", (unsigned long long)fi.catalog_root);
    printf("last change     %llu\n", (unsigned long long)fi.change_seq);
    return 0;
}

static int cmd_stats(const char *path) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_stats st;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_get_stats(db, &st, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("stats", rc, &err);
    }
    printf("database size    %llu bytes (%llu pages of %llu, %llu free)\n",
           (unsigned long long)st.db_size_bytes, (unsigned long long)st.page_count,
           (unsigned long long)st.page_size, (unsigned long long)st.free_pages);
    printf("collections      %llu\n", (unsigned long long)st.collections);
    printf("records          %llu\n", (unsigned long long)st.records);
    printf("indexes          %llu\n", (unsigned long long)st.indexes);
    printf("records with ttl %llu\n", (unsigned long long)st.ttl_entries);
    printf("expired records  %llu\n", (unsigned long long)st.expired_records);
    printf("cache            %llu pages, %llu bytes (limit %llu)\n",
           (unsigned long long)st.cache_pages, (unsigned long long)st.cache_bytes,
           (unsigned long long)st.cache_limit_bytes);
    printf("cache hits       %llu\n", (unsigned long long)st.cache_hits);
    printf("cache misses     %llu\n", (unsigned long long)st.cache_misses);
    printf("cache evictions  %llu\n", (unsigned long long)st.cache_evictions);
    printf("wal size         %llu bytes, %llu records\n",
           (unsigned long long)st.wal_size_bytes, (unsigned long long)st.wal_records);
    printf("change feed      %llu pending, last seq %llu\n",
           (unsigned long long)st.changes_pending, (unsigned long long)st.last_change_seq);
    printf("transactions     %llu committed, %llu rolled back\n",
           (unsigned long long)st.txns_committed, (unsigned long long)st.txns_rolled_back);
    printf("queries          %llu (%llu indexed, %llu full scans)\n",
           (unsigned long long)st.queries, (unsigned long long)st.index_scans,
           (unsigned long long)st.full_scans);
    printf("documents read   %llu examined, %llu returned\n",
           (unsigned long long)st.docs_examined, (unsigned long long)st.results_returned);
    printf("disk io          %llu bytes read, %llu bytes written\n",
           (unsigned long long)st.bytes_read, (unsigned long long)st.bytes_written);
    printf("library memory   %llu bytes\n", (unsigned long long)st.memory_bytes);
    mica_close(db, NULL);
    return 0;
}

static int cmd_collections(const char *path) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    char **names = NULL;
    size_t n = 0;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_collection_list(db, &names, &n, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("collection list", rc, &err);
    }
    for (size_t i = 0; i < n; i++) printf("%s\n", names[i]);
    mica_string_list_free(names, n);
    mica_close(db, NULL);
    return 0;
}

static int cmd_collstat(const char *path, const char *coll) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_collection_info ci;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_get_collection_info(db, coll, &ci, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(coll, rc, &err);
    }
    uint64_t live = 0;
    mica_count(db, coll, &live, NULL);
    printf("collection      %s\n", ci.name);
    printf("records         %llu (live: %llu)\n", (unsigned long long)ci.records,
           (unsigned long long)live);
    printf("indexes         %llu\n", (unsigned long long)ci.indexes);
    printf("default ttl     %llu ms\n", (unsigned long long)ci.default_ttl_ms);
    printf("records with ttl %llu\n", (unsigned long long)ci.ttl_entries);
    mica_close(db, NULL);
    return 0;
}

static int cmd_indexes(const char *path, const char *coll) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    char **names = NULL;
    size_t n = 0;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_index_list(db, coll, &names, &n, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(coll, rc, &err);
    }
    for (size_t i = 0; i < n; i++) {
        mica_index_info ii;
        if (mica_get_index_info(db, coll, names[i], &ii, &err) == MICA_OK)
            printf("%-24s %-24s %s %llu entries\n", ii.name, ii.path,
                   ii.unique ? "unique " : "       ", (unsigned long long)ii.entries);
        else
            printf("%s\n", names[i]);
    }
    mica_string_list_free(names, n);
    mica_close(db, NULL);
    return 0;
}

static int cmd_check(const char *path) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_check_report rep;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_check(db, &rep, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("check", rc, &err);
    }
    printf("pages checked        %llu\n", (unsigned long long)rep.pages_checked);
    printf("pages corrupt        %llu\n", (unsigned long long)rep.pages_corrupt);
    printf("btree errors         %llu\n", (unsigned long long)rep.btree_errors);
    printf("record errors        %llu\n", (unsigned long long)rep.record_errors);
    printf("index errors         %llu\n", (unsigned long long)rep.index_errors);
    printf("metadata errors      %llu\n", (unsigned long long)rep.meta_errors);
    printf("leaked pages         %llu\n", (unsigned long long)rep.leaked_pages);
    printf("collections checked  %llu\n", (unsigned long long)rep.collections_checked);
    printf("records checked      %llu\n", (unsigned long long)rep.records_checked);
    printf("index entries        %llu\n", (unsigned long long)rep.index_entries_checked);
    if (rep.wal_pending)
        printf("note: the write-ahead log holds committed data that is not "
               "checkpointed yet\n");
    for (size_t i = 0; i < rep.message_count; i++) printf("  ! %s\n", rep.messages[i]);
    printf("%s\n", rep.ok ? "integrity check passed" : "integrity check FAILED");
    int ok = rep.ok;
    mica_check_report_free(&rep);
    mica_close(db, NULL);
    return ok ? 0 : 1;
}

static int cmd_walinfo(const char *path) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_wal_info wi;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_get_wal_info(db, &wi, &err);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("wal", rc, &err);
    if (!wi.exists) {
        printf("no write-ahead log (the database is checkpointed)\n");
        return 0;
    }
    printf("size            %llu bytes\n", (unsigned long long)wi.size_bytes);
    printf("records         %llu\n", (unsigned long long)wi.records);
    printf("committed txns  %llu\n", (unsigned long long)wi.committed_txns);
    printf("state           %s\n", wi.valid ? "valid" : "damaged");
    printf("recovery        %s\n", wi.recovery_pending ? "pending" : "not needed");
    return 0;
}

static int cmd_compact(const char *path) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_stats before, after;
    mica_err err;
    mica_err_clear(&err);
    mica_get_stats(db, &before, NULL);
    rc = mica_compact(db, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("compact", rc, &err);
    }
    mica_get_stats(db, &after, NULL);
    printf("compacted: %llu -> %llu pages (%llu -> %llu bytes)\n",
           (unsigned long long)before.page_count, (unsigned long long)after.page_count,
           (unsigned long long)before.db_size_bytes, (unsigned long long)after.db_size_bytes);
    mica_close(db, NULL);
    return 0;
}

static int cmd_backup(const char *path, const char *out) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_backup(db, out, &err);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("backup", rc, &err);
    printf("backup written to %s\n", out);
    return 0;
}

static int cmd_restore(const char *backup, const char *path) {
    mica_err err;
    mica_err_clear(&err);
    int rc = mica_restore(backup, path, &err);
    if (rc != MICA_OK) return fail("restore", rc, &err);
    printf("restored %s into %s\n", backup, path);
    return 0;
}

static int cmd_get(const char *path, const char *coll, const char *key) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_doc *doc = NULL;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_get(db, coll, key, strlen(key), &doc, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("get", rc, &err);
    }
    char *json = NULL;
    size_t len = 0;
    rc = mica_doc_to_json(doc, &json, &len, &err);
    mica_doc_free(doc);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("to json", rc, &err);
    printf("%s\n", json);
    mica_free(json);
    return 0;
}

static int cmd_put(const char *path, const char *coll, const char *key, const char *json) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_doc *doc = NULL;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_doc_from_json(json, strlen(json), &doc, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("parse json", rc, &err);
    }
    rc = mica_upsert(db, coll, key, strlen(key), doc, &err);
    mica_doc_free(doc);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("put", rc, &err);
    printf("ok\n");
    return 0;
}

static int cmd_del(const char *path, const char *coll, const char *key) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_delete(db, coll, key, strlen(key), &err);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("delete", rc, &err);
    printf("ok\n");
    return 0;
}

static int cmd_dump(const char *path, const char *coll, const char *limitstr) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_cursor *cur = NULL;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_scan(db, coll, &cur, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("scan", rc, &err);
    }
    size_t limit = limitstr ? (size_t)strtoul(limitstr, NULL, 10) : 0;
    size_t n = 0;
    mica_key key;
    mica_doc *doc = NULL;
    int step;
    while ((step = mica_cursor_next(cur, &key, &doc, &err)) == MICA_OK) {
        char *json = NULL;
        size_t len = 0;
        if (mica_doc_to_json(doc, &json, &len, &err) == MICA_OK) {
            printf("%.*s\t%s\n", (int)key.len, (const char *)key.ptr, json);
            mica_free(json);
        }
        mica_doc_free(doc);
        if (limit && ++n >= limit) break;
    }
    mica_cursor_close(cur);
    mica_close(db, NULL);
    if (step != MICA_DONE && step != MICA_OK) return fail("cursor", step, &err);
    return 0;
}

static int cmd_export(const char *path, const char *coll, const char *out) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_export_json(db, coll, out, &err);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("export", rc, &err);
    printf("exported %s to %s\n", coll, out);
    return 0;
}

static int cmd_import(const char *path, const char *coll, const char *in) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    size_t n = 0;
    rc = mica_import_json(db, coll, in, &n, &err);
    mica_close(db, NULL);
    if (rc != MICA_OK) return fail("import", rc, &err);
    printf("imported %zu document(s)\n", n);
    return 0;
}

static int cmd_mkcoll(const char *path, const char *coll) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_collection_create(db, coll, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(coll, rc, &err);
    }
    printf("created collection %s\n", coll);
    mica_close(db, NULL);
    return 0;
}

static int cmd_dropcoll(const char *path, const char *coll) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_collection_drop(db, coll, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(coll, rc, &err);
    }
    printf("dropped collection %s\n", coll);
    mica_close(db, NULL);
    return 0;
}

static int cmd_count(const char *path, const char *coll) {
    mica_db *db = NULL;
    int rc = open_db(path, 1, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    uint64_t n = 0;
    rc = mica_count(db, coll, &n, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(coll, rc, &err);
    }
    printf("%llu\n", (unsigned long long)n);
    mica_close(db, NULL);
    return 0;
}

static int cmd_ttl(const char *path, const char *coll, const char *ms) {
    char *end = NULL;
    unsigned long long v = strtoull(ms, &end, 10);
    if (!ms[0] || (end && *end)) {
        fprintf(stderr, "mica: ttl: '%s' is not a number of milliseconds\n", ms);
        return 1;
    }
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_collection_set_ttl(db, coll, (uint64_t)v, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(coll, rc, &err);
    }
    printf("default ttl of %s is now %llu ms\n", coll, v);
    mica_close(db, NULL);
    return 0;
}

static int cmd_expire(const char *path) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    size_t removed = 0;
    rc = mica_expire(db, 0, &removed, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail("expire", rc, &err);
    }
    printf("removed %zu expired record(s)\n", removed);
    mica_close(db, NULL);
    return 0;
}

static int cmd_mkindex(const char *path, const char *coll, const char *name,
                       const char *ipath, int unique) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_index_create(db, coll, name, ipath, unique, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(name, rc, &err);
    }
    printf("created %sindex %s on %s\n", unique ? "unique " : "", name, ipath);
    mica_close(db, NULL);
    return 0;
}

static int cmd_dropindex(const char *path, const char *coll, const char *name) {
    mica_db *db = NULL;
    int rc = open_db(path, 0, &db);
    if (rc != 0) return rc;
    mica_err err;
    mica_err_clear(&err);
    rc = mica_index_drop(db, coll, name, &err);
    if (rc != MICA_OK) {
        mica_close(db, NULL);
        return fail(name, rc, &err);
    }
    printf("dropped index %s\n", name);
    mica_close(db, NULL);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return usage();
    const char *cmd = argv[1];
    if (strcmp(cmd, "version") == 0) {
        printf("mica %s (format version %d)\n", mica_version(), MICA_FORMAT_VERSION);
        return 0;
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "-h") == 0) return usage();

    if (strcmp(cmd, "create") == 0 && argc == 3) return cmd_create(argv[2]);
    if (strcmp(cmd, "info") == 0 && argc == 3) return cmd_info(argv[2]);
    if (strcmp(cmd, "stats") == 0 && argc == 3) return cmd_stats(argv[2]);
    if (strcmp(cmd, "collections") == 0 && argc == 3) return cmd_collections(argv[2]);
    if (strcmp(cmd, "mkcoll") == 0 && argc == 4) return cmd_mkcoll(argv[2], argv[3]);
    if (strcmp(cmd, "dropcoll") == 0 && argc == 4) return cmd_dropcoll(argv[2], argv[3]);
    if (strcmp(cmd, "collstat") == 0 && argc == 4) return cmd_collstat(argv[2], argv[3]);
    if (strcmp(cmd, "count") == 0 && argc == 4) return cmd_count(argv[2], argv[3]);
    if (strcmp(cmd, "ttl") == 0 && argc == 5) return cmd_ttl(argv[2], argv[3], argv[4]);
    if (strcmp(cmd, "expire") == 0 && argc == 3) return cmd_expire(argv[2]);
    if (strcmp(cmd, "indexes") == 0 && argc == 4) return cmd_indexes(argv[2], argv[3]);
    if (strcmp(cmd, "mkindex") == 0 && (argc == 6 || argc == 7)) {
        int unique = (argc == 7 && strcmp(argv[6], "unique") == 0);
        if (argc == 7 && !unique) {
            fprintf(stderr, "mica: mkindex: the only accepted flag is 'unique'\n");
            return 2;
        }
        return cmd_mkindex(argv[2], argv[3], argv[4], argv[5], unique);
    }
    if (strcmp(cmd, "dropindex") == 0 && argc == 5)
        return cmd_dropindex(argv[2], argv[3], argv[4]);
    if (strcmp(cmd, "check") == 0 && argc == 3) return cmd_check(argv[2]);
    if (strcmp(cmd, "walinfo") == 0 && argc == 3) return cmd_walinfo(argv[2]);
    if (strcmp(cmd, "compact") == 0 && argc == 3) return cmd_compact(argv[2]);
    if (strcmp(cmd, "backup") == 0 && argc == 4) return cmd_backup(argv[2], argv[3]);
    if (strcmp(cmd, "restore") == 0 && argc == 4) return cmd_restore(argv[2], argv[3]);
    if (strcmp(cmd, "get") == 0 && argc == 5) return cmd_get(argv[2], argv[3], argv[4]);
    if (strcmp(cmd, "put") == 0 && argc == 6)
        return cmd_put(argv[2], argv[3], argv[4], argv[5]);
    if (strcmp(cmd, "del") == 0 && argc == 5) return cmd_del(argv[2], argv[3], argv[4]);
    if (strcmp(cmd, "dump") == 0 && (argc == 4 || argc == 5))
        return cmd_dump(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    if (strcmp(cmd, "export") == 0 && argc == 5) return cmd_export(argv[2], argv[3], argv[4]);
    if (strcmp(cmd, "import") == 0 && argc == 5) return cmd_import(argv[2], argv[3], argv[4]);
    return usage();
}
