/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_select.c
 * @brief SELECT and VALUES to VM code (codegen.h): one SELECT core (FROM through the loop nest,
 *        WHERE, GROUP BY / HAVING, aggregates, DISTINCT, ORDER BY by the access path or a
 *        sorter with a top-N cut under LIMIT, LIMIT / OFFSET) sending its rows to a
 *        destination (result rows, a subquery's value or set, a materialized table).
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo None
 *
 * Names are resolved in SQLite's order (resolveSelectStep): LIMIT / OFFSET (no names at all),
 * the FROM subqueries, the result columns, WHERE then the ON clauses (result aliases visible
 * when no column has the name), GROUP BY, HAVING, then ORDER BY (an alias first, then a column
 * number, then an expression; an expression equal to a result column reuses that column's
 * value). Every expression is evaluated per row, as SQLite's code does for these shapes; seek
 * keys are evaluated before their loop (plan.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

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

/* The integer an ORDER BY / GROUP BY term is (sqlite3ExprIsInteger: an integer literal, + / -
 * of one, fitting 32 bits, or what the parser made 0 / 1: a literal IS [NOT] NULL, x AND 0); 0 = not one. */
static int term_integer(const idb_sql_expr *e, int *v)
{
    int sign = 1, f;
    long long x = 0;

    while (e && e->kind == IDB_SQL_E_UNARY && (e->op == IDB_SQL_OP_POS || e->op == IDB_SQL_OP_NEG)) {
        if (e->op == IDB_SQL_OP_NEG)
            sign = -sign;
        e = e->left;
    }
    if ((f = idb_sql_fold_isnull(e)) >= 0 || (f = idb_sql_fold_and(e)) >= 0) {
        *v = sign * f;
        return 1;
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

/* SQLite's sqlite3ExprIsInteger for a LIMIT: an integer literal that fits in 32 bits, under unary
 * minus, or a parameter (SQLite reprepares once an integer is bound to it). */
static int limit_is_int(const idb_sql_bx *e)
{
    while (e->kind == IDB_SQL_BX_NEG)
        e = e->a;
    if (e->kind == IDB_SQL_BX_VARIABLE)
        return 1;
    return e->kind == IDB_SQL_BX_LITERAL && e->lit.type == IDB_SQL_INTEGER && e->lit.i >= -2147483647 &&
           e->lit.i <= 2147483647;
}

int idb_cg_limit(idb_cg *g, const idb_sql_select *s, int end)
{
    idb_sql_bx *lim = NULL, *off = NULL;
    idb_cg_scope tmp, *save = g->sc;
    int rL;

    if (!s->limit)
        return 0;
    idb_cg_push(g, &tmp, NULL);
    tmp.outer = NULL; /* LIMIT and OFFSET see no names (resolveSelectStep) */
    idb_cg_bind(g, s->limit, 0, &lim);
    if (s->offset)
        idb_cg_bind(g, s->offset, 0, &off);
    tmp.outer = save;
    idb_cg_pop(g, &tmp);
    if (g->rc)
        return 0;
    if (off || !limit_is_int(lim))
        g->may_abort = 1; /* computeLimitRegisters: OP_MustBeInt, sqlite3MayAbort */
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
    const idb_cg_src *s;

    if (!x || x->kind != IDB_SQL_BX_COLUMN || x->index >= IDB_CG_ALIAS_SLOT)
        return NULL;
    s = idb_cg_src_of(g, x->cur);
    return s ? idb_cg_src_colname(s, x->index) : NULL;
}

static idb_sql_bx *star_column(idb_cg *g, const idb_cg_src *s, int j)
{
    idb_sql_bx *x = idb_cg_alloc(g, sizeof *x);

    if (!x)
        return NULL;
    x->kind = IDB_SQL_BX_COLUMN;
    x->cur = s->cur;
    x->coll = &idb_sql_coll_binary;
    if (s->kind == IDB_CG_SRC_ROWS) {
        x->index = j;
        x->aff = s->colaff[j];
    } else {
        x->index = j == s->ti->ipk ? IDB_CG_ROWID_SLOT : j;
        x->aff = (uint8_t)(j == s->ti->ipk ? IDB_SQL_AFF_INTEGER : s->ti->cols[j].aff);
    }
    return x;
}

static int using_col(const idb_cg_src *s, const char *name)
{
    for (int k = 0; k < s->nusing; k++) {
        if (idb_sql_ieq(s->using_names[k].z, name))
            return 1;
    }
    return 0;
}

int idb_cg_bind_results(idb_cg *g, const idb_sql_list *list)
{
    idb_cg_scope *sc = g->sc;
    int n = 0, cap = 0;

    for (int i = 0; i < list->n; i++) {
        const idb_sql_expr *e = list->items[i].expr;
        if (e->kind == IDB_SQL_E_STAR) {
            for (int k = 0; k < sc->nsrc; k++)
                cap += sc->src[k].ncols;
            cap++;
        } else {
            cap++;
        }
    }
    sc->res = idb_cg_alloc(g, sizeof *sc->res * (size_t)(cap + 1));
    sc->resnames = idb_cg_alloc(g, sizeof *sc->resnames * (size_t)(cap + 1));
    int *item_of = idb_cg_alloc(g, sizeof *item_of * (size_t)(cap + 1));
    if (!sc->res || !sc->resnames || !item_of)
        return g->rc;
    sc->result = NULL; /* aliases are not visible inside the result list */
    for (int i = 0; i < list->n && !g->rc; i++) {
        const idb_sql_item *it = &list->items[i];
        const idb_sql_expr *e = it->expr;

        if (e->kind == IDB_SQL_E_STAR) {
            const char *tq = e->nnames >= 1 ? e->names[e->nnames - 1].z : NULL;
            int any = 0;
            if (!sc->nsrc)
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "no tables specified");
            for (int k = 0; k < sc->nsrc; k++) {
                const idb_cg_src *s = &sc->src[k];
                if (tq && !idb_sql_ieq(tq, s->name))
                    continue;
                any = 1;
                for (int j = 0; j < s->ncols; j++) {
                    const char *cn = idb_cg_src_colname(s, s->kind == IDB_CG_SRC_ROWS ? j : j);
                    if (s->kind == IDB_CG_SRC_TABLE)
                        cn = s->ti->cols[j].name;
                    if (!tq && using_col(s, cn))
                        continue; /* a USING column appears once, from the left */
                    sc->res[n] = star_column(g, s, j);
                    sc->resnames[n] = cn;
                    item_of[n++] = -1;
                }
            }
            if (!any)
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s", tq);
            continue;
        }
        if (idb_cg_bind(g, e, 1, &sc->res[n]))
            return g->rc;
        if (it->name.z)
            sc->resnames[n] = idb_cg_str(g, it->name.z, strlen(it->name.z));
        else if (column_name(g, sc->res[n]))
            sc->resnames[n] = column_name(g, sc->res[n]);
        else { /* the item's text, its spaces trimmed (SQLite's sqlite3DbSpanDup) */
            const char *z = g->sql + it->span.off;
            size_t len = it->span.len;
            while (len && ((unsigned char)*z == ' ' || (*z >= '\t' && *z <= '\r')))
                z++, len--;
            while (len && (z[len - 1] == ' ' || (z[len - 1] >= '\t' && z[len - 1] <= '\r')))
                len--;
            sc->resnames[n] = idb_cg_str(g, z, len);
        }
        item_of[n++] = i;
    }
    sc->nres = n;
    /* aliases (WHERE, ORDER BY) look up result items by alias: keep a list aligned with res */
    idb_sql_list *al = idb_cg_alloc(g, sizeof *al);
    idb_sql_item *items = idb_cg_alloc(g, sizeof *items * (size_t)(n + 1));
    if (!al || !items)
        return g->rc;
    for (int k = 0; k < n; k++) {
        if (item_of[k] >= 0)
            items[k] = list->items[item_of[k]];
    }
    al->n = al->cap = n;
    al->items = items;
    sc->result = al;
    return g->rc;
}

/* GROUP BY terms (resolveOrderGroupBy with "GROUP"): a column number is that result column; an
 * expression is bound with aliases visible. */
/* The first aggregate call in e, or NULL. */
static const idb_sql_bx *first_agg(const idb_sql_bx *e)
{
    const idb_sql_bx *r = NULL;

    if (!e || e->kind == IDB_SQL_BX_COLUMN || e->kind == IDB_SQL_BX_AGG)
        return e && e->kind == IDB_SQL_BX_AGG ? e : NULL;
    if ((r = first_agg(e->a)) || (r = first_agg(e->b)) || (e->c != e && (r = first_agg(e->c))))
        return r;
    for (int i = 0; i < e->nargs && !r; i++)
        r = first_agg(e->args[i]);
    return r;
}

/* An aggregate in a GROUP BY term (SQLite's EP_Agg check), also a term that is exactly an
 * aggregate's alias. An alias inside a larger term: SQLite copies the aggregate in and fails when
 * it codes it ("misuse of aggregate: f()", set here); 0 when there is none. */
static int group_agg(idb_cg *g, const idb_cg_scope *sc, const idb_sql_bx *e, int top)
{
    if (e && e->kind == IDB_SQL_BX_COLUMN && e->index >= IDB_CG_ALIAS_SLOT) {
        const idb_sql_bx *a = first_agg(sc->res[e->index - IDB_CG_ALIAS_SLOT]);
        if (a && !top)
            idb_cg_error(g, IDB_SQL_ERROR, -1, "misuse of aggregate: %s()", a->name ? a->name : "");
        return a != NULL;
    }
    if (!e || e->kind == IDB_SQL_BX_COLUMN)
        return 0;
    if (e->kind == IDB_SQL_BX_AGG || group_agg(g, sc, e->a, 0) || group_agg(g, sc, e->b, 0) ||
        (e->c != e && group_agg(g, sc, e->c, 0)))
        return 1;
    for (int i = 0; i < e->nargs; i++) {
        if (group_agg(g, sc, e->args[i], 0))
            return 1;
    }
    return 0;
}

static int bind_group(idb_cg *g, const idb_sql_list *gb, const idb_sql_bx ***out)
{
    idb_cg_scope *sc = g->sc;
    const idb_sql_bx **k = idb_cg_alloc(g, sizeof *k * (size_t)(gb->n + 1));
    char buf[16];

    *out = k;
    if (!k)
        return g->rc;
    for (int i = 0; i < gb->n && !g->rc; i++) {
        const idb_sql_expr *e = gb->items[i].expr;
        int v;
        if (term_integer(e, &v)) {
            if (v < 1 || v > sc->nres)
                return idb_cg_error(g, IDB_SQL_ERROR, -1,
                                    "%s GROUP BY term out of range - should be between 1 and %d",
                                    ordinal(i + 1, buf, sizeof buf), sc->nres);
            k[i] = sc->res[v - 1];
        } else {
            idb_sql_bx *x;
            /* resolveOrderGroupBy runs with NC_AllowAgg: an aggregate (or an aliased one) binds, then
             * the EP_Agg check below refuses it with its own message */
            if (idb_cg_bind(g, e, 1, &x))
                return g->rc;
            k[i] = x;
        }
        if (group_agg(g, sc, k[i], 1))
            return g->rc ? g->rc
                         : idb_cg_error(g, IDB_SQL_ERROR, -1, "aggregate functions are not allowed in the GROUP BY clause");
    }
    return g->rc;
}

/* ORDER BY: each term as a result column or an expression (resolveOrderGroupBy). */
static int bind_order(idb_cg *g, const idb_sql_list *ob, idb_cg_output *o, char **desc)
{
    idb_cg_scope *sc = g->sc;
    char buf[16];

    o->nkey = ob->n;
    o->key = idb_cg_alloc(g, sizeof *o->key * (size_t)(ob->n + 1));
    o->key_col = idb_cg_alloc(g, sizeof *o->key_col * (size_t)(ob->n + 1));
    *desc = idb_cg_alloc(g, (size_t)ob->n + 1);
    if (!o->key || !o->key_col || !*desc)
        return g->rc;
    for (int i = 0; i < ob->n && !g->rc; i++) {
        const idb_sql_item *it = &ob->items[i];
        const idb_sql_expr *e = it->expr;
        int k = -1, v;

        (*desc)[i] = it->sort == IDB_SQL_SORT_DESC ? 'D' : 'A';
        o->key[i] = NULL;
        if (e->kind == IDB_SQL_E_ID && e->nnames == 1 && sc->result) {
            for (int j = 0; j < sc->nres && k < 0; j++) {
                const char *as = sc->result->items[j].name.z;
                if (as && idb_sql_ieq(as, e->names[0].z))
                    k = j;
            }
        }
        if (k < 0 && term_integer(e, &v)) {
            if (v < 1 || v > sc->nres)
                return idb_cg_error(g, IDB_SQL_ERROR, -1,
                                    "%s ORDER BY term out of range - should be between 1 and %d",
                                    ordinal(i + 1, buf, sizeof buf), sc->nres);
            k = v - 1;
        }
        if (k < 0) {
            idb_sql_bx *x;
            if (idb_cg_bind(g, e, 1, &x))
                return g->rc;
            for (int j = 0; j < sc->nres; j++) {
                if (idb_cg_same(x, sc->res[j]))
                    k = j; /* the last equal one, as SQLite's loop */
            }
            o->key[i] = x;
        }
        o->key_col[i] = k;
    }
    (*desc)[ob->n] = 0;
    return g->rc;
}

/* ---- the output of rows ---- */

void idb_cg_dest_put(idb_cg *g, const idb_cg_dest *d, int R, int n)
{
    switch (d->kind) {
    case IDB_CG_DEST_MEM:
        idb_cg_op(g, IDB_OP_Copy, R, d->reg, 1);
        idb_cg_op(g, IDB_OP_Goto, 0, d->stop, 0);
        return;
    case IDB_CG_DEST_EXISTS:
        idb_cg_op(g, IDB_OP_Integer, 1, d->reg, 0);
        idb_cg_op(g, IDB_OP_Goto, 0, d->stop, 0);
        return;
    case IDB_CG_DEST_SET: {
        int t = idb_cg_reg(g, 1), ins = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_Copy, R, t, 1);
        if (d->affstr) { /* the rightmost arm decides it: patched once that is bound */
            idb_vop *a = idb_cg_at(g, idb_cg_op(g, IDB_OP_Affinity, t, 1, 0));
            a->p4.z = d->affstr;
            a->p5 = 2; /* an IN set's key */
        }
        idb_cg_op(g, IDB_OP_Integer, 1, d->reg + 1, 0);
        idb_cg_op(g, IDB_OP_NotNull, t, ins, 0);
        idb_cg_op(g, IDB_OP_Integer, 1, d->reg, 0);
        idb_cg_here(g, ins);
        idb_cg_op(g, IDB_OP_EphemInsert, d->cur, t, 1);
        return;
    }
    case IDB_CG_DEST_DISCARD:
        return;
    case IDB_CG_DEST_ROWS:
    case IDB_CG_DEST_UNION:
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterInsert, d->cur, R, R))->p4.i = n;
        return;
    default:
        idb_cg_op(g, IDB_OP_ResultRow, R, n, 0);
        return;
    }
}

void idb_cg_emit_row(idb_cg *g, idb_cg_output *o, int skip)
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
    idb_cg_dest_put(g, o->dest, o->R, o->n);
    if (o->rL)
        idb_cg_op(g, IDB_OP_DecrJumpZero, o->rL, o->done, 0);
}

/* After the loop: read the sorter back through OFFSET and LIMIT. */
static void emit_sorted(idb_cg *g, idb_cg_output *o, int end)
{
    int top = idb_cg_label(g), next = idb_cg_label(g);

    if (o->sorter < 0)
        return;
    idb_cg_op(g, IDB_OP_SorterSort, o->sorter, end, 0);
    idb_cg_here(g, top);
    idb_cg_op(g, IDB_OP_SorterData, o->sorter, o->R, 0);
    if (o->rL)
        idb_cg_op(g, IDB_OP_IfPosDecr, o->rL + 1, next, 0);
    idb_cg_dest_put(g, o->dest, o->R, o->n);
    if (o->rL)
        idb_cg_op(g, IDB_OP_DecrJumpZero, o->rL, end, 0);
    idb_cg_here(g, next);
    idb_cg_op(g, IDB_OP_SorterNext, o->sorter, top, 0);
}

static void open_output(idb_cg *g, idb_cg_output *o, int distinct, const char *desc, int end)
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
    }
}

/* The destination's checks and the affinity its value takes, once the results are bound. */
static int dest_ready(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d)
{
    idb_cg_scope *sc = g->sc;

    if (g->nbound == g->capbound) {
        int cap = g->capbound ? g->capbound * 2 : 8;
        struct idb_cg_bound *n = idb_cg_alloc(g, sizeof *n * (size_t)cap);
        if (!n)
            return g->rc;
        if (g->nbound)
            memcpy(n, g->bound, sizeof *n * (size_t)g->nbound);
        g->bound = n;
        g->capbound = cap;
    }
    g->bound[g->nbound++] = (struct idb_cg_bound){s, sc->res, sc->nres};
    d->res = sc->res;
    d->names = sc->resnames;
    d->nres = sc->nres;
    if (d->ncols && sc->nres != d->ncols)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "sub-select returns %d columns - expected %d", sc->nres, d->ncols);
    if (d->kind == IDB_CG_DEST_MEM)
        d->aff = sc->res[0] ? sc->res[0]->aff : 0;
    else if (d->kind == IDB_CG_DEST_SET)
        d->aff = idb_sql_compare_affinity(sc->res[0] ? sc->res[0]->aff : 0, d->lhs_aff);
    if (d->kind == IDB_CG_DEST_SET && d->affstr)
        d->affstr[0] = (char)(d->aff ? d->aff : IDB_SQL_AFF_BLOB);
    if (d->kind == IDB_CG_DEST_OUTPUT && g->depth == 0 && !g->p->colnames) {
        g->p->colnames = sc->resnames;
        g->p->ncolumns = sc->nres;
    }
    return g->rc;
}

static int compile_values(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d, int arm)
{
    idb_cg_output o;
    idb_cg_scope sc;
    char *desc = NULL;
    int end = idb_cg_label(g), n = s->nrows ? s->rows[0]->n : 0;
    char name[32];

    memset(&o, 0, sizeof o);
    idb_cg_push(g, &sc, arm ? NULL : s->with);
    sc.resnames = idb_cg_alloc(g, sizeof *sc.resnames * (size_t)(n + 1));
    sc.res = idb_cg_alloc(g, sizeof *sc.res * (size_t)(n + 1));
    if (!sc.resnames || !sc.res)
        return idb_cg_pop(g, &sc);
    for (int j = 0; j < n; j++) {
        snprintf(name, sizeof name, "column%d", j + 1);
        sc.resnames[j] = idb_cg_str(g, name, strlen(name));
    }
    sc.nres = n;
    o.n = n;
    o.dest = d;
    o.rL = arm ? 0 : idb_cg_limit(g, s, end);
    /* every row's expressions are bound before any code runs */
    idb_sql_bx **vals = idb_cg_alloc(g, sizeof *vals * (size_t)(s->nrows * (n ? n : 1) + 1));
    if (!vals)
        return idb_cg_pop(g, &sc);
    for (int r = 0; r < s->nrows && !g->rc; r++) {
        if (s->rows[r]->n != n)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "all VALUES must have the same number of terms"),
                   idb_cg_pop(g, &sc);
        for (int j = 0; j < n && !g->rc; j++)
            idb_cg_bind(g, s->rows[r]->items[j].expr, 0, &vals[r * n + j]);
    }
    for (int j = 0; j < n && s->nrows; j++)
        sc.res[j] = vals[j]; /* the first row names the affinities (a subquery's columns) */
    if (s->order_by && !arm) {
        idb_sql_list empty = {0};
        sc.result = &empty; /* VALUES columns have no AS names */
        bind_order(g, s->order_by, &o, &desc);
        sc.result = NULL;
    }
    if (g->rc || dest_ready(g, s, d))
        return idb_cg_pop(g, &sc);
    o.R = idb_cg_reg(g, n);
    open_output(g, &o, 0, desc, end);
    for (int r = 0; r < s->nrows && !g->rc; r++) {
        int skip = idb_cg_label(g);
        for (int j = 0; j < n; j++)
            idb_cg_expr(g, vals[r * n + j], o.R + j);
        idb_cg_emit_row(g, &o, skip);
        idb_cg_here(g, skip);
    }
    emit_sorted(g, &o, end);
    idb_cg_here(g, end);
    return idb_cg_pop(g, &sc);
}

/* One SELECT core (arm: one arm of a compound, whose ORDER BY, LIMIT and WITH are the
 * compound's). */
int idb_cg_select_arm(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d, int arm)
{
    idb_cg_scope sc;
    idb_cg_output o;
    idb_cg_where w;
    idb_sql_bx *where = NULL, *having = NULL;
    const idb_sql_bx **group = NULL, **okey = NULL;
    char *desc = NULL;
    int end, agg, ordered = 0;

    if (s->is_values)
        return compile_values(g, s, d, arm);
    memset(&o, 0, sizeof o);
    o.dest = d;
    idb_cg_push(g, &sc, arm ? NULL : s->with);
    end = idb_cg_label(g);
    if (idb_cg_from(g, s->from))
        return idb_cg_pop(g, &sc);
    o.rL = arm ? 0 : idb_cg_limit(g, s, end);
    if (idb_cg_bind_results(g, s->result))
        return idb_cg_pop(g, &sc);
    sc.alias_ok = 1;
    if (s->where && idb_cg_bind(g, s->where, 0, &where))
        return idb_cg_pop(g, &sc);
    if (where && idb_cg_pushdown_check(g, where, -1))
        return idb_cg_pop(g, &sc);
    if (idb_cg_bind_joins(g))
        return idb_cg_pop(g, &sc);
    if (s->group_by && bind_group(g, s->group_by, &group))
        return idb_cg_pop(g, &sc);
    if (s->having && idb_cg_bind(g, s->having, 1, &having))
        return idb_cg_pop(g, &sc);
    if (s->order_by && !arm && bind_order(g, s->order_by, &o, &desc))
        return idb_cg_pop(g, &sc);
    sc.alias_ok = 0;
    if (s->having && !s->group_by && !sc.b.naggs)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "a GROUP BY clause is required before HAVING"), idb_cg_pop(g, &sc);
    if (dest_ready(g, s, d))
        return idb_cg_pop(g, &sc);
    agg = sc.b.naggs > 0 || s->group_by;
    o.n = sc.nres;
    o.R = idb_cg_reg(g, o.n);
    if (agg && !s->group_by)
        o.nkey = 0; /* one row: ORDER BY has nothing to order */
    if (!agg && o.nkey) {
        okey = idb_cg_alloc(g, sizeof *okey * (size_t)(o.nkey + 1));
        if (!okey)
            return idb_cg_pop(g, &sc);
        for (int i = 0; i < o.nkey; i++)
            okey[i] = o.key_col[i] >= 0 ? sc.res[o.key_col[i]] : o.key[i];
    }
    if (agg) {
        idb_cg_agg *a = idb_cg_agg_begin(g, group, s->group_by ? s->group_by->n : 0, having, &o);
        open_output(g, &o, s->distinct == IDB_SQL_DISTINCT_DISTINCT && s->group_by, desc, end);
        if (idb_cg_where_begin(g, &w, where, NULL, 0, NULL, NULL) == 0 && a) {
            idb_cg_agg_step(g, a);
            idb_cg_where_end(g, &w);
            idb_cg_agg_end(g, a);
        }
    } else {
        /* the sorter and the DISTINCT set open before the loops; an order the outermost loop
         * delivers leaves the sorter unused */
        open_output(g, &o, s->distinct == IDB_SQL_DISTINCT_DISTINCT, desc, end);
        if (idb_cg_where_begin(g, &w, where, okey, o.nkey, desc, &ordered))
            return idb_cg_pop(g, &sc);
        if (ordered)
            o.sorter = -1;
        /* EXISTS needs no values (selectInnerLoop's SRT_Exists): an error in the select list
         * is never raised */
        int values = d->kind != IDB_CG_DEST_EXISTS || o.distinct >= 0 || o.sorter >= 0;
        for (int i = 0; values && i < o.n; i++)
            idb_cg_expr(g, sc.res[i], o.R + i);
        idb_cg_emit_row(g, &o, w.skip);
        idb_cg_where_end(g, &w);
    }
    if (o.sorter >= 0)
        idb_plan_describe(g, NULL, NULL, "USE TEMP B-TREE FOR ORDER BY", g->depth);
    if (o.distinct >= 0)
        idb_plan_describe(g, NULL, NULL, "USE TEMP B-TREE FOR DISTINCT", g->depth);
    emit_sorted(g, &o, end);
    idb_cg_here(g, end);
    return idb_cg_pop(g, &sc);
}

int idb_cg_select_to(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d)
{
    if (s->prior)
        return idb_cg_compound(g, s, d);
    return idb_cg_select_arm(g, s, d, 0);
}

int idb_cg_select(idb_cg *g, const idb_sql_select *s)
{
    idb_cg_dest d;

    memset(&d, 0, sizeof d);
    d.kind = IDB_CG_DEST_OUTPUT;
    idb_cg_select_to(g, s, &d);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}
