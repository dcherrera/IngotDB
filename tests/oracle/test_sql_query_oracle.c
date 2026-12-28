/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_query_oracle.c
 * @brief Phase 15's planner and multi-table queries against the SQLite 3.54.0 oracle: three
 *        random tables (rowid or INTEGER PRIMARY KEY, mixed declared types, plain and unique
 *        indexes, rows from a small value domain so joins match), then random queries run as
 *        the same SQL text with the same bound values on both:
 *          joins (comma, JOIN ... ON, LEFT JOIN, USING, three tables), scalar / EXISTS /
 *          IN (SELECT ...) subqueries (correlated or not, ORDER BY / LIMIT inside), FROM
 *          subqueries and CTEs, GROUP BY / HAVING (aliases, column numbers), UNION / UNION
 *          ALL (ORDER BY, LIMIT), DISTINCT, ORDER BY by the access path or a sorter,
 *          INSERT ... SELECT, UPDATE / DELETE with subqueries.
 *        Compared per statement: prepare outcome and message, the rows (in order under a total
 *        ORDER BY, else as a multiset), the step result and message, changes(),
 *        last_insert_rowid(); after every write each table by rowid. Every SELECT also runs on
 *        a planner-off connection and must return the same rows.
 *
 * @status Active (make difftest). test_sql_query_oracle --seed S --rounds R --stmts N
 * @issues None
 * @todo None
 *
 * Left out on purpose (spec v2 §22.7, order-dependent): bare columns beside aggregates,
 * group_concat(), equal values of two classes under DISTINCT / min / max (the domain has no
 * 1 and 1.0 pair), LIMIT without a total ORDER BY, which row fails first.
 */
#include "test_harness.h"

#include "oracle_common.h"

#define NT 3

typedef struct {
    int ipk;              /* the table has id INTEGER PRIMARY KEY */
    char name[4];
} qtab;

static qtab T[NT];

static const char *const COLS[] = {"a", "b", "c"};

static void value(tbuf *b)
{
    static const char *v[] = {"NULL", "0", "1", "2", "3", "'1'", "'a'", "'b'", "2.5", "-1", "X'61'", "'2'"};
    tb_printf(b, "%s", v[below((int)(sizeof v / sizeof v[0]))]);
}

static void make_tables(tbuf *ddl)
{
    static const char *types[] = {"INTEGER", "TEXT", "", "NUMERIC", "BLOB"}; /* no REAL: it makes 1.0 of 1 */

    for (int k = 0; k < NT; k++) {
        snprintf(T[k].name, sizeof T[k].name, "t%d", k + 1);
        T[k].ipk = below(2);
        tb_printf(ddl, "CREATE TABLE %s(%s", T[k].name, T[k].ipk ? "id INTEGER PRIMARY KEY, " : "");
        for (int j = 0; j < 3; j++)
            tb_printf(ddl, "%s%s %s", j ? ", " : "", COLS[j], types[below(5)]);
        tb_printf(ddl, ");");
        for (int x = 0, n = below(3); x < n; x++) {
            int a = below(3), b2 = below(3);
            if (a == b2 || below(2))
                tb_printf(ddl, "CREATE INDEX %s_i%d ON %s(%s);", T[k].name, x, T[k].name, COLS[a]);
            else
                tb_printf(ddl, "CREATE INDEX %s_i%d ON %s(%s, %s);", T[k].name, x, T[k].name, COLS[a], COLS[b2]);
        }
        for (int r = 0, n = below(9); r < n; r++) {
            tb_printf(ddl, "INSERT INTO %s(a, b, c) VALUES (", T[k].name);
            value(ddl);
            tb_printf(ddl, ", ");
            value(ddl);
            tb_printf(ddl, ", ");
            value(ddl);
            tb_printf(ddl, ");");
        }
    }
}

/* A column of table k under alias (or its name). */
static void qcol(tbuf *b, const char *alias, int k)
{
    int sub = k < 0, j;

    if (sub) /* a FROM subquery: its columns, no rowid */
        k = -1 - k;
    j = below(T[k].ipk ? 5 : 4);
    if (sub && j == 3)
        j = T[k].ipk ? 4 : below(3);
    tb_printf(b, "%s.%s", alias, j < 3 ? COLS[j] : j == 3 ? "rowid" : "id");
}

static void operand(tbuf *b, const char *const *al, const int *tk, int n)
{
    int k = below(8);

    if (k < 2)
        tb_printf(b, "?%d", 1 + below(NPARAM));
    else if (k < 3)
        value(b);
    else {
        int i = below(n);
        qcol(b, al[i], tk[i]);
    }
}

static void subquery(tbuf *b, const char *const *al, const int *tk, int n, int depth, int scalar);

/* A condition over the items al[0..n) (tables tk[i]). */
static void qcond(tbuf *b, const char *const *al, const int *tk, int n, int depth)
{
    static const char *cmp[] = {"=", "<", "<=", ">", ">=", "<>", "IS", "IS NOT"};
    int k = depth > 1 ? below(4) : below(11);
    int i = below(n);

    if (k < 4) {
        qcol(b, al[i], tk[i]);
        tb_printf(b, " %s ", cmp[below(8)]);
        operand(b, al, tk, n);
    } else if (k == 4) {
        qcol(b, al[i], tk[i]);
        tb_printf(b, " IN (");
        operand(b, al, tk, n);
        tb_printf(b, ", ");
        value(b);
        tb_printf(b, ", ");
        value(b);
        tb_printf(b, ")");
    } else if (k == 5) {
        tb_printf(b, "(");
        qcond(b, al, tk, n, depth + 1);
        tb_printf(b, below(2) ? ") AND (" : ") OR (");
        qcond(b, al, tk, n, depth + 1);
        tb_printf(b, ")");
    } else if (k == 6) {
        tb_printf(b, "%s", below(2) ? "EXISTS " : "NOT EXISTS ");
        subquery(b, al, tk, n, depth + 1, 0);
    } else if (k == 7) {
        qcol(b, al[i], tk[i]);
        tb_printf(b, "%s", below(2) ? " IN " : " NOT IN ");
        subquery(b, al, tk, n, depth + 1, 0);
    } else if (k == 8) {
        qcol(b, al[i], tk[i]);
        tb_printf(b, " = ");
        subquery(b, al, tk, n, depth + 1, 1);
    } else if (k == 9) {
        qcol(b, al[i], tk[i]);
        tb_printf(b, " BETWEEN ");
        operand(b, al, tk, n);
        tb_printf(b, " AND ");
        operand(b, al, tk, n);
    } else {
        qcol(b, al[i], tk[i]);
        tb_printf(b, " IS NULL");
    }
}

/* (SELECT one column FROM another table, maybe correlated with the outer items). */
static void subquery(tbuf *b, const char *const *al, const int *tk, int n, int depth, int scalar)
{
    static const char *inner[] = {"s1", "s2", "s3"};
    int k = below(NT), form = below(5);
    const char *ial[1 + 8];
    int itk[1 + 8], m = 0;

    ial[m] = inner[depth % 3];
    itk[m++] = k;
    for (int i = 0; i < n && m < 9; i++) /* the outer items stay visible: correlation */
        ial[m] = al[i], itk[m++] = tk[i];
    tb_printf(b, "(SELECT ");
    if (form == 0)
        tb_printf(b, "count(*)");
    else if (form == 1)
        tb_printf(b, "max(%s.%s)", ial[0], COLS[below(3)]);
    else
        qcol(b, ial[0], k);
    tb_printf(b, " FROM %s AS %s", T[k].name, ial[0]);
    if (below(4)) {
        tb_printf(b, " WHERE ");
        qcond(b, ial, itk, below(2) ? m : 1, depth + 1);
    }
    if (form >= 2 && (scalar || below(2))) { /* a total order inside (a scalar: its first row), then LIMIT */
        tb_printf(b, " ORDER BY 1%s, %s.rowid", below(2) ? " DESC" : "", ial[0]);
        tb_printf(b, " LIMIT %d", below(3));
    }
    tb_printf(b, ")");
}

/* A FROM clause: one to three items; al / tk get the names in scope. */
static int from_clause(tbuf *b, const char **al, int *tk)
{
    static const char *names[] = {"x", "y", "z"};
    int n = 1 + below(3);

    tb_printf(b, " FROM ");
    for (int i = 0; i < n; i++) {
        int k = below(NT), kind = below(10), j = i ? below(6) : 0;
        al[i] = names[i];
        tk[i] = k;
        if (i)
            tb_printf(b, "%s", j == 0 ? ", " : j < 3 ? " LEFT JOIN " : " JOIN ");
        if (kind == 0) { /* a FROM subquery: the same columns as a table, so tk stays valid */
            tb_printf(b, "(SELECT a, b, c%s FROM %s", T[k].ipk ? ", id" : "", T[k].name);
            if (below(2))
                tb_printf(b, " WHERE a IS NOT %d", below(3));
            tb_printf(b, ") AS %s", al[i]);
            tk[i] = -1 - k; /* marks a subquery item: qcol leaves its rowid alone */
        } else {
            tb_printf(b, "%s AS %s", T[k].name, al[i]);
        }
        if (i && j) { /* JOIN: ON or USING */
            if (below(5) == 0) {
                tb_printf(b, " USING (%s)", COLS[below(3)]);
            } else {
                tb_printf(b, " ON ");
                qcond(b, al, tk, i + 1, 1);
            }
        }
    }
    return n;
}

/* One statement into b; *ordered = its rows come in a promised order. */
static void statement(tbuf *b, int *ordered)
{
    const char *al[8];
    int tk[8], n, k = below(100);
    tbuf f = {0};

    *ordered = 0;
    if (k < 8) { /* writes with subqueries */
        int t = below(NT);
        if (below(3) == 0) {
            tb_printf(b, "INSERT INTO %s(a, b, c) SELECT ", T[t].name);
            n = from_clause(&f, al, tk);
            for (int i = 0; i < 3; i++) {
                tb_printf(b, "%s", i ? ", " : "");
                int it = below(n);
                qcol(b, al[it], tk[it]);
            }
            tb_printf(b, "%s", f.z);
            if (below(2)) {
                tb_printf(b, " WHERE ");
                qcond(b, al, tk, n, 1);
            }
            tb_printf(b, " ORDER BY 1, 2, 3 LIMIT 4"); /* rowids follow the row order: total; tables stay small */
        } else if (below(2)) {
            const char *me[1] = {T[t].name};
            int mk[1] = {t};
            tb_printf(b, "DELETE FROM %s WHERE ", T[t].name);
            qcond(b, me, mk, 1, 0);
        } else {
            const char *me[1] = {T[t].name};
            int mk[1] = {t};
            tb_printf(b, "UPDATE %s SET %s = ", T[t].name, COLS[below(3)]);
            if (below(2))
                subquery(b, me, mk, 1, 1, 1);
            else
                value(b);
            tb_printf(b, " WHERE ");
            qcond(b, me, mk, 1, 0);
        }
        free(f.z);
        return;
    }
    if (k < 20) { /* UNION / UNION ALL */
        int arms = 2 + below(2), order = below(2);
        for (int a = 0; a < arms; a++) {
            int t = below(NT);
            if (a)
                tb_printf(b, " %s ", below(2) ? "UNION" : "UNION ALL");
            int c1 = below(3), c2 = below(3);
            tb_printf(b, "SELECT %s, %s FROM %s", COLS[c1], COLS[c2], T[t].name);
            if (below(2))
                tb_printf(b, " WHERE %s IS NOT NULL", COLS[below(3)]);
        }
        if (order) {
            int d1 = below(2), d2 = below(2);
            tb_printf(b, " ORDER BY 1%s, 2%s", d1 ? " DESC" : "", d2 ? " DESC" : "");
            *ordered = 1;
            if (below(2)) {
                int l = below(6), o = below(3);
                tb_printf(b, " LIMIT %d OFFSET %d", l, o);
            }
        }
        return;
    }
    if (k < 30) { /* a CTE or a grouped FROM subquery joined back */
        int t = below(NT), u = below(NT);
        const char *gc = COLS[below(3)], *oc = COLS[below(3)], *jc = COLS[below(3)];
        if (below(2))
            tb_printf(b, "WITH d(k, n) AS (SELECT %s, count(*) FROM %s GROUP BY 1) SELECT d.k, d.n, %s.%s FROM d JOIN %s ON %s.%s = d.k",
                      gc, T[t].name, T[u].name, oc, T[u].name, T[u].name, jc);
        else
            tb_printf(b, "SELECT d.k, d.n, %s.%s FROM (SELECT %s AS k, count(*) AS n FROM %s GROUP BY k) AS d LEFT JOIN %s ON %s.%s = d.k",
                      T[u].name, oc, gc, T[t].name, T[u].name, T[u].name, jc);
        if (below(2))
        {
            int gt = below(2), v = 1 + below(2);
            tb_printf(b, " WHERE d.n %s %d", gt ? ">" : "<=", v);
        }
        return;
    }
    if (k < 50) { /* GROUP BY / HAVING over a join */
        static const char *agg[] = {"count(*)", "count(%s)", "sum(%s)", "max(%s)", "min(%s)", "total(%s)", "count(DISTINCT %s)"};
        n = from_clause(&f, al, tk);
        int g = below(n);
        tbuf key = {0}, a1 = {0};
        qcol(&key, al[g], tk[g]);
        int it = below(n);
        qcol(&a1, al[it], tk[it]);
        tb_printf(b, "SELECT %s AS g, ", key.z);
        tb_fill(b, agg[below(7)], a1.z);
        tb_printf(b, " AS m%s", f.z);
        if (below(2)) {
            tb_printf(b, " WHERE ");
            qcond(b, al, tk, n, 1);
        }
        tb_printf(b, " GROUP BY %s", below(2) ? "1" : below(2) ? "g" : key.z);
        if (below(2))
        {
            int gt = below(2), v = 1 + below(3);
            tb_printf(b, " HAVING count(*) %s %d", gt ? ">" : "<", v);
        }
        if (below(2)) {
            tb_printf(b, " ORDER BY 1%s, 2", below(2) ? " DESC" : "");
            *ordered = 1;
            if (below(2))
                tb_printf(b, " LIMIT %d", below(4));
        }
        free(key.z);
        free(a1.z);
        free(f.z);
        return;
    }
    /* a join with subqueries in the results and the WHERE */
    n = from_clause(&f, al, tk);
    int distinct = below(8) == 0, ncols = 1 + below(3);
    tb_printf(b, "SELECT %s", distinct ? "DISTINCT " : "");
    for (int i = 0; i < ncols; i++) {
        tb_printf(b, "%s", i ? ", " : "");
        if (below(4) == 0) {
            subquery(b, al, tk, n, 1, 1);
        } else {
            int x = below(n);
            qcol(b, al[x], tk[x]);
        }
    }
    tb_printf(b, "%s", f.z);
    if (below(4)) {
        tb_printf(b, " WHERE ");
        qcond(b, al, tk, n, 0);
    }
    if (below(2)) { /* a total order: every result column */
        tb_printf(b, " ORDER BY ");
        for (int i = 0; i < ncols; i++)
            tb_printf(b, "%s%d%s", i ? ", " : "", i + 1, below(2) ? " DESC" : "");
        *ordered = 1;
        if (below(3) == 0)
        {
            int l = below(5), o = below(2);
            tb_printf(b, " LIMIT %d OFFSET %d", l, o);
        }
    }
    free(f.z);
}

static void dump(sqlite3 *sq, idb_sql_conn *c, tbuf *da, tbuf *db)
{
    result ra = {0}, rb = {0};

    tb_reset(da);
    tb_reset(db);
    for (int k = 0; k < NT; k++) {
        char q[100];
        snprintf(q, sizeof q, "SELECT rowid, * FROM %s ORDER BY rowid", T[k].name);
        run_sq(sq, q, 0, 1, &ra);
        run_idb(c, q, 0, 1, &rb);
        tb_printf(da, "%s\n%s", T[k].name, ra.rows.z ? ra.rows.z : "");
        tb_printf(db, "%s\n%s", T[k].name, rb.rows.z ? rb.rows.z : "");
    }
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

typedef struct {
    long stmts, rows, errors, offplan;
} counts;

static void round_once(const char *base, int round, long nstmts, counts *cn)
{
    sides s = {0};
    tbuf ddl = {0}, sql = {0}, da = {0}, db = {0};
    result ra = {0}, rb = {0}, rc = {0};
    char *p, *e;

    snprintf(s.dir, sizeof s.dir, "%s/q%d", base, round);
    EXPECT(sqlite3_open(":memory:", &s.sq) == SQLITE_OK, "sqlite open");
    EXPECT(open_idb(&s) == 0, "idb open %s", s.dir);
    make_tables(&ddl);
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
        statement(&sql, &ordered);
        if (TRACE)
            fprintf(stderr, "[%d.%ld] %s;\n", round, i, sql.z);
        run_sq(s.sq, sql.z, NPARAM, ordered, &ra);
        run_idb(s.c, sql.z, NPARAM, ordered, &rb);
        cn->stmts++;
        cn->rows += ra.nrows;
        cn->errors += !ra.prepared || strncmp(ra.tail.z, "R101", 4) != 0;
        EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0 && strcmp(ra.rows.z ? ra.rows.z : "", rb.rows.z ? rb.rows.z : "") == 0,
               "round %d stmt %ld: %s\n  sqlite %s%s\n  idb    %s%s", round, i, sql.z, ra.rows.z ? ra.rows.z : "",
               ra.tail.z, rb.rows.z ? rb.rows.z : "", rb.tail.z);
        EXPECT(sqlite3_changes64(s.sq) == idb_sql_conn_changes(s.c) &&
                   sqlite3_last_insert_rowid(s.sq) == idb_sql_conn_last_insert_rowid(s.c),
               "round %d stmt %ld: %s\n  changes %lld/%lld rowid %lld/%lld", round, i, sql.z,
               (long long)sqlite3_changes64(s.sq), (long long)idb_sql_conn_changes(s.c),
               (long long)sqlite3_last_insert_rowid(s.sq), (long long)idb_sql_conn_last_insert_rowid(s.c));
        if (strncmp(sql.z, "SELECT", 6) == 0 || strncmp(sql.z, "WITH", 4) == 0) {
            run_idb(s.off, sql.z, NPARAM, 0, &rc);
            sort_rows(&rb.rows);
            EXPECT(strcmp(rb.tail.z, rc.tail.z) == 0 && strcmp(rb.rows.z ? rb.rows.z : "", rc.rows.z ? rc.rows.z : "") == 0,
                   "planner off: %s\n  on  %s%s\n  off %s%s", sql.z, rb.rows.z ? rb.rows.z : "", rb.tail.z,
                   rc.rows.z ? rc.rows.z : "", rc.tail.z);
            cn->offplan++;
        } else {
            dump(s.sq, s.c, &da, &db);
            EXPECT(strcmp(da.z ? da.z : "", db.z ? db.z : "") == 0, "round %d stmt %ld: state after %s\n  sqlite\n%s  idb\n%s",
                   round, i, sql.z, da.z ? da.z : "", db.z ? db.z : "");
        }
    }
    close_idb(&s);
    sqlite3_close(s.sq);
    idb_vt_rmtree(s.dir);
    free(ddl.z);
    free(sql.z);
    free(da.z);
    free(db.z);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
    free(rc.rows.z);
    free(rc.tail.z);
}

IDB_TEST_MAIN("test_sql_query_oracle")
{
    const char *dir = idb_test_dir("test_sql_query_oracle");
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 40), nstmts = (long)idb_test_arg_u64("--stmts", 100);
    counts n = {0};

    TRACE = (int)idb_test_arg_u64("--trace", 0);
    for (int p = 0; p < NPARAM; p++)
        idb_sql_value_init(&PARAMS[p]);
    for (long r = (long)idb_test_arg_u64("--first", 0); r < rounds && BAD < 12; r++) {
        RNG = seed * 1000003u + (uint64_t)r;
        round_once(dir, (int)r, nstmts, &n);
    }
    for (int p = 0; p < NPARAM; p++)
        idb_sql_value_clear(&PARAMS[p]);
    CHECK_EQ_INT(BAD, 0);
    printf("query oracle: seed %llu, %ld rounds, %ld statements (%ld errors), %ld rows, %ld planner-off reruns, "
           "%ld mismatches\n",
           (unsigned long long)seed, rounds, n.stmts, n.errors, n.rows, n.offplan, BAD);
    return 0;
}
