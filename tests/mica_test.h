/*
 * mica_test.h - a very small test framework.
 *
 * Tests register themselves through mica_test_register(); the runner in
 * mica_test.c executes them one at a time, each with a fresh scratch
 * directory, and reports every failed assertion with file and line.
 */
#ifndef MICA_TEST_H
#define MICA_TEST_H

#include "mica.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mica_test_case {
    const char *name;
    void (*fn)(void);
} mica_test_case;

void mica_test_register(const char *name, void (*fn)(void));
void mica_test_fail(const char *file, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Path inside the scratch directory of the running test.  The directory is
 * recreated empty before every test. */
const char *mica_test_path(const char *name);
/* A second path, useful for backups and restores. */
const char *mica_test_path2(const char *name);

/* Convenience: a document with a few fields. */
mica_doc *mica_test_doc(const char *name, long long age, int active);

#define T_ASSERT(cond)                                                              \
    do {                                                                            \
        if (!(cond))                                                                \
            mica_test_fail(__FILE__, __LINE__, "assertion failed: %s", #cond);      \
    } while (0)

#define T_EQ(a, b)                                                                  \
    do {                                                                            \
        long long _a = (long long)(a), _b = (long long)(b);                         \
        if (_a != _b)                                                               \
            mica_test_fail(__FILE__, __LINE__, "%s == %s (%lld vs %lld)", #a, #b,   \
                           _a, _b);                                                 \
    } while (0)

#define T_OK(expr)                                                                  \
    do {                                                                            \
        int _rc = (expr);                                                           \
        if (_rc != MICA_OK)                                                         \
            mica_test_fail(__FILE__, __LINE__, "%s failed: %s", #expr,              \
                           mica_strerror(_rc));                                     \
    } while (0)

#define T_ERR(expr, want)                                                           \
    do {                                                                            \
        int _rc = (expr);                                                           \
        if (_rc != (want))                                                          \
            mica_test_fail(__FILE__, __LINE__, "%s returned %d (%s), expected %d",  \
                           #expr, _rc, mica_strerror(_rc), (int)(want));            \
    } while (0)

#define T_STR(a, b)                                                                 \
    do {                                                                            \
        const char *_a = (a), *_b = (b);                                            \
        if (!_a || !_b || strcmp(_a, _b) != 0)                                      \
            mica_test_fail(__FILE__, __LINE__, "%s == %s (\"%s\" vs \"%s\")", #a,   \
                           #b, _a ? _a : "(null)", _b ? _b : "(null)");             \
    } while (0)

/* Test modules. */
void mica_tests_storage(void);
void mica_tests_document(void);
void mica_tests_crud(void);
void mica_tests_index(void);
void mica_tests_query(void);
void mica_tests_txn(void);
void mica_tests_maintenance(void);

#endif /* MICA_TEST_H */
