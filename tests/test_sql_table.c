/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_table.c
 * @brief SQL tables on v1 storage (spec v2 §23.5, §22.6): CREATE TABLE / CREATE INDEX (stored
 *        text, implicit index names and dedup, INTEGER PRIMARY KEY detection, refusals and
 *        SQLite's messages), dynamic typing, unique indexes (NULLs distinct, 1 == 1.0), index
 *        scans in SQLite's value order with mixed bounds, rowid allocation (max + 1,
 *        AUTOINCREMENT, IDB_EFULL), the schema cookie, a failed DDL changing nothing, and the
 *        schema surviving a seal and a reopen. make difftest checks the same against SQLite.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/table.h"

static char DIR[600];
static char MSG[512];

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    return db;
}

static idb_val I(int64_t i) { return (idb_val){.type = IDB_INT, .i = i}; }
static idb_val R(double r) { return (idb_val){.type = IDB_REAL, .r = r}; }
static idb_val T(const char *s) { return (idb_val){.type = IDB_TEXT, .p = s, .len = strlen(s)}; }
static idb_val B(const char *s, size_t n) { return (idb_val){.type = IDB_BLOB, .p = s, .len = n}; }
static const idb_val N = {.type = IDB_NULL};

/* Every sqlite_schema row as "type name tbl sql|" lines. */
typedef struct {
    char buf[4096];
    size_t n;
} rows_t;

static int add_row(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    rows_t *r = arg;

    r->n += (size_t)snprintf(r->buf + r->n, sizeof r->buf - r->n, "%s %s %s %s|", type, name, tbl,
                             sql ? sql : "NULL");
    return 0;
}

static void schema_is(idb_txn *t, const char *want)
{
    rows_t r = {.n = 0};

    r.buf[0] = '\0';
    CHECK_EQ_INT(idb_sql_schema_rows(t, add_row, &r), 0);
    CHECK(strcmp(r.buf, want) == 0);
    if (strcmp(r.buf, want) != 0)
        fprintf(stderr, "  schema: got\n    %s\n  want\n    %s\n", r.buf, want);
}

#define DDL_OK(t, fn, sql)                                                          \
    do {                                                                            \
        int rc_ = fn(t, sql, MSG, sizeof MSG);                                      \
        CHECK_EQ_INT(rc_, 0);                                                       \
        if (rc_)                                                                    \
            fprintf(stderr, "  %s: %s\n", sql, MSG);                                \
    } while (0)

#define DDL_ERR(t, fn, sql, code, msg)                                              \
    do {                                                                            \
        CHECK_EQ_INT(fn(t, sql, MSG, sizeof MSG), code);                            \
        CHECK(strcmp(MSG, msg) == 0);                                               \
        if (strcmp(MSG, msg) != 0)                                                  \
            fprintf(stderr, "  %s: got \"%s\" want \"%s\"\n", sql, MSG, msg);       \
    } while (0)

static void test_create(idb *db)
{
    idb_txn *t;
    uint64_t c0, c1;
    int sp;

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    c0 = idb_sql_schema_cookie(t);
    DDL_OK(t, idb_sql_table_create,
           "create  table  t(a INTEGER PRIMARY KEY, b TEXT UNIQUE, c, UNIQUE(b, c), UNIQUE (b))");
    c1 = idb_sql_schema_cookie(t);
    CHECK(c1 != c0);
    DDL_OK(t, idb_sql_table_create, "CREATE TABLE IF NOT EXISTS main.u (x INT PRIMARY KEY DESC, y) -- c");
    DDL_OK(t, idb_sql_table_create, "CREATE TABLE IF NOT EXISTS t(z)"); /* exists: nothing */
    DDL_OK(t, idb_sql_table_create, "CREATE TABLE v(k integer, w, PRIMARY KEY(k DESC))");
    DDL_OK(t, idb_sql_table_create, "CREATE TABLE seq(id INTEGER PRIMARY KEY AUTOINCREMENT, n)");
    DDL_OK(t, idb_sql_table_create, "CREATE TABLE d(x INTEGER PRIMARY KEY DESC, y UNIQUE)");
    DDL_OK(t, idb_sql_index_create, "CREATE UNIQUE INDEX IF NOT EXISTS t_c ON t(c)");
    DDL_OK(t, idb_sql_index_create, "create index t_a on t(a)");
    schema_is(t,
              "table t t CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT UNIQUE, c, UNIQUE(b, c), "
              "UNIQUE (b))|"
              "index sqlite_autoindex_t_1 t NULL|index sqlite_autoindex_t_2 t NULL|"
              "table u u CREATE TABLE u (x INT PRIMARY KEY DESC, y)|"
              "index sqlite_autoindex_u_1 u NULL|"
              "table v v CREATE TABLE v(k integer, w, PRIMARY KEY(k DESC))|"
              "table seq seq CREATE TABLE seq(id INTEGER PRIMARY KEY AUTOINCREMENT, n)|"
              "table d d CREATE TABLE d(x INTEGER PRIMARY KEY DESC, y UNIQUE)|"
              "index sqlite_autoindex_d_1 d NULL|index sqlite_autoindex_d_2 d NULL|"
              "index t_c t CREATE UNIQUE INDEX t_c ON t(c)|"
              "index t_a t CREATE INDEX t_a on t(a)|");
    {
        const idb_stable *tab = idb_schema_table(t->schema, "t");

        CHECK(tab && (tab->flags & IDB_TABLE_SQL) && tab->ncols == 4 && tab->cols[1].type == 0);
        CHECK(tab && tab->nidx == 4 && tab->idx[3].cols[0] == 0); /* t_a on the rowid */
        tab = idb_schema_table(t->schema, "seq");
        CHECK(tab && (tab->flags & IDB_KEY_AUTO));
        tab = idb_schema_table(t->schema, "u");
        CHECK(tab && tab->nidx == 1 && tab->idx[0].cols[0] == 1);
    }

    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE T(q)", IDB_EEXIST, "table T already exists");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE t_c(q)", IDB_EEXIST,
            "there is already an index named t_c");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE e(a, A)", IDB_ESCHEMA,
            "duplicate column name: A");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE e(a PRIMARY KEY, b, PRIMARY KEY(b))",
            IDB_ESCHEMA, "table \"e\" has more than one primary key");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE e(a INT PRIMARY KEY AUTOINCREMENT)",
            IDB_ESCHEMA, "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE sqlite_x(a)", IDB_ESCHEMA,
            "object name reserved for internal use: sqlite_x");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE e(a) WITHOUT ROWID", IDB_ESCHEMA,
            "unsupported: WITHOUT ROWID");
    DDL_ERR(t, idb_sql_table_create, "CREATE TABLE e(a, UNIQUE(zz))", IDB_ENOTFOUND,
            "no such column: zz");
    DDL_ERR(t, idb_sql_index_create, "CREATE INDEX t_c ON t(b)", IDB_EEXIST,
            "index t_c already exists");
    DDL_ERR(t, idb_sql_index_create, "CREATE INDEX i ON nope(b)", IDB_ENOTFOUND,
            "no such table: main.nope");
    DDL_ERR(t, idb_sql_index_create, "CREATE INDEX i ON t(b + 1)", IDB_ESCHEMA,
            "unsupported: expressions or collations in an index");
    DDL_ERR(t, idb_sql_index_create, "CREATE INDEX i ON t(zz)", IDB_ENOTFOUND,
            "no such column: zz");
    DDL_ERR(t, idb_sql_index_create, "CREATE INDEX i ON t(b) WHERE b > 1", IDB_ESCHEMA,
            "unsupported: partial indexes");
    DDL_ERR(t, idb_sql_table_create, "CREATE INDEX i ON t(b)", IDB_EARG,
            "not a CREATE TABLE statement");
    CHECK(idb_schema_table(t->schema, "e") == NULL); /* every failure above changed nothing */

    /* a DDL inside a savepoint, rolled back: the cookie returns with the schema */
    c1 = idb_sql_schema_cookie(t);
    CHECK_EQ_INT(idb_savepoint(t, &sp), 0);
    DDL_OK(t, idb_sql_table_create, "CREATE TABLE gone(a)");
    CHECK(idb_sql_schema_cookie(t) != c1);
    CHECK_EQ_INT(idb_savepoint_rollback(t, sp), 0);
    CHECK(idb_sql_schema_cookie(t) == c1);
    CHECK(idb_sql_table_name(t, "GONE") == NULL);
    CHECK(strcmp(idb_sql_table_name(t, "SEQ"), "seq") == 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK(idb_sql_schema_cookie(t) != c0);
    CHECK_EQ_INT(idb_sql_table_create(t, "CREATE TABLE r(a)", MSG, sizeof MSG), IDB_EREADONLY);
    idb_rollback(t);
}

static int put(idb_txn *t, const char *table, idb_val rowid, idb_val b, idb_val c)
{
    idb_val row[4] = {rowid, N, b, c};

    return idb_put(t, table, row, 4);
}

/* "rowid,..." of an index scan (lo/nlo/prefix optional). */
static void scan_is(idb_txn *t, const char *index, const idb_val *lo, int prefix, const char *want)
{
    idb_range r = {.table = "t", .index = index, .lo = lo, .nlo = lo ? 1 : 0,
                   .flags = prefix ? IDB_RANGE_PREFIX : 0};
    idb_iter *it;
    idb_val row[4];
    char got[256];
    size_t n = 0;
    int rc;

    got[0] = '\0';
    CHECK_EQ_INT(idb_scan(t, &r, &it), 0);
    while ((rc = idb_iter_next(it, row, 4)) == 1)
        n += (size_t)snprintf(got + n, sizeof got - n, "%s%lld", n ? "," : "", (long long)row[0].i);
    CHECK_EQ_INT(rc, 0);
    idb_iter_free(it);
    CHECK(strcmp(got, want) == 0);
    if (strcmp(got, want) != 0)
        fprintf(stderr, "  scan %s: got %s want %s\n", index, got, want);
}

static void test_rows(idb *db)
{
    idb_txn *t;
    int64_t id;

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "t", &id), 0);
    CHECK_EQ_INT(id, 1); /* empty */
    /* b is UNIQUE (autoindex 1), (b, c) too; c has the unique t_c */
    CHECK_EQ_INT(put(t, "t", I(1), I(2), T("x")), 0);
    CHECK_EQ_INT(put(t, "t", I(2), R(2.0), T("y")), IDB_EEXIST); /* 2.0 == 2 */
    CHECK_EQ_INT(put(t, "t", I(2), T("2"), T("y")), 0);          /* '2' is not 2 */
    CHECK_EQ_INT(put(t, "t", I(3), N, N), 0);
    CHECK_EQ_INT(put(t, "t", I(4), N, N), 0);                    /* NULLs never conflict */
    CHECK_EQ_INT(put(t, "t", I(5), R(2.5), R(NAN)), 0);          /* NaN is NULL */
    CHECK_EQ_INT(put(t, "t", I(6), B("\0", 1), R(-0.0)), 0);
    CHECK_EQ_INT(put(t, "t", I(7), T("a"), I(0)), IDB_EEXIST);   /* c: 0 == -0.0 */
    CHECK_EQ_INT(put(t, "t", I(7), I(9007199254740993LL), R(9007199254740992.0)), 0);
    CHECK_EQ_INT(put(t, "t", I(8), I(9007199254740992LL), I(9007199254740993LL)), 0);
    CHECK_EQ_INT(put(t, "t", I(-5), T(""), T("")), 0);
    /* index order is SQLite's value order: NULL < numbers < TEXT < BLOB; ties by rowid */
    scan_is(t, "sqlite_autoindex_t_1", NULL, 0, "3,4,1,5,8,7,-5,2,6");
    scan_is(t, "t_c", NULL, 0, "3,4,5,6,7,8,-5,1,2");
    {
        idb_val lo = R(2.0), lo2 = T("2");

        scan_is(t, "sqlite_autoindex_t_1", &lo, 1, "1");      /* 2.0 finds the INTEGER 2 */
        scan_is(t, "sqlite_autoindex_t_1", &lo, 0, "1,5,8,7,-5,2,6");
        scan_is(t, "sqlite_autoindex_t_1", &lo2, 1, "2");
        scan_is(t, "t_a", NULL, 0, "-5,1,2,3,4,5,6,7,8");     /* the rowid column */
    }
    CHECK_EQ_INT(idb_sql_rowid_new(t, "t", &id), 0);
    CHECK_EQ_INT(id, 9);
    CHECK_EQ_INT(idb_delete(t, "t", &(idb_val){.type = IDB_INT, .i = 8}), 1);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "t", &id), 0);
    CHECK_EQ_INT(id, 8); /* a plain table reuses a deleted top rowid */

    /* AUTOINCREMENT: never reuses, raised by explicit rowids, counter in the manifest */
    CHECK_EQ_INT(idb_sql_rowid_new(t, "seq", &id), 0);
    CHECK_EQ_INT(id, 1);
    CHECK_EQ_INT(idb_put(t, "seq", (idb_val[]){I(10), N, T("ten")}, 3), 0);
    CHECK_EQ_INT(idb_delete(t, "seq", &(idb_val){.type = IDB_INT, .i = 10}), 1);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "seq", &id), 0);
    CHECK_EQ_INT(id, 11);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "nope", &id), IDB_ENOTFOUND);
    /* a negative top: plain max + 1, AUTOINCREMENT from 1 */
    CHECK_EQ_INT(idb_put(t, "v", (idb_val[]){I(-7), N, N}, 3), 0);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "v", &id), 0);
    CHECK_EQ_INT(id, -6);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "seq", &id), 0);
    CHECK_EQ_INT(id, 11); /* the counter was committed */
    CHECK_EQ_INT(idb_put(t, "v", (idb_val[]){I(INT64_MAX), N, N}, 3), 0);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "v", &id), IDB_EFULL);
    CHECK_EQ_INT(idb_put(t, "seq", (idb_val[]){I(INT64_MAX), N, N}, 3), 0);
    CHECK_EQ_INT(idb_delete(t, "seq", &(idb_val){.type = IDB_INT, .i = INT64_MAX}), 1);
    CHECK_EQ_INT(idb_sql_rowid_new(t, "seq", &id), IDB_EFULL);
    idb_rollback(t);

    /* a unique index over duplicate rows is refused, and leaves nothing behind */
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_put(t, "u", (idb_val[]){I(1), I(5), I(1)}, 3), 0);
    CHECK_EQ_INT(idb_put(t, "u", (idb_val[]){I(2), I(6), I(1)}, 3), 0);
    DDL_ERR(t, idb_sql_index_create, "CREATE UNIQUE INDEX u_y ON u(y)", IDB_EEXIST,
            "UNIQUE constraint failed: u.y");
    CHECK_EQ_INT(idb_schema_table(t->schema, "u")->nidx, 1);
    DDL_OK(t, idb_sql_index_create, "CREATE INDEX u_y ON u(y)");
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
}

static void test_reopen(void)
{
    idb *db = open_db();
    idb_txn *t;

    if (!db)
        return;
    db->log_limit = 1; /* freeze at once: the next commit's log gets sealed */
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(put(t, "t", I(20), T("twenty"), T("z")), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    while (idb_seal_step(db) == 1)
        ;
    CHECK(db->man.nsegs > 0);
    idb_close(db);
    db = open_db();
    if (!db)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    scan_is(t, "sqlite_autoindex_t_1", NULL, 0, "3,4,1,5,7,-5,2,20,6");
    {
        rows_t r = {.n = 0};

        CHECK_EQ_INT(idb_sql_schema_rows(t, add_row, &r), 0);
        CHECK(strstr(r.buf, "index t_a t CREATE INDEX t_a on t(a)|") != NULL);
        CHECK(strstr(r.buf, "index u_y u CREATE INDEX u_y ON u(y)|") != NULL);
    }
    {
        int64_t id;

        CHECK_EQ_INT(idb_sql_rowid_new(t, "seq", &id), 0);
        CHECK_EQ_INT(id, 11);
    }
    idb_rollback(t);
    idb_close(db);
}

IDB_TEST_MAIN("test_sql_table")
{
    idb *db;

    idb_seal_default = 0;
    snprintf(DIR, sizeof DIR, "%s/sqltab.idb", idb_test_dir("test_sql_table"));
    db = open_db();
    if (!db)
        return 1;
    test_create(db);
    test_rows(db);
    idb_close(db);
    test_reopen();
    return 0;
}
