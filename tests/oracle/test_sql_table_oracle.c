/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_table_oracle.c
 * @brief Phase 14a against the SQLite 3.54.0 oracle itself (spec v2 §23.5-§23.6, §22.6):
 *        1. key order: 10^6 random mixed values, IngotDB sorted by the mixed-type encoding vs
 *           SQLite's ORDER BY x (ties by rowid in both), position by position;
 *        2. DDL: CREATE TABLE / CREATE INDEX statements on both, the same rc class, SQLite's
 *           message, and the same sqlite_schema rows (sqlite_sequence left out);
 *        3. writes: random transactions of INSERT (explicit and new rowids), UPDATE, DELETE,
 *           SAVEPOINT / ROLLBACK TO / RELEASE, COMMIT / ROLLBACK on a UNIQUE-indexed table and
 *           an AUTOINCREMENT table, run as SQL on SQLite and through the storage calls on
 *           IngotDB: every statement's outcome and new rowid, and both tables and the unique
 *           index order compared after every statement; reopens between transactions.
 *
 * @status Active (make difftest). test_sql_table_oracle --seed S --n N --txns T
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include "idb_internal.h"
#include "idb_key.h"
#include "sql/keyenc.h"
#include "sql/table.h"
#include "test_sql_mixed.h"

static char DIR[600];
static long BAD;

#define EXPECT(cond, ...)                                                                    \
    do {                                                                                     \
        if (!(cond) && BAD++ < 10) {                                                         \
            fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);                                  \
            fprintf(stderr, __VA_ARGS__);                                                    \
            fputc('\n', stderr);                                                             \
        }                                                                                    \
    } while (0)

static void bind_val(sqlite3_stmt *st, int i, const idb_val *v)
{
    switch (v->type) {
    case IDB_INT:
        sqlite3_bind_int64(st, i, v->i);
        break;
    case IDB_REAL:
        sqlite3_bind_double(st, i, v->r); /* NaN: SQLite stores NULL */
        break;
    case IDB_TEXT:
        sqlite3_bind_text(st, i, v->len ? v->p : "", (int)v->len, SQLITE_TRANSIENT);
        break;
    case IDB_BLOB:
        sqlite3_bind_blob(st, i, v->len ? v->p : "", (int)v->len, SQLITE_TRANSIENT);
        break;
    default:
        sqlite3_bind_null(st, i);
        break;
    }
}

/* ---- 1. key order ---- */

static idb_buf *SK;

static int by_key(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    int c = idb_key_cmp(SK[x].p, SK[x].len, SK[y].p, SK[y].len);

    return c ? c : (x > y) - (x < y);
}

static void key_order(sqlite3 *db, long n)
{
    mixed *m = calloc((size_t)n, sizeof(*m));
    int *ord = calloc((size_t)n, sizeof(*ord));
    sqlite3_stmt *st = NULL;
    long i = 0, bad = 0;

    SK = calloc((size_t)n, sizeof(*SK));
    CHECK(m && ord && SK);
    if (!m || !ord || !SK)
        return;
    sqlite3_exec(db, "CREATE TABLE kv(x); BEGIN", NULL, NULL, NULL);
    sqlite3_prepare_v2(db, "INSERT INTO kv(rowid, x) VALUES(?, ?)", -1, &st, NULL);
    for (i = 0; i < n; i++) {
        gen(&m[i]);
        if (m[i].v.p)
            m[i].v.p = m[i].bytes;
        idb_sql_key_put(&SK[i], &m[i].v);
        ord[i] = (int)i;
        sqlite3_bind_int64(st, 1, i);
        bind_val(st, 2, &m[i].v);
        CHECK_EQ_INT(sqlite3_step(st), SQLITE_DONE);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    qsort(ord, (size_t)n, sizeof(*ord), by_key);
    sqlite3_prepare_v2(db, "SELECT rowid FROM kv ORDER BY x, rowid", -1, &st, NULL);
    for (i = 0; sqlite3_step(st) == SQLITE_ROW && i < n; i++) {
        long want = (long)sqlite3_column_int64(st, 0);

        if (want != ord[i] && bad++ < 5)
            fprintf(stderr, "key order: position %ld: SQLite row %ld (type %d), IngotDB row %d "
                            "(type %d)\n", i, want, m[want].v.type, ord[i], m[ord[i]].v.type);
    }
    sqlite3_finalize(st);
    CHECK_EQ_INT(i, n);
    CHECK_EQ_INT(bad, 0);
    printf("oracle key order: %ld mixed values, %ld positions differ\n", n, bad);
    for (i = 0; i < n; i++)
        idb_buf_free(&SK[i]);
    free(SK);
    free(ord);
    free(m);
}

/* ---- 2. DDL and sqlite_schema ---- */

static const char *DDL[] = {
    "CREATE TABLE t(a INTEGER PRIMARY KEY, b UNIQUE, c)",
    "CREATE TABLE s(id INTEGER PRIMARY KEY AUTOINCREMENT, v UNIQUE)",
    "create  table if not exists main.u (x INT PRIMARY KEY DESC, y, UNIQUE(y, x), unique(x)) -- c",
    "CREATE TABLE v(k integer, w text unique not null, PRIMARY KEY(k DESC))",
    "CREATE TABLE w(p, q, PRIMARY KEY(q, p), UNIQUE(q, p), UNIQUE(p, q))",
    "CREATE TABLE IF NOT EXISTS t(z)",
    "CREATE TABLE \"Odd Name\"([a b] INTEGER, `c` TEXT DEFAULT 'x' CHECK (c <> ''))",
    "CREATE TABLE T(q)",
    "CREATE TABLE e(a, A)",
    "CREATE TABLE e(a PRIMARY KEY, b, PRIMARY KEY(b))",
    "CREATE TABLE e(a INT PRIMARY KEY AUTOINCREMENT)",
    "CREATE TABLE sqlite_x(a)",
    "CREATE INDEX t_c ON t(c)",
    "CREATE UNIQUE INDEX IF NOT EXISTS t_bc ON t (b, c)",
    "create index if not exists t_c on t(c)",
    "CREATE INDEX t_c ON t(b)",
    "CREATE INDEX t ON u(y)",
    "CREATE TABLE t_c(a)",
    "CREATE INDEX i ON nope(b)",
    "CREATE INDEX i ON t(zz)",
    "CREATE INDEX t_a ON t(a)",
    "CREATE INDEX v_k ON v(k, w)",
};

typedef struct {
    char buf[8192];
    size_t n;
} rows_t;

static int add_row(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    rows_t *r = arg;

    r->n += (size_t)snprintf(r->buf + r->n, sizeof r->buf - r->n, "%s|%s|%s|%s\n", type, name, tbl,
                             sql ? sql : "NULL");
    return 0;
}

static void schema_same(sqlite3 *db, idb *idb_db)
{
    rows_t a = {.n = 0}, b = {.n = 0};
    sqlite3_stmt *st;
    idb_txn *t;

    a.buf[0] = b.buf[0] = '\0';
    sqlite3_prepare_v2(db, "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE name <> "
                           "'sqlite_sequence' AND name <> 'kv' ORDER BY rowid", -1, &st, NULL);
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *sql = (const char *)sqlite3_column_text(st, 3);

        add_row(&a, (const char *)sqlite3_column_text(st, 0), (const char *)sqlite3_column_text(st, 1),
                (const char *)sqlite3_column_text(st, 2), sql);
    }
    sqlite3_finalize(st);
    CHECK_EQ_INT(idb_begin(idb_db, IDB_READ, &t), 0);
    idb_sql_schema_rows(t, add_row, &b);
    idb_rollback(t);
    EXPECT(strcmp(a.buf, b.buf) == 0, "sqlite_schema differs:\n--- SQLite\n%s--- IngotDB\n%s",
           a.buf, b.buf);
}

static void ddl(sqlite3 *db, idb *idb_db)
{
    long ok = 0;

    for (size_t i = 0; i < sizeof DDL / sizeof DDL[0]; i++) {
        char msg[512];
        idb_txn *t;
        int src = sqlite3_exec(db, DDL[i], NULL, NULL, NULL), rc;

        CHECK_EQ_INT(idb_begin(idb_db, IDB_WRITE, &t), 0);
        rc = strstr(DDL[i], "INDEX") || strstr(DDL[i], "index")
                 ? idb_sql_index_create(t, DDL[i], msg, sizeof msg)
                 : idb_sql_table_create(t, DDL[i], msg, sizeof msg);
        EXPECT((src == SQLITE_OK) == (rc == 0), "%s: SQLite rc %d (%s), IngotDB %s (%s)", DDL[i],
               src, sqlite3_errmsg(db), idb_error_name(rc), msg);
        if (src != SQLITE_OK && rc != 0)
            EXPECT(strcmp(sqlite3_errmsg(db), msg) == 0, "%s: SQLite \"%s\", IngotDB \"%s\"",
                   DDL[i], sqlite3_errmsg(db), msg);
        ok += src == SQLITE_OK;
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    schema_same(db, idb_db);
    printf("oracle DDL: %zu statements (%ld accepted), schema rows compared\n",
           sizeof DDL / sizeof DDL[0], ok);
}

#include "test_sql_table_oracle_writes.h"

IDB_TEST_MAIN("test_sql_table_oracle")
{
    uint64_t seed = idb_test_arg_u64("--seed", 20261225);
    long n = (long)idb_test_arg_u64("--n", 1000000);
    long txns = (long)idb_test_arg_u64("--txns", 2000);
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    sqlite3 *db = NULL;
    idb *idb_db = NULL;

    R.s = seed;
    snprintf(DIR, sizeof DIR, "%s/oracle.idb", idb_test_dir("test_sql_table_oracle"));
    CHECK_EQ_INT(sqlite3_open(":memory:", &db), SQLITE_OK);
    CHECK_EQ_INT(idb_open(DIR, &o, &idb_db, NULL, 0), 0);
    if (!db || !idb_db)
        return 1;
    key_order(db, n);
    ddl(db, idb_db);
    writes(db, &idb_db, &o, txns);
    CHECK_EQ_INT(BAD, 0);
    idb_close(idb_db);
    sqlite3_close(db);
    return 0;
}
