/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_run.c
 * @brief The fuzzer's two sides (fz.h): each statement on the SQLite oracle and on IngotDB,
 *        compared by the spec v2 §26.3 rules (prepare outcome and message, rows, step code,
 *        extended code and message, changes(), last_insert_rowid(), autocommit), every read
 *        again on a planner-off connection, every table compared after every write; and the
 *        logic oracles on IngotDB alone (TLP, NoREC).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * Equal values of two classes (1 and 1.0, 0 and -0.0) that a DISTINCT, GROUP BY, compound or
 * min / max keeps one of are SQLite's plan order (spec v2 §22.7): a difference made only of such
 * values is counted as a tie, not a mismatch.
 */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "diff_compare.h"
#include "fz.h"
#include "idb_internal.h"
#include "sqlite3.h"
#include "sql/codegen.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

struct fz_run {
    sqlite3 *sq;
    idb *db;
    idb_sql_conn *c, *off;
    char root[1024], dir[1200];
    fz_stats *st;
    int last_ok; /* SQLite ran the last statement without an error */
    int rowid_apart; /* a statement failed since last_insert_rowid() was last alike */
    char **hist;     /* the case's statements so far (write_plan_dependent replays them) */
    int nhist, caphist;
};

typedef struct {
    int prepared, prep_rc;
    int rc, ext;
    char msg[600];
    diff_rows rows;
    int64_t changes, rowid;
    int autocommit, readonly;
} side;

static long RUNS;

fz_run *fz_run_open(const char *work, fz_stats *st)
{
    fz_run *r = calloc(1, sizeof *r);
    idb_opts o = {0};
    char err[256];

    if (!r)
        exit(2);
    r->st = st;
    snprintf(r->root, sizeof r->root, "%s", work);
    if (fz_mkdirs(work) != 0) {
        fprintf(stderr, "idb_sqlfuzz: cannot make %s\n", work);
        exit(2);
    }
    snprintf(r->dir, sizeof r->dir, "%s/run-%ld-%ld", work, (long)getpid(), RUNS++);
    fz_rmtree(r->root, r->dir);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    if (idb_open(r->dir, &o, &r->db, err, sizeof err) != 0 || idb_sql_conn_open(r->db, &r->c) ||
        idb_sql_conn_open(r->db, &r->off) || sqlite3_open(":memory:", &r->sq) != SQLITE_OK) {
        fprintf(stderr, "idb_sqlfuzz: cannot open the sides under %s: %s\n", r->dir, err);
        exit(2);
    }
    idb_sql_conn_set_plan(r->off, IDB_SQL_PLAN_SCAN);
    return r;
}

void fz_run_close(fz_run *r)
{
    if (!r)
        return;
    idb_sql_conn_close(r->off);
    idb_sql_conn_close(r->c);
    idb_close(r->db);
    sqlite3_close(r->sq);
    fz_rmtree(r->root, r->dir);
    for (int i = 0; i < r->nhist; i++)
        free(r->hist[i]);
    free(r->hist);
    free(r);
}

static void rows_push(diff_rows *rs, int ncol, const diff_value *vals)
{
    if (rs->nrows == 0)
        rs->ncol = ncol;
    if (rs->nrows == rs->cap) {
        rs->cap = rs->cap ? rs->cap * 2 : 16;
        diff_value **v = realloc(rs->v, rs->cap * (size_t)(rs->ncol ? rs->ncol : 1) * sizeof *v);
        if (!v)
            exit(2);
        rs->v = v;
    }
    for (int c = 0; c < rs->ncol; c++)
        rs->v[rs->nrows * (size_t)rs->ncol + (size_t)c] = diff_value_dup(&vals[c < ncol ? c : 0]);
    rs->nrows++;
}

static void sq_value(sqlite3_stmt *st, int c, diff_value *v)
{
    memset(v, 0, sizeof *v);
    v->cls = sqlite3_column_type(st, c);
    if (v->cls == SQLITE_INTEGER) {
        v->i = sqlite3_column_int64(st, c);
    } else if (v->cls == SQLITE_FLOAT) {
        v->r = sqlite3_column_double(st, c);
    } else if (v->cls == SQLITE_TEXT || v->cls == SQLITE_BLOB) {
        v->p = v->cls == SQLITE_TEXT ? (const char *)sqlite3_column_text(st, c) : sqlite3_column_blob(st, c);
        v->n = (size_t)sqlite3_column_bytes(st, c);
        if (!v->p)
            v->p = "";
    }
}

static void en_value(idb_sql_value *x, diff_value *v)
{
    memset(v, 0, sizeof *v);
    v->cls = x->type;
    if (v->cls == DV_INT)
        v->i = x->i;
    else if (v->cls == DV_REAL)
        v->r = x->r;
    else if (v->cls == DV_TEXT || v->cls == DV_BLOB) {
        v->p = x->z ? x->z : "";
        v->n = (size_t)x->n;
    }
}

static void side_free(side *s)
{
    diff_rows_free(&s->rows);
}

/* names: SQLite's column names (for the ORDER BY key resolution), kept in names[]. */
static void run_sq(fz_run *r, const char *sql, side *s, char names[][64], int *ncol)
{
    sqlite3_stmt *st = NULL;
    diff_value vals[64];

    memset(s, 0, sizeof *s);
    s->prep_rc = sqlite3_prepare_v2(r->sq, sql, -1, &st, NULL);
    s->prepared = s->prep_rc == SQLITE_OK;
    *ncol = 0;
    if (!s->prepared) {
        s->ext = sqlite3_extended_errcode(r->sq);
        snprintf(s->msg, sizeof s->msg, "%s", sqlite3_errmsg(r->sq));
    } else if (!st) {
        s->rc = SQLITE_DONE;
    } else {
        int n = sqlite3_column_count(st);
        *ncol = n > 64 ? 64 : n;
        for (int c = 0; c < *ncol; c++)
            snprintf(names[c], 64, "%s", sqlite3_column_name(st, c) ? sqlite3_column_name(st, c) : "");
        s->readonly = sqlite3_stmt_readonly(st);
        while ((s->rc = sqlite3_step(st)) == SQLITE_ROW) {
            for (int c = 0; c < *ncol; c++)
                sq_value(st, c, &vals[c]);
            rows_push(&s->rows, *ncol, vals);
        }
        if (s->rc != SQLITE_DONE) {
            s->ext = sqlite3_extended_errcode(r->sq);
            snprintf(s->msg, sizeof s->msg, "%s", sqlite3_errmsg(r->sq));
        }
        sqlite3_finalize(st);
    }
    s->changes = sqlite3_changes64(r->sq);
    s->rowid = sqlite3_last_insert_rowid(r->sq);
    s->autocommit = sqlite3_get_autocommit(r->sq);
}

static void run_en(idb_sql_conn *c, const char *sql, side *s)
{
    idb_sql_prep *st = NULL;
    diff_value vals[64];

    memset(s, 0, sizeof *s);
    s->prep_rc = idb_sql_prepare(c, sql, -1, &st, NULL);
    s->prepared = s->prep_rc == IDB_VM_OK;
    if (!s->prepared) {
        s->ext = idb_sql_conn_errcode(c);
        snprintf(s->msg, sizeof s->msg, "%s", idb_sql_conn_errmsg(c));
    } else if (!st) {
        s->rc = SQLITE_DONE;
    } else {
        int n = idb_sql_prep_column_count(st);
        n = n > 64 ? 64 : n;
        s->readonly = idb_sql_readonly(st);
        while ((s->rc = idb_sql_prep_step(st)) == IDB_VM_ROW) {
            for (int k = 0; k < n; k++)
                en_value(idb_sql_column_value(st, k), &vals[k]);
            rows_push(&s->rows, n, vals);
        }
        if (s->rc != IDB_VM_DONE) {
            s->ext = idb_sql_conn_errcode(c);
            snprintf(s->msg, sizeof s->msg, "%s", idb_sql_conn_errmsg(c));
        }
        idb_sql_prep_finalize(st);
    }
    s->changes = idb_sql_conn_changes(c);
    s->rowid = idb_sql_conn_last_insert_rowid(c);
    s->autocommit = idb_sql_conn_autocommit(c);
}

/* Both values are numbers that compare equal (1 and 1.0; 0, 0.0 and -0.0). */
static int num_equal(const diff_value *a, const diff_value *b)
{
    double x, y;

    if ((a->cls != DV_INT && a->cls != DV_REAL) || (b->cls != DV_INT && b->cls != DV_REAL))
        return 0;
    x = a->cls == DV_INT ? (double)a->i : a->r;
    y = b->cls == DV_INT ? (double)b->i : b->r;
    return x == y;
}

static int has_word_at_start(const char *z, const char *w)
{
    while (*z == ' ' || *z == '\n' || *z == '\t')
        z++;
    return strncasecmp(z, w, strlen(w)) == 0;
}

static int TIE_NCOL; /* the width row_cmp_num compares (qsort_r is not portable) */
static int row_cmp_num(const void *pa, const void *pb);

/* Case-insensitive substring (strcasestr is not C11 or POSIX). */
static int has_word(const char *z, const char *w)
{
    size_t n = strlen(w);
    for (; *z; z++) {
        if (strncasecmp(z, w, n) == 0)
            return 1;
    }
    return 0;
}

/* A difference made only of equal numbers of two classes (or two zeros): SQLite keeps one of
 * them by plan order. Compared as multisets, numbers by value. */
static int ties_only(const char *sql, const diff_rows *a, const diff_rows *b)
{
    if (a->nrows != b->nrows || (a->nrows && a->ncol != b->ncol))
        return 0;
    if (!(has_word(sql, "DISTINCT") || has_word(sql, "GROUP BY") || has_word(sql, "UNION") ||
          has_word(sql, "INTERSECT") || has_word(sql, "EXCEPT") || has_word(sql, "min(") ||
          has_word(sql, "max(")))
        return 0;
    /* sort both by number value (class ignored for numbers), then compare value by value */
    size_t n = a->nrows, w = (size_t)a->ncol;
    const diff_value ***ra = malloc((n ? n : 1) * sizeof *ra), ***rb = malloc((n ? n : 1) * sizeof *rb);
    int same = 1;
    if (!ra || !rb)
        exit(2);
    for (size_t i = 0; i < n; i++) {
        ra[i] = (const diff_value **)&a->v[i * w];
        rb[i] = (const diff_value **)&b->v[i * w];
    }
    TIE_NCOL = a->ncol;
    qsort(ra, n, sizeof *ra, row_cmp_num);
    qsort(rb, n, sizeof *rb, row_cmp_num);
    for (size_t i = 0; i < n && same; i++) {
        for (size_t c = 0; c < w && same; c++) {
            const diff_value *x = ra[i][c], *y = rb[i][c];
            same = diff_value_eq(x, y, 0) || num_equal(x, y);
        }
    }
    free(ra);
    free(rb);
    return same;
}

static int val_cmp_num(const diff_value *x, const diff_value *y)
{
    if (num_equal(x, y))
        return 0;
    int cx = x->cls == DV_REAL ? DV_INT : x->cls, cy = y->cls == DV_REAL ? DV_INT : y->cls;
    if (cx != cy)
        return cx < cy ? -1 : 1;
    if (cx == DV_INT) {
        double a = x->cls == DV_INT ? (double)x->i : x->r, b = y->cls == DV_INT ? (double)y->i : y->r;
        return a < b ? -1 : a > b ? 1 : 0;
    }
    return diff_value_cmp(x, y);
}

static int row_cmp_num(const void *pa, const void *pb)
{
    const diff_value *const *a = *(const diff_value *const *const *)pa;
    const diff_value *const *b = *(const diff_value *const *const *)pb;
    int n = TIE_NCOL;

    for (int c = 0; c < n; c++) {
        int k = val_cmp_num(a[c], b[c]);
        if (k)
            return k;
    }
    return 0;
}

/* Compare the engine's side e with SQLite's q; conn_state 1: changes(), last_insert_rowid() and
 * autocommit too, 2: all but last_insert_rowid(). */
static int compare(const char *sql, const side *q, const side *e, char names[][64], int ncol, const char *who,
                   int conn_state, dbuf *why)
{
    const char *nm[64];

    if (!q->prepared || !e->prepared) {
        if (!e->prepared && strncmp(e->msg, "unsupported:", 12) == 0) { /* SQLite may reject it too */
            dbuf_printf(why, "%s", e->msg);
            return FZ_REFUSED;
        }
        if (q->prepared != e->prepared) {
            dbuf_printf(why, "%s: prepare %d vs %d: %s / %s", who, q->prep_rc, e->prep_rc, q->msg, e->msg);
            return FZ_DIFF;
        }
        if ((q->prep_rc & 0xff) != (e->prep_rc & 0xff) || strcmp(q->msg, e->msg) != 0) {
            dbuf_printf(why, "%s: prepare error %d \"%s\" vs %d \"%s\"", who, q->prep_rc, q->msg, e->prep_rc, e->msg);
            return FZ_DIFF;
        }
        return FZ_SAME;
    }
    /* both stopped at the same error: the rows before it are the plan's order (which row fails first) */
    int same_error = q->rc != SQLITE_DONE && q->rc == e->rc && q->ext == e->ext && strcmp(q->msg, e->msg) == 0;
    for (int c = 0; c < ncol; c++)
        nm[c] = names[c];
    diff_cmp_opts o = {.sql = sql, .colnames = nm, .complete = 1,
                       .max_ulps = diff_sql_mentions(sql, "bm25(") || diff_sql_mentions(sql, "rank") ? 4 : 0};
    dbuf rw = {0};
    int v = same_error ? DIFF_SAME : diff_rows_compare(&q->rows, &e->rows, &o, &rw);
    if (v == DIFF_MISMATCH) {
        int tie = ties_only(sql, &q->rows, &e->rows);
        /* sum() / avg() / total() of REALs (or past i64) round by the order the rows come in, which is
         * the plan's (a join's loop order is not an optimization SQLITE_TESTCTRL_OPTIMIZATIONS turns off) */
        int summed = 0;
        if (!tie && !o.max_ulps &&
            (diff_sql_mentions(sql, "sum(") || diff_sql_mentions(sql, "avg(") || diff_sql_mentions(sql, "total("))) {
            dbuf r4 = {0};
            o.max_ulps = 4;
            summed = diff_rows_compare(&q->rows, &e->rows, &o, &r4) != DIFF_MISMATCH;
            dbuf_free(&r4);
        }
        dbuf_printf(why, "%s: %s%s%s", who, tie ? "tie: " : "", rw.p ? rw.p : "rows differ",
                    summed ? " (within 4 ulps in a sum: the plan's row order)" : "");
        dbuf_free(&rw);
        return tie ? FZ_TIE : summed ? FZ_PLAN : FZ_DIFF;
    }
    dbuf_free(&rw);
    if (q->rc != e->rc || (q->rc != SQLITE_DONE && (q->ext != e->ext || strcmp(q->msg, e->msg) != 0))) {
        dbuf_printf(why, "%s: step %d/%d \"%s\" vs %d/%d \"%s\"", who, q->rc, q->ext, q->msg, e->rc, e->ext, e->msg);
        return FZ_DIFF;
    }
    /* changes() only after DML: SQLite's fts5 shadow writes set it at the next statement's start (a
     * known difference, docs/sql.md) */
    int dml = has_word_at_start(sql, "INSERT") || has_word_at_start(sql, "UPDATE") || has_word_at_start(sql, "DELETE") ||
              has_word_at_start(sql, "REPLACE");
    /* last_insert_rowid() after a statement that failed: whether SQLite inserted a row before the error
     * is its plan (a streamed INSERT ... SELECT, its multi-write rule for foreign keys): not compared,
     * there or after it, until a statement that succeeds leaves both alike (fz_run_stmt) */
    int rowid_cmp = q->rc == SQLITE_DONE && conn_state == 1;
    if (conn_state && ((dml && q->changes != e->changes) || (rowid_cmp && q->rowid != e->rowid) ||
                       q->autocommit != e->autocommit)) {
        dbuf_printf(why, "%s: changes %lld/%lld rowid %lld/%lld autocommit %d/%d", who, (long long)q->changes,
                    (long long)e->changes, (long long)q->rowid, (long long)e->rowid, q->autocommit, e->autocommit);
        return FZ_DIFF;
    }
    return FZ_SAME;
}

/* Every table's rows (by rowid) on both sides; 0 when equal, else why gets the first difference. */
static int dump_diff(fz_run *r, dbuf *why)
{
    sqlite3_stmt *st = NULL;
    int bad = 0;

    if (sqlite3_prepare_v2(r->sq, "SELECT name FROM sqlite_schema WHERE type = 'table' AND name NOT LIKE 'sqlite_%' "
                                  "AND sql NOT LIKE '%WITHOUT ROWID%' AND name NOT IN (SELECT v.name || s.x FROM "
                                  "sqlite_schema v, (SELECT '_data' AS x UNION ALL SELECT '_idx' UNION ALL SELECT "
                                  "'_content' UNION ALL SELECT '_docsize' UNION ALL SELECT '_config') s WHERE v.sql "
                                  "LIKE 'CREATE VIRTUAL TABLE%') ORDER BY name", -1, &st, NULL) != SQLITE_OK)
        return 0;
    while (!bad && sqlite3_step(st) == SQLITE_ROW) {
        dbuf q = {0};
        side a, b;
        char names[64][64];
        int ncol;
        const char *t = (const char *)sqlite3_column_text(st, 0);
        dbuf_puts(&q, "SELECT rowid, * FROM \"");
        for (const char *p = t; *p; p++) {
            if (*p == '"')
                dbuf_puts(&q, "\"");
            dbuf_put(&q, p, 1);
        }
        dbuf_puts(&q, "\" ORDER BY rowid");
        run_sq(r, q.p, &a, names, &ncol);
        run_en(r->c, q.p, &b);
        if (a.prepared && (!b.prepared || a.rows.nrows != b.rows.nrows || a.rc != b.rc)) {
            dbuf_printf(why, "table %s: %zu rows vs %zu (%s)", t, a.rows.nrows, b.rows.nrows, b.msg);
            bad = 1;
        }
        for (size_t i = 0; !bad && i < a.rows.nrows * (size_t)a.rows.ncol; i++) {
            if (a.rows.ncol != b.rows.ncol || !diff_value_eq(a.rows.v[i], b.rows.v[i], 0)) {
                dbuf_printf(why, "table %s differs at row %zu", t, i / (size_t)(a.rows.ncol ? a.rows.ncol : 1));
                bad = 1;
            }
        }
        side_free(&a);
        side_free(&b);
        dbuf_free(&q);
    }
    sqlite3_finalize(st);
    return bad;
}

/* SQLite's own answer depends on its plan: with every optimization off (no flattening, no constant
 * factoring, no column elimination) it gives the engine's answer e. Errors an expression raises
 * or not by plan, and values picked by plan order, land here (spec v2 §22.7). */
static int plan_dependent(fz_run *r, const char *sql, const side *e, dbuf *why)
{
    side q;
    char names[64][64];
    int ncol, v;
    dbuf w = {0};

    sqlite3_test_control(SQLITE_TESTCTRL_OPTIMIZATIONS, r->sq, 0xffffffff);
    run_sq(r, sql, &q, names, &ncol);
    sqlite3_test_control(SQLITE_TESTCTRL_OPTIMIZATIONS, r->sq, 0);
    v = compare(sql, &q, e, names, ncol, "unoptimized", 0, &w);
    side_free(&q);
    dbuf_free(&w);
    if (v == FZ_SAME)
        dbuf_puts(why, " (SQLite without optimizations agrees with the engine)");
    return v == FZ_SAME;
}

/* An error a value raises: malformed JSON, an integer overflow, an fts5 query that does not parse.
 * Whether SQLite evaluates that expression at all is its plan's (it folds x > NULL and NULL % x at
 * parse time, drives an IN from its subquery, skips an EXISTS's values). */
static int value_error(const side *s)
{
    static const char *const MSG[] = {"malformed JSON", "JSON cannot hold BLOB values", "integer overflow",
                                      "fts5: syntax error", "bad JSON path", "unterminated string", "unknown special query",
                                      "no such column: " /* at step: an fts5 query's column filter */};

    if (s->rc != SQLITE_ERROR)
        return 0;
    for (size_t i = 0; i < sizeof MSG / sizeof MSG[0]; i++) {
        if (strncmp(s->msg, MSG[i], strlen(MSG[i])) == 0)
            return 1;
    }
    return 0;
}

/* One side stopped at an error a value raises (above) and the other finished, or stopped at
 * another error: whether that expression is evaluated at all, and which row fails first, are the
 * plan's. Counted, not compared. */
static int value_error_by_order(const side *q, const side *e)
{
    if (!q->prepared || !e->prepared || (q->rc == e->rc && strcmp(q->msg, e->msg) == 0))
        return 0;
    if (q->rc == SQLITE_DONE)
        return value_error(e);
    if (e->rc == SQLITE_DONE)
        return value_error(q);
    return value_error(q) || value_error(e);
}

/* A table on SQLite's side has the rowid 9223372036854775807. */
static int rowid_at_max(fz_run *r)
{
    sqlite3_stmt *st = NULL, *t = NULL;
    int hit = 0;

    if (sqlite3_prepare_v2(r->sq, "SELECT name FROM sqlite_schema WHERE type = 'table' AND sql NOT LIKE 'CREATE VIRTUAL%' "
                                  "AND name NOT LIKE 'sqlite_%'", -1, &st, NULL) != SQLITE_OK)
        return 0;
    while (!hit && sqlite3_step(st) == SQLITE_ROW) {
        char *q = sqlite3_mprintf("SELECT 1 FROM \"%w\" WHERE rowid = 9223372036854775807", sqlite3_column_text(st, 0));
        if (q && sqlite3_prepare_v2(r->sq, q, -1, &t, NULL) == SQLITE_OK)
            hit = sqlite3_step(t) == SQLITE_ROW;
        sqlite3_finalize(t);
        t = NULL;
        sqlite3_free(q);
    }
    sqlite3_finalize(st);
    return hit;
}

/* A write that differs: the case so far again on a new SQLite with every optimization off, then
 * this statement; plan-dependent when its outcome and every table then agree with the engine (a
 * read's plan inside the write, such as the order an aggregate's rows come in). */
static int write_plan_dependent(fz_run *r, const char *sql, const side *e, dbuf *why)
{
    sqlite3 *main_sq = r->sq;
    char names[64][64];
    int ncol, v = FZ_DIFF;
    side q;
    dbuf w = {0};

    if (sqlite3_open(":memory:", &r->sq) != SQLITE_OK) {
        sqlite3_close(r->sq);
        r->sq = main_sq;
        return 0;
    }
    sqlite3_test_control(SQLITE_TESTCTRL_OPTIMIZATIONS, r->sq, 0xffffffff);
    for (int i = 0; i < r->nhist; i++) {
        run_sq(r, r->hist[i], &q, names, &ncol);
        side_free(&q);
    }
    run_sq(r, sql, &q, names, &ncol);
    v = compare(sql, &q, e, names, ncol, "unoptimized", r->rowid_apart ? 2 : 1, &w);
    if (v == FZ_SAME && dump_diff(r, &w))
        v = FZ_DIFF;
    side_free(&q);
    dbuf_free(&w);
    sqlite3_close(r->sq);
    r->sq = main_sq;
    if (v == FZ_SAME)
        dbuf_puts(why, " (SQLite without optimizations, from the case's start, agrees with the engine)");
    return v == FZ_SAME;
}

int fz_run_stmt(fz_run *r, const char *sql, dbuf *why)
{
    side q, e;
    char names[64][64];
    int ncol, v;

    why->n = 0;
    if (why->p)
        why->p[0] = 0;
    r->st->stmts++;
    if (getenv("IDB_SQLFUZZ_TRACE")) /* every statement before it runs (a crash names its statement) */
        fprintf(stderr, "stmt: %s\n", sql);
    run_sq(r, sql, &q, names, &ncol);
    r->last_ok = q.prepared && q.rc == SQLITE_DONE;
    run_en(r->c, sql, &e);
    v = compare(sql, &q, &e, names, ncol, "planner on", r->rowid_apart ? 2 : 1, why);
    if (q.prepared && e.prepared && (q.rc != SQLITE_DONE || e.rc != SQLITE_DONE))
        r->rowid_apart = 1;
    else if (q.prepared && e.prepared && q.rowid == e.rowid)
        r->rowid_apart = 0;
    if (v == FZ_DIFF && q.prepared && q.readonly && fz_is_query(sql) && plan_dependent(r, sql, &e, why))
        v = FZ_PLAN;
    if (q.prepared && q.rc != SQLITE_DONE)
        r->st->errors++;
    if (v == FZ_SAME && q.prepared && q.readonly)
        r->st->selects++;
    if (v == FZ_SAME && q.prepared && !q.readonly) {
        r->st->writes++;
        if (dump_diff(r, why))
            v = FZ_DIFF;
    }
    if (v == FZ_DIFF && q.prepared && !q.readonly && write_plan_dependent(r, sql, &e, why))
        v = FZ_PLAN;
    /* a read again with every table a full scan (outside a transaction: the other connection
     * sees only what is committed) */
    if (v == FZ_SAME && q.prepared && q.readonly && q.autocommit && fz_is_query(sql)) {
        side off;
        run_en(r->off, sql, &off);
        r->st->planoff++;
        v = compare(sql, &q, &off, names, ncol, "planner off", 0, why);
        if (v == FZ_DIFF && (plan_dependent(r, sql, &off, why) || value_error_by_order(&q, &off)))
            v = FZ_PLAN;
        side_free(&off);
    }
    if (v == FZ_DIFF && value_error_by_order(&q, &e)) {
        dbuf_puts(why, " (a value error one side's evaluation order reaches: spec v2 §26.8)");
        v = FZ_PLAN;
    }
    if (v == FZ_DIFF && e.rc == SQLITE_FULL && q.rc != SQLITE_FULL && rowid_at_max(r)) {
        dbuf_puts(why, " (a rowid is at i64 max: SQLite picks a random one, the engine is full)");
        v = FZ_PLAN;
    }
    if (v == FZ_REFUSED)
        r->st->refused++;
    else if (v == FZ_TIE)
        r->st->ties++;
    else if (v == FZ_PLAN)
        r->st->plandep++;
    else if (v == FZ_DIFF)
        r->st->diffs++;
    side_free(&q);
    side_free(&e);
    if (r->nhist == r->caphist) {
        r->caphist = r->caphist ? r->caphist * 2 : 64;
        r->hist = realloc(r->hist, sizeof *r->hist * (size_t)r->caphist);
        if (!r->hist)
            exit(2);
    }
    if (!(r->hist[r->nhist++] = strdup(sql)))
        exit(2);
    return v;
}

/* The engine's rows of sql as sorted encoded lines; -1 when it does not run to its end. */
static int en_multiset(fz_run *r, const char *sql, char ***lines, size_t *n)
{
    side s;
    dbuf row = {0};

    run_en(r->c, sql, &s);
    *lines = NULL;
    *n = 0;
    if (!s.prepared || s.rc != SQLITE_DONE) {
        side_free(&s);
        return -1;
    }
    *lines = malloc((s.rows.nrows + 1) * sizeof **lines);
    if (!*lines)
        exit(2);
    for (size_t i = 0; i < s.rows.nrows; i++) {
        row.n = 0;
        for (int c = 0; c < s.rows.ncol; c++)
            diff_value_put(&row, s.rows.v[i * (size_t)s.rows.ncol + (size_t)c]);
        (*lines)[i] = strdup(row.p ? row.p : "");
    }
    *n = s.rows.nrows;
    dbuf_free(&row);
    side_free(&s);
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void lines_free(char **v, size_t n)
{
    for (size_t i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/* The queries of a logic oracle ran on IngotDB and broke its rule: find the one that differs from
 * SQLite; it becomes the case's failing statement. */
static int to_repro(fz_run *r, const char *const *qs, int nq, dbuf *repro, dbuf *why)
{
    for (int i = 0; i < nq; i++) {
        if (fz_run_stmt(r, qs[i], why) == FZ_DIFF) {
            repro->n = 0;
            dbuf_puts(repro, qs[i]);
            return FZ_DIFF;
        }
    }
    r->st->tlp_oracle++; /* SQLite breaks the rule the same way: the generator's query, not the engine */
    return FZ_SAME;
}

static void where_and(dbuf *b, const fz_parts *p, const char *extra)
{
    if (p->where.n && extra)
        dbuf_printf(b, " WHERE (%s) AND (%s)", p->where.p, extra);
    else if (p->where.n)
        dbuf_printf(b, " WHERE %s", p->where.p);
    else if (extra)
        dbuf_printf(b, " WHERE %s", extra);
}

int fz_run_tlp(fz_run *r, const fz_parts *p, const char *pred, dbuf *repro, dbuf *why)
{
    dbuf q[4] = {{0}}, parts[3] = {{0}};
    char **all = NULL, **pieces[3] = {NULL, NULL, NULL};
    size_t nall = 0, np[3] = {0, 0, 0};
    int v = FZ_SAME, ok = 1;

    dbuf_printf(&parts[0], "%s", pred);
    dbuf_printf(&parts[1], "NOT (%s)", pred);
    dbuf_printf(&parts[2], "(%s) IS NULL", pred);
    dbuf_printf(&q[0], "SELECT %s FROM %s", p->list.p, p->from.p);
    where_and(&q[0], p, NULL);
    for (int i = 0; i < 3; i++) {
        dbuf_printf(&q[i + 1], "SELECT %s FROM %s", p->list.p, p->from.p);
        where_and(&q[i + 1], p, parts[i].p);
    }
    r->st->tlp++;
    if (en_multiset(r, q[0].p, &all, &nall) != 0)
        ok = 0;
    for (int i = 0; ok && i < 3; i++)
        ok = en_multiset(r, q[i + 1].p, &pieces[i], &np[i]) == 0;
    if (ok) {
        size_t n = np[0] + np[1] + np[2], k = 0;
        char **u = malloc((n + 1) * sizeof *u);
        if (!u)
            exit(2);
        for (int i = 0; i < 3; i++)
            for (size_t j = 0; j < np[i]; j++)
                u[k++] = pieces[i][j];
        qsort(all, nall, sizeof *all, cmp_str);
        qsort(u, n, sizeof *u, cmp_str);
        int same = n == nall;
        for (size_t j = 0; same && j < n; j++)
            same = strcmp(all[j], u[j]) == 0;
        free(u);
        if (!same) {
            const char *qs[4] = {q[0].p, q[1].p, q[2].p, q[3].p};
            v = to_repro(r, qs, 4, repro, why);
            if (v == FZ_DIFF)
                dbuf_printf(why, " (TLP: %zu rows vs %zu + %zu + %zu)", nall, np[0], np[1], np[2]);
        }
    }
    lines_free(all, nall);
    for (int i = 0; i < 3; i++)
        lines_free(pieces[i], np[i]);
    for (int i = 0; i < 4; i++)
        dbuf_free(&q[i]);
    for (int i = 0; i < 3; i++)
        dbuf_free(&parts[i]);
    return v;
}

int fz_run_norec(fz_run *r, const fz_parts *p, const char *pred, dbuf *repro, dbuf *why)
{
    dbuf opt = {0}, unopt = {0};
    side a, b;
    int v = FZ_SAME;

    dbuf_printf(&opt, "SELECT 1 FROM %s", p->from.p);
    where_and(&opt, p, pred);
    dbuf_printf(&unopt, "SELECT (%s) IS TRUE FROM %s", pred, p->from.p);
    where_and(&unopt, p, NULL);
    r->st->norec++;
    run_en(r->c, opt.p, &a);
    run_en(r->c, unopt.p, &b);
    if (a.prepared && b.prepared && a.rc == SQLITE_DONE && b.rc == SQLITE_DONE) {
        size_t ones = 0;
        for (size_t i = 0; i < b.rows.nrows; i++) {
            const diff_value *x = b.rows.v[i * (size_t)b.rows.ncol];
            ones += x->cls == DV_INT && x->i == 1;
        }
        if (ones != a.rows.nrows) {
            const char *qs[2] = {opt.p, unopt.p};
            v = to_repro(r, qs, 2, repro, why);
            if (v == FZ_DIFF)
                dbuf_printf(why, " (NoREC: %zu rows vs %zu true)", a.rows.nrows, ones);
        }
    }
    side_free(&a);
    side_free(&b);
    dbuf_free(&opt);
    dbuf_free(&unopt);
    return v;
}

int fz_run_last_ok(const fz_run *r)
{
    return r->last_ok;
}

int fz_run_case(const char *work, const fz_case *c, fz_stats *st, dbuf *why)
{
    fz_run *r = fz_run_open(work, st);
    int at = -1;

    for (int i = 0; i < c->n; i++) {
        int v = fz_run_stmt(r, c->sql[i], why);
        if (v == FZ_DIFF) {
            at = i;
            break;
        }
        if ((v == FZ_REFUSED || v == FZ_PLAN) && !fz_is_query(c->sql[i])) {
            at = v == FZ_PLAN ? -1 : -2; /* the two sides part here (refused, or a known difference) */
            break;
        }
    }
    fz_run_close(r);
    return at;
}

int fz_run_prepare(fz_run *r, const char *sql, dbuf *why)
{
    sqlite3_stmt *st = NULL;
    idb_sql_prep *en = NULL;
    int qr = sqlite3_prepare_v2(r->sq, sql, -1, &st, NULL), er;
    char qm[600];

    snprintf(qm, sizeof qm, "%s", qr == SQLITE_OK ? "" : sqlite3_errmsg(r->sq));
    sqlite3_finalize(st);
    er = idb_sql_prepare(r->c, sql, -1, &en, NULL);
    const char *em = er == IDB_VM_OK ? "" : idb_sql_conn_errmsg(r->c);
    why->n = 0;
    if (why->p)
        why->p[0] = 0;
    if (er != IDB_VM_OK && strncmp(em, "unsupported:", 12) == 0) {
        dbuf_printf(why, "%s", em);
        idb_sql_prep_finalize(en);
        return FZ_REFUSED;
    }
    int v = (qr == SQLITE_OK) == (er == IDB_VM_OK) && ((qr & 0xff) == (er & 0xff)) && strcmp(qm, em) == 0
                ? FZ_SAME
                : FZ_DIFF;
    if (v == FZ_DIFF)
        dbuf_printf(why, "prepare %d \"%s\" vs %d \"%s\"", qr, qm, er, em);
    idb_sql_prep_finalize(en);
    return v;
}
