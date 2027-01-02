/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file test_sql_view_oracle.c
 * @brief Phase 15's views against the SQLite 3.54.0 oracle.
 *          Scripted (view_cases.h, on ddl_oracle.h's two stores with three connections each):
 *          CREATE / DROP VIEW and every error around them, reads (column names compared too),
 *          the errors a view raises where it is read, writes / indexes / triggers / ALTER on a
 *          view, transactions, savepoints, other connections, held statements, reopen.
 *          Random: three random tables, four random views (filters, UNION ALL, joins, GROUP BY,
 *          DISTINCT, column lists, a view over a view, correlated EXISTS / NOT EXISTS and scalar
 *          subqueries, ORDER BY + LIMIT), then random reads of them (filters, joins with tables
 *          and views, EXISTS / IN subqueries, aggregates, compounds), writes to the tables and
 *          views dropped and made again; rows (in order under a total ORDER BY, else as a
 *          multiset), messages and column names compared, every SELECT again planner-off.
 *
 * @status Active (make difftest). test_sql_view_oracle --seed S --rounds R --stmts N
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdio.h>

#include "ddl_oracle.h"
#include "view_cases.h"

/* ---- column names ---- */

/* The result column names of sql on both sides ("" when either does not prepare). */
static void names_check(sqlite3 *sq, idb_sql_conn *c, const char *sql, const char *where)
{
    sqlite3_stmt *st = NULL;
    idb_sql_prep *ps = NULL;
    tbuf a = {0}, b = {0};

    if (sqlite3_prepare_v2(sq, sql, -1, &st, NULL) == SQLITE_OK && st &&
        idb_sql_prepare(c, sql, -1, &ps, NULL) == IDB_VM_OK && ps) {
        for (int i = 0; i < sqlite3_column_count(st); i++)
            tb_printf(&a, "%s|", sqlite3_column_name(st, i));
        for (int i = 0; i < idb_sql_prep_column_count(ps); i++)
            tb_printf(&b, "%s|", idb_sql_prep_column_name(ps, i));
        EXPECT(strcmp(a.z ? a.z : "", b.z ? b.z : "") == 0, "[%s] column names of %s\n  sqlite %s\n  idb    %s", where,
               sql, a.z ? a.z : "", b.z ? b.z : "");
    }
    sqlite3_finalize(st);
    idb_sql_prep_finalize(ps);
    free(a.z);
    free(b.z);
}

/* ---- scripted cases ---- */

/* 1 until a line on connection 1: until then no connection holds a stale schema, so no outcome is
 * excused (pair_run excuses SQLite's old-cache shapes, which would hide a wrong error here). */
static int STRICT = 1;

/* Connection 0's outcome on both sides, compared as is (the rows, the step result and message). */
static void strict_check(pair *p, const char *sql, const char *where)
{
    result ra = {0}, rb = {0};

    sq_fresh(p->sq[0]);
    run_sq(p->sq[0], sql, 0, 1, &ra);
    run_idb(p->c[0], sql, 0, 1, &rb);
    EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0 && strcmp(ra.rows.z ? ra.rows.z : "", rb.rows.z ? rb.rows.z : "") == 0,
           "[%s] (strict) %s\n  sqlite %s%s\n  idb    %s%s", where, sql, ra.rows.z ? ra.rows.z : "", ra.tail.z,
           rb.rows.z ? rb.rows.z : "", rb.tail.z);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

static void run_line(pair *p, const char *line, const char *where)
{
    int k = line[0] - '0';
    const char *sql = line + 2;

    STRICT &= k == 0;

    if (strcmp(sql, "!reopen") == 0) {
        pair_close(p);
        EXPECT(pair_open(p) == 0, "reopen %s", p->dir);
    } else if (strncmp(sql, "!hold ", 6) == 0) {
        pair_hold(p, sql + 6);
    } else if (strcmp(sql, "!step") == 0) {
        pair_step_held(p, where);
    } else if (STRICT && (strncmp(sql, "SELECT", 6) == 0 || strncmp(sql, "WITH", 4) == 0)) {
        strict_check(p, sql, where); /* a read: run it twice, strict first */
        pair_run_check(p, k, sql, where);
        names_check(p->sq[k], p->c[k], sql, where);
    } else if (STRICT) { /* a write or DDL runs once: prepare both sides and compare the error first */
        sqlite3_stmt *st = NULL;
        idb_sql_prep *ps = NULL;
        int a = sqlite3_prepare_v2(p->sq[0], sql, -1, &st, NULL), b = idb_sql_prepare(p->c[0], sql, -1, &ps, NULL);
        EXPECT((a == SQLITE_OK) == (b == IDB_VM_OK) &&
                   (a == SQLITE_OK || strcmp(sqlite3_errmsg(p->sq[0]), idb_sql_conn_errmsg(p->c[0])) == 0),
               "[%s] (strict prepare) %s\n  sqlite %d %s\n  idb    %d %s", where, sql, a, a ? sqlite3_errmsg(p->sq[0]) : "",
               b, b ? idb_sql_conn_errmsg(p->c[0]) : "");
        sqlite3_finalize(st);
        idb_sql_prep_finalize(ps);
        pair_run_check(p, k, sql, where);
    } else {
        pair_run_check(p, k, sql, where);
        if (strncmp(sql, "SELECT", 6) == 0 || strncmp(sql, "WITH", 4) == 0)
            names_check(p->sq[k], p->c[k], sql, where);
    }
}

static void cases(const char *base, long *n)
{
    pair p;
    char where[32], wal[800];

    memset(&p, 0, sizeof p);
    snprintf(p.dir, sizeof p.dir, "%s/cases.idb", base);
    snprintf(p.path, sizeof p.path, "%s/cases.db", base);
    idb_vt_rmtree(p.dir);
    remove(p.path);
    EXPECT(pair_open(&p) == 0, "open cases");
    for (size_t i = 0; i < sizeof VIEW_CASES / sizeof *VIEW_CASES && BAD < 12; i++) {
        snprintf(where, sizeof where, "case %zu", i);
        if (TRACE)
            fprintf(stderr, "[%s] %s\n", where, VIEW_CASES[i]);
        run_line(&p, VIEW_CASES[i], where);
    }
    for (size_t i = 0; i < sizeof VIEW_REFUSALS / sizeof *VIEW_REFUSALS && BAD < 12; i++) {
        const char *sql = VIEW_REFUSALS[i][0], *want = VIEW_REFUSALS[i][1];
        snprintf(where, sizeof where, "refusal %zu", i);
        if (!want) { /* answered, and as SQLite answers */
            pair_run_check(&p, 0, sql, where);
            continue;
        }
        idb_sql_prep *ps = NULL;
        int rc = idb_sql_prepare(p.c[0], sql, -1, &ps, NULL);
        while (rc == IDB_VM_OK && ps && (rc = idb_sql_prep_step(ps)) == IDB_VM_ROW)
            ; /* some refusals come when it runs (table_info) */
        if (rc == IDB_VM_DONE)
            rc = IDB_VM_OK;
        EXPECT(rc != IDB_VM_OK && strcmp(idb_sql_conn_errmsg(p.c[0]), want) == 0, "[%s] %s\n  want %s\n  got  %s", where,
               sql, want, rc == IDB_VM_OK ? "(prepared)" : idb_sql_conn_errmsg(p.c[0]));
        idb_sql_prep_finalize(ps);
    }
    *n += p.stmts;
    pair_close(&p);
    idb_vt_rmtree(p.dir);
    remove(p.path);
    snprintf(wal, sizeof wal, "%s-wal", p.path);
    remove(wal);
    snprintf(wal, sizeof wal, "%s-shm", p.path);
    remove(wal);
}

/* ---- random views ---- */

#define NT 3
#define NV 4

static const char *const COLS[] = {"a", "b", "c"};

static void value(tbuf *b)
{
    static const char *v[] = {"NULL", "0", "1", "2", "3", "'1'", "'a'", "'b'", "2.5", "-1", "X'61'", "'2'"};
    tb_printf(b, "%s", v[below((int)(sizeof v / sizeof v[0]))]);
}

/* A condition on columns a, b, c (qualified by q when given). */
static void cond(tbuf *b, const char *q)
{
    const char *d = q ? "." : "";
    int k = below(7);

    q = q ? q : "";
    if (k == 0) {
        tb_printf(b, "%s%s%s IS NOT NULL", q, d, COLS[below(3)]);
    } else if (k == 1) {
        tb_printf(b, "%s%s%s IS NULL", q, d, COLS[below(3)]);
    } else if (k == 2) {
        tb_printf(b, "%s%s%s = %s%s%s", q, d, COLS[below(3)], q, d, COLS[below(3)]);
    } else if (k == 3) {
        tb_printf(b, "%s%s%s = ?%d", q, d, COLS[below(3)], 1 + below(NPARAM));
    } else {
        static const char *ops[] = {"=", "<", ">=", "<>"};
        tb_printf(b, "%s%s%s %s ", q, d, COLS[below(3)], ops[below(4)]);
        value(b);
    }
}

static void make_tables(tbuf *ddl)
{
    static const char *types[] = {"INTEGER", "TEXT", "", "NUMERIC", "BLOB"};

    for (int k = 0; k < NT; k++) {
        tb_printf(ddl, "CREATE TABLE t%d(%s", k + 1, below(2) ? "id INTEGER PRIMARY KEY, " : "");
        for (int j = 0; j < 3; j++)
            tb_printf(ddl, "%s%s %s", j ? ", " : "", COLS[j], types[below(5)]);
        tb_printf(ddl, ");");
        if (below(2))
            tb_printf(ddl, "CREATE INDEX t%d_%s ON t%d(%s);", k + 1, COLS[k], k + 1, COLS[below(3)]);
        for (int r = 0, n = 2 + below(6); r < n; r++) {
            tb_printf(ddl, "INSERT INTO t%d(a, b, c) VALUES (", k + 1);
            for (int j = 0; j < 3; j++) {
                tb_printf(ddl, "%s", j ? ", " : "");
                value(ddl);
            }
            tb_printf(ddl, ");");
        }
    }
}

/* CREATE VIEW v<i>: columns a, b, c, one of ten shapes (over tables, or over v<i-1>). */
static void make_view(tbuf *b, int i)
{
    int t = 1 + below(NT), u = 1 + below(NT), k = below(10);

    tb_printf(b, "CREATE VIEW v%d", i);
    if (k == 0) {
        tb_printf(b, "(a, b, c) AS SELECT c, a, b FROM t%d", t);
    } else if (k == 1) {
        tb_printf(b, " AS SELECT a, b, c FROM t%d WHERE ", t);
        cond(b, NULL);
        tb_printf(b, " UNION ALL SELECT a, b, c FROM t%d WHERE ", u);
        cond(b, NULL);
    } else if (k == 2) {
        tb_printf(b, " AS SELECT x.a AS a, y.b AS b, x.c AS c FROM t%d x %sJOIN t%d y ON x.a = y.%s", t,
                  below(2) ? "LEFT " : "", u, COLS[below(3)]);
    } else if (k == 3) {
        tb_printf(b, " AS SELECT a, count(*) AS b, max(c) AS c FROM t%d GROUP BY a", t);
    } else if (k == 4 && i > 0) {
        tb_printf(b, " AS SELECT a, b, c FROM v%d WHERE ", i - 1);
        cond(b, NULL);
    } else if (k == 5) {
        tb_printf(b, " AS SELECT DISTINCT a, b, c FROM t%d", t);
    } else if (k == 6) { /* the Superconnector shape: a UNION ALL arm with a correlated NOT EXISTS */
        tb_printf(b, " AS SELECT a, b, c FROM t%d WHERE b IS NOT NULL UNION ALL SELECT x.a, x.b, x.c FROM t%d x WHERE "
                     "NOT EXISTS (SELECT 1 FROM t%d i WHERE i.a = x.a AND i.b = x.b)",
                  t, u, t);
    } else if (k == 7) {
        tb_printf(b, " AS SELECT a, b, c FROM t%d ORDER BY a, b, c LIMIT %d", t, 1 + below(4));
    } else if (k == 8) {
        tb_printf(b, " AS SELECT a, (SELECT max(b) FROM t%d j WHERE j.a = t%d.a) AS b, c FROM t%d", u, t, t);
    } else {
        tb_printf(b, " AS SELECT a, b, c FROM t%d WHERE ", t);
        cond(b, NULL);
    }
}

/* One statement into b; *ordered = its rows come in a promised order. */
static void statement(tbuf *b, int *ordered)
{
    int v = below(NV), w = below(NV), t = 1 + below(NT), k = below(100);

    *ordered = 0;
    if (k < 10) { /* a write to a table */
        if (below(3) == 0) {
            tb_printf(b, "INSERT INTO t%d(a, b, c) VALUES (", t);
            for (int j = 0; j < 3; j++) {
                tb_printf(b, "%s", j ? ", " : "");
                value(b);
            }
            tb_printf(b, ")");
        } else if (below(2)) {
            tb_printf(b, "UPDATE t%d SET %s = ", t, COLS[below(3)]);
            value(b);
            tb_printf(b, " WHERE ");
            cond(b, NULL);
        } else {
            tb_printf(b, "DELETE FROM t%d WHERE ", t);
            cond(b, NULL);
        }
        return;
    }
    if (k < 13) { /* a write through a view (an error) or into a table from a view */
        if (below(2))
            tb_printf(b, "INSERT INTO v%d(a) VALUES (1)", v);
        else
            tb_printf(b, "INSERT INTO t%d(a, b, c) SELECT a, b, c FROM v%d ORDER BY 1, 2, 3 LIMIT 2", t, v);
        return;
    }
    if (k < 35) {
        tb_printf(b, "SELECT %s FROM v%d", below(2) ? "*" : "c, a", v);
        if (below(2)) {
            tb_printf(b, " WHERE ");
            cond(b, NULL);
        }
        if (below(2)) {
            tb_printf(b, " ORDER BY 1, 2%s", b->z && strncmp(b->z, "SELECT *", 8) == 0 ? ", 3" : "");
            *ordered = 1;
        }
        return;
    }
    if (k < 50) {
        tb_printf(b, "SELECT x.a, y.%s FROM v%d x %sJOIN %s%d y ON x.%s = y.%s", COLS[below(3)], v, below(2) ? "LEFT " : "",
                  below(2) ? "t" : "v", below(2) ? t : w, COLS[below(3)], COLS[below(3)]);
        if (below(2)) {
            tb_printf(b, " WHERE ");
            cond(b, "x");
        }
        return;
    }
    if (k < 65) { /* the Superconnector reads: EXISTS over a view, correlated */
        tb_printf(b, "SELECT a FROM t%d p WHERE %sEXISTS (SELECT 1 FROM v%d i WHERE i.%s = p.a AND ", t, below(2) ? "NOT " : "",
                  v, COLS[below(3)]);
        cond(b, "i");
        tb_printf(b, ")");
        return;
    }
    if (k < 75) {
        tb_printf(b, "SELECT a, b FROM t%d WHERE %s %sIN (SELECT %s FROM v%d)", t, COLS[below(3)], below(3) ? "" : "NOT ",
                  COLS[below(3)], v);
        return;
    }
    if (k < 85) {
        tb_printf(b, "SELECT %s AS g, count(*), count(%s), max(%s) FROM v%d GROUP BY g", COLS[below(3)], COLS[below(3)],
                  COLS[below(3)], v);
        if (below(2))
            tb_printf(b, " HAVING count(*) > 1");
        return;
    }
    if (k < 92) {
        tb_printf(b, "SELECT a, b FROM v%d %s SELECT a, b FROM v%d", v, below(2) ? "UNION" : "UNION ALL", w);
        if (below(2)) {
            tb_printf(b, " ORDER BY 1, 2");
            *ordered = 1;
        }
        return;
    }
    tb_printf(b, "SELECT a, (SELECT count(*) FROM v%d WHERE v%d.a = t%d.a) FROM t%d", v, v, t, t);
}

static void round_once(const char *base, int round, long nstmts, long *n, long *offplan, long *refused)
{
    sides s = {0};
    tbuf ddl = {0}, sql = {0};
    result ra = {0}, rb = {0}, rc = {0};
    char *p, *e;

    snprintf(s.dir, sizeof s.dir, "%s/v%d", base, round);
    EXPECT(sqlite3_open(":memory:", &s.sq) == SQLITE_OK, "sqlite open");
    EXPECT(open_idb(&s) == 0, "idb open %s", s.dir);
    make_tables(&ddl);
    for (int i = 0; i < NV; i++) {
        make_view(&ddl, i);
        tb_printf(&ddl, ";");
    }
    for (p = ddl.z; p && *p; p = e + 1) { /* one statement at a time, both sides */
        e = strchr(p, ';');
        *e = 0;
        if (TRACE)
            fprintf(stderr, "[%d] %s;\n", round, p);
        run_sq(s.sq, p, 0, 1, &ra);
        run_idb(s.c, p, 0, 1, &rb);
        EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0, "%s\n  sqlite %s\n  idb    %s", p, ra.tail.z, rb.tail.z);
    }
    for (long i = 0; i < nstmts && BAD < 12; i++) {
        int ordered;
        for (int q = 0; q < NPARAM; q++)
            random_value(&PARAMS[q]);
        tb_reset(&sql);
        if (below(25) == 0) { /* a view made again, maybe differently */
            int v = below(NV);
            tb_printf(&sql, "DROP VIEW v%d", v);
            run_sq(s.sq, sql.z, 0, 1, &ra);
            run_idb(s.c, sql.z, 0, 1, &rb);
            EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0, "%s\n  sqlite %s\n  idb    %s", sql.z, ra.tail.z, rb.tail.z);
            tb_reset(&sql);
            make_view(&sql, v);
            ordered = 1;
        } else {
            statement(&sql, &ordered);
        }
        if (TRACE)
            fprintf(stderr, "[%d.%ld] %s;\n", round, i, sql.z);
        run_sq(s.sq, sql.z, NPARAM, ordered, &ra);
        run_idb(s.c, sql.z, NPARAM, ordered, &rb);
        if (TRACE)
            fprintf(stderr, "  changes %lld / %lld\n", (long long)sqlite3_changes64(s.sq), (long long)idb_sql_conn_changes(s.c));
        (*n)++;
        if (strstr(rb.tail.z, "P1:unsupported: a filter on a compound column whose arms differ")) {
            (*refused)++; /* SQLite's answer depends on its push-down (docs/sql.md): refused */
            if (strncmp(sql.z, "SELECT", 6) != 0)
                break; /* a refused write: the two stores differ from here */
            continue;
        }
        EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0 && strcmp(ra.rows.z ? ra.rows.z : "", rb.rows.z ? rb.rows.z : "") == 0,
               "round %d stmt %ld: %s\n  sqlite %s%s\n  idb    %s%s", round, i, sql.z, ra.rows.z ? ra.rows.z : "",
               ra.tail.z, rb.rows.z ? rb.rows.z : "", rb.tail.z);
        EXPECT(sqlite3_changes64(s.sq) == idb_sql_conn_changes(s.c), "round %d stmt %ld: %s\n  changes %lld/%lld", round,
               i, sql.z, (long long)sqlite3_changes64(s.sq), (long long)idb_sql_conn_changes(s.c));
        if (strncmp(sql.z, "SELECT", 6) == 0) {
            char where[48];
            snprintf(where, sizeof where, "round %d stmt %ld", round, i);
            names_check(s.sq, s.c, sql.z, where);
            run_idb(s.off, sql.z, NPARAM, 0, &rc);
            sort_rows(&rb.rows);
            EXPECT(strcmp(rb.tail.z, rc.tail.z) == 0 && strcmp(rb.rows.z ? rb.rows.z : "", rc.rows.z ? rc.rows.z : "") == 0,
                   "planner off: %s\n  on  %s%s\n  off %s%s", sql.z, rb.rows.z ? rb.rows.z : "", rb.tail.z,
                   rc.rows.z ? rc.rows.z : "", rc.tail.z);
            (*offplan)++;
        }
    }
    close_idb(&s);
    sqlite3_close(s.sq);
    idb_vt_rmtree(s.dir);
    free(ddl.z);
    free(sql.z);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
    free(rc.rows.z);
    free(rc.tail.z);
}

IDB_TEST_MAIN("test_sql_view_oracle")
{
    const char *dir = idb_test_dir("test_sql_view_oracle");
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 40), nstmts = (long)idb_test_arg_u64("--stmts", 100);
    long scripted = 0, n = 0, offplan = 0, refused = 0;

    TRACE = (int)idb_test_arg_u64("--trace", 0);
    for (int p = 0; p < NPARAM; p++)
        idb_sql_value_init(&PARAMS[p]);
    if (!idb_test_arg_u64("--random-only", 0))
        cases(dir, &scripted);
    for (long r = (long)idb_test_arg_u64("--first", 0); r < rounds && BAD < 12; r++) {
        RNG = seed * 1000003u + (uint64_t)r;
        round_once(dir, (int)r, nstmts, &n, &offplan, &refused);
    }
    for (int p = 0; p < NPARAM; p++)
        idb_sql_value_clear(&PARAMS[p]);
    CHECK_EQ_INT(BAD, 0);
    printf("view oracle: %zu scripted lines (%ld statements), seed %llu, %ld rounds, %ld random statements, "
           "%ld refused (mixed-affinity compound filters), %ld planner-off reruns, %ld mismatches\n",
           sizeof VIEW_CASES / sizeof *VIEW_CASES, scripted, (unsigned long long)seed, rounds, n, refused, offplan, BAD);
    return 0;
}
