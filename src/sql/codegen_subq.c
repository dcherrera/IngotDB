/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_subq.c
 * @brief Subqueries in expressions (codegen.h, spec v2 §23.3): scalar (SELECT ...), EXISTS and
 *        x [NOT] IN (SELECT ...), correlated or not.
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo None
 *
 * The binder calls idb_cg_subquery when it meets one; the SELECT is compiled there and then, as
 * a subroutine (Gosub / Return) skipped over by the code around it. It runs in a boundary
 * scope: a column of an outer query it reads is a parameter register, loaded by every call
 * site from the caller's own view of that column (its row, a GROUP BY group's saved values, or
 * the caller's own parameters). With no parameters the subquery is uncorrelated and runs once
 * per statement (OP_Once), as SQLite's sqlite3CodeSubselect does; otherwise on every call.
 *
 * Results (sqlite3CodeSubselect, sqlite3ExprCodeIN):
 * - scalar: column 0 of the first row (OFFSET applies), NULL when there is none; more than one
 *   column is "sub-select returns N columns - expected 1".
 * - EXISTS: 1 when there is a row, else 0.
 * - x IN (SELECT y ...): the subquery fills an ephemeral set first, with the comparison
 *   affinity of x and y (exprINAffinity) applied to each value, then x (that affinity applied)
 *   is looked up: found = 1; x NULL = NULL, unless the set is empty (0); not found = NULL when a
 *   NULL went into the set, else 0. NOT IN is the NOT of that.
 */
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

typedef struct {
    int kind;                   /* IDB_SQL_SUBQ_* */
    int entry;                  /* the subroutine's label */
    int ret;                    /* its return address */
    int result;                 /* scalar / EXISTS: the value; IN: hasnull (result + 1: nonempty) */
    int set;                    /* IN: the ephemeral set cursor */
    int aff;                    /* IN: the comparison affinity */
    int once;                   /* uncorrelated: the OP_Once flag */
    idb_cg_ref *params;
    int nparams;
} subq;

const idb_cg_ref *idb_cg_subquery_params(const idb_sql_bx *x, int *n)
{
    const subq *q = x->ext;

    *n = q ? q->nparams : 0;
    return q ? q->params : NULL;
}

int idb_cg_subquery(void *user, const idb_sql_expr *e, idb_sql_bx *x)
{
    idb_cg *g = user;
    idb_cg_scope w;
    idb_cg_dest d;
    subq *q = idb_cg_alloc(g, sizeof *q);
    int skip, stop;

    if (!q)
        return g->rc;
    if (g->depth >= 100) /* SQLite's resolver fails nested subqueries near this depth */
        return idb_cg_error(g, IDB_SQL_ERROR, (int)e->off, "unsupported: subqueries nested this deep");
    q->kind = x->sub;
    q->entry = idb_cg_label(g);
    q->ret = idb_cg_reg(g, 1);
    skip = idb_cg_label(g);
    stop = idb_cg_label(g);
    memset(&d, 0, sizeof d);
    d.ncols = 1;
    d.stop = stop;
    idb_cg_op(g, IDB_OP_Goto, 0, skip, 0);
    idb_cg_here(g, q->entry);
    switch (q->kind) {
    case IDB_SQL_SUBQ_SCALAR:
        q->result = idb_cg_reg(g, 1);
        idb_cg_op(g, IDB_OP_Null, 0, q->result, q->result);
        d.kind = IDB_CG_DEST_MEM;
        d.reg = q->result;
        break;
    case IDB_SQL_SUBQ_EXISTS:
        q->result = idb_cg_reg(g, 1);
        idb_cg_op(g, IDB_OP_Integer, 0, q->result, 0);
        d.kind = IDB_CG_DEST_EXISTS;
        d.reg = q->result;
        d.ncols = 0;
        break;
    default:
        q->result = idb_cg_reg(g, 2);
        q->set = idb_cg_cursor(g, IDB_VC_SET);
        g->p->curs[q->set].nkey = 1;
        idb_cg_op(g, IDB_OP_EphemOpen, q->set, 0, 0);
        idb_cg_op(g, IDB_OP_Integer, 0, q->result, 0);
        idb_cg_op(g, IDB_OP_Integer, 0, q->result + 1, 0);
        d.kind = IDB_CG_DEST_SET;
        d.reg = q->result;
        d.cur = q->set;
        d.lhs_aff = x->a ? x->a->aff : 0; /* the select makes it the comparison affinity */
        d.affstr = idb_cg_alloc(g, 2);
        if (d.affstr)
            d.affstr[0] = (char)IDB_SQL_AFF_BLOB;
        break;
    }
    idb_cg_push(g, &w, NULL);
    w.boundary = 1;
    g->depth++;
    idb_cg_select_to(g, e->select, &d);
    g->depth--;
    q->params = w.params;
    q->nparams = w.nparams;
    idb_cg_pop(g, &w);
    idb_cg_here(g, stop);
    idb_cg_op(g, IDB_OP_Return, q->ret, 0, 0);
    idb_cg_here(g, skip);
    if (g->rc)
        return g->rc;
    q->aff = d.aff;
    if (!q->nparams)
        q->once = idb_cg_reg(g, 1);
    x->ext = q;
    if (q->kind == IDB_SQL_SUBQ_SCALAR)
        x->aff = (uint8_t)d.aff; /* the result column's affinity (sqlite3ExprAffinity of a SELECT) */
    if (q->kind == IDB_SQL_SUBQ_IN)
        x->cmp_aff = (uint8_t)q->aff;
    return 0;
}

/* Load the parameters from the caller's view, then run the subroutine (once if uncorrelated). */
static void call(idb_cg *g, const subq *q)
{
    int after = idb_cg_label(g);

    if (q->once)
        idb_cg_op(g, IDB_OP_Once, q->once, after, 0);
    for (int k = 0; k < q->nparams; k++)
        idb_cg_column(g, q->params[k].cur, q->params[k].slot, q->params[k].reg, 0);
    idb_cg_op(g, IDB_OP_Gosub, q->ret, q->entry, 0);
    idb_cg_here(g, after);
}

void idb_cg_subquery_code(idb_cg *g, const idb_sql_bx *x, int target)
{
    const subq *q = x->ext;
    int rx, end, found, null;
    uint8_t aff;

    if (!q) {
        idb_cg_error(g, IDB_SQL_ERROR, (int)x->off, "internal error: an unbound subquery");
        return;
    }
    call(g, q);
    if (q->kind != IDB_SQL_SUBQ_IN) {
        idb_cg_op(g, IDB_OP_Copy, q->result, target, 1);
        return;
    }
    rx = idb_cg_reg(g, 1);
    end = idb_cg_label(g);
    found = idb_cg_label(g);
    null = idb_cg_label(g);
    idb_cg_expr(g, x->a, rx);
    aff = (uint8_t)q->aff;
    idb_cg_affinity(g, rx, 1, &aff, 2); /* as the set's keys took it */
    idb_cg_op(g, IDB_OP_NotNull, rx, found, 0);
    /* x is NULL: NULL, or FALSE when the set is empty */
    idb_cg_op(g, IDB_OP_If, q->result + 1, null, 0);
    idb_cg_op(g, IDB_OP_Integer, 0, target, 0);
    idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
    idb_cg_here(g, found);
    {
        int hit = idb_cg_label(g);
        idb_vop *f = idb_cg_at(g, idb_cg_op(g, IDB_OP_Found, q->set, hit, rx));
        f->p4.i = 1;
        idb_cg_op(g, IDB_OP_If, q->result, null, 0);
        idb_cg_op(g, IDB_OP_Integer, 0, target, 0);
        idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
        idb_cg_here(g, hit);
        idb_cg_op(g, IDB_OP_Integer, 1, target, 0);
        idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
    }
    idb_cg_here(g, null);
    idb_cg_op(g, IDB_OP_Null, 0, target, target);
    idb_cg_here(g, end);
}
