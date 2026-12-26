/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_select.c
 * @brief SELECT and VALUES to VM code (codegen.h): one table or none, WHERE, DISTINCT,
 *        aggregates without GROUP BY, ORDER BY through a sorter (a top-N cut under LIMIT),
 *        LIMIT / OFFSET.
 *
 * @status Complete for Phase 14b.
 * @issues None
 * @todo Phase 15: GROUP BY / HAVING, joins, compounds, subqueries, index order for ORDER BY.
 *
 * Names are resolved in SQLite's order (resolveSelectStep): LIMIT / OFFSET (no names), the
 * result columns, WHERE (result aliases visible when no column has the name), then ORDER BY
 * (an alias first, then a column number, then an expression; an expression equal to a result
 * column reuses that column's value). Every expression is evaluated per row, as SQLite's code
 * does for these shapes; seek keys are evaluated once before the loop (plan.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

typedef struct {
    int R, n;           /* result registers */
    int distinct;       /* ephemeral set cursor, -1 none */
    int sorter;         /* sorter cursor, -1 none */
    int nkey;
    const idb_sql_bx **key; /* ORDER BY expressions (key_col < 0) */
    int *key_col;       /* ORDER BY term = result column k, else -1 */
    int K;              /* key registers */
    int rL;             /* LIMIT (rL + 1 = OFFSET), 0 = none */
    int done;
} output;

/* "1st", "2nd", "3rd", "4th", ... "11th", "21st" (SQLite's %r). */
static const char *ordinal(int n, char *buf, size_t cap)
{
    const char *suf = "th";
    int m = n % 100;

    if (m < 11 || m > 13) {
        if (n % 10 == 1)
            suf = "st";
        else if (n % 10 == 2)
            suf = "nd";
        else if (n % 10 == 3)
            suf = "rd";
    }
    snprintf(buf, cap, "%d%s", n, suf);
    return buf;
}

/* The integer an ORDER BY term is (sqlite3ExprIsInteger: an integer literal, + / - of one,
 * fitting 32 bits); 0 = not one. */
static int term_integer(const idb_sql_expr *e, int *v)
{
    int sign = 1;
    long long x = 0;

    while (e && e->kind == IDB_SQL_E_UNARY && (e->op == IDB_SQL_OP_POS || e->op == IDB_SQL_OP_NEG)) {
        if (e->op == IDB_SQL_OP_NEG)
            sign = -sign;
        e = e->left;
    }
    if (!e || e->kind != IDB_SQL_E_INTEGER || !e->text)
        return 0;
    const char *t = e->text;
    if (t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        for (t += 2; *t; t++) {
            int d = *t <= '9' ? *t - '0' : (*t | 32) - 'a' + 10;
            x = x * 16 + d;
            if (x > 0x7fffffff)
                return 0;
        }
    } else {
        for (; *t; t++) {
            x = x * 10 + (*t - '0');
            if (x > 0x80000000LL)
                return 0;
        }
    }
    x *= sign;
    if (x > 0x7fffffff || x < -0x80000000LL)
        return 0;
    *v = (int)x;
    return 1;
}

/* LIMIT / OFFSET into r[rL], r[rL + 1] (bound with no names in scope). */
static int code_limit(idb_cg *g, const idb_sql_select *s, int end)
{
    idb_sql_bx *lim = NULL, *off = NULL;
    int have = g->have_table, alias = g->alias_ok, rL;

    if (!s->limit)
        return 0;
    g->have_table = 0;
    g->alias_ok = 0;
    idb_cg_bind(g, s->limit, 0, &lim);
    if (s->offset)
        idb_cg_bind(g, s->offset, 0, &off);
    g->have_table = have;
    g->alias_ok = alias;
    if (g->rc)
        return 0;
    rL = idb_cg_reg(g, 2);
    idb_cg_expr(g, lim, rL);
    idb_cg_op(g, IDB_OP_LimitPrep, rL, 0, 0);
    if (off) {
        idb_cg_expr(g, off, rL + 1);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_LimitPrep, rL + 1, 0, 0))->p5 = 1;
    } else {
        idb_cg_op(g, IDB_OP_Integer, 0, rL + 1, 0);
    }
    idb_cg_op(g, IDB_OP_IfZero, rL, end, 0);
    return rL;
}

/* The column a result expression names when it is a plain column (SQLite's short names). */
static const char *column_name(idb_cg *g, const idb_sql_bx *x)
{
    if (!x || x->kind != IDB_SQL_BX_COLUMN || x->index >= IDB_CG_ALIAS_SLOT)
        return NULL;
    if (x->index == IDB_CG_ROWID_SLOT)
        return g->ti.ipk >= 0 ? g->ti.cols[g->ti.ipk].name : "rowid";
    return g->ti.cols[x->index].name;
}

static idb_sql_bx *star_column(idb_cg *g, int j)
{
    idb_sql_bx *x = idb_sql_arena_alloc(&g->p->arena, sizeof *x);

    if (!x) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return NULL;
    }
    memset(x, 0, sizeof *x);
    x->kind = IDB_SQL_BX_COLUMN;
    x->index = j;
    x->aff = (uint8_t)(j == g->ti.ipk ? IDB_SQL_AFF_INTEGER : g->ti.cols[j].aff);
    return x;
}

/* Bind the result list (expanding * and t.*) into g->res / g->p->colnames. */
static int bind_results(idb_cg *g, const idb_sql_list *list)
{
    int n = 0, cap = 0;

    for (int i = 0; i < list->n; i++) {
        const idb_sql_expr *e = list->items[i].expr;
        cap += e->kind == IDB_SQL_E_STAR ? (g->have_table ? g->ti.ncols : 1) : 1;
    }
    g->res = idb_sql_arena_alloc(&g->p->arena, sizeof *g->res * (size_t)(cap + 1));
    g->p->colnames = idb_sql_arena_alloc(&g->p->arena, sizeof *g->p->colnames * (size_t)(cap + 1));
    int *item_of = idb_sql_arena_alloc(&g->p->arena, sizeof *item_of * (size_t)(cap + 1));
    if (!g->res || !g->p->colnames || !item_of)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    g->result = NULL; /* aliases are not visible inside the result list */
    for (int i = 0; i < list->n && !g->rc; i++) {
        const idb_sql_item *it = &list->items[i];
        const idb_sql_expr *e = it->expr;

        if (e->kind == IDB_SQL_E_STAR) {
            if (!g->have_table)
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "no tables specified");
            if (e->nnames >= 1 && !idb_sql_ieq(e->names[e->nnames - 1].z, g->tname))
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s", e->names[e->nnames - 1].z);
            for (int j = 0; j < g->ti.ncols; j++) {
                g->res[n] = star_column(g, j);
                g->p->colnames[n] = g->ti.cols[j].name;
                item_of[n++] = -1;
            }
            continue;
        }
        if (idb_cg_bind(g, e, 1, &g->res[n]))
            return g->rc;
        if (it->name.z)
            g->p->colnames[n] = idb_cg_str(g, it->name.z, strlen(it->name.z));
        else if (column_name(g, g->res[n]))
            g->p->colnames[n] = column_name(g, g->res[n]);
        else
            g->p->colnames[n] = idb_cg_str(g, g->sql + it->span.off, it->span.len);
        item_of[n++] = i;
    }
    g->nres = n;
    g->p->ncolumns = n;
    /* aliases (WHERE, ORDER BY) look up result items by alias: keep a list aligned with res */
    idb_sql_list *al = idb_sql_arena_alloc(&g->p->arena, sizeof *al);
    idb_sql_item *items = idb_sql_arena_alloc(&g->p->arena, sizeof *items * (size_t)(n + 1));
    if (!al || !items)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    memset(items, 0, sizeof *items * (size_t)(n + 1));
    for (int k = 0; k < n; k++) {
        if (item_of[k] >= 0)
            items[k] = list->items[item_of[k]];
    }
    al->n = al->cap = n;
    al->items = items;
    g->result = al;
    return g->rc;
}

/* ORDER BY: each term as a result column or an expression (resolveOrderGroupBy). */
static int bind_order(idb_cg *g, const idb_sql_list *ob, output *o, char **desc)
{
    char buf[16];

    o->nkey = ob->n;
    o->key = idb_sql_arena_alloc(&g->p->arena, sizeof *o->key * (size_t)(ob->n + 1));
    o->key_col = idb_sql_arena_alloc(&g->p->arena, sizeof *o->key_col * (size_t)(ob->n + 1));
    *desc = idb_sql_arena_alloc(&g->p->arena, (size_t)ob->n + 1);
    if (!o->key || !o->key_col || !*desc)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    for (int i = 0; i < ob->n && !g->rc; i++) {
        const idb_sql_item *it = &ob->items[i];
        const idb_sql_expr *e = it->expr;
        int k = -1, v;

        (*desc)[i] = it->sort == IDB_SQL_SORT_DESC ? 'D' : 'A';
        o->key[i] = NULL;
        if (e->kind == IDB_SQL_E_ID && e->nnames == 1) {
            for (int j = 0; j < g->nres && k < 0; j++) {
                const char *as = g->result->items[j].name.z;
                if (as && idb_sql_ieq(as, e->names[0].z))
                    k = j;
            }
        }
        if (k < 0 && term_integer(e, &v)) {
            if (v < 1 || v > g->nres)
                return idb_cg_error(g, IDB_SQL_ERROR, -1,
                                    "%s ORDER BY term out of range - should be between 1 and %d",
                                    ordinal(i + 1, buf, sizeof buf), g->nres);
            k = v - 1;
        }
        if (k < 0) {
            idb_sql_bx *x;
            if (idb_cg_bind(g, e, 1, &x))
                return g->rc;
            for (int j = 0; j < g->nres; j++) {
                if (idb_cg_same(x, g->res[j]))
                    k = j; /* the last equal one, as SQLite's loop */
            }
            o->key[i] = x;
        }
        o->key_col[i] = k;
    }
    (*desc)[ob->n] = 0;
    return g->rc;
}

/* The same aggregate call (SQLite keeps one AggInfo function per distinct expression). */
static int agg_same(const idb_sql_bx *a, const idb_sql_bx *b)
{
    if (a->func != b->func || a->distinct != b->distinct || a->nargs != b->nargs)
        return 0;
    for (int i = 0; i < a->nargs; i++) {
        if (!idb_cg_same(a->args[i], b->args[i]))
            return 0;
    }
    return 1;
}

/* What one row does once its results are in R: DISTINCT, then the sorter or the output. */
static void emit_row(idb_cg *g, output *o, int skip)
{
    if (o->distinct >= 0) {
        idb_vop *f = idb_cg_at(g, idb_cg_op(g, IDB_OP_Found, o->distinct, skip, o->R));
        f->p4.i = o->n;
        idb_cg_op(g, IDB_OP_EphemInsert, o->distinct, o->R, o->n);
    }
    if (o->sorter >= 0) {
        for (int i = 0; i < o->nkey; i++) {
            if (o->key_col[i] >= 0)
                idb_cg_op(g, IDB_OP_Copy, o->R + o->key_col[i], o->K + i, 1);
            else
                idb_cg_expr(g, o->key[i], o->K + i);
        }
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterInsert, o->sorter, o->K, o->R))->p4.i = o->n;
        return;
    }
    if (o->rL)
        idb_cg_op(g, IDB_OP_IfPosDecr, o->rL + 1, skip, 0);
    idb_cg_op(g, IDB_OP_ResultRow, o->R, o->n, 0);
    if (o->rL)
        idb_cg_op(g, IDB_OP_DecrJumpZero, o->rL, o->done, 0);
}

/* After the loop: read the sorter back through OFFSET and LIMIT. */
static void emit_sorted(idb_cg *g, output *o, int end)
{
    int top = idb_cg_label(g), next = idb_cg_label(g);

    if (o->sorter < 0)
        return;
    idb_cg_op(g, IDB_OP_SorterSort, o->sorter, end, 0);
    idb_cg_here(g, top);
    idb_cg_op(g, IDB_OP_SorterData, o->sorter, o->R, 0);
    if (o->rL)
        idb_cg_op(g, IDB_OP_IfPosDecr, o->rL + 1, next, 0);
    idb_cg_op(g, IDB_OP_ResultRow, o->R, o->n, 0);
    if (o->rL)
        idb_cg_op(g, IDB_OP_DecrJumpZero, o->rL, end, 0);
    idb_cg_here(g, next);
    idb_cg_op(g, IDB_OP_SorterNext, o->sorter, top, 0);
}

static void open_output(idb_cg *g, output *o, int distinct, const char *desc, int end)
{
    o->distinct = -1;
    o->sorter = -1;
    o->done = end;
    if (distinct) {
        o->distinct = idb_cg_cursor(g, IDB_VC_SET);
        g->p->curs[o->distinct].nkey = o->n;
        idb_cg_op(g, IDB_OP_EphemOpen, o->distinct, 0, 0);
    }
    if (o->nkey) {
        o->sorter = idb_cg_cursor(g, IDB_VC_SORTER);
        g->p->curs[o->sorter].nkey = o->nkey;
        g->p->curs[o->sorter].npay = o->n;
        g->p->curs[o->sorter].desc = desc;
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, o->sorter, o->nkey, o->rL))->p4.z = desc;
        o->K = idb_cg_reg(g, o->nkey);
        o->done = end; /* unused with a sorter: the read-back loop applies LIMIT */
    }
}

static int compile_values(idb_cg *g, const idb_sql_select *s)
{
    output o;
    char *desc = NULL;
    int end = idb_cg_label(g), n = s->nrows ? s->rows[0]->n : 0;
    char name[32];

    memset(&o, 0, sizeof o);
    g->p->colnames = idb_sql_arena_alloc(&g->p->arena, sizeof *g->p->colnames * (size_t)(n + 1));
    g->res = idb_sql_arena_alloc(&g->p->arena, sizeof *g->res * (size_t)(n + 1));
    if (!g->p->colnames || !g->res)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    for (int j = 0; j < n; j++) {
        snprintf(name, sizeof name, "column%d", j + 1);
        g->p->colnames[j] = idb_cg_str(g, name, strlen(name));
        g->res[j] = NULL;
    }
    g->p->ncolumns = n;
    g->nres = n;
    o.n = n;
    o.R = idb_cg_reg(g, n);
    o.rL = code_limit(g, s, end);
    if (s->order_by) {
        idb_sql_list empty = {0};
        g->result = &empty; /* VALUES columns have no AS names */
        bind_order(g, s->order_by, &o, &desc);
        g->result = NULL;
    }
    /* every row's expressions are bound before any code runs */
    idb_sql_bx **vals = idb_sql_arena_alloc(&g->p->arena, sizeof *vals * (size_t)(s->nrows * (n ? n : 1) + 1));
    if (!vals)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    for (int r = 0; r < s->nrows && !g->rc; r++) {
        if (s->rows[r]->n != n)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "all VALUES must have the same number of terms");
        for (int j = 0; j < n && !g->rc; j++)
            idb_cg_bind(g, s->rows[r]->items[j].expr, 0, &vals[r * n + j]);
    }
    if (g->rc)
        return g->rc;
    open_output(g, &o, 0, desc, end);
    for (int r = 0; r < s->nrows && !g->rc; r++) {
        int skip = idb_cg_label(g);
        for (int j = 0; j < n; j++)
            idb_cg_expr(g, vals[r * n + j], o.R + j);
        emit_row(g, &o, skip);
        idb_cg_here(g, skip);
    }
    emit_sorted(g, &o, end);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_select(idb_cg *g, const idb_sql_select *s)
{
    output o;
    idb_plan pl;
    idb_sql_bx *where = NULL;
    char *desc = NULL;
    int end, done, next, body, agg, pseudo = -1, table_cur = -1, *canon = NULL;

    if (s->prior)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: compound SELECT");
    if (s->is_values)
        return compile_values(g, s);
    if (s->from && s->from->n > 0) {
        const idb_sql_src_item *it = &s->from->items[0];
        if (s->from->n > 1 || it->subquery || it->nested || it->has_args)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this FROM clause");
        if (idb_cg_table(g, &it->schema, &it->table, &it->alias, 0))
            return g->rc;
        table_cur = g->cur = idb_cg_cursor(g, IDB_VC_TABLE);
        g->p->curs[g->cur].table = g->ti.name;
        g->p->curs[g->cur].ncols = g->ti.ncols + 1;
    }
    memset(&o, 0, sizeof o);
    end = idb_cg_label(g);
    done = idb_cg_label(g);
    o.rL = code_limit(g, s, end);
    if (bind_results(g, s->result))
        return g->rc;
    g->alias_ok = 1;
    if (s->where && idb_cg_bind(g, s->where, 0, &where))
        return g->rc;
    if (s->order_by && bind_order(g, s->order_by, &o, &desc))
        return g->rc;
    g->alias_ok = 0;
    agg = g->b.naggs > 0;
    o.n = g->nres;
    o.R = idb_cg_reg(g, o.n);
    if (agg) {
        o.nkey = 0; /* one row: ORDER BY has nothing to order */
        g->nagg_reg = g->b.naggs;
        g->agg_reg = idb_sql_arena_alloc(&g->p->arena, sizeof *g->agg_reg * (size_t)(g->b.naggs + 1));
        g->p->aggs = idb_sql_arena_alloc(&g->p->arena, sizeof *g->p->aggs * (size_t)(g->b.naggs + 1));
        if (!g->agg_reg || !g->p->aggs)
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        g->p->naggs = g->b.naggs;
        canon = idb_sql_arena_alloc(&g->p->arena, sizeof *canon * (size_t)(g->b.naggs + 1));
        if (!canon)
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        for (int i = 0; i < g->b.naggs; i++) {
            canon[i] = i;
            for (int j = 0; j < i && canon[i] == i; j++) {
                if (canon[j] == j && agg_same(g->b.aggs[i], g->b.aggs[j]))
                    canon[i] = j;
            }
            g->agg_reg[i] = canon[i] == i ? idb_cg_reg(g, 1) : g->agg_reg[canon[i]];
            g->p->aggs[i] = g->b.aggs[i];
        }
    }
    open_output(g, &o, !agg && s->distinct == IDB_SQL_DISTINCT_DISTINCT, desc, end);
    if (table_cur >= 0) {
        idb_cg_op(g, IDB_OP_OpenRead, table_cur, 0, 0);
        if (agg) {
            pseudo = idb_cg_cursor(g, IDB_VC_PSEUDO);
            g->p->curs[pseudo].table = g->ti.name;
            g->p->curs[pseudo].ncols = g->ti.ncols + 1;
            idb_cg_op(g, IDB_OP_OpenRead, pseudo, 0, 0);
        }
        idb_plan_choose(g, where, &pl);
        idb_plan_describe(g, &pl, NULL);
        idb_plan_begin(g, &pl, done, &next, &body);
    } else {
        next = idb_cg_label(g);
    }
    if (where)
        idb_cg_if_false(g, where, next, 1);
    if (agg) {
        /* SQLite's updateAccumulator: with a min() / max(), bare columns are loaded unless the
         * last one stepped said this row is not its new extreme (OP_CollSeq + skipFlag);
         * without one, from the first row only (regAcc) */
        int hit = 0, skip = idb_cg_label(g);
        for (int i = 0; i < g->b.naggs; i++) {
            const idb_sql_bx *x = g->b.aggs[i];
            if (canon[i] != i)
                continue; /* the same call as an earlier one: one accumulator */
            int r = idb_cg_reg(g, x->nargs ? x->nargs : 1), a;
            for (int k = 0; k < x->nargs; k++)
                idb_cg_expr(g, x->args[k], r + k);
            a = idb_cg_op(g, IDB_OP_AggStep, r, x->nargs, i);
            if (pseudo >= 0 && x->func && (x->func->flags & IDB_SQL_FUNC_NEEDCOLL) && x->nargs == 1) {
                if (!hit)
                    hit = idb_cg_reg(g, 1);
                idb_cg_at(g, a)->p4.i = hit;
            }
        }
        if (pseudo >= 0) {
            if (hit)
                idb_cg_op(g, IDB_OP_If, hit, skip, 0);
            else
                idb_cg_op(g, IDB_OP_Once, idb_cg_reg(g, 1), skip, 0);
            idb_cg_op(g, IDB_OP_SaveRow, table_cur, pseudo, 0);
        }
        idb_cg_here(g, skip);
    } else {
        for (int i = 0; i < o.n; i++)
            idb_cg_expr(g, g->res[i], o.R + i);
        emit_row(g, &o, next);
    }
    if (table_cur >= 0)
        idb_plan_end(g, &pl, next, body);
    else
        idb_cg_here(g, next);
    idb_cg_here(g, done);
    if (agg) {
        for (int i = 0; i < g->b.naggs; i++) {
            if (canon[i] == i)
                idb_cg_op(g, IDB_OP_AggFinal, i, g->agg_reg[i], 0);
        }
        g->cur = pseudo;
        for (int i = 0; i < o.n; i++)
            idb_cg_expr(g, g->res[i], o.R + i);
        if (o.rL)
            idb_cg_op(g, IDB_OP_IfPosDecr, o.rL + 1, end, 0);
        idb_cg_op(g, IDB_OP_ResultRow, o.R, o.n, 0);
        g->cur = table_cur;
    }
    if (o.sorter >= 0)
        idb_plan_describe(g, NULL, "USE TEMP B-TREE FOR ORDER BY");
    if (o.distinct >= 0)
        idb_plan_describe(g, NULL, "USE TEMP B-TREE FOR DISTINCT");
    emit_sorted(g, &o, end);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}
