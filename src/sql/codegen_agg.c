/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_agg.c
 * @brief Aggregates (codegen.h, spec v2 §23.3): without GROUP BY, stepped in the loop body
 *        and output once; with GROUP BY, the rows go through a sorter keyed by the group terms
 *        and the groups are aggregated as they come back (SQLite's groupBySort path).
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo GROUP BY in index order (no sorter) when the access path gives it.
 *
 * Bare columns (read outside an aggregate's arguments) follow SQLite's updateAccumulator: they
 * are copied into accumulator registers on the first row of a group, or with a min() / max()
 * on the row the last one stepped took as its new extreme; the output reads those registers.
 * Identical aggregate calls share one accumulator (AggInfo dedup). The group sorter's record
 * is the group keys then every column the aggregate reads; ties keep the loop's order (the
 * sorter is stable), so a group's first row is its first row in loop order. Group keys compare
 * as IS (NULLs group together), with no affinity (1 and 1.0 are one group).
 */
#include <string.h>

#include "sql/codegen.h"

struct idb_cg_agg {
    idb_cg_output *o;
    const idb_sql_bx *const *group;
    int ngroup;
    const idb_sql_bx *having;
    int *canon;
    idb_cg_ref *cols;           /* every column of this scope the aggregate reads */
    int ncols, capcols;
    int *bare;                  /* the ones read outside aggregate arguments (index into cols) */
    int nbare;
    int acc;                    /* their accumulator registers */
    int hit;                    /* min() / max(): 1 = not a new extreme (0 = none) */
    int useflag;                /* no min() / max(): 1 once a group has its first row */
    int gsort, PL, PL2, prevK;  /* GROUP BY: the sorter, the record written and read, last keys */
};

typedef struct {
    idb_cg *g;
    idb_cg_agg *a;
    int bare;
} col_walk;

static int find_col(const idb_cg_agg *a, int cur, int slot)
{
    for (int i = 0; i < a->ncols; i++) {
        if (a->cols[i].cur == cur && a->cols[i].slot == slot)
            return i;
    }
    return -1;
}

static void add_col(void *user, int cur, int slot)
{
    col_walk *w = user;
    idb_cg_agg *a = w->a;
    int i;

    if (idb_cg_src_index(w->g, cur) < 0)
        return; /* an outer column: a parameter, the same on every row */
    i = find_col(a, cur, slot);
    if (i < 0) {
        if (a->ncols == a->capcols) {
            int cap = a->capcols ? a->capcols * 2 : 16;
            idb_cg_ref *n = idb_cg_alloc(w->g, sizeof *n * (size_t)cap);
            int *b = idb_cg_alloc(w->g, sizeof *b * (size_t)cap);
            if (!n || !b)
                return;
            if (a->ncols) {
                memcpy(n, a->cols, sizeof *n * (size_t)a->ncols);
                memcpy(b, a->bare, sizeof *b * (size_t)a->nbare);
            }
            a->cols = n;
            a->bare = b;
            a->capcols = cap;
        }
        i = a->ncols++;
        a->cols[i] = (idb_cg_ref){cur, slot, 0};
    }
    if (w->bare) {
        for (int k = 0; k < a->nbare; k++) {
            if (a->bare[k] == i)
                return;
        }
        a->bare[a->nbare++] = i;
    }
}

/* The same aggregate call (SQLite keeps one AggInfo function per distinct expression). */
static int agg_same(const idb_sql_bx *x, const idb_sql_bx *y)
{
    if (x->func != y->func || x->distinct != y->distinct || x->nargs != y->nargs)
        return 0;
    for (int i = 0; i < x->nargs; i++) {
        if (!idb_cg_same(x->args[i], y->args[i]))
            return 0;
    }
    return 1;
}

/* Read the columns in idx[0..n) through regs (map[i] -> base + i). */
static void set_map(idb_cg *g, idb_cg_agg *a, const int *idx, int n, int base, int all)
{
    idb_cg_scope *sc = g->sc;
    int m = all ? a->ncols : n;
    idb_cg_ref *map = idb_cg_alloc(g, sizeof *map * (size_t)(m + 1));

    if (!map)
        return;
    for (int i = 0; i < m; i++) {
        const idb_cg_ref *c = &a->cols[all ? i : idx[i]];
        map[i] = (idb_cg_ref){c->cur, c->slot, base + i};
    }
    sc->map = map;
    sc->nmap = m;
}

static void clear_map(idb_cg *g)
{
    g->sc->map = NULL;
    g->sc->nmap = 0;
}

idb_cg_agg *idb_cg_agg_begin(idb_cg *g, const idb_sql_bx *const *group, int ngroup, const idb_sql_bx *having,
                             idb_cg_output *o)
{
    idb_cg_scope *sc = g->sc;
    idb_cg_agg *a = idb_cg_alloc(g, sizeof *a);
    col_walk cw;
    int n = sc->b.naggs;

    if (!a)
        return NULL;
    a->o = o;
    a->group = group;
    a->ngroup = ngroup;
    a->having = having;
    /* the program's aggregate slots */
    sc->agg_base = g->p->naggs;
    sc->nagg_reg = n;
    sc->agg_reg = idb_cg_alloc(g, sizeof *sc->agg_reg * (size_t)(n + 1));
    a->canon = idb_cg_alloc(g, sizeof *a->canon * (size_t)(n + 1));
    const idb_sql_bx **all = idb_cg_alloc(g, sizeof *all * (size_t)(g->p->naggs + n + 1));
    if (!sc->agg_reg || !a->canon || !all)
        return NULL;
    if (g->p->naggs)
        memcpy(all, g->p->aggs, sizeof *all * (size_t)g->p->naggs);
    for (int i = 0; i < n; i++) {
        a->canon[i] = i;
        for (int j = 0; j < i && a->canon[i] == i; j++) {
            if (a->canon[j] == j && agg_same(sc->b.aggs[i], sc->b.aggs[j]))
                a->canon[i] = j;
        }
        sc->agg_reg[i] = a->canon[i] == i ? idb_cg_reg(g, 1) : sc->agg_reg[a->canon[i]];
        all[sc->agg_base + i] = sc->b.aggs[i];
    }
    g->p->aggs = all;
    g->p->naggs += n;
    /* the columns it reads */
    cw.g = g;
    cw.a = a;
    cw.bare = 0;
    for (int i = 0; i < ngroup; i++)
        idb_cg_walk_columns(group[i], 1, add_col, &cw);
    for (int i = 0; i < n; i++)
        idb_cg_walk_columns(sc->b.aggs[i], 1, add_col, &cw);
    cw.bare = 1;
    for (int i = 0; i < sc->nres; i++)
        idb_cg_walk_columns(sc->res[i], 0, add_col, &cw);
    idb_cg_walk_columns(having, 0, add_col, &cw);
    for (int i = 0; i < o->nkey; i++) {
        if (o->key_col[i] < 0)
            idb_cg_walk_columns(o->key[i], 0, add_col, &cw);
    }
    if (g->rc)
        return NULL;
    a->acc = idb_cg_reg(g, a->nbare ? a->nbare : 1);
    a->useflag = idb_cg_reg(g, 1);
    for (int i = 0; i < n; i++) {
        if (a->canon[i] == i)
            idb_cg_op(g, IDB_OP_AggReset, sc->agg_base + i, 0, 0);
    }
    idb_cg_op(g, IDB_OP_Null, 0, a->acc, a->acc + (a->nbare ? a->nbare - 1 : 0));
    idb_cg_op(g, IDB_OP_Integer, 0, a->useflag, 0);
    if (ngroup) {
        char *desc = idb_cg_alloc(g, (size_t)ngroup + 1);
        int npl = ngroup + a->ncols;
        if (!desc)
            return NULL;
        memset(desc, 'A', (size_t)ngroup);
        a->gsort = idb_cg_cursor(g, IDB_VC_SORTER);
        g->p->curs[a->gsort].nkey = ngroup;
        g->p->curs[a->gsort].npay = npl;
        g->p->curs[a->gsort].desc = desc;
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, a->gsort, ngroup, 0))->p4.z = desc;
        a->PL = idb_cg_reg(g, npl);
        a->PL2 = idb_cg_reg(g, npl);
        a->prevK = idb_cg_reg(g, ngroup);
        idb_plan_describe(g, NULL, NULL, "USE TEMP B-TREE FOR GROUP BY", g->depth);
    }
    return a;
}

/* Step every aggregate, then the bare columns (updateAccumulator). */
static void step(idb_cg *g, idb_cg_agg *a)
{
    idb_cg_scope *sc = g->sc;
    int skip = idb_cg_label(g), hit = 0;

    for (int i = 0; i < sc->b.naggs; i++) {
        const idb_sql_bx *x = sc->b.aggs[i];
        if (a->canon[i] != i)
            continue; /* the same call as an earlier one: one accumulator */
        int r = idb_cg_reg(g, x->nargs ? x->nargs : 1), op;
        for (int k = 0; k < x->nargs; k++)
            idb_cg_expr(g, x->args[k], r + k);
        op = idb_cg_op(g, IDB_OP_AggStep, r, x->nargs, sc->agg_base + i);
        if (a->nbare && x->func && (x->func->flags & IDB_SQL_FUNC_NEEDCOLL) && x->nargs == 1) {
            if (!hit)
                hit = idb_cg_reg(g, 1);
            idb_cg_at(g, op)->p4.i = hit;
        }
    }
    if (a->nbare) {
        idb_cg_op(g, IDB_OP_If, hit ? hit : a->useflag, skip, 0);
        for (int k = 0; k < a->nbare; k++) {
            const idb_cg_ref *c = &a->cols[a->bare[k]];
            idb_cg_column(g, c->cur, c->slot, a->acc + k, 0);
        }
    }
    idb_cg_here(g, skip);
    idb_cg_op(g, IDB_OP_Integer, 1, a->useflag, 0);
}

void idb_cg_agg_step(idb_cg *g, idb_cg_agg *a)
{
    if (!a->ngroup) {
        step(g, a);
        return;
    }
    for (int i = 0; i < a->ngroup; i++)
        idb_cg_expr(g, a->group[i], a->PL + i);
    for (int i = 0; i < a->ncols; i++)
        idb_cg_column(g, a->cols[i].cur, a->cols[i].slot, a->PL + a->ngroup + i, 0);
    idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterInsert, a->gsort, a->PL, a->PL))->p4.i = a->ngroup + a->ncols;
}

/* A group's output: finals, HAVING, the result row. */
static void output(idb_cg *g, idb_cg_agg *a, int skip)
{
    idb_cg_scope *sc = g->sc;
    idb_cg_output *o = a->o;

    for (int i = 0; i < sc->b.naggs; i++) {
        if (a->canon[i] == i)
            idb_cg_op(g, IDB_OP_AggFinal, sc->agg_base + i, sc->agg_reg[i], 0);
    }
    set_map(g, a, a->bare, a->nbare, a->acc, 0);
    if (a->having)
        idb_cg_if_false(g, a->having, skip, 1);
    for (int i = 0; i < o->n; i++)
        idb_cg_expr(g, sc->res[i], o->R + i);
    idb_cg_emit_row(g, o, skip);
    clear_map(g);
}

void idb_cg_agg_end(idb_cg *g, idb_cg_agg *a)
{
    idb_cg_scope *sc = g->sc;
    int sub, ret, top, changed, fresh, same, none;

    if (!a->ngroup) {
        int skip = idb_cg_label(g);
        output(g, a, skip);
        idb_cg_here(g, skip);
        return;
    }
    sub = idb_cg_label(g);
    ret = idb_cg_reg(g, 1);
    top = idb_cg_label(g);
    changed = idb_cg_label(g);
    fresh = idb_cg_label(g);
    same = idb_cg_label(g);
    none = idb_cg_label(g);
    int first = idb_cg_reg(g, 1);
    idb_cg_op(g, IDB_OP_Integer, 1, first, 0);
    idb_cg_op(g, IDB_OP_SorterSort, a->gsort, none, 0);
    idb_cg_here(g, top);
    idb_cg_op(g, IDB_OP_SorterData, a->gsort, a->PL2, 0);
    set_map(g, a, NULL, 0, a->PL2 + a->ngroup, 1);
    idb_cg_op(g, IDB_OP_If, first, fresh, 0);
    for (int i = 0; i < a->ngroup; i++) {
        idb_vop *c = idb_cg_at(g, idb_cg_op(g, IDB_OP_Ne, a->PL2 + i, a->prevK + i, changed));
        c->p5 = IDB_CMP_ONTRUE | IDB_CMP_NULLEQ;
    }
    idb_cg_op(g, IDB_OP_Goto, 0, same, 0);
    idb_cg_here(g, changed);
    idb_cg_op(g, IDB_OP_Gosub, ret, sub, 0);
    for (int i = 0; i < sc->b.naggs; i++) {
        if (a->canon[i] == i)
            idb_cg_op(g, IDB_OP_AggReset, sc->agg_base + i, 0, 0);
    }
    idb_cg_op(g, IDB_OP_Integer, 0, a->useflag, 0);
    idb_cg_here(g, fresh);
    idb_cg_op(g, IDB_OP_Integer, 0, first, 0);
    idb_cg_op(g, IDB_OP_Copy, a->PL2, a->prevK, a->ngroup);
    idb_cg_here(g, same);
    step(g, a);
    idb_cg_op(g, IDB_OP_SorterNext, a->gsort, top, 0);
    clear_map(g);
    idb_cg_op(g, IDB_OP_Gosub, ret, sub, 0); /* the last group */
    idb_cg_op(g, IDB_OP_Goto, 0, none, 0);
    /* the output subroutine */
    idb_cg_here(g, sub);
    {
        int skip = idb_cg_label(g);
        output(g, a, skip);
        idb_cg_here(g, skip);
        idb_cg_op(g, IDB_OP_Return, ret, 0, 0);
    }
    idb_cg_here(g, none);
}
