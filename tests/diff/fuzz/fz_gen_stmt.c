/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_gen_stmt.c
 * @brief The generator's statements (fz_gen.h): SELECT in every catalogued shape (joins,
 *        subqueries, GROUP BY / HAVING, DISTINCT, compounds, CTEs, ORDER BY / LIMIT / OFFSET),
 *        INSERT (VALUES, SELECT, conflict clauses, UPSERT), UPDATE, DELETE, transactions and
 *        savepoints, text-index MATCH queries, and each case's data.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "fz_gen.h"

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

fz_gen *fz_gen_new(const fz_schema *s, uint64_t seed)
{
    fz_gen *g = calloc(1, sizeof *g);
    if (!g)
        exit(2);
    g->s = s;
    g->r.s = seed * 0x2545f4914f6cdd1du + 1;
    return g;
}

void fz_gen_free(fz_gen *g)
{
    free(g);
}

void fz_parts_free(fz_parts *p)
{
    free(p->scope);
    p->scope = NULL;
    dbuf_free(&p->list);
    dbuf_free(&p->from);
    dbuf_free(&p->where);
}

static int nitems(fz_gen *g)
{
    int k = fz_below(&g->r, 100);
    return k < 55 ? 1 : k < 85 ? 2 : k < 96 ? 3 : 4;
}

/* The select list: n expressions named c0.. (a star sometimes). */
static void select_list(fz_gen *g, dbuf *b, const fz_scope *sc, int *ncol)
{
    if (fz_chance(&g->r, 8) && sc->n) {
        dbuf_puts(b, "*");
        *ncol = -1;
        return;
    }
    *ncol = 1 + fz_below(&g->r, 4);
    for (int j = 0; j < *ncol; j++) {
        if (j)
            dbuf_puts(b, ", ");
        fz_expr(g, b, sc, FZ_EXPR_DEPTH);
        dbuf_printf(b, " AS c%d", j);
    }
}

/* A plain or aggregate SELECT (no compound). parts gets a plain one's parts. */
static void select_core(fz_gen *g, dbuf *b, fz_parts *parts)
{
    fz_scope sc = {0};
    dbuf from = {0}, where = {0}, list = {0};
    int mode = fz_below(&g->r, 100), ncol = 0;

    fz_from(g, &from, &sc, nitems(g));
    if (fz_chance(&g->r, 75))
        fz_cond(g, &where, &sc, FZ_EXPR_DEPTH);
    if (mode < 62) { /* plain */
        select_list(g, &list, &sc, &ncol);
        dbuf_printf(b, "SELECT %s FROM %s", list.p, from.p);
        if (where.n)
            dbuf_printf(b, " WHERE %s", where.p);
        if (parts) {
            dbuf_puts(&parts->list, list.p);
            dbuf_puts(&parts->from, from.p);
            if (where.n)
                dbuf_puts(&parts->where, where.p);
            parts->plain = 1;
            free(parts->scope);
            parts->scope = malloc(sizeof sc);
            if (!parts->scope)
                exit(2);
            memcpy(parts->scope, &sc, sizeof sc);
        }
        if (fz_chance(&g->r, 35)) {
            int total = sc.n == 1 && sc.it[0].rowid && ncol > 0;
            dbuf_puts(b, " ORDER BY ");
            if (ncol > 0) {
                for (int j = 0, n = 1 + fz_below(&g->r, ncol); j < n; j++)
                    dbuf_printf(b, "%sc%d%s", j ? ", " : "", fz_below(&g->r, ncol), fz_chance(&g->r, 30) ? " DESC" : "");
            } else {
                dbuf_puts(b, "1");
            }
            if (total) { /* the rowid ends every tie: LIMIT and OFFSET may cut */
                dbuf_printf(b, ", %s.rowid", sc.it[0].alias);
                if (fz_chance(&g->r, 60)) {
                    dbuf_printf(b, " LIMIT %d", fz_below(&g->r, 5));
                    if (fz_chance(&g->r, 50))
                        dbuf_printf(b, " OFFSET %d", fz_below(&g->r, 4));
                }
                if (parts)
                    parts->plain = 0;
            }
        }
    } else if (mode < 85) { /* aggregate: the group keys and aggregates only */
        char keys[2][80];
        int nk = fz_below(&g->r, 3);
        dbuf_puts(b, "SELECT ");
        for (int k = 0; k < nk; k++) {
            dbuf kb = {0};
            fz_colref(g, &kb, &sc);
            snprintf(keys[k], sizeof keys[k], "%s", kb.p);
            dbuf_printf(b, "%s AS k%d, ", kb.p, k);
            dbuf_free(&kb);
        }
        for (int j = 0, n = 1 + fz_below(&g->r, 3); j < n; j++) {
            if (j)
                dbuf_puts(b, ", ");
            fz_agg(g, b, &sc);
        }
        dbuf_printf(b, " FROM %s", from.p);
        if (where.n)
            dbuf_printf(b, " WHERE %s", where.p);
        if (nk) {
            dbuf_puts(b, " GROUP BY ");
            for (int k = 0; k < nk; k++)
                dbuf_printf(b, "%s%s", k ? ", " : "", fz_chance(&g->r, 30) ? (k ? "2" : "1") : keys[k]);
        }
        if (fz_chance(&g->r, 35)) {
            dbuf_puts(b, " HAVING ");
            fz_agg(g, b, &sc);
            dbuf_puts(b, fz_chance(&g->r, 50) ? " > " : " <> ");
            fz_lit(g, b);
        }
        if (nk && fz_chance(&g->r, 40))
            dbuf_printf(b, " ORDER BY k0%s", nk > 1 ? ", k1" : "");
    } else { /* DISTINCT */
        dbuf_puts(b, "SELECT DISTINCT ");
        ncol = 1 + fz_below(&g->r, 2);
        for (int j = 0; j < ncol; j++) {
            if (j)
                dbuf_puts(b, ", ");
            fz_expr(g, b, &sc, 2);
            dbuf_printf(b, " AS c%d", j);
        }
        dbuf_printf(b, " FROM %s", from.p);
        if (where.n)
            dbuf_printf(b, " WHERE %s", where.p);
        if (fz_chance(&g->r, 40))
            dbuf_puts(b, " ORDER BY 1");
    }
    dbuf_free(&from);
    dbuf_free(&where);
    dbuf_free(&list);
}

/* A simple one-table SELECT of ncol expressions (a compound arm, a CTE body). */
static void arm(fz_gen *g, dbuf *b, int ncol)
{
    fz_scope sc = {0};
    dbuf from = {0};

    fz_from(g, &from, &sc, 1);
    dbuf_puts(b, "SELECT ");
    for (int j = 0; j < ncol; j++) {
        if (j)
            dbuf_puts(b, ", ");
        fz_expr(g, b, &sc, 2);
        dbuf_printf(b, " AS c%d", j);
    }
    dbuf_printf(b, " FROM %s", from.p);
    if (fz_chance(&g->r, 60)) {
        dbuf_puts(b, " WHERE ");
        fz_cond(g, b, &sc, 2);
    }
    dbuf_free(&from);
}

static void select_stmt(fz_gen *g, dbuf *b, fz_parts *parts)
{
    static const char *const OPS[] = {" UNION ", " UNION ALL ", " INTERSECT ", " EXCEPT "};
    int k = fz_below(&g->r, 100);

    if (k < 80) {
        select_core(g, b, parts);
    } else if (k < 90) { /* compound */
        int ncol = 1 + fz_below(&g->r, 2);
        arm(g, b, ncol);
        for (int i = 0, n = 1 + fz_below(&g->r, 2); i < n; i++) {
            dbuf_puts(b, OPS[fz_below(&g->r, k < 86 ? 2 : N(OPS))]);
            arm(g, b, ncol);
        }
        if (fz_chance(&g->r, 50))
            dbuf_puts(b, ncol > 1 ? " ORDER BY 1, 2" : " ORDER BY 1");
    } else if (k < 97) { /* a CTE used as a FROM item */
        int ncol = 1 + fz_below(&g->r, 3);
        fz_scope sc = {0};
        sc.n = 1;
        snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "w%d", ++g->seq);
        sc.it[0].ncol = ncol;
        for (int j = 0; j < ncol; j++)
            snprintf(sc.it[0].dcol[j], sizeof sc.it[0].dcol[j], "c%d", j);
        dbuf_printf(b, "WITH %s AS (", sc.it[0].alias);
        arm(g, b, ncol);
        dbuf_printf(b, ") SELECT ");
        for (int j = 0, n = 1 + fz_below(&g->r, 3); j < n; j++) {
            if (j)
                dbuf_puts(b, ", ");
            fz_expr(g, b, &sc, 3);
        }
        dbuf_printf(b, " FROM %s", sc.it[0].alias);
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, " WHERE ");
            fz_cond(g, b, &sc, 3);
        }
    } else { /* WITH RECURSIVE: a counter */
        dbuf_printf(b, "WITH RECURSIVE r(n) AS (SELECT %d UNION ALL SELECT n + 1 FROM r WHERE n < %d) "
                       "SELECT n, ", fz_below(&g->r, 3), 2 + fz_below(&g->r, 6));
        fz_scope sc = {0};
        sc.n = 1;
        snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "r");
        sc.it[0].ncol = 1;
        snprintf(sc.it[0].dcol[0], sizeof sc.it[0].dcol[0], "n");
        fz_expr(g, b, &sc, 3);
        dbuf_puts(b, " FROM r");
    }
}

/* Columns of t that may be written (fts tables: every column). */
static int pick_cols(fz_gen *g, const fz_tab *t, int *cols, int all)
{
    int n = 0;

    for (int j = 0; j < t->ncol; j++) {
        if (all || t->cols[j].notnull || fz_chance(&g->r, 60))
            cols[n++] = j;
    }
    if (!n && t->ncol)
        cols[n++] = fz_below(&g->r, t->ncol);
    return n;
}

static void values_row(fz_gen *g, dbuf *b, const fz_tab *t, const int *cols, int n, int exprs)
{
    fz_scope none = {0};

    dbuf_puts(b, "(");
    for (int j = 0; j < n; j++) {
        if (j)
            dbuf_puts(b, ", ");
        if (exprs && !t->cols[cols[j]].pk && fz_chance(&g->r, 20)) /* no i64 max into a rowid */
            fz_expr(g, b, &none, 2);
        else if (t->kind == FZ_FTS)
            fz_text_words(g, b);
        else
            fz_lit_for(g, b, &t->cols[cols[j]]);
    }
    dbuf_puts(b, ")");
}

static void col_list(dbuf *b, const fz_tab *t, const int *cols, int n)
{
    dbuf_puts(b, "(");
    for (int j = 0; j < n; j++) {
        if (j)
            dbuf_puts(b, ", ");
        fz_qname(b, t->cols[cols[j]].name);
    }
    dbuf_puts(b, ")");
}

static const char *const CONFLICT[] = {"OR IGNORE ", "OR REPLACE ", "OR ABORT ", "OR FAIL ", "OR ROLLBACK "};

static void insert_stmt(fz_gen *g, dbuf *b)
{
    const fz_tab *t = fz_pick(g, 0, 1);
    int cols[64], n, rows = 1 + fz_below(&g->r, 3);

    if (!t) {
        dbuf_puts(b, "SELECT 1");
        return;
    }
    n = pick_cols(g, t, cols, t->kind == FZ_FTS);
    int k = fz_below(&g->r, 100);
    int upsert = t->kind == FZ_TABLE && t->nkey && k < 20;
    int from_select = t->kind == FZ_TABLE && k >= 20 && k < 32;
    dbuf_puts(b, "INSERT ");
    if (!upsert && (rows == 1 || from_select) && fz_chance(&g->r, 25))
        dbuf_puts(b, CONFLICT[fz_below(&g->r, N(CONFLICT))]);
    dbuf_puts(b, "INTO ");
    fz_qname(b, t->name);
    dbuf_puts(b, " ");
    col_list(b, t, cols, n);
    if (from_select) { /* one source, in rowid order: the new rows' rowids are fixed */
        fz_scope sc = {0};
        dbuf from = {0};
        const fz_tab *src = fz_pick(g, FZ_TABLE, 0);
        sc.n = 1;
        snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "s%d", ++g->seq);
        sc.it[0].t = src;
        sc.it[0].ncol = src->ncol;
        sc.it[0].rowid = src->rowid;
        fz_qname(&from, src->name);
        dbuf_puts(b, " SELECT ");
        for (int j = 0; j < n; j++) {
            if (j)
                dbuf_puts(b, ", ");
            fz_expr(g, b, &sc, 2);
        }
        dbuf_printf(b, " FROM %s AS %s", from.p, sc.it[0].alias);
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, " WHERE ");
            fz_cond(g, b, &sc, 2);
        }
        if (src->rowid)
            dbuf_printf(b, " ORDER BY %s.rowid", sc.it[0].alias);
        dbuf_free(&from);
        return;
    }
    dbuf_puts(b, " VALUES ");
    for (int r = 0; r < rows; r++) {
        if (r)
            dbuf_puts(b, ", ");
        values_row(g, b, t, cols, n, 1);
    }
    if (upsert) {
        const fz_key *key = &t->keys[fz_below(&g->r, t->nkey)];
        dbuf_puts(b, " ON CONFLICT (");
        for (int j = 0; j < key->n; j++) {
            if (j)
                dbuf_puts(b, ", ");
            fz_qname(b, t->cols[key->col[j]].name);
        }
        if (fz_chance(&g->r, 25)) {
            dbuf_puts(b, ") DO NOTHING");
            return;
        }
        int c = cols[fz_below(&g->r, n)];
        dbuf_puts(b, ") DO UPDATE SET ");
        fz_qname(b, t->cols[c].name);
        dbuf_puts(b, " = ");
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, "excluded.");
            fz_qname(b, t->cols[c].name);
        } else {
            fz_scope sc = {0};
            sc.n = 1;
            snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "excluded");
            sc.it[0].t = t;
            sc.it[0].ncol = t->ncol;
            fz_expr(g, b, &sc, 2);
        }
        if (fz_chance(&g->r, 30)) {
            fz_scope sc = {0};
            sc.n = 1;
            snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "excluded");
            sc.it[0].t = t;
            sc.it[0].ncol = t->ncol;
            dbuf_puts(b, " WHERE ");
            fz_cond(g, b, &sc, 2);
        }
    }
}

static int is_key_col(const fz_tab *t, int c)
{
    for (int k = 0; k < t->nkey; k++) {
        for (int j = 0; j < t->keys[k].n; j++) {
            if (t->keys[k].col[j] == c)
                return 1;
        }
    }
    return 0;
}

static void update_stmt(fz_gen *g, dbuf *b)
{
    const fz_tab *t = fz_pick(g, 0, 1);
    fz_scope sc = {0};
    int one_row, c;

    if (!t || !t->ncol) {
        dbuf_puts(b, "SELECT 1");
        return;
    }
    sc.n = 1;
    sc.it[0].t = t;
    sc.it[0].ncol = t->ncol;
    sc.it[0].rowid = t->rowid;
    snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "%s", "u");
    c = fz_below(&g->r, t->ncol);
    /* a unique column, or a conflict clause, changes one row at a time: which row meets a
     * conflict first is SQLite's plan order */
    one_row = t->rowid && (is_key_col(t, c) || fz_chance(&g->r, 15));
    dbuf_puts(b, "UPDATE ");
    if (one_row && fz_chance(&g->r, 40))
        dbuf_puts(b, CONFLICT[fz_below(&g->r, N(CONFLICT))]);
    fz_qname(b, t->name);
    dbuf_puts(b, " AS u SET ");
    fz_qname(b, t->cols[c].name);
    dbuf_puts(b, " = ");
    fz_expr(g, b, &sc, 3);
    if (t->ncol > 1 && fz_chance(&g->r, 30)) {
        int c2 = fz_below(&g->r, t->ncol);
        if (c2 != c && (!is_key_col(t, c2) || one_row)) {
            dbuf_puts(b, ", ");
            fz_qname(b, t->cols[c2].name);
            dbuf_puts(b, " = ");
            fz_expr(g, b, &sc, 3);
        }
    }
    if (one_row) {
        dbuf_printf(b, " WHERE u.rowid = %d", 1 + fz_below(&g->r, 10));
    } else if (!t->rowid && t->kind == FZ_TABLE) {
        dbuf_puts(b, " WHERE 0"); /* WITHOUT ROWID: no unique handle here */
    } else if (fz_chance(&g->r, 90)) {
        dbuf_puts(b, " WHERE ");
        fz_cond(g, b, &sc, 3);
    }
}

static void delete_stmt(fz_gen *g, dbuf *b)
{
    const fz_tab *t = fz_pick(g, 0, 1);
    fz_scope sc = {0};

    if (!t) {
        dbuf_puts(b, "SELECT 1");
        return;
    }
    sc.n = 1;
    sc.it[0].t = t;
    sc.it[0].ncol = t->ncol;
    sc.it[0].rowid = t->rowid;
    snprintf(sc.it[0].alias, sizeof sc.it[0].alias, "%s", "d");
    dbuf_puts(b, "DELETE FROM ");
    fz_qname(b, t->name);
    dbuf_puts(b, " AS d");
    if (fz_chance(&g->r, 95)) {
        dbuf_puts(b, " WHERE ");
        fz_cond(g, b, &sc, 3);
    }
}

static void txn_stmt(fz_gen *g, dbuf *b)
{
    int k = fz_below(&g->r, 100);

    if (!g->txn) {
        if (k < 80) {
            static const char *const B[] = {"BEGIN", "BEGIN DEFERRED", "BEGIN IMMEDIATE", "BEGIN EXCLUSIVE"};
            dbuf_puts(b, B[fz_below(&g->r, N(B))]);
            g->txn = 1;
        } else if (k < 90) {
            dbuf_printf(b, "SAVEPOINT s%d", g->savepoints);
            g->txn = 1;
            g->savepoints = 1;
        } else {
            dbuf_puts(b, fz_chance(&g->r, 50) ? "COMMIT" : "ROLLBACK"); /* no transaction: an error */
        }
    } else if (k < 30 && g->savepoints < 4) {
        dbuf_printf(b, "SAVEPOINT s%d", g->savepoints++);
    } else if (k < 50 && g->savepoints) {
        dbuf_printf(b, "ROLLBACK TO s%d", fz_below(&g->r, g->savepoints));
    } else if (k < 60 && g->savepoints) {
        int s = fz_below(&g->r, g->savepoints);
        dbuf_printf(b, "RELEASE s%d", s);
        g->savepoints = s;
        if (!s)
            g->txn = 0; /* the outermost savepoint began it */
    } else {
        dbuf_puts(b, k < 80 ? "COMMIT" : "ROLLBACK");
        g->txn = 0;
        g->savepoints = 0;
    }
}

static const char *const FTSQ[] = {"%w", "%w*", "\"%w %w\"", "%w AND %w", "%w OR %w", "%w NOT %w", "NEAR(%w %w, 2)",
                                   "%c : %w", "(%w OR %w) %w", "^%w", "%w %w", "NEAR(%w %w)", "- %c : %w",
                                   "\"%w\" + \"%w\"", "AND", "\"%w", "%w:", "%w OR", "*"};
static const char *const FTSW[] = {"alpha", "Alpha", "beta", "gamma", "caf\xc3\xa9", "cafe", "uber", "k80", "the",
                                   "x", "\xe4\xb8\xad\xe6\x96\x87", "123", "alp", "delta", "r\xc3\xa9sum\xc3\xa9"};

static void fts_query_text(fz_gen *g, dbuf *b, const fz_tab *t)
{
    const char *q = FTSQ[fz_below(&g->r, fz_chance(&g->r, 90) ? N(FTSQ) - 5 : N(FTSQ))];

    dbuf_puts(b, "'");
    for (const char *p = q; *p; p++) {
        if (p[0] == '%' && p[1] == 'w') {
            dbuf_puts(b, FTSW[fz_below(&g->r, N(FTSW))]);
            p++;
        } else if (p[0] == '%' && p[1] == 'c') {
            dbuf_puts(b, t->cols[fz_below(&g->r, t->ncol)].name);
            p++;
        } else if (*p == '\'') {
            dbuf_puts(b, "''");
        } else {
            dbuf_put(b, p, 1);
        }
    }
    dbuf_puts(b, "'");
}

static void fts_stmt(fz_gen *g, dbuf *b)
{
    const fz_tab *t = fz_pick(g, FZ_FTS, 0);
    dbuf q = {0};

    if (!t || !t->ncol) {
        select_stmt(g, b, NULL);
        return;
    }
    fts_query_text(g, &q, t);
    int k = fz_below(&g->r, 100);
    if (k < 45) {
        dbuf_puts(b, "SELECT rowid, bm25(");
        fz_qname(b, t->name);
        dbuf_puts(b, ") AS s FROM ");
        fz_qname(b, t->name);
        dbuf_puts(b, " WHERE ");
        fz_qname(b, t->name);
        dbuf_printf(b, " MATCH %s ORDER BY s, rowid", q.p);
        if (fz_chance(&g->r, 30))
            dbuf_printf(b, " LIMIT %d", 1 + fz_below(&g->r, 4));
    } else if (k < 70) {
        dbuf_puts(b, "SELECT rowid, * FROM ");
        fz_qname(b, t->name);
        dbuf_puts(b, " WHERE ");
        fz_qname(b, t->name);
        dbuf_printf(b, " MATCH %s ORDER BY rank, rowid", q.p);
    } else if (k < 85) {
        dbuf_puts(b, "SELECT count(*) FROM ");
        fz_qname(b, t->name);
        dbuf_puts(b, " WHERE ");
        fz_qname(b, t->name);
        dbuf_printf(b, " = %s AND rowid > %d", q.p, fz_below(&g->r, 4));
    } else { /* a MATCH inside a larger query */
        dbuf_puts(b, "SELECT f.rowid, typeof(f.rowid) FROM ");
        fz_qname(b, t->name);
        dbuf_puts(b, " AS f WHERE f.rowid IN (SELECT rowid FROM ");
        fz_qname(b, t->name);
        dbuf_puts(b, " WHERE ");
        fz_qname(b, t->name);
        dbuf_printf(b, " MATCH %s)", q.p);
    }
    dbuf_free(&q);
}

void fz_gen_stmt(fz_gen *g, dbuf *b, fz_parts *parts)
{
    int k = fz_below(&g->r, 100);

    b->n = 0;
    if (b->p)
        b->p[0] = 0;
    if (parts) {
        parts->list.n = parts->from.n = parts->where.n = 0;
        if (parts->list.p)
            parts->list.p[0] = 0;
        if (parts->from.p)
            parts->from.p[0] = 0;
        if (parts->where.p)
            parts->where.p[0] = 0;
        parts->plain = 0;
    }
    if (k < 48)
        select_stmt(g, b, parts);
    else if (k < 62)
        insert_stmt(g, b);
    else if (k < 72)
        update_stmt(g, b);
    else if (k < 79)
        delete_stmt(g, b);
    else if (k < 86)
        txn_stmt(g, b);
    else
        fts_stmt(g, b);
}

void fz_gen_pred(fz_gen *g, const fz_parts *parts, dbuf *b)
{
    fz_scope none = {0};
    const fz_scope *sc = parts->scope ? parts->scope : &none;

    b->n = 0;
    if (b->p)
        b->p[0] = 0;
    fz_cond(g, b, sc, 3);
}

void fz_gen_data(fz_gen *g, fz_case *c)
{
    dbuf b = {0};

    if (g->s->fk && fz_chance(&g->r, 50))
        fz_case_add(c, "PRAGMA foreign_keys = ON");
    for (int i = 0; i < g->s->nt; i++) {
        const fz_tab *t = &g->s->t[i];
        int cols[64], n;
        if (t->kind == FZ_VIEW || !t->ncol)
            continue;
        for (int r = 0, rows = 2 + fz_below(&g->r, 10); r < rows; r++) {
            b.n = 0;
            n = pick_cols(g, t, cols, t->kind == FZ_FTS || fz_chance(&g->r, 50));
            dbuf_puts(&b, "INSERT INTO ");
            fz_qname(&b, t->name);
            dbuf_puts(&b, " ");
            col_list(&b, t, cols, n);
            dbuf_puts(&b, " VALUES ");
            values_row(g, &b, t, cols, n, 0);
            fz_case_add(c, b.p);
        }
    }
    dbuf_free(&b);
}
