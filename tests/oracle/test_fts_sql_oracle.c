/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_fts_sql_oracle.c
 * @brief fts5 tables through SQL against SQLite 3.54.0 (make fts-sql-oracle): the same statements
 *        on both, every result compared.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * Each round makes one of two schemas on both sides:
 * - **External content** (the stores' shape): docs(id INTEGER PRIMARY KEY, a, b, status, au, ts),
 *   authors(id INTEGER PRIMARY KEY, handle), docs_fts(a, b, content='docs', content_rowid='id')
 *   with one of three tokenizer option sets. The writes do what the stores' triggers do: an
 *   insert into docs, then into docs_fts; an update as 'delete' of the old values, the UPDATE,
 *   the new values; a delete as 'delete', then DELETE. Some updates skip the index (stale
 *   postings), and some writes carry odd rowids ('7', 'abc', 2.5, NULL).
 * - **Internal content**: notes_fts(a, b): inserts with and without rowids, OR REPLACE,
 *   duplicates.
 * Then the commands ('rebuild', 'delete-all', 'integrity-check' 0 and 1, unknown and unbuilt
 * ones) and the queries: MATCH on the table, on a column, `f = ?`, two MATCH terms, rowid
 * bounds and lookups, ORDER BY rowid DESC, bm25 with weights, rank, count(*), full scans, the
 * stores' query shapes (MATCH joined to the content table, a status filter, ORDER BY bm25
 * LIMIT, a third table), IN (SELECT rowid ... MATCH), a LEFT JOIN, MATCH where it cannot be
 * used. Compared per statement: the result code and message, every row and value (REAL within
 * 4 ulps, bit-equal ones counted), changes() and last_insert_rowid().
 *
 *   build/<cfg>/oracle/test_fts_sql_oracle [--seed N] [--rounds N] [--stmts N]
 */
#include "test_harness.h"

#include "sqlite3.h"

#include "fts_gen.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

#define MAXP 8

typedef struct {
    int type; /* 0 null, 1 int, 2 real, 3 text */
    int64_t i;
    double r;
    char t[400];
} param;

typedef struct {
    sqlite3 *db;
    idb *store;
    idb_sql_conn *conn;
    int external, ncol;
    const char *fts;     /* the fts table's name */
    char live[121][2][400];
    int has[121];
    long stmts, rows, exact, ulp, errors_eq, mismatches;
    uint64_t seed;
} round_t;

typedef struct {
    int rc;
    char msg[300];
    int nrow, ncol;
    char rows[64][16][120];  /* typed text of each value (REALs by bits) */
    double reals[64][16];
    int isreal[64][16];
    int64_t changes, lastrow;
} outcome;

static void cell(char *out, size_t cap, int type, int64_t i, double r, const unsigned char *t, int n, double *rv,
                 int *isr)
{
    *isr = 0;
    switch (type) {
    case 1: snprintf(out, cap, "i:%lld", (long long)i); break;
    case 2: *rv = r, *isr = 1, snprintf(out, cap, "r"); break;
    case 3: snprintf(out, cap, "t:%.*s", n > 100 ? 100 : n, t); break;
    case 4: snprintf(out, cap, "b:%d", n); break;
    default: snprintf(out, cap, "n"); break;
    }
}

static void run_sqlite(round_t *t, const char *sql, const param *p, int np, outcome *o)
{
    sqlite3_stmt *st;

    memset(o, 0, sizeof *o);
    o->rc = sqlite3_prepare_v2(t->db, sql, -1, &st, NULL);
    if (o->rc == SQLITE_OK) {
        for (int i = 0; i < np; i++) {
            if (p[i].type == 1)
                sqlite3_bind_int64(st, i + 1, p[i].i);
            else if (p[i].type == 2)
                sqlite3_bind_double(st, i + 1, p[i].r);
            else if (p[i].type == 3)
                sqlite3_bind_text(st, i + 1, p[i].t, -1, SQLITE_STATIC);
        }
        while ((o->rc = sqlite3_step(st)) == SQLITE_ROW && o->nrow < 64) {
            o->ncol = sqlite3_column_count(st) < 16 ? sqlite3_column_count(st) : 16;
            for (int c = 0; c < o->ncol; c++) {
                int ty = sqlite3_column_type(st, c);
                cell(o->rows[o->nrow][c], sizeof o->rows[0][0],
                     ty == SQLITE_INTEGER ? 1 : ty == SQLITE_FLOAT ? 2 : ty == SQLITE_TEXT ? 3 : ty == SQLITE_BLOB ? 4 : 0,
                     sqlite3_column_int64(st, c), sqlite3_column_double(st, c), sqlite3_column_text(st, c),
                     sqlite3_column_bytes(st, c), &o->reals[o->nrow][c], &o->isreal[o->nrow][c]);
            }
            o->nrow++;
        }
        if (o->rc == SQLITE_DONE || o->rc == SQLITE_ROW)
            o->rc = 0;
        sqlite3_finalize(st);
    }
    if (o->rc)
        snprintf(o->msg, sizeof o->msg, "%s", sqlite3_errmsg(t->db));
    o->rc = o->rc ? sqlite3_extended_errcode(t->db) : 0;
    o->changes = sqlite3_changes64(t->db);
    o->lastrow = sqlite3_last_insert_rowid(t->db);
}

static void run_idb(round_t *t, const char *sql, const param *p, int np, outcome *o)
{
    idb_sql_prep *st = NULL;
    int rc;

    memset(o, 0, sizeof *o);
    rc = idb_sql_prepare(t->conn, sql, -1, &st, NULL);
    if (rc == IDB_VM_OK && st) {
        for (int i = 0; i < np; i++) {
            idb_sql_value v;
            idb_sql_value_init(&v);
            if (p[i].type == 1)
                idb_sql_value_set_int(&v, p[i].i);
            else if (p[i].type == 2)
                idb_sql_value_set_real(&v, p[i].r);
            else if (p[i].type == 3)
                idb_sql_value_set_text(&v, p[i].t, (int64_t)strlen(p[i].t));
            idb_sql_bind(st, i + 1, &v);
            idb_sql_value_clear(&v);
        }
        while ((rc = idb_sql_prep_step(st)) == IDB_VM_ROW && o->nrow < 64) {
            o->ncol = idb_sql_prep_column_count(st) < 16 ? idb_sql_prep_column_count(st) : 16;
            for (int c = 0; c < o->ncol; c++) {
                idb_sql_value *v = idb_sql_column_value(st, c);
                int ty = v->type == IDB_SQL_INTEGER ? 1 : v->type == IDB_SQL_FLOAT ? 2 : v->type == IDB_SQL_TEXT ? 3
                       : v->type == IDB_SQL_BLOB    ? 4 : 0;
                cell(o->rows[o->nrow][c], sizeof o->rows[0][0], ty, v->i, v->r, (const unsigned char *)v->z, (int)v->n,
                     &o->reals[o->nrow][c], &o->isreal[o->nrow][c]);
            }
            o->nrow++;
        }
        if (rc == IDB_VM_DONE || rc == IDB_VM_ROW)
            rc = 0;
        idb_sql_prep_finalize(st);
    }
    if (rc) {
        snprintf(o->msg, sizeof o->msg, "%s", idb_sql_conn_errmsg(t->conn));
        o->rc = idb_sql_conn_errcode(t->conn);
    }
    o->changes = idb_sql_conn_changes(t->conn);
    o->lastrow = idb_sql_conn_last_insert_rowid(t->conn);
}

/* Run sql on both and compare. Returns SQLite's result code. */
static int both(round_t *t, const char *sql, const param *p, int np)
{
    static outcome a, b;
    int ok;

    run_sqlite(t, sql, p, np, &a);
    run_idb(t, sql, p, np, &b);
    t->stmts++;
    if (strncmp(b.msg, "unsupported:", 12) == 0) {
        fprintf(stderr, "refused (seed %llu): %s: %s\n", (unsigned long long)t->seed, sql, b.msg);
        t->mismatches++;
        CHECK(0);
        return a.rc;
    }
    ok = a.rc == b.rc && strcmp(a.msg, b.msg) == 0 && a.nrow == b.nrow && a.changes == b.changes &&
         a.lastrow == b.lastrow;
    t->errors_eq += ok && a.rc;
    for (int r = 0; ok && r < a.nrow; r++) {
        ok = a.ncol == b.ncol;
        for (int c = 0; ok && c < a.ncol; c++) {
            ok = strcmp(a.rows[r][c], b.rows[r][c]) == 0;
            if (ok && a.isreal[r][c]) {
                int64_t d = ulps(a.reals[r][c], b.reals[r][c]);
                ok = d <= 4;
                t->exact += d == 0;
                t->ulp += d > 0 && d <= 4;
            }
        }
        t->rows++;
    }
    CHECK(ok);
    if (!ok) {
        t->mismatches++;
        if (t->mismatches <= 25) {
            fprintf(stderr, "mismatch (seed %llu): %s [", (unsigned long long)t->seed, sql);
            for (int i = 0; i < np; i++)
                fprintf(stderr, "%s%s", i ? " | " : "", p[i].type == 3 ? p[i].t : p[i].type == 1 ? "<int>" : "<other>");
            fprintf(stderr, "]\n  sqlite: rc %d [%s] rows %d changes %lld last %lld\n", a.rc, a.msg, a.nrow,
                    (long long)a.changes, (long long)a.lastrow);
            for (int r = 0; r < a.nrow && r < 6; r++) {
                fprintf(stderr, "   ");
                for (int c = 0; c < a.ncol; c++)
                    fprintf(stderr, " %s%s", a.rows[r][c], a.isreal[r][c] ? "" : "");
                for (int c = 0; c < a.ncol; c++)
                    if (a.isreal[r][c])
                        fprintf(stderr, " %.17g", a.reals[r][c]);
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "  ingotdb: rc %d [%s] rows %d changes %lld last %lld\n", b.rc, b.msg, b.nrow,
                    (long long)b.changes, (long long)b.lastrow);
            for (int r = 0; r < b.nrow && r < 6; r++) {
                fprintf(stderr, "   ");
                for (int c = 0; c < b.ncol; c++)
                    fprintf(stderr, " %s", b.rows[r][c]);
                for (int c = 0; c < b.ncol; c++)
                    if (b.isreal[r][c])
                        fprintf(stderr, " %.17g", b.reals[r][c]);
                fprintf(stderr, "\n");
            }
        }
    }
    return a.rc;
}

static void ptext(param *p, const char *z)
{
    p->type = 3;
    snprintf(p->t, sizeof p->t, "%s", z);
}

static void pint(param *p, int64_t i)
{
    p->type = 1;
    p->i = i;
}

/* ---- writes ---- */

static void ext_insert(round_t *t, rng *r)
{
    char sql[300];
    param p[6];
    int id = 1 + rint_(r, 120), k = rint_(r, 20);

    memset(p, 0, sizeof p);
    pint(&p[0], id);
    gen_text(r, p[1].t, sizeof p[1].t), p[1].type = 3;
    gen_text(r, p[2].t, sizeof p[2].t), p[2].type = 3;
    ptext(&p[3], rint_(r, 3) == 0 ? "gone" : rint_(r, 2) ? "active" : "pruned");
    pint(&p[4], 1 + rint_(r, 5));
    pint(&p[5], rint_(r, 1000));
    if (both(t, "INSERT INTO docs(id, a, b, status, au, ts) VALUES(?1, ?2, ?3, ?4, ?5, ?6)", p, 6) != 0)
        return;
    t->has[id] = 1;
    snprintf(t->live[id][0], sizeof t->live[id][0], "%s", p[1].t);
    snprintf(t->live[id][1], sizeof t->live[id][1], "%s", p[2].t);
    if (k == 0) { /* odd rowids */
        static const char *const odd[] = {"'7'", "'abc'", "2.5", "NULL", "7.0"};
        snprintf(sql, sizeof sql, "INSERT INTO docs_fts(rowid, a, b) VALUES(%s, ?2, ?3)", odd[rint_(r, 5)]);
        both(t, sql, p, 3);
    } else if (k == 1) {
        both(t, "INSERT INTO docs_fts(a, b) VALUES(?2, ?3)", p, 3); /* no rowid: the next free one */
    } else {
        both(t, "INSERT INTO docs_fts(rowid, a, b) VALUES(?1, ?2, ?3)", p, 3);
    }
}

static void ext_update(round_t *t, rng *r, int stale)
{
    param p[3];
    int id = 1 + rint_(r, 120);

    if (!t->has[id])
        return;
    memset(p, 0, sizeof p);
    pint(&p[0], id);
    ptext(&p[1], t->live[id][0]);
    ptext(&p[2], t->live[id][1]);
    if (!stale)
        both(t, "INSERT INTO docs_fts(docs_fts, rowid, a, b) VALUES('delete', ?1, ?2, ?3)", p, 3);
    gen_text(r, p[1].t, sizeof p[1].t);
    if (both(t, "UPDATE docs SET a = ?2 WHERE id = ?1", p, 2) == 0)
        snprintf(t->live[id][0], sizeof t->live[id][0], "%s", p[1].t);
    if (!stale)
        both(t, "INSERT INTO docs_fts(rowid, a, b) VALUES(?1, ?2, ?3)", p, 3);
}

static void ext_delete(round_t *t, rng *r)
{
    param p[3];
    int id = 1 + rint_(r, 120);

    memset(p, 0, sizeof p);
    pint(&p[0], id);
    if (t->has[id]) {
        ptext(&p[1], t->live[id][0]);
        ptext(&p[2], t->live[id][1]);
    } else {
        gen_text(r, p[1].t, sizeof p[1].t), p[1].type = 3;
        gen_text(r, p[2].t, sizeof p[2].t), p[2].type = 3;
    }
    both(t, "INSERT INTO docs_fts(docs_fts, rowid, a, b) VALUES('delete', ?1, ?2, ?3)", p, 3);
    both(t, "DELETE FROM docs WHERE id = ?1", p, 1);
    t->has[id] = 0;
}

static void int_insert(round_t *t, rng *r)
{
    param p[3];
    int k = rint_(r, 10);

    memset(p, 0, sizeof p);
    pint(&p[0], 1 + rint_(r, 120));
    gen_text(r, p[1].t, sizeof p[1].t), p[1].type = 3;
    gen_text(r, p[2].t, sizeof p[2].t), p[2].type = 3;
    if (k == 0)
        both(t, "INSERT INTO notes_fts(a, b) VALUES(?2, ?3)", p, 3);
    else if (k == 1)
        both(t, "INSERT OR REPLACE INTO notes_fts(rowid, a, b) VALUES(?1, ?2, ?3)", p, 3);
    else if (k == 2)
        both(t, "INSERT INTO notes_fts VALUES(?2, ?3)", p, 3);
    else if (k == 3)
        both(t, "INSERT INTO notes_fts(rowid, a, b) VALUES('abc', ?2, ?3)", p, 3);
    else
        both(t, "INSERT INTO notes_fts(rowid, a, b) VALUES(?1, ?2, ?3)", p, 3);
}

static void command(round_t *t, rng *r)
{
    static const char *const cmds[] = {"'rebuild'", "'delete-all'", "'bogus'", "'REBUILD'"};
    char sql[300];
    int k = rint_(r, 6);

    if (k < 4)
        snprintf(sql, sizeof sql, "INSERT INTO %s(%s) VALUES(%s)", t->fts, t->fts, cmds[k]);
    else
        snprintf(sql, sizeof sql, "INSERT INTO %s(%s, rank) VALUES('integrity-check', %d)", t->fts, t->fts, k - 4);
    if (k == 1 && rint_(r, 4)) /* delete-all mostly is followed by a rebuild, else the index stays empty */
        return;
    both(t, sql, NULL, 0);
}

/* ---- queries ---- */

static void query(round_t *t, rng *r)
{
    char sql[600], q[1200];
    param p[6];
    const char *F = t->fts;
    int k = rint_(r, 22);

    memset(p, 0, sizeof p);
    gen_query(r, 2, q, sizeof q);
    if (rint_(r, 3) == 0) { /* single words match more */
        snprintf(q, sizeof q, "%s", vocab[rint_(r, NVOCAB)]);
        if (rint_(r, 3) == 0)
            snprintf(q + strlen(q), sizeof q - strlen(q), " OR %s", vocab[rint_(r, NVOCAB)]);
    }
    ptext(&p[0], q);
    pint(&p[1], rint_(r, 60));
    pint(&p[2], 40 + rint_(r, 90));
    static const double wv[] = {1.0, 0.5, 2.0, 10.0, 0.0};
    p[3].type = 2, p[3].r = wv[rint_(r, 5)];
    p[4].type = 2, p[4].r = wv[rint_(r, 5)];
    switch (k) {
    case 0: snprintf(sql, sizeof sql, "SELECT rowid, bm25(%s) FROM %s WHERE %s MATCH ?1", F, F, F); break;
    case 1: snprintf(sql, sizeof sql, "SELECT rowid, bm25(%s, ?4, ?5), rank FROM %s WHERE %s MATCH ?1 ORDER BY rowid DESC", F, F, F); break;
    case 2: snprintf(sql, sizeof sql, "SELECT rowid, a, b FROM %s WHERE a MATCH ?1", F); break;
    case 3: snprintf(sql, sizeof sql, "SELECT rowid, bm25(%s) FROM %s WHERE %s = ?1 AND rowid >= ?2 AND rowid <= ?3", F, F, F); break;
    case 4: snprintf(sql, sizeof sql, "SELECT count(*) FROM %s WHERE %s MATCH ?1", F, F); break;
    case 5: snprintf(sql, sizeof sql, "SELECT rowid FROM %s WHERE %s MATCH ?1 AND %s MATCH 'alpha OR beta OR gamma'", F, F, F); break;
    case 6: snprintf(sql, sizeof sql, "SELECT count(*) FROM %s", F); break;
    case 7: snprintf(sql, sizeof sql, "SELECT rowid, a FROM %s WHERE rowid = ?2", F); break;
    case 8: snprintf(sql, sizeof sql, "SELECT rowid, b FROM %s WHERE rowid > ?2 AND rowid < ?3 ORDER BY rowid DESC", F); break;
    case 9: snprintf(sql, sizeof sql, "SELECT rowid, bm25(%s) FROM %s WHERE %s MATCH ?1 ORDER BY bm25(%s) LIMIT 5", F, F, F, F); break;
    case 10: snprintf(sql, sizeof sql, "SELECT rowid FROM %s WHERE NOT (%s MATCH ?1)", F, F); break;
    case 11: snprintf(sql, sizeof sql, "SELECT bm25(%s) FROM %s", F, F); break;
    case 12: snprintf(sql, sizeof sql, "SELECT rank, rowid FROM %s WHERE rowid >= ?2", F); break;
    default:
        if (!t->external) {
            snprintf(sql, sizeof sql, "SELECT rowid, a, bm25(%s) FROM %s WHERE %s MATCH ?1 AND rowid <= ?3", F, F, F);
            break;
        }
        switch (k) {
        case 13: /* the context store's keyword query: the words as one phrase */
            for (char *c = q; *c; c++)
                if (*c == '"')
                    *c = ' ';
            snprintf(p[0].t, sizeof p[0].t, "\"%s\"", q);
            snprintf(sql, sizeof sql, "SELECT p.id, bm25(docs_fts) b FROM docs_fts JOIN docs p ON p.id = docs_fts.rowid "
                                      "WHERE docs_fts MATCH ?1 AND p.status IN ('active','pruned') ORDER BY b LIMIT 64");
            break;
        case 14:
            snprintf(sql, sizeof sql, "SELECT count(*) FROM docs_fts f JOIN docs p ON p.id = f.rowid WHERE docs_fts MATCH ?1");
            break;
        case 15:
            snprintf(sql, sizeof sql, "SELECT p.id FROM docs_fts f JOIN docs p ON p.id = f.rowid WHERE docs_fts MATCH ?1 "
                                      "ORDER BY bm25(docs_fts) LIMIT 1");
            break;
        case 16:
            snprintf(sql, sizeof sql, "SELECT p.id, a.handle, p.ts AS at, p.a AS t FROM docs_fts f JOIN docs p ON p.id = f.rowid "
                                      "JOIN authors a ON a.id = p.au WHERE docs_fts MATCH ?1 AND p.ts >= ?2 "
                                      "ORDER BY bm25(docs_fts), p.id LIMIT 20");
            break;
        case 17: /* a valid query: SQLite drives id IN (SELECT ...) from the subquery, so its error shows even
                  * over an empty docs, where Phase 15 runs it per outer row (a Phase 20 item) */
            ptext(&p[0], vocab[rint_(r, NVOCAB)]);
            snprintf(sql, sizeof sql, "SELECT id FROM docs WHERE id IN (SELECT rowid FROM docs_fts WHERE docs_fts MATCH ?1) ORDER BY id");
            break;
        case 18:
            snprintf(sql, sizeof sql, "SELECT p.id, f.rowid FROM docs p LEFT JOIN docs_fts f ON f.rowid = p.id AND docs_fts MATCH ?1 ORDER BY p.id");
            break;
        case 19:
            snprintf(sql, sizeof sql, "SELECT f.rowid, f.a, p.status FROM docs_fts f JOIN docs p ON p.id = f.rowid WHERE f.b MATCH ?1");
            break;
        case 20:
            snprintf(sql, sizeof sql, "SELECT rowid, a, b FROM docs_fts WHERE docs_fts MATCH ?1 AND rowid = ?2");
            break;
        default:
            snprintf(sql, sizeof sql, "SELECT a, rowid FROM docs_fts WHERE rowid BETWEEN ?2 AND ?3");
            break;
        }
    }
    both(t, sql, p, 5);
}

/* ---- a round ---- */

static const char *const tok_opts[] = {"", ", tokenize = 'unicode61 remove_diacritics 2'", ", tokenize='unicode61 remove_diacritics 0'"};

static void run_round(const char *base, uint64_t seed, round_t *t, long nstmt)
{
    rng r = {seed * 0x9e3779b97f4a7c15ull + 7};
    char dir[512], sql[400];
    idb_opts o = {0};

    memset(t, 0, sizeof *t);
    t->seed = seed;
    t->external = rint_(&r, 4) != 0;
    t->fts = t->external ? "docs_fts" : "notes_fts";
    CHECK(sqlite3_open(":memory:", &t->db) == SQLITE_OK);
    snprintf(dir, sizeof dir, "%s/r%llu", base, (unsigned long long)seed);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    CHECK(idb_open(dir, &o, &t->store, NULL, 0) == 0);
    CHECK(idb_sql_conn_open(t->store, &t->conn) == 0);
    const char *tok = tok_opts[rint_(&r, 3)];
    if (t->external) {
        both(t, "CREATE TABLE docs(id INTEGER PRIMARY KEY, a TEXT, b TEXT, status TEXT, au INTEGER, ts INTEGER)", NULL, 0);
        both(t, "CREATE TABLE authors(id INTEGER PRIMARY KEY, handle TEXT)", NULL, 0);
        for (int i = 1; i <= 5; i++) {
            snprintf(sql, sizeof sql, "INSERT INTO authors VALUES(%d, '%s')", i, vocab[i]);
            both(t, sql, NULL, 0);
        }
        snprintf(sql, sizeof sql, "CREATE VIRTUAL TABLE IF NOT EXISTS docs_fts USING fts5( a, b, content='docs', content_rowid='id'%s)",
                 tok);
    } else {
        snprintf(sql, sizeof sql, "CREATE VIRTUAL TABLE notes_fts USING fts5(a, b%s)", tok);
    }
    both(t, sql, NULL, 0);
    both(t, sql, NULL, 0); /* again: "table x already exists", or nothing with IF NOT EXISTS */
    for (long i = 0; i < nstmt; i++) {
        int k = rint_(&r, 20);
        if (k < 7)
            t->external ? ext_insert(t, &r) : int_insert(t, &r);
        else if (k < 8 && t->external)
            ext_update(t, &r, rint_(&r, 5) == 0);
        else if (k < 9 && t->external)
            ext_delete(t, &r);
        else if (k < 10)
            command(t, &r);
        else
            query(t, &r);
    }
    idb_sql_conn_close(t->conn);
    idb_close(t->store);
    idb_vt_rmtree(dir);
    sqlite3_close(t->db);
}

IDB_TEST_MAIN("test_fts_sql_oracle")
{
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 100), nstmt = (long)idb_test_arg_u64("--stmts", 300);
    long st = 0, rows = 0, exact = 0, ulp = 0, eq = 0, bad = 0;
    const char *base = idb_test_dir("fts_sql_oracle");
    round_t *t = calloc(1, sizeof *t);

    CHECK(t != NULL);
    for (long i = 0; t && i < rounds; i++) {
        run_round(base, seed + (uint64_t)i, t, nstmt);
        st += t->stmts;
        rows += t->rows;
        exact += t->exact;
        ulp += t->ulp;
        eq += t->errors_eq;
        bad += t->mismatches;
    }
    printf("fts sql oracle: seed %llu, %ld rounds, %ld statements (%ld matching errors), %ld rows: REALs %ld bit-equal, "
           "%ld within 4 ulps; %ld mismatches\n",
           (unsigned long long)seed, rounds, st, eq, rows, exact, ulp, bad);
    free(t);
    idb_vt_rmtree(base);
    return 0;
}
