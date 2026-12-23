/* mica_test.c - test runner. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_test.h"

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_TESTS 256

static mica_test_case g_tests[MAX_TESTS];
static size_t g_ntests = 0;
static int g_failures = 0;
static char g_dir[512];

void mica_test_register(const char *name, void (*fn)(void)) {
    if (g_ntests >= MAX_TESTS) {
        fprintf(stderr, "too many tests\n");
        exit(2);
    }
    g_tests[g_ntests].name = name;
    g_tests[g_ntests].fn = fn;
    g_ntests++;
}

void mica_test_fail(const char *file, int line, const char *fmt, ...) {
    g_failures++;
    fprintf(stderr, "    %s:%d: ", file, line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
}

/* A small ring of buffers so that two calls in the same expression (for
 * example mica_restore(mica_test_path(a), mica_test_path(b))) do not alias
 * each other. */
const char *mica_test_path(const char *name) {
    static char bufs[4][600];
    static int next = 0;
    char *buf = bufs[next];
    next = (next + 1) % 4;
    snprintf(buf, 600, "%s/%s", g_dir, name);
    return buf;
}

const char *mica_test_path2(const char *name) {
    static char bufs[4][600];
    static int next = 0;
    char *buf = bufs[next];
    next = (next + 1) % 4;
    snprintf(buf, 600, "%s/%s", g_dir, name);
    return buf;
}

mica_doc *mica_test_doc(const char *name, long long age, int active) {
    mica_doc *d = mica_doc_new();
    if (!d) return NULL;
    mica_value v = mica_value_string(name);
    mica_doc_set(d, "name", &v);
    mica_value_free(&v);
    v = mica_value_int(age);
    mica_doc_set(d, "age", &v);
    mica_value_free(&v);
    v = mica_value_bool(active);
    mica_doc_set(d, "active", &v);
    mica_value_free(&v);
    return d;
}

static void remove_tree(const char *dir) {
    /* The scratch directory only ever holds database files and backups. */
    static const char *names[] = {"test.mica",     "test.mica-wal", "other.mica",
                                  "other.mica-wal", "backup.mica",   "restored.mica",
                                  "restored.mica-wal", "export.jsonl", "import.jsonl",
                                  "import.json",   "test.mica-tmp", "big.mica",
                                  "big.mica-wal",  "big.mica-tmp",  NULL};
    for (size_t i = 0; names[i]; i++) {
        char p[700];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        unlink(p);
    }
    /* Anything else the test created. */
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "rm -f '%s'/* 2>/dev/null", dir);
    int ignored = system(cmd);
    (void)ignored;
}

static void reset_scratch(void) {
    if (!g_dir[0]) {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp) tmp = "/tmp";
        snprintf(g_dir, sizeof(g_dir), "%s/micadb-test-XXXXXX", tmp);
        if (!mkdtemp(g_dir)) {
            fprintf(stderr, "cannot create a scratch directory: %s\n", strerror(errno));
            exit(2);
        }
    }
    remove_tree(g_dir);
}

int main(int argc, char **argv) {
    mica_tests_storage();
    mica_tests_document();
    mica_tests_crud();
    mica_tests_index();
    mica_tests_query();
    mica_tests_txn();
    mica_tests_maintenance();

    const char *filter = argc > 1 ? argv[1] : NULL;
    size_t ran = 0, failed = 0;
    for (size_t i = 0; i < g_ntests; i++) {
        if (filter && !strstr(g_tests[i].name, filter)) continue;
        reset_scratch();
        int before = g_failures;
        printf("[ RUN  ] %s\n", g_tests[i].name);
        fflush(stdout);
        g_tests[i].fn();
        if (g_failures != before) {
            failed++;
            printf("[ FAIL ] %s\n", g_tests[i].name);
        } else {
            printf("[  OK  ] %s\n", g_tests[i].name);
        }
        fflush(stdout);
        ran++;
    }
    printf("\n%zu test(s), %d failure(s)\n", ran, g_failures);
    if (ran == 0) {
        fprintf(stderr, "no test matched\n");
        return 2;
    }
    (void)failed;
    return g_failures ? 1 : 0;
}
