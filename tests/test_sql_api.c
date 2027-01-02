/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_api.c
 * @brief The public SQL API's IngotDB-only contract (include/idb_sql.h): what the oracle cannot
 *        be compared on. Store paths (x.db -> x.idb), db_filename, refused names (":memory:",
 *        "", URI, a VFS), libversion / compile options, busy_timeout really waiting for the
 *        store's LOCK (and giving up), NOMUTEX connections, explain, PROFILE times, pointer
 *        lifetimes under ASan, and the compat header compiling on its own. SQLite's semantics
 *        of every call are checked against the oracle by tests/compat (make compattest).
 *
 * @status Complete for Phase 18.
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <pthread.h>
#include <time.h>

#include "idb_sqlite_compat.h"
#include "ingotdb.h"

static char DIR_[600];

static const char *at(const char *name)
{
    static char p[4][700];
    static int k;
    k = (k + 1) % 4;
    snprintf(p[k], sizeof p[k], "%s/%s", DIR_, name);
    return p[k];
}

static int is_dir(const char *p)
{
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode);
}

static int exists(const char *p)
{
    struct stat sb;
    return stat(p, &sb) == 0;
}

static long long ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void test_paths(void)
{
    sqlite3 *db = NULL;
    char cwd[512], want[1400];

    CHECK_EQ_INT(sqlite3_open_v2(at("x.db"), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL),
                 SQLITE_OK);
    CHECK(is_dir(at("x.idb")));
    CHECK(!exists(at("x.db")));
    CHECK(getcwd(cwd, sizeof cwd) != NULL);
    snprintf(want, sizeof want, "%s/%s", cwd, at("x.db"));
    CHECK(sqlite3_db_filename(db, "main") && strcmp(sqlite3_db_filename(db, "main"), want) == 0);
    CHECK(sqlite3_db_filename(db, NULL) == sqlite3_db_filename(db, "main"));
    CHECK(sqlite3_db_filename(db, "temp") == NULL);
    CHECK_EQ_INT(sqlite3_close(db), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_open(at("y.idb"), &db), SQLITE_OK);
    CHECK(is_dir(at("y.idb")) && !exists(at("y.idb.idb")));
    sqlite3_close(db);
    CHECK_EQ_INT(sqlite3_open(at("plain"), &db), SQLITE_OK);
    CHECK(is_dir(at("plain.idb")));
    sqlite3_close(db);
}

static void test_refused(void)
{
    sqlite3 *db = NULL;

    CHECK_EQ_INT(sqlite3_open(":memory:", &db), SQLITE_CANTOPEN);
    CHECK(db && strstr(sqlite3_errmsg(db), "unsupported") != NULL);
    sqlite3_close(db);
    CHECK_EQ_INT(sqlite3_open("", &db), SQLITE_CANTOPEN);
    sqlite3_close(db);
    CHECK_EQ_INT(sqlite3_open_v2("file:x.db", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI, NULL),
                 SQLITE_CANTOPEN);
    sqlite3_close(db);
    CHECK_EQ_INT(sqlite3_open_v2(at("v.db"), &db, SQLITE_OPEN_READWRITE, "unix"), SQLITE_ERROR);
    CHECK(strcmp(sqlite3_errmsg(db), "no such vfs: unix") == 0);
    sqlite3_close(db);
    CHECK(strcmp(sqlite3_errmsg(NULL), "out of memory") == 0);
    CHECK_EQ_INT(sqlite3_errcode(NULL), SQLITE_NOMEM);
    CHECK_EQ_INT(sqlite3_prepare_v2(NULL, "SELECT 1", -1, NULL, NULL), SQLITE_MISUSE);
    CHECK_EQ_INT(sqlite3_step(NULL), SQLITE_MISUSE);
}

static void test_library(void)
{
    CHECK(strcmp(sqlite3_libversion(), "0.1.0") == 0);
    CHECK_EQ_INT(sqlite3_libversion_number(), IDB_VERSION_MAJOR * 1000000 + IDB_VERSION_MINOR * 1000);
    CHECK_EQ_INT(sqlite3_compileoption_used("ENABLE_FTS5"), 1); /* the text index (Phase 19b) */
    CHECK_EQ_INT(sqlite3_compileoption_used("SQLITE_OMIT_LOAD_EXTENSION"), 1);
    CHECK_EQ_INT(sqlite3_threadsafe(), 1);
}

typedef struct {
    sqlite3 *db;
    int delay_ms;
    int rc;
} release_arg;

static void *release_later(void *p)
{
    release_arg *a = p;
    struct timespec ts = {0, (long)a->delay_ms * 1000000L};
    nanosleep(&ts, NULL);
    a->rc = sqlite3_exec(a->db, "RELEASE hold", NULL, NULL, NULL);
    return NULL;
}

/* busy_timeout is the store's lock wait: it gives up after about ms, and a writer that frees the
 * lock inside the wait lets the waiter through. */
static void test_busy_timeout(void)
{
    sqlite3 *c1 = NULL, *c2 = NULL;
    release_arg a;
    pthread_t th;
    long long t0, waited;

    CHECK_EQ_INT(sqlite3_open(at("busy.db"), &c1), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_open(at("busy.db"), &c2), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_exec(c1, "CREATE TABLE b(x)", NULL, NULL, NULL), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_exec(c1, "SAVEPOINT hold; INSERT INTO b VALUES (1)", NULL, NULL, NULL),
                 SQLITE_OK);
    t0 = ms_now();
    CHECK_EQ_INT(sqlite3_exec(c2, "INSERT INTO b VALUES (2)", NULL, NULL, NULL), SQLITE_BUSY);
    CHECK(ms_now() - t0 < 2000); /* no timeout set: fails at once */
    sqlite3_busy_timeout(c2, 300);
    t0 = ms_now();
    CHECK_EQ_INT(sqlite3_exec(c2, "INSERT INTO b VALUES (2)", NULL, NULL, NULL), SQLITE_BUSY);
    waited = ms_now() - t0;
    CHECK(waited >= 250);
    sqlite3_busy_timeout(c2, 10000);
    a.db = c1;
    a.delay_ms = 200;
    a.rc = -1;
    pthread_create(&th, NULL, release_later, &a);
    t0 = ms_now();
    CHECK_EQ_INT(sqlite3_exec(c2, "INSERT INTO b VALUES (3)", NULL, NULL, NULL), SQLITE_OK);
    waited = ms_now() - t0;
    pthread_join(th, NULL);
    CHECK_EQ_INT(a.rc, SQLITE_OK);
    CHECK(waited >= 150 && waited < 9000);
    sqlite3_busy_timeout(c2, 0);
    sqlite3_close(c1);
    sqlite3_close(c2);
}

static int profiles;
static long long profile_ns;
static int on_profile(unsigned t, void *ctx, void *p, void *x)
{
    (void)ctx;
    (void)p;
    if (t == SQLITE_TRACE_PROFILE) {
        profiles++;
        profile_ns += *(sqlite3_int64 *)x;
    }
    return 0;
}

static void test_misc(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *s = NULL;
    const unsigned char *z;
    char plan[4096];

    CHECK_EQ_INT(sqlite3_open_v2(at("m.db"), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                 SQLITE_OPEN_NOMUTEX, NULL), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_exec(db, "CREATE TABLE m(a INTEGER PRIMARY KEY, b TEXT); "
                                  "CREATE INDEX m_b ON m(b); INSERT INTO m(b) VALUES ('one'), ('two')",
                              NULL, NULL, NULL), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_prepare_v2(db, "SELECT a, b FROM m WHERE b = ?", -1, &s, NULL), SQLITE_OK);
    CHECK(idb_sql_explain(s, plan, sizeof plan) > 0 && strstr(plan, "USING INDEX m_b") != NULL);
    sqlite3_bind_text(s, 1, "two", -1, SQLITE_STATIC);
    sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, on_profile, NULL);
    CHECK_EQ_INT(sqlite3_step(s), SQLITE_ROW);
    /* A text pointer outlives other column calls on the row (ASan checks the reads). */
    z = sqlite3_column_text(s, 1);
    CHECK_EQ_INT(sqlite3_column_bytes(s, 1), 3);
    CHECK_EQ_INT(sqlite3_column_int64(s, 0), 2);
    CHECK_EQ_INT(sqlite3_column_type(s, 1), SQLITE_TEXT);
    CHECK(z && strcmp((const char *)z, "two") == 0 && z == sqlite3_column_text(s, 1));
    CHECK_EQ_INT(sqlite3_step(s), SQLITE_DONE);
    CHECK_EQ_INT(profiles, 1);
    CHECK(profile_ns > 0);
    CHECK_EQ_INT(sqlite3_finalize(s), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_close(db), SQLITE_OK);
}

/* A parameter never bound is NULL (the 2026-12 engine read an unset value as neither NULL nor a
 * number: ? IS NULL was false, NOT IN (?, ?) was true, and an INSERT stored a value no read could
 * decode; found by make difftest on mail's corpora). */
static void test_unbound(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *s = NULL;

    CHECK_EQ_INT(sqlite3_open(at("u.db"), &db), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_exec(db, "CREATE TABLE u(a, b)", NULL, NULL, NULL), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_prepare_v2(db, "SELECT ?1 IS NULL, 'a' IN (?2), 3 NOT IN (?3, ?4), typeof(?5)", -1, &s, NULL),
                 SQLITE_OK);
    CHECK_EQ_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_EQ_INT(sqlite3_column_int(s, 0), 1);
    CHECK_EQ_INT(sqlite3_column_type(s, 1), SQLITE_NULL);
    CHECK_EQ_INT(sqlite3_column_type(s, 2), SQLITE_NULL);
    CHECK(strcmp((const char *)sqlite3_column_text(s, 3), "null") == 0);
    CHECK_EQ_INT(sqlite3_finalize(s), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_prepare_v2(db, "INSERT INTO u VALUES (?, ?)", -1, &s, NULL), SQLITE_OK);
    sqlite3_bind_int(s, 1, 7);
    CHECK_EQ_INT(sqlite3_step(s), SQLITE_DONE);
    CHECK_EQ_INT(sqlite3_finalize(s), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_prepare_v2(db, "SELECT a, typeof(b) FROM u", -1, &s, NULL), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_EQ_INT(sqlite3_column_int(s, 0), 7);
    CHECK(strcmp((const char *)sqlite3_column_text(s, 1), "null") == 0);
    CHECK_EQ_INT(sqlite3_finalize(s), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_close(db), SQLITE_OK);
}

IDB_TEST_MAIN("test_sql_api")
{
    snprintf(DIR_, sizeof DIR_, "%s", idb_test_dir("sql_api"));
    test_paths();
    test_refused();
    test_library();
    test_busy_timeout();
    test_misc();
    test_unbound();
    return 0;
}
