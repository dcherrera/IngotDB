/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file plan.c
 * @brief The single-table access path (spec v2 §23.3, codegen.h): WHERE terms split on AND,
 *        classified, and ranked rowid = > unique index all = > index with the longest =
 *        prefix then one range > rowid range > full scan (ties: the index made first).
 *
 * @status Complete for one table.
 * @issues None
 * @todo Phase 15: IN terms, index order for ORDER BY, the inner loops of joins.
 *
 * A term is usable when one side is a column of the table and the other is constant (no
 * columns, no non-deterministic calls; parameters allowed), and the comparison's affinity is
 * the column's (or both are numeric, or neither converts): then the key, given that affinity,
 * orders in the index exactly as the comparison does. Seeks are conservative (vdbe_cursor.c)
 * and the loop body still tests the whole WHERE, so the plan changes speed, and which seek key
 * expressions run before the first row (as in SQLite), never which rows match.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

typedef struct {
    int col;                /* declared column, or -1 the rowid */
    int op;                 /* IDB_SQL_CMP_EQ / LT / LE / GT / GE */
    const idb_sql_bx *val;
    int aff;                /* the comparison's affinity */
} term;

#define MAX_TERMS 64

static int flip(int op)
{
    switch (op) {
    case IDB_SQL_CMP_LT: return IDB_SQL_CMP_GT;
    case IDB_SQL_CMP_LE: return IDB_SQL_CMP_GE;
    case IDB_SQL_CMP_GT: return IDB_SQL_CMP_LT;
    case IDB_SQL_CMP_GE: return IDB_SQL_CMP_LE;
    default: return op;
    }
}

/* The column a bound node reads directly, or -2 (-1 = the rowid; the IPK column is the rowid). */
static int column_of(const idb_cg *g, const idb_sql_bx *e)
{
    if (!e || e->kind != IDB_SQL_BX_COLUMN || e->opaque)
        return -2;
    if (e->index == IDB_CG_ROWID_SLOT || e->index == g->ti.ipk)
        return -1;
    return e->index >= 0 && e->index < g->ti.ncols ? e->index : -2;
}

static int col_aff(const idb_cg *g, int col)
{
    return col < 0 ? IDB_SQL_AFF_INTEGER : g->ti.cols[col].aff;
}

/* The comparison orders like the column's stored keys (see the file comment). */
static int aff_ok(int col_aff, int cmp_aff)
{
    if (cmp_aff == col_aff)
        return 1;
    if (idb_sql_aff_is_numeric(col_aff) && idb_sql_aff_is_numeric(cmp_aff))
        return 1;
    return col_aff <= IDB_SQL_AFF_BLOB && cmp_aff <= IDB_SQL_AFF_BLOB;
}

static void add(const idb_cg *g, term *t, int *n, int col, int op, const idb_sql_bx *val, int aff)
{
    if (*n >= MAX_TERMS || !val->constant || !aff_ok(col_aff(g, col), aff))
        return;
    t[(*n)++] = (term){col, op, val, aff};
}

static void collect(const idb_cg *g, const idb_sql_bx *e, term *t, int *n)
{
    int c;

    if (!e || e->opaque)
        return;
    if (e->kind == IDB_SQL_BX_AND) {
        if (e->c && e->c != e) {
            collect(g, e->c, t, n);
        } else {
            collect(g, e->a, t, n);
            collect(g, e->b, t, n);
        }
        return;
    }
    if (e->kind == IDB_SQL_BX_COMPARE && !e->nulleq && e->sub != IDB_SQL_CMP_NE) {
        if ((c = column_of(g, e->a)) >= -1)
            add(g, t, n, c, e->sub, e->b, e->cmp_aff);
        else if ((c = column_of(g, e->b)) >= -1)
            add(g, t, n, c, flip(e->sub), e->a, e->cmp_aff);
        return;
    }
    if (e->kind == IDB_SQL_BX_BETWEEN && (c = column_of(g, e->a)) >= -1) {
        add(g, t, n, c, IDB_SQL_CMP_GE, e->b, e->cmp_aff);
        add(g, t, n, c, IDB_SQL_CMP_LE, e->c, e->cmp_aff2);
    }
}

static const term *find(const term *t, int n, int col, int eq)
{
    for (int i = 0; i < n; i++) {
        if (t[i].col == col && (t[i].op == IDB_SQL_CMP_EQ) == eq)
            return &t[i];
    }
    return NULL;
}

/* The range bounds on col: lo (>, >=) and hi (<, <=). */
static void range_of(const term *t, int n, int col, const term **lo, const term **hi)
{
    *lo = *hi = NULL;
    for (int i = 0; i < n; i++) {
        if (t[i].col != col)
            continue;
        if ((t[i].op == IDB_SQL_CMP_GT || t[i].op == IDB_SQL_CMP_GE) && !*lo)
            *lo = &t[i];
        if ((t[i].op == IDB_SQL_CMP_LT || t[i].op == IDB_SQL_CMP_LE) && !*hi)
            *hi = &t[i];
    }
}

void idb_plan_choose(idb_cg *g, const idb_sql_bx *where, idb_plan *pl)
{
    term t[MAX_TERMS];
    const term *lo, *hi, *x;
    int n = 0, best = -1, best_eq = -1, best_range = 0, best_unique_all = 0;

    memset(pl, 0, sizeof *pl);
    pl->kind = IDB_PLAN_SCAN;
    if (!where || (g->flags & IDB_SQL_PLAN_SCAN) || !g->have_table)
        return;
    collect(g, where, t, &n);
    if ((x = find(t, n, -1, 1)) != NULL) {
        pl->kind = IDB_PLAN_ROWID_EQ;
        pl->eq[0] = x->val;
        return;
    }
    for (int i = 0; i < g->ti.nidx; i++) {
        const idb_sql_idxinfo *ix = &g->ti.idx[i];
        int neq = 0, range = 0, unique_all;
        while (neq < ix->ncols) {
            int col = ix->scols[neq] == 0 ? -1 : ix->scols[neq] - 1;
            if (!find(t, n, col, 1))
                break;
            neq++;
        }
        if (neq < ix->ncols) {
            int col = ix->scols[neq] == 0 ? -1 : ix->scols[neq] - 1;
            range_of(t, n, col, &lo, &hi);
            range = lo || hi;
        }
        unique_all = ix->unique && neq == ix->ncols;
        if (!neq && !range)
            continue;
        if (best < 0 || (unique_all && !best_unique_all) ||
            (unique_all == best_unique_all && (neq > best_eq || (neq == best_eq && range > best_range)))) {
            best = i;
            best_eq = neq;
            best_range = range;
            best_unique_all = unique_all;
        }
    }
    if (best >= 0) {
        const idb_sql_idxinfo *ix = &g->ti.idx[best];
        pl->kind = IDB_PLAN_INDEX;
        pl->index = ix;
        pl->neq = best_eq;
        for (int k = 0; k < best_eq; k++) {
            int col = ix->scols[k] == 0 ? -1 : ix->scols[k] - 1;
            x = find(t, n, col, 1);
            pl->eq[k] = x->val;
            pl->key_aff[k] = x->aff;
        }
        if (best_range) {
            int col = ix->scols[best_eq] == 0 ? -1 : ix->scols[best_eq] - 1;
            range_of(t, n, col, &lo, &hi);
            if (lo)
                pl->lo = lo->val, pl->lo_aff = lo->aff, pl->range |= 1;
            if (hi)
                pl->hi = hi->val, pl->hi_aff = hi->aff, pl->range |= 2, pl->hi_incl = hi->op == IDB_SQL_CMP_LE;
        }
        return;
    }
    range_of(t, n, -1, &lo, &hi);
    if (lo || hi) {
        pl->kind = IDB_PLAN_ROWID_RANGE;
        if (lo)
            pl->lo = lo->val, pl->lo_aff = IDB_SQL_AFF_INTEGER, pl->range |= 1;
        if (hi)
            pl->hi = hi->val, pl->hi_aff = IDB_SQL_AFF_INTEGER, pl->range |= 2, pl->hi_incl = hi->op == IDB_SQL_CMP_LE;
    }
}

/* r[reg] = v with affinity aff applied (the key a seek compares with). */
static void key(idb_cg *g, const idb_sql_bx *v, int reg, int aff)
{
    char *a;

    idb_cg_expr(g, v, reg);
    if (aff <= IDB_SQL_AFF_BLOB)
        return;
    a = idb_sql_arena_alloc(&g->p->arena, 2);
    if (!a) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return;
    }
    a[0] = (char)aff;
    a[1] = 0;
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Affinity, reg, 1, 0));
    o->p4.z = a;
    o->p5 = 1; /* the comparison's affinity: REAL does not round an INTEGER key */
}

void idb_plan_begin(idb_cg *g, const idb_plan *pl, int done, int *next, int *body)
{
    idb_vcursor_def *c = &g->p->curs[g->cur];
    int hi = 0, nhi = 0;

    *next = idb_cg_label(g);
    *body = idb_cg_label(g);
    if (pl->kind == IDB_PLAN_INDEX) {
        c->index = pl->index->name;
        c->nidx = pl->index->ncols;
        c->idx_cols = pl->index->scols;
    }
    switch (pl->kind) {
    case IDB_PLAN_ROWID_EQ: {
        int r = idb_cg_reg(g, 1);
        idb_cg_expr(g, pl->eq[0], r);
        idb_cg_op(g, IDB_OP_SeekRowid, g->cur, done, r);
        idb_cg_here(g, *body);
        return; /* one row: no loop */
    }
    case IDB_PLAN_ROWID_RANGE:
    case IDB_PLAN_INDEX: {
        int neq = pl->kind == IDB_PLAN_INDEX ? pl->neq : 0;
        int r = idb_cg_reg(g, neq + 1);
        for (int k = 0; k < neq; k++)
            key(g, pl->eq[k], r + k, pl->key_aff[k]);
        if (pl->range & 1)
            key(g, pl->lo, r + neq, pl->lo_aff);
        if (pl->range & 2) {
            hi = idb_cg_reg(g, neq + 1);
            if (neq)
                idb_cg_op(g, IDB_OP_Copy, r, hi, neq);
            key(g, pl->hi, hi + neq, pl->hi_aff);
            nhi = neq + 1;
        } else if (neq) {
            hi = r;
            nhi = neq;
        }
        int nlo = neq + ((pl->range & 1) != 0);
        if (nlo)
            idb_cg_at(g, idb_cg_op(g, IDB_OP_SeekGE, g->cur, done, r))->p4.i = nlo;
        else
            idb_cg_op(g, IDB_OP_Rewind, g->cur, done, 0);
        break;
    }
    default:
        idb_cg_op(g, IDB_OP_Rewind, g->cur, done, 0);
        break;
    }
    idb_cg_here(g, *body);
    if (nhi) {
        int a = idb_cg_op(g, IDB_OP_IdxEnd, g->cur, done, hi);
        idb_vop *o = idb_cg_at(g, a);
        o->p4.i = nhi;
        o->p5 = (pl->range & 2) ? !pl->hi_incl : 0;
    }
}

void idb_plan_end(idb_cg *g, const idb_plan *pl, int next, int body)
{
    idb_cg_here(g, next);
    if (pl->kind != IDB_PLAN_ROWID_EQ)
        idb_cg_op(g, IDB_OP_Next, g->cur, body, 0);
}

void idb_plan_describe(idb_cg *g, const idb_plan *pl, const char *extra)
{
    char line[512];
    size_t n = 0, old = g->p->plan ? strlen(g->p->plan) : 0;
    const char *t = g->have_table ? g->ti.name : "";

    line[0] = 0;
    if (!extra) {
        switch (pl->kind) {
        case IDB_PLAN_ROWID_EQ:
            n = (size_t)snprintf(line, sizeof line, "SEARCH %s USING INTEGER PRIMARY KEY (rowid=?)", t);
            break;
        case IDB_PLAN_ROWID_RANGE:
            n = (size_t)snprintf(line, sizeof line, "SEARCH %s USING INTEGER PRIMARY KEY (%s%s%s)", t,
                                 pl->range & 1 ? "rowid>?" : "", pl->range == 3 ? " AND " : "",
                                 pl->range & 2 ? "rowid<?" : "");
            break;
        case IDB_PLAN_INDEX:
            n = (size_t)snprintf(line, sizeof line, "SEARCH %s USING INDEX %s (", t, pl->index->name);
            for (int k = 0; k < pl->neq + (pl->range != 0) && n < sizeof line; k++) {
                int s = pl->index->scols[k];
                const char *cn = s == 0 ? "rowid" : g->ti.cols[s - 1].name;
                const char *op = k < pl->neq ? "=?" : pl->range == 1 ? ">?" : pl->range == 2 ? "<?" : ">? AND <?";
                n += (size_t)snprintf(line + n, sizeof line - n, "%s%s%s", k ? " AND " : "", cn, op);
            }
            if (n < sizeof line)
                n += (size_t)snprintf(line + n, sizeof line - n, ")");
            break;
        default:
            n = (size_t)snprintf(line, sizeof line, "SCAN %s", t);
            break;
        }
    } else {
        n = (size_t)snprintf(line, sizeof line, "%s", extra);
    }
    if (n >= sizeof line)
        n = sizeof line - 1;
    char *p = realloc(g->p->plan, old + n + 2);
    if (!p) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return;
    }
    memcpy(p + old, line, n);
    p[old + n] = '\n';
    p[old + n + 1] = 0;
    g->p->plan = p;
}
