/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_vm_oracle.c
 * @brief Phase 14b's VM and single-table statements against the SQLite 3.54.0 oracle: random
 *        schemas (INTEGER PRIMARY KEY or not, AUTOINCREMENT, NOT NULL, DEFAULT, UNIQUE column
 *        and table constraints, secondary and unique indexes), then random statements run as
 *        the same SQL text with the same bound values on both:
 *          INSERT (one row, many rows, column lists, explicit rowids, bad counts and names),
 *          UPDATE (SET of any column incl. the rowid, WHERE), DELETE (WHERE),
 *          SELECT (expressions, *, WHERE over rowid / indexed / plain columns, DISTINCT,
 *          aggregates, ORDER BY by alias / number / expression, ASC / DESC, LIMIT / OFFSET),
 *          VALUES, SAVEPOINT / RELEASE / ROLLBACK TO.
 *        Compared per statement: prepare outcome and message, every row (in order under a total
 *        ORDER BY, else as a multiset), the step result, extended code and message,
 *        changes(), total_changes(), last_insert_rowid(); after every statement the table (by
 *        rowid) and each index's order (rowids in index order). Every SELECT also runs on a
 *        planner-off connection (IDB_SQL_PLAN_SCAN) and must return the same rows.
 *
 * @status Active (make difftest). test_sql_vm_oracle --seed S --rounds R --stmts N
 * @issues None
 * @todo Phase 15+: joins, subqueries, GROUP BY (the generator grows with the engine).
 */
#include "test_harness.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include "ingotdb.h"
#include "sql/codegen.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

static long BAD;
static int TRACE; /* --trace 1: print every statement */
static uint64_t RNG;

#define EXPECT(cond, ...)                                                                    \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            if (BAD++ < 12) {                                                                \
                fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);                              \
                fprintf(stderr, __VA_ARGS__);                                                \
                fputc('\n', stderr);                                                         \
            }                                                                                \
        }                                                                                    \
    } while (0)

static uint64_t rnd(void)
{
    uint64_t z = (RNG += 0x9e3779b97f4a7c15u);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}

static int below(int n)
{
    return n > 0 ? (int)(rnd() % (uint64_t)n) : 0;
}

/* ---- text buffers ---- */

typedef struct {
    char *z;
    size_t n, cap;
} tbuf;

static void tb_printf(tbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tb_printf(tbuf *b, const char *fmt, ...)
{
    va_list ap;
    int k;

    for (;;) {
        va_start(ap, fmt);
        k = vsnprintf(b->z ? b->z + b->n : NULL, b->z ? b->cap - b->n : 0, fmt, ap);
        va_end(ap);
        if (k < 0)
            return;
        if (b->z && b->n + (size_t)k < b->cap) {
            b->n += (size_t)k;
            return;
        }
        size_t cap = (b->cap + (size_t)k + 64) * 2;
        char *z = realloc(b->z, cap);
        if (!z)
            exit(2);
        b->z = z;
        b->cap = cap;
    }
}

/* fmt with its one "%s" replaced by arg (fmt is one of the generator's own templates). */
static void tb_fill(tbuf *b, const char *fmt, const char *arg)
{
    const char *at = strstr(fmt, "%s");

    if (!at) {
        tb_printf(b, "%s", fmt);
        return;
    }
    tb_printf(b, "%.*s%s%s", (int)(at - fmt), fmt, arg, at + 2);
}

static void tb_reset(tbuf *b)
{
    b->n = 0;
    if (b->z)
        b->z[0] = 0;
}

/* ---- values ---- */

#define NPARAM 8

static idb_sql_value PARAMS[NPARAM];

static void random_value(idb_sql_value *v)
{
    static const char *texts[] = {"", "a", "B", "10", " 5", "abc", "x%", "2.5", "-1", "zz", "A"};
    static const int64_t ints[] = {0, 1, 2, 3, 5, 7, 10, -1, -3, 100, INT64_MAX, INT64_MIN, 9007199254740993LL};
    static const double reals[] = {1.5, -0.0, 2.0, 0.1, 1e308, -2.5, 3.0, 100.0};
    int k = below(20);

    idb_sql_value_clear(v);
    if (k < 2) {
        return; /* NULL */
    } else if (k < 9) {
        idb_sql_value_set_int(v, ints[below(k < 6 ? 7 : (int)(sizeof ints / sizeof ints[0]))]);
    } else if (k < 12) {
        idb_sql_value_set_real(v, reals[below((int)(sizeof reals / sizeof reals[0]))]);
    } else if (k < 18) {
        const char *t = texts[below((int)(sizeof texts / sizeof texts[0]))];
        idb_sql_value_set_text(v, t, (int64_t)strlen(t));
    } else {
        idb_sql_value_set_blob(v, k == 18 ? "\x00" : "AB", k == 18 ? 1 : 2);
    }
}

static void canon(tbuf *b, int type, int64_t i, double r, const unsigned char *z, int n)
{
    uint64_t bits;

    switch (type) {
    case SQLITE_INTEGER:
        tb_printf(b, "i:%lld", (long long)i);
        break;
    case SQLITE_FLOAT:
        memcpy(&bits, &r, 8);
        tb_printf(b, "r:%016llx", (unsigned long long)bits);
        break;
    case SQLITE_TEXT:
    case SQLITE_BLOB:
        tb_printf(b, "%c:", type == SQLITE_TEXT ? 't' : 'b');
        for (int k = 0; k < n; k++)
            tb_printf(b, "%02x", z[k]);
        break;
    default:
        tb_printf(b, "n");
    }
}

static void canon_sq(tbuf *b, sqlite3_stmt *st, int c)
{
    int t = sqlite3_column_type(st, c);
    const unsigned char *z = t == SQLITE_BLOB ? sqlite3_column_blob(st, c) : sqlite3_column_text(st, c);

    canon(b, t, sqlite3_column_int64(st, c), sqlite3_column_double(st, c), z, sqlite3_column_bytes(st, c));
}

static void canon_idb(tbuf *b, idb_sql_value *v)
{
    canon(b, v->type, v->i, v->r, (const unsigned char *)v->z, v->n);
}

/* ---- the two sides ---- */

typedef struct {
    sqlite3 *sq;
    idb *db;
    idb_sql_conn *c, *off; /* planner on, planner off */
    char dir[700];
} sides;

static int open_idb(sides *s)
{
    idb_opts o = {0};
    char err[200];

    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    if (idb_open(s->dir, &o, &s->db, err, sizeof err) != 0)
        return -1;
    if (idb_sql_conn_open(s->db, &s->c) || idb_sql_conn_open(s->db, &s->off))
        return -1;
    idb_sql_conn_set_plan(s->off, IDB_SQL_PLAN_SCAN);
    return 0;
}

static void close_idb(sides *s)
{
    idb_sql_conn_close(s->off);
    idb_sql_conn_close(s->c);
    idb_close(s->db);
    s->off = s->c = NULL;
    s->db = NULL;
}

/* One execution's result: "P<rc>:<msg>" when it did not prepare, else the rows (one per
 * line, sorted unless ordered), then "R<rc>/<ext>:<msg>". */
typedef struct {
    tbuf rows, tail;
    int prepared, nrows;
} result;

static int cmp_lines(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void sort_rows(tbuf *b)
{
    char **v = NULL;
    size_t n = 0;
    tbuf o = {0};

    for (char *p = b->z, *e; p && *p; p = e + 1) {
        e = strchr(p, '\n');
        *e = 0;
        v = realloc(v, sizeof *v * (n + 1));
        v[n++] = p;
    }
    if (n > 1)
        qsort(v, n, sizeof *v, cmp_lines);
    for (size_t i = 0; i < n; i++)
        tb_printf(&o, "%s\n", v[i]);
    free(v);
    tb_reset(b);
    if (o.z)
        tb_printf(b, "%s", o.z);
    free(o.z);
}

static void run_sq(sqlite3 *db, const char *sql, int nparam, int ordered, result *r)
{
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);

    tb_reset(&r->rows);
    tb_reset(&r->tail);
    r->nrows = 0;
    r->prepared = rc == SQLITE_OK;
    if (rc != SQLITE_OK) {
        tb_printf(&r->tail, "P%d:%s", rc, sqlite3_errmsg(db));
        return;
    }
    for (int i = 0; i < nparam && i < sqlite3_bind_parameter_count(st); i++) {
        idb_sql_value *v = &PARAMS[i];
        if (v->type == IDB_SQL_INTEGER)
            sqlite3_bind_int64(st, i + 1, v->i);
        else if (v->type == IDB_SQL_FLOAT)
            sqlite3_bind_double(st, i + 1, v->r);
        else if (v->type == IDB_SQL_TEXT)
            sqlite3_bind_text(st, i + 1, v->n ? v->z : "", v->n, SQLITE_TRANSIENT);
        else if (v->type == IDB_SQL_BLOB)
            sqlite3_bind_blob(st, i + 1, v->n ? v->z : "", v->n, SQLITE_TRANSIENT);
    }
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        for (int c = 0; c < sqlite3_column_count(st); c++) {
            if (c)
                tb_printf(&r->rows, ",");
            canon_sq(&r->rows, st, c);
        }
        tb_printf(&r->rows, "\n");
        r->nrows++;
    }
    tb_printf(&r->tail, "R%d/%d:%s", rc, rc == SQLITE_DONE ? 0 : sqlite3_extended_errcode(db),
              rc == SQLITE_DONE ? "" : sqlite3_errmsg(db));
    sqlite3_finalize(st);
    if (!ordered)
        sort_rows(&r->rows);
}

static void run_idb(idb_sql_conn *c, const char *sql, int nparam, int ordered, result *r)
{
    idb_sql_prep *st = NULL;
    int rc = idb_sql_prepare(c, sql, -1, &st, NULL);

    tb_reset(&r->rows);
    tb_reset(&r->tail);
    r->nrows = 0;
    r->prepared = rc == IDB_VM_OK && st;
    if (!r->prepared) {
        tb_printf(&r->tail, "P%d:%s", rc, idb_sql_conn_errmsg(c));
        return;
    }
    for (int i = 0; i < nparam && i < idb_sql_bind_count(st); i++)
        idb_sql_bind(st, i + 1, &PARAMS[i]);
    while ((rc = idb_sql_prep_step(st)) == IDB_VM_ROW) {
        for (int k = 0; k < idb_sql_prep_column_count(st); k++) {
            if (k)
                tb_printf(&r->rows, ",");
            canon_idb(&r->rows, idb_sql_column_value(st, k));
        }
        tb_printf(&r->rows, "\n");
        r->nrows++;
    }
    tb_printf(&r->tail, "R%d/%d:%s", rc, rc == IDB_VM_DONE ? 0 : idb_sql_conn_errcode(c),
              rc == IDB_VM_DONE ? "" : idb_sql_conn_errmsg(c));
    idb_sql_prep_finalize(st);
    if (!ordered)
        sort_rows(&r->rows);
}

/* ---- the schema ---- */

typedef struct {
    int ncols, ipk, autoinc;
    int indexed;          /* any index: scan order is the plan's (spec v2 §22.7) */
    int uniq[8];          /* the column is in a UNIQUE / PRIMARY KEY index */
    char name[8][16];
    int unique_cols[8];
    int nidx;
} schema;

static void make_schema(schema *sc, tbuf *ddl)
{
    static const char *types[] = {"INTEGER", "TEXT", "REAL", "BLOB", "NUMERIC", "", "VARCHAR(10)", "INT", "FLOAT"};
    static const char *dflts[] = {"0", "'x'", "NULL", "-1", "1.5", "''", "(2+3)", "X'00'"};
    int pk_done = 0;

    memset(sc, 0, sizeof *sc);
    sc->ncols = 2 + below(5);
    sc->ipk = below(3) == 0 ? -1 : 0;
    tb_printf(ddl, "CREATE TABLE t(");
    for (int j = 0; j < sc->ncols; j++) {
        snprintf(sc->name[j], sizeof sc->name[j], "c%d", j);
        if (j == sc->ipk) {
            sc->autoinc = below(3) == 0;
            tb_printf(ddl, "c0 INTEGER PRIMARY KEY%s", sc->autoinc ? " AUTOINCREMENT" : "");
            continue;
        }
        tb_printf(ddl, ", %s %s", sc->name[j], types[below((int)(sizeof types / sizeof types[0]))]);
        if (below(4) == 0)
            tb_printf(ddl, " NOT NULL");
        if (below(3) == 0)
            tb_printf(ddl, " DEFAULT %s", dflts[below((int)(sizeof dflts / sizeof dflts[0]))]);
        if (below(6) == 0)
            tb_printf(ddl, " UNIQUE"), sc->indexed = 1, sc->uniq[j] = 1;
        else if (!pk_done && sc->ipk < 0 && below(5) == 0)
            tb_printf(ddl, " PRIMARY KEY"), pk_done = 1, sc->indexed = 1, sc->uniq[j] = 1;
    }
    if (below(4) == 0 && sc->ncols >= 3)
        tb_printf(ddl, ", UNIQUE(c1, c2)"), sc->indexed = 1, sc->uniq[1] = sc->uniq[2] = 1;
    tb_printf(ddl, ")");
    /* the generator writes "CREATE TABLE t(, c1 ...)" when there is no IPK: fix the comma */
    char *bad = strstr(ddl->z, "t(, ");
    if (bad)
        memmove(bad + 2, bad + 4, strlen(bad + 4) + 1), ddl->n -= 2;
}

/* ---- statement generation ---- */

static const char *col(const schema *sc)
{
    static const char *rowids[] = {"rowid", "oid", "_rowid_"};
    int k = below(sc->ncols + 1);

    return k == sc->ncols ? rowids[below(3)] : sc->name[k];
}

static void operand(tbuf *b, const schema *sc)
{
    static const char *lits[] = {"1", "0", "'a'", "NULL", "2.5", "'10'", "-1", "X'41'"};
    int k = below(10);

    if (k < 4)
        tb_printf(b, "?%d", 1 + below(NPARAM));
    else if (k < 6)
        tb_printf(b, "%s", lits[below(8)]);
    else
        tb_printf(b, "%s", col(sc));
}

static void expr(tbuf *b, const schema *sc, int depth)
{
    static const char *bin[] = {"+", "-", "*", "||", "%", "/"};
    static const char *fn[] = {"abs(%s)", "coalesce(%s, 7)", "typeof(%s)", "length(%s)", "lower(%s)",
                               "ifnull(%s, 'z')", "max(%s, 3)", "nullif(%s, 1)"};
    int k = depth > 1 ? 0 : below(6);
    tbuf a = {0};

    if (k <= 2) {
        operand(b, sc);
    } else if (k == 3) {
        expr(b, sc, depth + 1);
        tb_printf(b, " %s ", bin[below(6)]);
        expr(b, sc, depth + 1);
    } else if (k == 4) {
        expr(&a, sc, depth + 1);
        tb_fill(b, fn[below(8)], a.z);
    } else {
        tb_printf(b, "CASE WHEN ");
        expr(b, sc, depth + 1);
        tb_printf(b, " THEN ");
        expr(b, sc, depth + 1);
        tb_printf(b, " ELSE ");
        expr(b, sc, depth + 1);
        tb_printf(b, " END");
    }
    free(a.z);
}

static void cond(tbuf *b, const schema *sc, int depth)
{
    static const char *cmp[] = {"=", "<", "<=", ">", ">=", "<>", "IS", "IS NOT", "=="};
    int k = depth > 1 ? below(6) : below(10);

    if (k < 5) {
        tb_printf(b, "%s %s ", col(sc), cmp[below(9)]);
        operand(b, sc);
    } else if (k == 5) {
        tb_printf(b, "%s BETWEEN ", col(sc));
        operand(b, sc);
        tb_printf(b, " AND ");
        operand(b, sc);
    } else if (k == 6) {
        tb_printf(b, "%s IN (", col(sc));
        for (int i = 0, n = 1 + below(4); i < n; i++) {
            if (i)
                tb_printf(b, ", ");
            operand(b, sc);
        }
        tb_printf(b, ")");
    } else if (k == 7) {
        tb_printf(b, "(");
        cond(b, sc, depth + 1);
        tb_printf(b, below(2) ? ") AND (" : ") OR (");
        cond(b, sc, depth + 1);
        tb_printf(b, ")");
    } else if (k == 8) {
        tb_printf(b, "NOT (");
        cond(b, sc, depth + 1);
        tb_printf(b, ")");
    } else {
        tb_printf(b, "%s IS NULL AND %s LIKE ", col(sc), col(sc));
        operand(b, sc);
    }
}

/* One statement into b; *ordered = its rows come in a promised order. */
static void statement(tbuf *b, const schema *sc, int *ordered)
{
    int k = below(100);

    *ordered = 0;
    if (k < 30) { /* INSERT */
        int rows = below(4) ? 1 : 2 + below(3), ncol = sc->ncols, list = below(2);
        int pick[8], np = 0;
        tb_printf(b, "INSERT INTO t");
        if (list) {
            for (int j = 0; j < sc->ncols; j++) {
                if (below(3))
                    pick[np++] = j;
            }
            if (np == 0)
                pick[np++] = sc->ncols - 1;
            tb_printf(b, "(");
            for (int i = 0; i < np; i++)
                tb_printf(b, "%s%s", i ? ", " : "", below(25) == 0 ? "nosuch" : sc->name[pick[i]]);
            if (below(12) == 0)
                tb_printf(b, ", rowid"), np++;
            tb_printf(b, ")");
            ncol = np;
        }
        if (below(30) == 0)
            ncol += below(2) ? 1 : -1;
        tb_printf(b, " VALUES ");
        for (int r = 0; r < rows; r++) {
            tb_printf(b, "%s(", r ? ", " : "");
            for (int i = 0; i < ncol; i++) {
                tb_printf(b, "%s", i ? ", " : "");
                if (below(6) == 0)
                    tb_printf(b, "NULL");
                else if (below(5) == 0)
                    tb_printf(b, "?%d + 1", 1 + below(NPARAM));
                else
                    tb_printf(b, "?%d", 1 + below(NPARAM));
            }
            tb_printf(b, ")");
        }
    } else if (k < 45) { /* UPDATE */
        /* on a table with indexes rows are changed in the plan's order: a new rowid or UNIQUE
         * value can then conflict in one order and not the other, so those stay unchanged */
        tb_printf(b, "UPDATE t SET ");
        for (int i = 0, n = 1 + below(3); i < n; i++) {
            int j = below(sc->ncols), rowid = below(15) == 0;
            if (sc->indexed && (rowid || j == sc->ipk || sc->uniq[j])) {
                for (j = 0; j < sc->ncols && (j == sc->ipk || sc->uniq[j]); j++)
                    ;
                rowid = 0;
                if (j == sc->ncols) {
                    tb_printf(b, "%sc0 = c0", i ? ", " : "");
                    continue;
                }
            }
            tb_printf(b, "%s%s = ", i ? ", " : "", rowid ? "rowid" : sc->name[j]);
            expr(b, sc, 1);
        }
        if (below(5)) {
            tb_printf(b, " WHERE ");
            cond(b, sc, 0);
        }
    } else if (k < 53) { /* DELETE */
        tb_printf(b, "DELETE FROM t");
        if (below(6)) {
            tb_printf(b, " WHERE ");
            cond(b, sc, 0);
        }
    } else if (k < 68) { /* aggregates */
        /* group_concat's order and bare columns (first row, or min() / max()'s row) follow the
         * scan order, which is the plan's (spec v2 §22.7): only on a table without indexes */
        static const char *agg[] = {"count(*)", "count(%s)", "total(%s)", "avg(%s)", "count(DISTINCT %s)",
                                    "max(%s)", "min(%s)", "sum(%s)", "group_concat(%s)"};
        /* sum()'s integer overflow and which of equal values min() / max() keep (3 or 3.0)
         * depend on the order too */
        int nagg = sc->indexed ? 5 : 9;
        tb_printf(b, "SELECT ");
        for (int i = 0, n = 1 + below(3); i < n; i++) {
            char a[32];
            snprintf(a, sizeof a, "%s", col(sc));
            tb_printf(b, "%s", i ? ", " : "");
            tb_fill(b, agg[below(nagg)], a);
        }
        if (!sc->indexed && below(3) == 0)
            tb_printf(b, ", %s, count(*)", sc->name[below(sc->ncols)]);
        tb_printf(b, " FROM t");
        if (below(2)) {
            tb_printf(b, " WHERE ");
            cond(b, sc, 0);
        }
        *ordered = 1;
    } else if (k < 70) {
        tb_printf(b, "VALUES (?1, 2), (3, ?2)");
        if (below(2))
            tb_printf(b, " ORDER BY %d DESC", 1 + below(2)), *ordered = 1;
    } else if (k < 73) {
        static const char *sp[] = {"SAVEPOINT a", "SAVEPOINT b", "RELEASE a", "RELEASE b", "ROLLBACK TO a",
                                   "ROLLBACK TO b", "RELEASE nosuch"};
        tb_printf(b, "%s", sp[below(7)]);
    } else { /* SELECT */
        /* DISTINCT keeps the first of equal values (1 or 1.0): the scan order's, so only on a
         * table without indexes */
        int distinct = !sc->indexed && below(6) == 0, star = below(5) == 0, n = star ? sc->ncols : 1 + below(3);
        int order = below(2);
        tb_printf(b, "SELECT %s", distinct ? "DISTINCT " : "");
        if (star) {
            tb_printf(b, "*");
        } else {
            for (int i = 0; i < n; i++) {
                tb_printf(b, "%s", i ? ", " : "");
                expr(b, sc, 0);
                tb_printf(b, " AS e%d", i);
            }
        }
        tb_printf(b, " FROM t");
        if (below(4)) {
            tb_printf(b, " WHERE ");
            cond(b, sc, 0);
        }
        if (order) { /* a total order: every result column, then (not DISTINCT) the rowid */
            tb_printf(b, " ORDER BY ");
            for (int i = 0; i < n; i++) {
                int form = below(2);
                tb_printf(b, "%s", i ? ", " : "");
                if (form == 0)
                    tb_printf(b, "%d", i + 1);
                else
                    tb_printf(b, "%s%d", star ? "c" : "e", i);
                tb_printf(b, "%s", below(2) ? " DESC" : "");
            }
            if (!distinct)
                tb_printf(b, ", rowid%s", below(2) ? " DESC" : "");
            *ordered = 1;
            if (below(3) == 0) { /* LIMIT / OFFSET only under a total order */
                tb_printf(b, " LIMIT %d", below(5) - 1);
                if (below(2))
                    tb_printf(b, " OFFSET %d", below(4) - 1);
            }
        }
    }
}

/* SQLite's EXPLAIN QUERY PLAN of sql, one line (for messages). */
static const char *eqp(sqlite3 *db, const char *sql)
{
    static char out[600];
    char q[4200];
    sqlite3_stmt *st = NULL;
    size_t n = 0;

    out[0] = 0;
    snprintf(q, sizeof q, "EXPLAIN QUERY PLAN %s", sql);
    if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW && n < sizeof out - 2)
            n += (size_t)snprintf(out + n, sizeof out - n, "%s; ", (const char *)sqlite3_column_text(st, 3));
    }
    sqlite3_finalize(st);
    return out;
}

/* ---- state comparison ---- */

static void dump_sq(sqlite3 *db, const schema *sc, tbuf *out)
{
    result r = {0};

    tb_reset(out);
    run_sq(db, "SELECT rowid, * FROM t ORDER BY rowid", 0, 1, &r);
    tb_printf(out, "%s", r.rows.z ? r.rows.z : "");
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT name FROM sqlite_schema WHERE type = 'index' ORDER BY name", -1, &st, NULL);
    while (sqlite3_step(st) == SQLITE_ROW) {
        char q[200];
        const char *ix = (const char *)sqlite3_column_text(st, 0);
        snprintf(q, sizeof q, "SELECT rowid FROM t INDEXED BY \"%s\"", ix);
        result x = {0};
        run_sq(db, q, 0, 1, &x);
        tb_printf(out, "index %s\n%s", ix, x.rows.z ? x.rows.z : "");
        free(x.rows.z);
        free(x.tail.z);
    }
    sqlite3_finalize(st);
    (void)sc;
    free(r.rows.z);
    free(r.tail.z);
}

static void dump_idb(sides *s, tbuf *out)
{
    idb_txn *t = NULL;
    result r = {0};

    tb_reset(out);
    run_idb(s->c, "SELECT rowid, * FROM t ORDER BY rowid", 0, 1, &r);
    tb_printf(out, "%s", r.rows.z ? r.rows.z : "");
    idb_txn *shared = idb_sql_conn_txn(s->c); /* inside a SAVEPOINT: what the connection sees */
    if (shared || idb_begin(s->db, IDB_READ, &t) == 0) {
        if (shared)
            t = shared;
        idb_sql_arena a;
        idb_sql_tabinfo ti;
        idb_sql_arena_init(&a);
        if (idb_sql_tabinfo_load(t, &a, "t", &ti) == 0) {
            /* SQLite lists indexes by name */
            int order[64], n = ti.nidx < 64 ? ti.nidx : 64;
            for (int i = 0; i < n; i++)
                order[i] = i;
            for (int i = 1; i < n; i++)
                for (int j = i; j > 0 && strcmp(ti.idx[order[j - 1]].name, ti.idx[order[j]].name) > 0; j--) {
                    int x = order[j];
                    order[j] = order[j - 1];
                    order[j - 1] = x;
                }
            for (int i = 0; i < n; i++) {
                idb_range rg = {.table = "t", .index = ti.idx[order[i]].name};
                idb_iter *it = NULL;
                idb_val v;
                tb_printf(out, "index %s\n", ti.idx[order[i]].name);
                if (idb_scan(t, &rg, &it) == 0) {
                    while (idb_iter_next(it, &v, 1) == 1)
                        tb_printf(out, "i:%lld\n", (long long)v.i);
                }
                idb_iter_free(it);
            }
            idb_sql_tabinfo_free(&ti);
        }
        idb_sql_arena_free(&a);
        if (!shared)
            idb_rollback(t);
    }
    free(r.rows.z);
    free(r.tail.z);
}

/* ---- the run ---- */

typedef struct {
    long stmts, rows, errors, prep_errors, writes, offplan, orderdep;
} counts;

static void round_once(const char *base, int round, long nstmts, counts *n)
{
    sides s = {0};
    schema sc;
    tbuf ddl = {0}, sql = {0}, da = {0}, db = {0};
    result ra = {0}, rb = {0}, rc = {0};

    snprintf(s.dir, sizeof s.dir, "%s/r%d", base, round);
    EXPECT(sqlite3_open(":memory:", &s.sq) == SQLITE_OK, "sqlite open");
    EXPECT(open_idb(&s) == 0, "idb open %s", s.dir);
    make_schema(&sc, &ddl);
    if (TRACE)
        fprintf(stderr, "[%d] %s;\n", round, ddl.z);
    run_sq(s.sq, ddl.z, 0, 1, &ra);
    run_idb(s.c, ddl.z, 0, 1, &rb);
    EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0, "%s\n  sqlite %s\n  idb    %s", ddl.z, ra.tail.z, rb.tail.z);
    for (int i = 0, ni = below(3); i < ni; i++) {
        char q[160];
        int a = 1 + below(sc.ncols - 1), u = below(3) == 0, b2 = below(sc.ncols);
        if (u)
            sc.uniq[a] = 1;
        if (b2 == a || below(2)) /* one column, or two different ones (14a refuses a repeat) */
            snprintf(q, sizeof q, "CREATE %sINDEX i%d ON t(%s)", u ? "UNIQUE " : "", i, sc.name[a]);
        else
            snprintf(q, sizeof q, "CREATE %sINDEX i%d ON t(%s, %s)", u ? "UNIQUE " : "", i, sc.name[a], sc.name[b2]),
                sc.uniq[b2] |= u;
        if (TRACE)
            fprintf(stderr, "[%d] %s;\n", round, q);
        run_sq(s.sq, q, 0, 1, &ra);
        run_idb(s.c, q, 0, 1, &rb);
        sc.indexed = 1;
        EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0, "%s\n  sqlite %s\n  idb    %s", q, ra.tail.z, rb.tail.z);
    }
    for (long i = 0; i < nstmts && BAD < 12; i++) {
        int ordered;
        for (int p = 0; p < NPARAM; p++)
            random_value(&PARAMS[p]);
        tb_reset(&sql);
        statement(&sql, &sc, &ordered);
        /* a rowid of INT64_MAX makes SQLite try random rowids (IngotDB: SQLITE_FULL, spec v2
         * §22.6): writes never get it */
        for (int p = 0; p < NPARAM && strncmp(sql.z, "SELECT", 6) != 0; p++) {
            if (PARAMS[p].type == IDB_SQL_INTEGER && PARAMS[p].i == INT64_MAX)
                idb_sql_value_set_int(&PARAMS[p], 9007199254740993LL);
        }
        if (TRACE) {
            tbuf pv = {0};
            for (int p = 0; p < NPARAM; p++) {
                tb_printf(&pv, " ?%d=", p + 1);
                canon_idb(&pv, &PARAMS[p]);
            }
            fprintf(stderr, "[%d.%ld] %s;  --%s\n", round, i, sql.z, pv.z);
            free(pv.z);
        }
        run_sq(s.sq, sql.z, NPARAM, ordered, &ra);
        run_idb(s.c, sql.z, NPARAM, ordered, &rb);
        n->stmts++;
        n->rows += ra.nrows;
        n->prep_errors += !ra.prepared;
        n->errors += ra.prepared && strncmp(ra.tail.z, "R101", 4) != 0;
        /* rows before a run error, and which row fails first, follow the scan order (the
         * plan's) on a table with indexes: then both must fail, with any error */
        int both_failed = ra.prepared && rb.prepared && strncmp(ra.tail.z, "R101", 4) != 0 &&
                          strncmp(rb.tail.z, "R101", 4) != 0;
        int rows_cmp = !both_failed || (ordered && !sc.indexed); /* SQLite may stream an ORDER BY from an index */
        int tail_ok = strcmp(ra.tail.z, rb.tail.z) == 0 || (both_failed && sc.indexed);
        n->orderdep += both_failed && sc.indexed && strcmp(ra.tail.z, rb.tail.z) != 0;
        EXPECT(tail_ok && (!rows_cmp || strcmp(ra.rows.z ? ra.rows.z : "", rb.rows.z ? rb.rows.z : "") == 0),
               "round %d stmt %ld: %s\n  sqlite %s%s\n  idb    %s%s\n  sqlite plan: %s", round, i, sql.z,
               ra.rows.z ? ra.rows.z : "", ra.tail.z, rb.rows.z ? rb.rows.z : "", rb.tail.z, eqp(s.sq, sql.z));
        EXPECT(sqlite3_changes64(s.sq) == idb_sql_conn_changes(s.c) &&
                   sqlite3_total_changes64(s.sq) == idb_sql_conn_total_changes(s.c) &&
                   sqlite3_last_insert_rowid(s.sq) == idb_sql_conn_last_insert_rowid(s.c),
               "round %d stmt %ld: %s\n  changes %lld/%lld total %lld/%lld rowid %lld/%lld", round, i, sql.z,
               (long long)sqlite3_changes64(s.sq), (long long)idb_sql_conn_changes(s.c),
               (long long)sqlite3_total_changes64(s.sq), (long long)idb_sql_conn_total_changes(s.c),
               (long long)sqlite3_last_insert_rowid(s.sq), (long long)idb_sql_conn_last_insert_rowid(s.c));
        EXPECT(sqlite3_get_autocommit(s.sq) == idb_sql_conn_autocommit(s.c), "round %d stmt %ld: %s: autocommit %d/%d",
               round, i, sql.z, sqlite3_get_autocommit(s.sq), idb_sql_conn_autocommit(s.c));
        if (strncmp(sql.z, "SELECT", 6) == 0 && idb_sql_conn_autocommit(s.c)) {
            run_idb(s.off, sql.z, NPARAM, 0, &rc);
            sort_rows(&rb.rows);
            EXPECT(strcmp(rb.tail.z, rc.tail.z) == 0 && (strncmp(rb.tail.z, "R101", 4) != 0 ||
                                                         strcmp(rb.rows.z ? rb.rows.z : "", rc.rows.z ? rc.rows.z : "") == 0),
                   "planner off: %s\n  on  %s%s\n  off %s%s", sql.z, rb.rows.z ? rb.rows.z : "", rb.tail.z,
                   rc.rows.z ? rc.rows.z : "", rc.tail.z);
            n->offplan++;
        }
        if (strncmp(sql.z, "SELECT", 6) && strncmp(sql.z, "VALUES", 6)) {
            /* a rowid of INT64_MAX (an UPDATE can make one) sends SQLite to random rowids where
             * IngotDB says SQLITE_FULL (spec v2 §22.6): take that row out on both sides */
            static const char *drop = "DELETE FROM t WHERE rowid = 9223372036854775807";
            result x = {0};
            run_sq(s.sq, drop, 0, 1, &x);
            run_idb(s.c, drop, 0, 1, &x);
            free(x.rows.z);
            free(x.tail.z);
            n->writes++;
            dump_sq(s.sq, &sc, &da);
            dump_idb(&s, &db);
            EXPECT(strcmp(da.z ? da.z : "", db.z ? db.z : "") == 0, "round %d stmt %ld: state after %s\n  sqlite\n%s  idb\n%s",
                   round, i, sql.z, da.z ? da.z : "", db.z ? db.z : "");
        }
        if (below(60) == 0 && idb_sql_conn_autocommit(s.c)) { /* reopen: everything was committed */
            if (TRACE)
                fprintf(stderr, "[%d.%ld] (reopen)\n", round, i);
            idb_sql_env env = *idb_sql_conn_env(s.c); /* the connection state survives (SQLite's is never closed) */
            close_idb(&s);
            EXPECT(open_idb(&s) == 0, "reopen");
            if (s.c)
                *idb_sql_conn_env(s.c) = env;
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

IDB_TEST_MAIN("test_sql_vm_oracle")
{
    const char *dir = idb_test_dir("test_sql_vm_oracle");
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 60), nstmts = (long)idb_test_arg_u64("--stmts", 150);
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
    printf("vm oracle: seed %llu, %ld rounds, %ld statements (%ld writes, %ld prepare errors, %ld run errors, "
           "%ld of them a different first failing row), %ld rows, %ld planner-off reruns, %ld mismatches\n",
           (unsigned long long)seed, rounds, n.stmts, n.writes, n.prep_errors, n.errors, n.orderdep, n.rows, n.offplan,
           BAD);
    return 0;
}
