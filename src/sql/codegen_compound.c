/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_compound.c
 * @brief UNION and UNION ALL (codegen.h, spec v2 §23.3), with the compound's ORDER BY and
 *        LIMIT / OFFSET.
 *
 * @status Complete for Phase 15 (INTERSECT and EXCEPT are Phase 31).
 * @issues None
 * @todo None
 *
 * The chain is left-associative, as SQLite's multiSelect runs it: a UNION ALL sends the rows
 * of everything to its left, then its own arm, to the same place; a UNION collects everything
 * to its left and its own arm in a sorter keyed by every column, then reads it back in that
 * order (SQLite's ephemeral index order), one row per run of equal rows: the last one put, as
 * an index insert of an equal key replaces the one there. With an ORDER BY or a LIMIT the
 * compound's rows first go into a holding sorter in arrival order; then ORDER BY (terms are a
 * column number, or a name: an AS name of any arm, leftmost first, or the leftmost arm's column
 * name) sorts them, and OFFSET / LIMIT apply as they go out. Result names are the leftmost
 * arm's; the affinity a subquery's value takes is the rightmost arm's (sqlite3ExprAffinity of
 * a compound SELECT).
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

typedef struct {
    int ncols;                  /* the compound's column count (-1 until the first arm) */
    const char **names;         /* the leftmost arm's */
    idb_sql_bx **res;           /* the rightmost arm's */
} chain;

static int arm(idb_cg *g, chain *c, const idb_sql_select *s, idb_cg_dest *to)
{
    idb_cg_dest d = *to;

    d.res = NULL;
    d.names = NULL;
    d.nres = 0;
    if (idb_cg_select_arm(g, s, &d, 1))
        return g->rc;
    if (c->ncols >= 0 && d.nres != c->ncols)
        return idb_cg_error(g, IDB_SQL_ERROR, -1,
                            "SELECTs to the left and right of %s do not have the same number of result columns",
                            s->compound_op == IDB_SQL_COMPOUND_UNION_ALL ? "UNION ALL" : "UNION");
    if (c->ncols < 0) {
        c->ncols = d.nres;
        c->names = d.names;
    }
    c->res = d.res;
    to->aff = d.aff; /* MEM / SET passed through: the rightmost arm's */
    return 0;
}

/* Every row of chain s (its rightmost element) into to. */
static int run(idb_cg *g, chain *c, const idb_sql_select *s, idb_cg_dest *to)
{
    if (!s->prior)
        return arm(g, c, s, to);
    if (s->compound_op == IDB_SQL_COMPOUND_UNION_ALL) {
        if (run(g, c, s->prior, to))
            return g->rc;
        return arm(g, c, s, to);
    }
    if (s->compound_op != IDB_SQL_COMPOUND_UNION)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: INTERSECT / EXCEPT");
    /* UNION: the left side and this arm into a sorter keyed by every column */
    int u = idb_cg_cursor(g, IDB_VC_SORTER), at;
    idb_cg_dest ud;
    memset(&ud, 0, sizeof ud);
    ud.kind = IDB_CG_DEST_UNION;
    ud.cur = u;
    ud.ncols = to->ncols;
    at = idb_cg_op(g, IDB_OP_SorterOpen, u, 0, 0);
    if (run(g, c, s->prior, &ud) || arm(g, c, s, &ud))
        return g->rc;
    int n = c->ncols;
    char *desc = idb_cg_alloc(g, (size_t)n + 1);
    if (!desc)
        return g->rc;
    memset(desc, 'A', (size_t)n);
    g->p->curs[u].nkey = n;
    g->p->curs[u].npay = n;
    g->p->curs[u].desc = desc;
    idb_vop *o = idb_cg_at(g, at);
    o->p2 = n;
    o->p4.z = desc;
    idb_plan_describe(g, NULL, NULL, "USE TEMP B-TREE FOR UNION", g->depth);
    /* read back: a run of equal rows is one row, the last one put */
    int R = idb_cg_reg(g, n ? n : 1), P = idb_cg_reg(g, n ? n : 1), have = idb_cg_reg(g, 1);
    int top = idb_cg_label(g), differ = idb_cg_label(g), keep = idb_cg_label(g), done = idb_cg_label(g);
    int last = idb_cg_label(g);
    idb_cg_op(g, IDB_OP_Integer, 0, have, 0);
    idb_cg_op(g, IDB_OP_SorterSort, u, done, 0);
    idb_cg_here(g, top);
    idb_cg_op(g, IDB_OP_SorterData, u, R, 0);
    idb_cg_op(g, IDB_OP_IfNot, have, keep, 0);
    for (int i = 0; i < n; i++) {
        idb_vop *cmp = idb_cg_at(g, idb_cg_op(g, IDB_OP_Ne, R + i, P + i, differ));
        cmp->p5 = IDB_CMP_ONTRUE | IDB_CMP_NULLEQ;
    }
    idb_cg_op(g, IDB_OP_Goto, 0, keep, 0);
    idb_cg_here(g, differ);
    idb_cg_dest_put(g, to, P, n);
    idb_cg_here(g, keep);
    idb_cg_op(g, IDB_OP_Copy, R, P, n);
    idb_cg_op(g, IDB_OP_Integer, 1, have, 0);
    idb_cg_op(g, IDB_OP_SorterNext, u, top, 0);
    idb_cg_op(g, IDB_OP_IfNot, have, last, 0);
    idb_cg_dest_put(g, to, P, n);
    idb_cg_here(g, last);
    idb_cg_here(g, done);
    return g->rc;
}

/* The result column an ORDER BY term of the compound names (0-based), or -1. */
static int order_column(idb_cg *g, const idb_sql_select *s, const chain *c, const idb_sql_expr *e)
{
    const idb_sql_select *arms[512];
    int narms = 0;
    const idb_sql_expr *x = e;
    int sign = 1;

    while (x->kind == IDB_SQL_E_UNARY && (x->op == IDB_SQL_OP_POS || x->op == IDB_SQL_OP_NEG)) {
        if (x->op == IDB_SQL_OP_NEG)
            sign = -sign;
        x = x->left;
    }
    int f = idb_sql_fold_isnull(x) >= 0 ? idb_sql_fold_isnull(x) : idb_sql_fold_and(x);
    if (f >= 0) /* 0 or 1 to SQLite's parser (expr_bind.c) */
        return sign * f == 1 && c->ncols >= 1 ? 0 : -2;
    if (x->kind == IDB_SQL_E_INTEGER && x->text) {
        long long v = 0;
        for (const char *t = x->text; *t >= '0' && *t <= '9' && v < 100000; t++)
            v = v * 10 + (*t - '0');
        v *= sign;
        return v >= 1 && v <= c->ncols ? (int)(v - 1) : -2;
    }
    if (e->kind != IDB_SQL_E_ID || e->nnames != 1)
        return -1;
    for (const idb_sql_select *a = s; a && narms < 512; a = a->prior)
        arms[narms++] = a;
    for (int k = narms - 1; k >= 0; k--) { /* leftmost first: an AS name */
        const idb_sql_list *r = arms[k]->result;
        for (int j = 0; r && j < r->n && j < c->ncols; j++) {
            if (r->items[j].name.z && idb_sql_ieq(r->items[j].name.z, e->names[0].z))
                return j;
        }
    }
    for (int j = 0; j < c->ncols; j++) {
        if (c->names[j] && idb_sql_ieq(c->names[j], e->names[0].z))
            return j;
    }
    (void)g;
    return -1;
}

int idb_cg_compound(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d)
{
    idb_cg_scope sc;
    chain c = {-1, NULL, NULL};
    int hold = -1, end = idb_cg_label(g), rL = 0, at = 0;
    idb_cg_dest hd, *to = d;
    char buf[16];

    idb_cg_push(g, &sc, s->with); /* a WITH on a compound is the whole compound's */
    if (s->limit)
        rL = idb_cg_limit(g, s, end);
    if (s->order_by || s->limit) {
        hold = idb_cg_cursor(g, IDB_VC_SORTER);
        at = idb_cg_op(g, IDB_OP_SorterOpen, hold, 0, 0);
        idb_cg_at(g, at)->p4.z = "";
        memset(&hd, 0, sizeof hd);
        hd.kind = IDB_CG_DEST_ROWS;
        hd.cur = hold;
        hd.ncols = d->ncols;
        to = &hd;
    }
    if (idb_cg_compound_names(g, s)) /* a missing table of the rightmost arm is the one named */
        return idb_cg_pop(g, &sc);
    if (run(g, &c, s, to))
        return idb_cg_pop(g, &sc);
    if (to != d)
        d->aff = to->aff;
    if (g->depth == 0 && d->kind == IDB_CG_DEST_OUTPUT && !g->p->colnames) {
        g->p->colnames = c.names;
        g->p->ncolumns = c.ncols;
    }
    d->names = c.names;
    d->res = c.res;
    d->nres = c.ncols;
    if (d->kind == IDB_CG_DEST_MEM)
        d->aff = c.res && c.res[0] ? c.res[0]->aff : 0;
    if (d->kind == IDB_CG_DEST_SET) {
        d->aff = idb_sql_compare_affinity(c.res && c.res[0] ? c.res[0]->aff : 0, d->lhs_aff);
        if (d->affstr)
            d->affstr[0] = (char)(d->aff ? d->aff : IDB_SQL_AFF_BLOB);
    }
    if (hold >= 0) {
        int n = c.ncols, R = idb_cg_reg(g, n ? n : 1), src = hold;
        g->p->curs[hold].nkey = 0;
        g->p->curs[hold].npay = n;
        g->p->curs[hold].desc = "";
        if (s->order_by) { /* resolve the terms, then sort the held rows by them */
            int nk = s->order_by->n, K = idb_cg_reg(g, nk), o = idb_cg_cursor(g, IDB_VC_SORTER);
            int *col = idb_cg_alloc(g, sizeof *col * (size_t)(nk + 1));
            char *desc = idb_cg_alloc(g, (size_t)nk + 1);
            int top = idb_cg_label(g), none = idb_cg_label(g);
            if (!col || !desc)
                return idb_cg_pop(g, &sc);
            for (int i = 0; i < nk; i++) {
                col[i] = order_column(g, s, &c, s->order_by->items[i].expr);
                if (col[i] == -2)
                    return idb_cg_error(g, IDB_SQL_ERROR, -1,
                                        "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1,
                                        (i + 1) % 10 == 1 && (i + 1) % 100 != 11 ? "st"
                                        : (i + 1) % 10 == 2 && (i + 1) % 100 != 12 ? "nd"
                                        : (i + 1) % 10 == 3 && (i + 1) % 100 != 13 ? "rd" : "th",
                                        n),
                           idb_cg_pop(g, &sc);
                if (col[i] < 0) {
                    snprintf(buf, sizeof buf, "%d", i + 1);
                    return idb_cg_error(g, IDB_SQL_ERROR, -1, "%s%s ORDER BY term does not match any column in the result set",
                                        buf, (i + 1) % 10 == 1 && (i + 1) % 100 != 11 ? "st"
                                        : (i + 1) % 10 == 2 && (i + 1) % 100 != 12 ? "nd"
                                        : (i + 1) % 10 == 3 && (i + 1) % 100 != 13 ? "rd" : "th"),
                           idb_cg_pop(g, &sc);
                }
                desc[i] = s->order_by->items[i].sort == IDB_SQL_SORT_DESC ? 'D' : 'A';
            }
            g->p->curs[o].nkey = nk;
            g->p->curs[o].npay = n;
            g->p->curs[o].desc = desc;
            idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, o, nk, rL))->p4.z = desc;
            idb_cg_op(g, IDB_OP_SorterSort, hold, none, 0);
            idb_cg_here(g, top);
            idb_cg_op(g, IDB_OP_SorterData, hold, R, 0);
            for (int i = 0; i < nk; i++)
                idb_cg_op(g, IDB_OP_Copy, R + col[i], K + i, 1);
            idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterInsert, o, K, R))->p4.i = n;
            idb_cg_op(g, IDB_OP_SorterNext, hold, top, 0);
            idb_cg_here(g, none);
            idb_plan_describe(g, NULL, NULL, "USE TEMP B-TREE FOR ORDER BY", g->depth);
            src = o;
        }
        int top = idb_cg_label(g), next = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_SorterSort, src, end, 0);
        idb_cg_here(g, top);
        idb_cg_op(g, IDB_OP_SorterData, src, R, 0);
        if (rL)
            idb_cg_op(g, IDB_OP_IfPosDecr, rL + 1, next, 0);
        idb_cg_dest_put(g, d, R, n);
        if (rL)
            idb_cg_op(g, IDB_OP_DecrJumpZero, rL, end, 0);
        idb_cg_here(g, next);
        idb_cg_op(g, IDB_OP_SorterNext, src, top, 0);
    }
    idb_cg_here(g, end);
    return idb_cg_pop(g, &sc);
}
