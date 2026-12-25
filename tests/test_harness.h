/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_harness.h
 * @brief Minimal test harness: CHECK macros, a per-test scratch directory under the build tree,
 *        and the start-of-main environment rule of spec §14.1.
 *
 * @status Used by every tests/test_*.c.
 * @issues None
 * @todo None
 *
 * Use: IDB_TEST_MAIN(name) { ... CHECK(...); ... return 0; } — the macro defines main(), which
 * clears every IDB_* environment variable except IDB_TEST_CHILD (so a stray setting in the
 * caller's shell never changes what a test does), refuses an --idb-child argument (a test that
 * spawns no children never runs as one), keeps argv for idb_test_arg_u64, runs the body, and
 * prints one summary line. Exit status 0 = every CHECK passed.
 *
 * A test that spawns children (spec §14.1) uses IDB_TEST_MAIN_CHILD(name, child_fn) and
 * tests/test_spawn.h instead. Its main runs child_fn only when argv[1] is "--idb-child" AND
 * IDB_TEST_CHILD holds exactly the parent's pid (getppid()); any other --idb-child exits 2 at
 * once, before anything else runs.
 */
#ifndef IDB_TEST_HARNESS_H
#define IDB_TEST_HARNESS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef IDB_TEST_TMPDIR
#define IDB_TEST_TMPDIR "build/test-tmp"
#endif

extern char **environ;

static int idb_test_checks;
static int idb_test_failures;
static int idb_test_argc;
static char **idb_test_argv;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        idb_test_checks++;                                                              \
        if (!(cond)) {                                                                  \
            idb_test_failures++;                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                               \
    } while (0)

#define CHECK_EQ_INT(a, b)                                                              \
    do {                                                                                \
        long long idb_a_ = (long long)(a), idb_b_ = (long long)(b);                     \
        idb_test_checks++;                                                              \
        if (idb_a_ != idb_b_) {                                                         \
            idb_test_failures++;                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s == %s (%lld != %lld)\n", __FILE__, \
                    __LINE__, #a, #b, idb_a_, idb_b_);                                  \
        }                                                                               \
    } while (0)

/* Unset every IDB_* variable except IDB_TEST_CHILD. Rescans after each unsetenv, since unsetenv
 * reorders environ. */
static inline void idb_test_clean_env(void)
{
    for (int again = 1; again;) {
        again = 0;
        for (char **e = environ; *e; e++) {
            char name[256];
            const char *eq = strchr(*e, '=');
            size_t n = eq ? (size_t)(eq - *e) : strlen(*e);

            if (strncmp(*e, "IDB_", 4) != 0 || n >= sizeof name)
                continue;
            memcpy(name, *e, n);
            name[n] = '\0';
            if (strcmp(name, "IDB_TEST_CHILD") == 0)
                continue;
            unsetenv(name);
            again = 1;
            break;
        }
    }
}

/* Make (and return) IDB_TEST_TMPDIR/<test>-<pid>, creating parents. Exits on failure. */
static inline const char *idb_test_dir(const char *test)
{
    static char path[512];
    char parent[512];

    snprintf(parent, sizeof parent, "%s", IDB_TEST_TMPDIR);
    for (char *p = parent + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(parent, 0700);
            *p = '/';
        }
    }
    mkdir(parent, 0700);
    snprintf(path, sizeof path, "%s/%s-%ld", IDB_TEST_TMPDIR, test, (long)getpid());
    if (mkdir(path, 0700) != 0) {
        fprintf(stderr, "cannot create test dir %s\n", path);
        exit(2);
    }
    return path;
}

/* The value of "--name N" on the command line (decimal or 0x hex), or dflt. Used to replay a
 * randomized test from the seed it printed. */
static inline unsigned long long idb_test_arg_u64(const char *name, unsigned long long dflt)
{
    for (int i = 1; i + 1 < idb_test_argc; i++) {
        if (strcmp(idb_test_argv[i], name) == 0)
            return strtoull(idb_test_argv[i + 1], NULL, 0);
    }
    return dflt;
}

/* 1 when this process is a child its parent test spawned: argv[1] is --idb-child and
 * IDB_TEST_CHILD is the parent's pid. */
static inline int idb_test_is_child(int argc, char **argv)
{
    const char *e = getenv("IDB_TEST_CHILD");
    char *end = NULL;
    long ppid;

    if (argc < 2 || strcmp(argv[1], "--idb-child") != 0 || !e || !*e)
        return 0;
    ppid = strtol(e, &end, 10);
    return *end == '\0' && ppid > 1 && (pid_t)ppid == getppid();
}

#define IDB_TEST_MAIN_CHILD(name, child_fn)                                             \
    static int idb_test_body(void);                                                     \
    int main(int argc, char **argv)                                                     \
    {                                                                                   \
        int child = idb_test_is_child(argc, argv);                                     \
        for (int i = 1; i < argc; i++) {                                                \
            if (strcmp(argv[i], "--idb-child") == 0 && !(child && i == 1)) {            \
                fprintf(stderr, "%s: unexpected child invocation\n", name);             \
                return 2;                                                               \
            }                                                                           \
        }                                                                               \
        idb_test_clean_env();                                                           \
        if (child)                                                                      \
            return child_fn(argc, argv);                                                \
        unsetenv("IDB_TEST_CHILD"); /* a parent is never anyone's child */              \
        idb_test_argc = argc;                                                           \
        idb_test_argv = argv;                                                           \
        int rc = idb_test_body();                                                       \
        printf("%s: %d checks, %d failed%s\n", name, idb_test_checks, idb_test_failures, \
               (rc || idb_test_failures) ? " FAIL" : "");                               \
        return (rc || idb_test_failures) ? 1 : 0;                                       \
    }                                                                                   \
    static int idb_test_body(void)

#define IDB_TEST_MAIN(name)                                                             \
    static int idb_test_body(void);                                                     \
    int main(int argc, char **argv)                                                     \
    {                                                                                   \
        for (int i = 1; i < argc; i++) {                                                \
            if (strcmp(argv[i], "--idb-child") == 0) {                                  \
                fprintf(stderr, "%s: unexpected child invocation\n", name);             \
                return 2;                                                               \
            }                                                                           \
        }                                                                               \
        idb_test_clean_env();                                                           \
        idb_test_argc = argc;                                                           \
        idb_test_argv = argv;                                                           \
        int rc = idb_test_body();                                                       \
        printf("%s: %d checks, %d failed%s\n", name, idb_test_checks, idb_test_failures, \
               (rc || idb_test_failures) ? " FAIL" : "");                               \
        return (rc || idb_test_failures) ? 1 : 0;                                       \
    }                                                                                   \
    static int idb_test_body(void)

#endif /* IDB_TEST_HARNESS_H */
