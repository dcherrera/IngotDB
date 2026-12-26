/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_fts_index_oracle.c
 * @brief The text index core (src/fts: options, postings, MATCH, bm25) against SQLite 3.54.0's
 *        FTS5 on random rows and random queries (make fts-query-oracle).
 *
 * @status Active
 * @issues None
 * @todo The same comparison through SQL statements once fts5 tables reach the VM.
 *
 * Each round builds the same rows on both sides: an FTS5 table with content='' (so 'delete'
 * takes the given values, as for the stores' external-content tables) and an IngotDB store with
 * the index tables, then applies random inserts (new and repeated rowids), 'delete's with the
 * values indexed, stale values, or values that drive a total below zero (both must fail and
 * change nothing). After the writes it compares every posting (fts5vocab instance), the totals
 * (the averages record), every row size (%_docsize). Then random queries, valid and malformed:
 * the error message, or the rows in rowid order (ascending and ORDER BY rowid DESC, with and
 * without rowid bounds, a column on the MATCH's left, two MATCH terms) and bm25 with random
 * column weights per row: equal within 4 ulps (bit-equal ones counted), and the same bm25 error
 * at the same row.
 *
 *   build/<cfg>/oracle/test_fts_index_oracle [--seed N] [--rounds N] [--queries N]
 */
#include "test_harness.h"

#include <math.h>
#include <stdint.h>

#include "sqlite3.h"

#include "fts/fts.h"
#include "idb_internal.h"
#include "sql/vdbe.h"

typedef struct {
    uint64_t s;
} rng;

static uint64_t rnext(rng *r)
{
    r->s ^= r->s << 13;
    r->s ^= r->s >> 7;
    r->s ^= r->s << 17;
    return r->s;
}

static int rint_(rng *r, int n)
{
    return (int)(rnext(r) % (uint64_t)n);
}

static const char *const vocab[] = {
    "alpha", "Alpha", "ALPHA", "beta", "gamma", "delta", "café", "cafe", "CAFÉ", "résumé", "resume", "naïve",
    "über", "uber", "x", "k80", "gpu", "ternary", "model", "the", "a", "of", "and", "or", "not", "near",
    "中文", "123", "4x", "ǖber", "Ελλάδα", "ελλαδα", "alphabet", "alp", "be", "gam",
};
#define NVOCAB ((int)(sizeof vocab / sizeof vocab[0]))
static const char *const seps[] = {" ", " ", " ", ", ", ". ", "-", "'", " (", ") ", "\t"};
#define NSEPS ((int)(sizeof seps / sizeof seps[0]))

#define MAXROW 120
#define MAXCOL 3

typedef struct {
    sqlite3 *db;
    idb *store;
    idb_fts_config cfg;
    int ncol, rd;
    uint64_t seed;
    char *live[MAXROW + 1][MAXCOL]; /* what each rowid was last inserted with (NULL = none) */
    long queries, rows, exact, ulp, errors_eq, mismatches, writes, write_errors;
} round_t;

static void gen_text(rng *r, char *out, size_t cap)
{
    size_t n = 0;
    int words = rint_(r, 4) == 0 ? rint_(r, 28) : rint_(r, 9);

    out[0] = 0;
    for (int i = 0; i < words && n + 40 < cap; i++)
        n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? seps[rint_(r, NSEPS)] : "", vocab[rint_(r, NVOCAB)]);
}

static char *sdup(const char *z)
{
    size_t n = strlen(z) + 1;
    char *d = malloc(n);

    if (d)
        memcpy(d, z, n);
    return d;
}

static int64_t ulps(double a, double b)
{
    int64_t x, y;

    if (a == b || (isnan(a) && isnan(b)))
        return 0;
    memcpy(&x, &a, 8);
    memcpy(&y, &b, 8);
    if ((x < 0) != (y < 0))
        return INT64_MAX;
    return x > y ? x - y : y - x;
}

/* ---- the two sides' writes ---- */

static int sq_write(round_t *t, int del, int64_t rowid, char **vals)
{
    char sql[256];
    sqlite3_stmt *st;
    int rc, k = 1;

    snprintf(sql, sizeof sql, "INSERT INTO f(%srowid%s%s%s) VALUES(%s?%s%s%s)", del ? "f, " : "",
             t->ncol > 0 ? ", c0" : "", t->ncol > 1 ? ", c1" : "", t->ncol > 2 ? ", c2" : "", del ? "'delete', " : "",
             t->ncol > 0 ? ", ?" : "", t->ncol > 1 ? ", ?" : "", t->ncol > 2 ? ", ?" : "");
    if (sqlite3_prepare_v2(t->db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int64(st, k++, rowid);
    for (int c = 0; c < t->ncol; c++)
        sqlite3_bind_text(st, k++, vals[c], -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : rc;
}

static int idb_write(round_t *t, idb_txn *tx, int del, int64_t rowid, char **vals)
{
    idb_fts *f;
    idb_fts_text tx_[MAXCOL];
    int sp, rc;

    for (int c = 0; c < t->ncol; c++)
        tx_[c] = (idb_fts_text){vals[c], (int)strlen(vals[c])};
    if (idb_savepoint(tx, &sp))
        return -1;
    rc = idb_fts_open(tx, &t->cfg, &f);
    if (rc == 0) {
        rc = del ? idb_fts_delete(f, rowid, tx_) : idb_fts_insert(f, rowid, tx_);
        idb_fts_close(f);
    }
    if (rc) {
        idb_savepoint_rollback(tx, sp);
        idb_savepoint_release(tx, sp);
        return rc;
    }
    return idb_savepoint_release(tx, sp);
}

/* ---- index comparison ---- */

typedef struct {
    char term[256];
    int nterm;
    int64_t rowid;
    int col, off;
} inst;

typedef struct {
    inst *a;
    int n, cap;
} insts;

static int add_inst(insts *v, const char *term, int nterm, int64_t rowid, int col, int off)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 1024;
        v->a = realloc(v->a, sizeof *v->a * (size_t)v->cap);
        if (!v->a)
            return -1;
    }
    inst *x = &v->a[v->n++];
    x->nterm = nterm < 255 ? nterm : 255;
    memcpy(x->term, term, (size_t)x->nterm);
    x->rowid = rowid;
    x->col = col;
    x->off = off;
    return 0;
}

static int cmp_inst(const void *pa, const void *pb)
{
    const inst *a = pa, *b = pb;
    int n = a->nterm < b->nterm ? a->nterm : b->nterm, c = memcmp(a->term, b->term, (size_t)n);

    if (c)
        return c;
    if (a->nterm != b->nterm)
        return a->nterm < b->nterm ? -1 : 1;
    if (a->rowid != b->rowid)
        return a->rowid < b->rowid ? -1 : 1;
    if (a->col != b->col)
        return a->col - b->col;
    return a->off - b->off;
}

static int post_cb(void *ctx, const char *term, int nterm, int64_t rowid, const int64_t *pos, int npos)
{
    for (int i = 0; i < npos; i++) {
        if (add_inst(ctx, term, nterm, rowid, IDB_FTS_POS_COL(pos[i]), IDB_FTS_POS_OFF(pos[i])))
            return IDB_ENOMEM;
    }
    return 0;
}

/* SQLite's 1..9-byte varint (FTS5 records). */
static int sq_varint(const unsigned char *p, int n, int *i, int64_t *v)
{
    uint64_t x = 0;

    for (int k = 0; k < 9; k++) {
        if (*i >= n)
            return -1;
        unsigned char c = p[(*i)++];
        if (k == 8) {
            x = (x << 8) | c;
            break;
        }
        x = (x << 7) | (c & 0x7f);
        if (!(c & 0x80))
            break;
    }
    *v = (int64_t)x;
    return 0;
}

static void compare_index(round_t *t, idb_txn *tx)
{
    insts a = {0}, b = {0};
    sqlite3_stmt *st;
    idb_fts *f;
    int64_t nrow = 0, tot[MAXCOL] = {0};

    CHECK(sqlite3_prepare_v2(t->db, "SELECT term, doc, col, offset FROM v", -1, &st, NULL) == SQLITE_OK);
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *cn = (const char *)sqlite3_column_text(st, 2);
        add_inst(&a, (const char *)sqlite3_column_blob(st, 0), sqlite3_column_bytes(st, 0), sqlite3_column_int64(st, 1),
                 cn ? cn[1] - '0' : -1, sqlite3_column_int(st, 3));
    }
    sqlite3_finalize(st);
    CHECK(idb_fts_open(tx, &t->cfg, &f) == 0);
    CHECK(idb_fts_postings(f, post_cb, &b) == 0);
    qsort(a.a, (size_t)a.n, sizeof *a.a, cmp_inst);
    qsort(b.a, (size_t)b.n, sizeof *b.a, cmp_inst);
    int same = a.n == b.n;
    for (int i = 0; same && i < a.n; i++)
        same = cmp_inst(&a.a[i], &b.a[i]) == 0;
    CHECK(same);
    if (!same) {
        t->mismatches++;
        fprintf(stderr, "postings differ: sqlite %d, ingotdb %d\n", a.n, b.n);
    }
    /* totals: the averages record (%_data id 1) */
    CHECK(sqlite3_prepare_v2(t->db, "SELECT block FROM f_data WHERE id = 1", -1, &st, NULL) == SQLITE_OK);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *p = sqlite3_column_blob(st, 0);
        int n = sqlite3_column_bytes(st, 0), i = 0;
        int64_t v;
        CHECK(idb_fts_totals(f, &nrow, tot) == 0);
        CHECK(sq_varint(p, n, &i, &v) == 0 && v == nrow);
        for (int c = 0; c < t->ncol; c++)
            CHECK(sq_varint(p, n, &i, &v) == 0 && v == tot[c]);
    }
    sqlite3_finalize(st);
    /* every %_docsize row, and no other */
    long nsq = 0;
    CHECK(sqlite3_prepare_v2(t->db, "SELECT id, sz FROM f_docsize", -1, &st, NULL) == SQLITE_OK);
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *p = sqlite3_column_blob(st, 1);
        int n = sqlite3_column_bytes(st, 1), i = 0, sz[MAXCOL];
        CHECK(idb_fts_docsize(f, sqlite3_column_int64(st, 0), sz) == 0);
        for (int c = 0; c < t->ncol; c++) {
            int64_t v;
            CHECK(sq_varint(p, n, &i, &v) == 0 && v == sz[c]);
        }
        nsq++;
    }
    sqlite3_finalize(st);
    char doc[300];
    uint64_t nmine = 0;
    idb_range r = {0};
    idb_fts_table_name(t->cfg.name, "%doc", doc, sizeof doc);
    r.table = doc;
    CHECK(idb_count(tx, &r, &nmine) == 0 && (long)nmine == nsq);
    idb_fts_close(f);
    free(a.a);
    free(b.a);
}

/* ---- queries ---- */

static void gen_phrase(rng *r, int ncol, char *out, size_t cap)
{
    size_t n = strlen(out);
    int k = rint_(r, 10);

    (void)ncol;
    if (k < 5) {
        const char *w = vocab[rint_(r, NVOCAB)];
        if (rint_(r, 6) == 0)
            snprintf(out + n, cap - n, "%.*s*", 1 + rint_(r, 3), w);
        else if (rint_(r, 3) == 0 && w[0] && (w[0] & 0x80) == 0)
            snprintf(out + n, cap - n, "\"%s\"", w);
        else
            snprintf(out + n, cap - n, "%s", w);
    } else if (k < 8) {
        int m = 1 + rint_(r, 3);
        n += (size_t)snprintf(out + n, cap - n, "\"");
        for (int i = 0; i < m && n + 30 < cap; i++)
            n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? " " : "", vocab[rint_(r, NVOCAB)]);
        snprintf(out + n, cap - n, "\"%s", rint_(r, 5) == 0 ? "*" : "");
    } else {
        snprintf(out + n, cap - n, "%s + %s", vocab[rint_(r, NVOCAB)], vocab[rint_(r, NVOCAB)]);
    }
}

static void gen_colset(rng *r, int ncol, char *out, size_t cap)
{
    size_t n = strlen(out);
    int k = rint_(r, 5);

    if (k == 0)
        snprintf(out + n, cap - n, "c%d : ", rint_(r, ncol + 1)); /* c<ncol>: no such column */
    else if (k == 1)
        snprintf(out + n, cap - n, "-c%d:", rint_(r, ncol));
    else if (k == 2)
        snprintf(out + n, cap - n, "{c0 c%d}:", rint_(r, ncol));
    else if (k == 3)
        snprintf(out + n, cap - n, "-{c%d}: ", rint_(r, ncol));
    else
        snprintf(out + n, cap - n, "{c%d}:", rint_(r, ncol));
}

static void gen_expr(rng *r, int ncol, int depth, char *out, size_t cap)
{
    size_t n = strlen(out);
    int k = depth > 3 ? 0 : rint_(r, 12);

    if (n + 200 > cap)
        k = 0;
    switch (k) {
    case 0: case 1: case 2:
        gen_phrase(r, ncol, out, cap);
        return;
    case 3:
        snprintf(out + n, cap - n, "^");
        gen_phrase(r, ncol, out, cap);
        return;
    case 4: {
        int m = 1 + rint_(r, 3);
        strcat(out, "NEAR(");
        for (int i = 0; i < m; i++) {
            if (i)
                strcat(out, " ");
            gen_phrase(r, ncol, out, cap);
        }
        n = strlen(out);
        if (rint_(r, 2))
            snprintf(out + n, cap - n, ", %d)", rint_(r, 4) ? rint_(r, 6) : 8 + rint_(r, 6));
        else
            snprintf(out + n, cap - n, ")");
        return;
    }
    case 5:
        gen_colset(r, ncol, out, cap);
        gen_phrase(r, ncol, out, cap);
        return;
    case 6:
        gen_colset(r, ncol, out, cap);
        strcat(out, "(");
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, ")");
        return;
    case 7:
        strcat(out, "(");
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, ")");
        return;
    case 8:
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, " ");
        gen_expr(r, ncol, depth + 1, out, cap);
        return;
    default: {
        static const char *const ops[] = {" AND ", " OR ", " NOT "};
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, ops[rint_(r, 3)]);
        gen_expr(r, ncol, depth + 1, out, cap);
        return;
    }
    }
}

static void gen_query(rng *r, int ncol, char *out, size_t cap)
{
    static const char junk[] = "\"(){}:,+*-^ abNEAROR\x01.";

    out[0] = 0;
    switch (rint_(r, 20)) {
    case 0: /* garbage */
        for (int i = 0, m = rint_(r, 12); i < m; i++)
            out[i] = junk[rint_(r, (int)sizeof junk - 1)], out[i + 1] = 0;
        return;
    case 1:
        snprintf(out, cap, "%s", rint_(r, 2) ? "" : "\"\"");
        return;
    case 3: /* nested column filters intersect */
    case 4:
        gen_colset(r, ncol, out, cap);
        strcat(out, "(");
        gen_colset(r, ncol, out, cap);
        gen_phrase(r, ncol, out, cap);
        strcat(out, rint_(r, 2) ? " OR " : " ");
        gen_colset(r, ncol, out, cap);
        gen_phrase(r, ncol, out, cap);
        strcat(out, ")");
        return;
    case 2: /* one random byte damaged */
        gen_expr(r, ncol, 0, out, cap);
        if (out[0])
            out[rint_(r, (int)strlen(out))] = junk[rint_(r, (int)sizeof junk - 1)];
        return;
    default:
        gen_expr(r, ncol, 0, out, cap);
        return;
    }
}

typedef struct {
    int64_t rowid;
    double score;
    int bm_err;
} hit;

static void one_query(round_t *t, rng *r, idb_txn *tx)
{
    char q1[1200], q2[1200], sql[400];
    int two = rint_(r, 8) == 0, icol = rint_(r, 6) == 0 ? rint_(r, t->ncol) : t->ncol;
    int desc = rint_(r, 3) == 0, bounds = rint_(r, 4) == 0;
    int64_t lo = rint_(r, MAXROW), hi = lo + rint_(r, MAXROW);
    double w[MAXCOL];
    hit a[MAXROW + 2], b[MAXROW + 2];
    int na = 0, nb = 0, a_err = 0, b_err = 0, a_bm = -1, b_bm = -1;
    char a_msg[300] = "", b_msg[300] = "";
    sqlite3_stmt *st;

    static const double wv[] = {1.0, 0.5, 2.0, 10.0, -1.0, 0.0, 3.25};
    for (int c = 0; c < MAXCOL; c++)
        w[c] = wv[rint_(r, 7)];
    gen_query(r, t->ncol, q1, sizeof q1);
    if (two)
        gen_query(r, t->ncol, q2, sizeof q2);
    snprintf(sql, sizeof sql, "SELECT rowid, bm25(f, ?3, ?4, ?5) FROM f WHERE %s MATCH ?1%s%s ORDER BY rowid%s",
             icol < t->ncol ? (const char *[]){"c0", "c1", "c2"}[icol] : "f", two ? " AND f MATCH ?2" : "",
             bounds ? " AND rowid >= ?6 AND rowid <= ?7" : "", desc ? " DESC" : "");
    CHECK(sqlite3_prepare_v2(t->db, sql, -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, q1, -1, SQLITE_STATIC);
    if (two)
        sqlite3_bind_text(st, 2, q2, -1, SQLITE_STATIC);
    for (int c = 0; c < MAXCOL; c++)
        sqlite3_bind_double(st, 3 + c, w[c]);
    sqlite3_bind_int64(st, 6, lo);
    sqlite3_bind_int64(st, 7, hi);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && na < MAXROW + 1) {
        a[na].rowid = sqlite3_column_int64(st, 0);
        /* sqlite3_result_double makes a NaN NULL */
        a[na].score = sqlite3_column_type(st, 1) == SQLITE_NULL ? NAN : sqlite3_column_double(st, 1);
        na++;
    }
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        snprintf(a_msg, sizeof a_msg, "%s", sqlite3_errmsg(t->db));
        a_err = sqlite3_extended_errcode(t->db) == SQLITE_CORRUPT_VTAB ? 2 : 1;
        if (a_err == 2)
            a_bm = na;
    }
    sqlite3_finalize(st);

    /* IngotDB: parse in constraint order, AND the second in, iterate, score */
    idb_fts *f;
    idb_fts_expr *e = NULL, *e2 = NULL;
    idb_fts_bm25_cache cache = {0};
    CHECK(idb_fts_open(tx, &t->cfg, &f) == 0);
    /* SQLite hands FTS5 the MATCH constraints last term first: q2, then q1 ANDed in */
    if (two) {
        rc = idb_fts_expr_parse(f, q2, t->ncol, &e, b_msg, sizeof b_msg);
        if (rc == 0) {
            rc = idb_fts_expr_parse(f, q1, icol, &e2, b_msg, sizeof b_msg);
            if (rc == 0)
                rc = idb_fts_expr_and(&e, e2);
        }
    } else {
        rc = idb_fts_expr_parse(f, q1, icol, &e, b_msg, sizeof b_msg);
    }
    if (rc) {
        b_err = 1;
    } else {
        rc = idb_fts_expr_first(e, f, desc, bounds ? (desc ? hi : lo) : (desc ? INT64_MAX : INT64_MIN),
                                bounds ? (desc ? lo : hi) : (desc ? INT64_MIN : INT64_MAX));
        while (rc == 0 && !idb_fts_expr_eof(e) && nb < MAXROW + 1) {
            int64_t id = idb_fts_expr_rowid(e);
            if (!bounds || (id >= lo && id <= hi)) {
                b[nb].rowid = id;
                rc = idb_fts_bm25(f, e, id, w, MAXCOL, &cache, &b[nb].score);
                if (rc == IDB_ECORRUPT) {
                    b_err = 2;
                    b_bm = nb;
                    snprintf(b_msg, sizeof b_msg, "database disk image is malformed");
                    break;
                }
                nb++;
            }
            if (rc == 0)
                rc = idb_fts_expr_next(e);
        }
        if (rc && !b_err) {
            b_err = 1;
            snprintf(b_msg, sizeof b_msg, "error %d", rc);
        }
    }
    idb_fts_bm25_cache_free(&cache);
    idb_fts_expr_free(e);
    idb_fts_close(f);

    t->queries++;
    int ok = a_err == b_err && na == nb && a_bm == b_bm;
    if (ok && a_err == 1)
        ok = strcmp(a_msg, b_msg) == 0, t->errors_eq += ok;
    for (int i = 0; ok && i < na; i++) {
        int64_t d = ulps(a[i].score, b[i].score);
        ok = a[i].rowid == b[i].rowid && d <= 4;
        t->exact += d == 0;
        t->ulp += d > 0 && d <= 4;
        t->rows++;
    }
    CHECK(ok);
    if (!ok) {
        t->mismatches++;
        if (t->mismatches <= 20) {
            fprintf(stderr, "query mismatch (seed %llu): %s | q1 [%s]%s%s%s\n  sqlite: err %d [%s] rows %d:",
                    (unsigned long long)t->seed, sql, q1, two ? " q2 [" : "",
                    two ? q2 : "", two ? "]" : "", a_err, a_msg, na);
            for (int i = 0; i < na && i < 12; i++)
                fprintf(stderr, " %lld=%.17g", (long long)a[i].rowid, a[i].score);
            fprintf(stderr, "\n  ingotdb: err %d [%s] rows %d:", b_err, b_msg, nb);
            for (int i = 0; i < nb && i < 12; i++)
                fprintf(stderr, " %lld=%.17g", (long long)b[i].rowid, b[i].score);
            fprintf(stderr, "\n");
        }
    }
}

/* ---- a round ---- */

static const char *const tokenize_opts[] = {"", ", tokenize = 'unicode61 remove_diacritics 2'",
                                           ", tokenize='unicode61 remove_diacritics 0'"};
static const char *const tokenize_args[] = {NULL, "tokenize = 'unicode61 remove_diacritics 2'",
                                           "tokenize='unicode61 remove_diacritics 0'"};

static void run_round(const char *base, uint64_t seed, round_t *t, long nq)
{
    rng r = {seed * 0x9e3779b97f4a7c15ull + 1};
    char dir[512], sql[400], *vals[MAXCOL], buf[MAXCOL][900];
    const char *args[MAXCOL + 2];
    int tk = rint_(&r, 3), nargs = 0;
    idb_opts o = {0};
    idb_txn *tx;

    memset(t, 0, sizeof *t);
    t->seed = seed;
    t->ncol = 1 + rint_(&r, MAXCOL);
    snprintf(sql, sizeof sql, "CREATE VIRTUAL TABLE f USING fts5(c0%s%s, content=''%s)", t->ncol > 1 ? ", c1" : "",
             t->ncol > 2 ? ", c2" : "", tokenize_opts[tk]);
    CHECK(sqlite3_open(":memory:", &t->db) == SQLITE_OK);
    CHECK(sqlite3_exec(t->db, sql, NULL, NULL, NULL) == SQLITE_OK);
    CHECK(sqlite3_exec(t->db, "CREATE VIRTUAL TABLE temp.v USING fts5vocab(main, f, instance)", NULL, NULL, NULL) ==
          SQLITE_OK);
    static const char *const colnames[] = {"c0", "c1", "c2"};
    for (int c = 0; c < t->ncol; c++)
        args[nargs++] = colnames[c];
    args[nargs++] = "content='x'";
    if (tokenize_args[tk])
        args[nargs++] = tokenize_args[tk];
    CHECK(idb_fts_config_parse("f", nargs, args, &t->cfg, NULL, 0) == 0);
    snprintf(dir, sizeof dir, "%s/r%llu", base, (unsigned long long)seed);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    CHECK(idb_open(dir, &o, &t->store, NULL, 0) == 0);
    CHECK(idb_begin(t->store, IDB_WRITE, &tx) == 0);
    CHECK(idb_fts_create_tables(tx, &t->cfg) == 0);
    for (int c = 0; c < MAXCOL; c++)
        vals[c] = buf[c];
    for (int op = 0, nops = 40 + rint_(&r, 160); op < nops; op++) {
        int64_t rowid = 1 + rint_(&r, MAXROW);
        int k = rint_(&r, 10), del = k >= 6;
        if (del && k <= 8 && t->live[rowid][0]) {
            for (int c = 0; c < t->ncol; c++) /* the indexed values, or (k 8) stale ones */
                snprintf(buf[c], sizeof buf[c], "%s", k == 8 && c == 0 ? "alpha beta" : t->live[rowid][c]);
        } else {
            for (int c = 0; c < t->ncol; c++)
                gen_text(&r, buf[c], sizeof buf[c]);
        }
        int a = sq_write(t, del, rowid, vals), b = idb_write(t, tx, del, rowid, vals);
        CHECK((a == 0) == (b == 0));
        t->writes++;
        t->write_errors += a != 0 && b != 0;
        if (a == 0 && b != 0)
            fprintf(stderr, "write differs: sqlite ok, ingotdb %d (del %d)\n", b, del);
        if (a != 0 && b == 0)
            fprintf(stderr, "write differs: sqlite %d, ingotdb ok (del %d)\n", a, del);
        for (int c = 0; c < t->ncol && a == 0 && b == 0; c++) {
            free(t->live[rowid][c]);
            t->live[rowid][c] = del ? NULL : sdup(buf[c]);
        }
    }
    CHECK(idb_commit(tx, NULL) == 0);
    CHECK(idb_begin(t->store, IDB_READ, &tx) == 0);
    compare_index(t, tx);
    for (long i = 0; i < nq; i++)
        one_query(t, &r, tx);
    idb_rollback(tx);
    idb_close(t->store);
    idb_vt_rmtree(dir);
    sqlite3_close(t->db);
    idb_fts_config_free(&t->cfg);
    for (int i = 0; i <= MAXROW; i++)
        for (int c = 0; c < MAXCOL; c++)
            free(t->live[i][c]);
}

IDB_TEST_MAIN("test_fts_index_oracle")
{
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 200), nq = (long)idb_test_arg_u64("--queries", 300);
    const char *base = idb_test_dir("fts_index_oracle");
    long q = 0, rows = 0, exact = 0, ulp = 0, eq = 0, bad = 0, w = 0, we = 0;
    round_t *t = calloc(1, sizeof *t);

    CHECK(t != NULL);
    for (long i = 0; t && i < rounds; i++) {
        run_round(base, seed + (uint64_t)i, t, nq);
        q += t->queries;
        rows += t->rows;
        exact += t->exact;
        ulp += t->ulp;
        eq += t->errors_eq;
        bad += t->mismatches;
        w += t->writes;
        we += t->write_errors;
    }
    printf("fts index oracle: seed %llu, %ld rounds, %ld writes (%ld failing on both: totals below zero), %ld queries (%ld matching errors), %ld rows: bm25 %ld bit-equal, %ld "
           "within 4 ulps; %ld mismatches\n",
           (unsigned long long)seed, rounds, w, we, q, eq, rows, exact, ulp, bad);
    free(t);
    idb_vt_rmtree(base);
    return 0;
}
