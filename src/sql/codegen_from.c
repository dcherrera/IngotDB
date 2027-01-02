/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_from.c
 * @brief FROM clauses (codegen.h): tables, subqueries and CTEs as FROM items, their ON and
 *        USING clauses.
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo Recursive CTEs (Phase 31), views (wait for a stored view object), flattening simple
 *       subqueries instead of materializing them (speed only).
 *
 * A subquery or a CTE in FROM is materialized: compiled, where the FROM is, into a sorter with
 * no key columns (rows keep the order the subquery made them in) and read back through
 * registers, rescanned for every row of the loops outside it. Its columns are named as SQLite
 * names a subquery's result columns (an AS name, a column's name, else the expression's text;
 * a CTE's column list wins) and take the affinities sqlite3SubqueryColumnTypes gives them.
 * Every reference to a CTE materializes it again. A subquery or CTE body sees the scopes
 * outside the SELECT (and earlier CTEs), never the FROM items beside it.
 *
 * USING (a, b) on item k is the ON term k.a = j.a AND ... where j is the leftmost item before k
 * that has the column; * leaves k's USING columns out, and an unqualified a means the left one.
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"
#include "sql/table.h"
#include "sql/view.h"

/* The CTE named name the current scope sees (and the WITH it is in), or NULL. */
static const idb_sql_cte *find_cte(idb_cg *g, const char *name, const idb_sql_with **in)
{
    for (const idb_cg_scope *s = g->sc; s; s = s->outer) {
        if (!s->with)
            continue;
        for (int i = 0; i < s->with->n; i++) {
            if (idb_sql_ieq(s->with->ctes[i].name.z, name)) {
                *in = s->with;
                return &s->with->ctes[i];
            }
        }
    }
    return NULL;
}

/* Numeric / text / blob possibilities of a result expression (sqlite3ExprDataType). */
static int data_type(const idb_sql_bx *e)
{
    while (e) {
        switch (e->kind) {
        case IDB_SQL_BX_LITERAL:
            if (e->lit.type == IDB_SQL_NULL)
                return 0;
            if (e->lit.type == IDB_SQL_TEXT)
                return 0x02;
            if (e->lit.type == IDB_SQL_BLOB)
                return 0x04;
            return 0x01;
        case IDB_SQL_BX_CONCAT:
            return 0x06;
        case IDB_SQL_BX_VARIABLE: case IDB_SQL_BX_AGG: case IDB_SQL_BX_FUNCTION: case IDB_SQL_BX_COALESCE:
            return 0x07;
        case IDB_SQL_BX_COLUMN: case IDB_SQL_BX_SUBQUERY: case IDB_SQL_BX_CAST:
            if (idb_sql_aff_is_numeric(e->aff))
                return 0x05;
            if (e->aff == IDB_SQL_AFF_TEXT)
                return 0x06;
            return 0x07;
        case IDB_SQL_BX_CASE: {
            int r = 0;
            for (int i = 1; i < e->nargs; i += 2)
                r |= data_type(e->args[i]);
            if (e->b)
                r |= data_type(e->b);
            else
                r |= 0; /* no ELSE: NULL */
            return r;
        }
        default:
            return 0x01;
        }
    }
    return 0;
}

static const struct idb_cg_bound *bound_of(const idb_cg *g, const idb_sql_select *s)
{
    for (int i = g->nbound - 1; i >= 0; i--) {
        if (g->bound[i].s == s)
            return &g->bound[i];
    }
    return NULL;
}

void idb_cg_rows_affinity(idb_cg *g, const idb_sql_select *s, uint8_t *aff, int n)
{
    const idb_sql_select *arms[512], *left = s;
    int narms = 0;

    while (left->prior && narms < 511)
        arms[narms++] = left, left = left->prior;
    arms[narms++] = left; /* arms[narms - 1] is the leftmost, arms[0] the rightmost */
    for (int i = 0; i < n; i++) {
        int k = narms - 1, m = 0, a;
        const struct idb_cg_bound *b = bound_of(g, arms[k]);
        const idb_sql_bx *p = b && i < b->nres ? b->res[i] : NULL;
        a = p ? p->aff : 0;
        while (a <= IDB_SQL_AFF_NONE && k > 0) {
            m |= data_type(p);
            b = bound_of(g, arms[--k]);
            p = b && i < b->nres ? b->res[i] : NULL;
            a = p ? p->aff : 0;
        }
        if (a <= IDB_SQL_AFF_NONE)
            a = IDB_SQL_AFF_NONE;
        if (a >= IDB_SQL_AFF_TEXT && narms > 1) {
            const idb_sql_bx *first = NULL;
            const struct idb_cg_bound *b0 = bound_of(g, arms[narms - 1]);
            first = b0 && i < b0->nres ? b0->res[i] : NULL;
            for (int j = k - 1; j >= 0; j--) {
                const struct idb_cg_bound *bj = bound_of(g, arms[j]);
                m |= data_type(bj && i < bj->nres ? bj->res[i] : NULL);
            }
            if (a == IDB_SQL_AFF_TEXT && (m & 0x01))
                a = IDB_SQL_AFF_BLOB;
            else if (a >= IDB_SQL_AFF_NUMERIC && (m & 0x02))
                a = IDB_SQL_AFF_BLOB;
            if (a >= IDB_SQL_AFF_NUMERIC && first && first->kind == IDB_SQL_BX_CAST)
                a = IDB_SQL_AFF_FLEXNUM;
        }
        aff[i] = (uint8_t)a;
    }
}

/* 1 when e is a bare column of a FROM item already marked mixed (a view or subquery over a
 * compound): SQLite pushes a term through it into the compound's arms too. */
static int reads_mixed(const idb_cg *g, const idb_sql_bx *e)
{
    if (!e || e->kind != IDB_SQL_BX_COLUMN || e->index < 0)
        return 0;
    for (int i = 0; i < g->nmixmap; i++) {
        if (g->mixmap[i].cur == e->cur)
            return e->index < g->mixmap[i].n && g->mixmap[i].mixed[e->index];
    }
    return 0;
}

/* The columns of s (a compound, or a plain non-aggregate SELECT; no LIMIT: SQLite pushes WHERE
 * terms into it) where a pushed term would meet another affinity: a compound's arms differ in
 * affinity (compoundHasDifferentAffinities, per column), or the column reads such a column
 * below. NULL when there are none. */
static const uint8_t *mixed_columns(idb_cg *g, const idb_sql_select *s, int n)
{
    const struct idb_cg_bound *first = NULL;
    uint8_t *m = NULL;
    int any = 0;

    if (s->limit || (!s->prior && (s->group_by || s->is_values)))
        return NULL;
    for (const idb_sql_select *a = s; a; a = a->prior)
        first = bound_of(g, a); /* the leftmost arm */
    if (!first)
        return NULL;
    m = idb_cg_alloc(g, (size_t)n + 1);
    if (!m)
        return NULL;
    for (int j = 0; j < n; j++) {
        for (const idb_sql_select *a = s; a && !m[j]; a = a->prior) {
            const struct idb_cg_bound *b = bound_of(g, a);
            if (b && j < b->nres && j < first->nres &&
                (b->res[j]->aff != first->res[j]->aff || reads_mixed(g, b->res[j])))
                m[j] = 1;
        }
        if (!s->prior && first && j < first->nres && idb_cg_has_agg(first->res[j]))
            return NULL; /* an aggregate without GROUP BY: one row, not pushed */
        any |= m[j];
    }
    if (!any)
        return NULL;
    if (g->nmixmap == g->capmixmap) {
        int cap = g->capmixmap ? g->capmixmap * 2 : 8;
        struct idb_cg_mixmap *x = idb_cg_alloc(g, sizeof *x * (size_t)cap);
        if (!x)
            return NULL;
        if (g->nmixmap)
            memcpy(x, g->mixmap, sizeof *x * (size_t)g->nmixmap);
        g->mixmap = x;
        g->capmixmap = cap;
    }
    return m;
}

typedef struct {
    const idb_cg *g;
    int outer;
} push_outer;

static void push_col(void *user, int cur, int slot)
{
    push_outer *p = user;

    (void)slot;
    if (idb_cg_src_index(p->g, cur) < 0)
        p->outer = 1;
}

/* 1 when e is a column of s whose compound arms differ in affinity. */
static int mixed_col(const idb_cg_src *s, const idb_sql_bx *e)
{
    return e && e->kind == IDB_SQL_BX_COLUMN && e->cur == s->cur && e->index >= 0 && e->index < s->ncols &&
           s->mixed[e->index];
}

/* 1 when such a column is an operand whose affinity a comparison applies (=, <, IS, BETWEEN, IN,
 * CASE x WHEN): there, each arm's own affinity would decide. */
static int mixed_compare(const idb_cg_src *s, const idb_sql_bx *e)
{
    if (!e || e->kind == IDB_SQL_BX_COLUMN)
        return 0;
    if ((e->kind == IDB_SQL_BX_COMPARE || e->kind == IDB_SQL_BX_BETWEEN || e->kind == IDB_SQL_BX_IN ||
         (e->kind == IDB_SQL_BX_SUBQUERY && e->sub == IDB_SQL_SUBQ_IN) || (e->kind == IDB_SQL_BX_CASE && e->a)) &&
        (mixed_col(s, e->a) || (e->kind != IDB_SQL_BX_CASE && mixed_col(s, e->b)) ||
         (e->kind == IDB_SQL_BX_BETWEEN && mixed_col(s, e->c))))
        return 1;
    for (int i = 0; i < e->nargs; i++) {
        if ((e->kind == IDB_SQL_BX_IN || (e->kind == IDB_SQL_BX_CASE && e->a && i % 2 == 0 && i + 1 < e->nargs)) &&
            mixed_col(s, e->args[i]))
            return 1;
        if (mixed_compare(s, e->args[i]))
            return 1;
    }
    return mixed_compare(s, e->a) || mixed_compare(s, e->b) || (e->c != e && mixed_compare(s, e->c));
}

int idb_cg_pushdown_check(idb_cg *g, const idb_sql_bx *e, int on_item)
{
    const idb_cg_scope *sc = g->sc;
    uint64_t m;
    int ok = 1, i = 0;

    if (!e || g->rc)
        return g->rc;
    if (e->kind == IDB_SQL_BX_AND && !e->opaque) {
        if (idb_cg_pushdown_check(g, e->a, on_item))
            return g->rc;
        return idb_cg_pushdown_check(g, e->b, on_item);
    }
    m = idb_cg_deps(g, e, &ok);
    if (!m || (m & (m - 1)) != 0)
        return 0; /* no FROM item or more than one: not pushed */
    while (!(m & ((uint64_t)1 << i)))
        i++;
    if (i >= sc->nsrc || !sc->src[i].mixed)
        return 0;
    if (on_item < 0 && (sc->src[i].join & IDB_SQL_JOIN_LEFT))
        return 0; /* a WHERE term is not pushed into the right side of a LEFT JOIN */
    push_outer p = {g, 0};
    idb_cg_walk_columns(e, 1, push_col, &p);
    if (!p.outer && mixed_compare(&sc->src[i], e))
        return idb_cg_error(g, IDB_SQL_ERROR, -1,
                            "unsupported: a filter on a compound column whose arms differ in affinity");
    return 0;
}

/* A unique name: SQLite's sqlite3ColumnsFromExprList appends ":N" to a repeated one. */
static const char *unique_name(idb_cg *g, const char **names, int n, const char *z)
{
    char buf[300];
    int k = 0, clash;

    snprintf(buf, sizeof buf, "%s", z);
    do {
        clash = 0;
        for (int i = 0; i < n && !clash; i++)
            clash = idb_sql_ieq(names[i], buf);
        if (clash)
            snprintf(buf, sizeof buf, "%s:%d", z, ++k);
    } while (clash);
    return idb_cg_str(g, buf, strlen(buf));
}

idb_cg_src *idb_cg_rows_src(idb_cg *g, const idb_sql_select *sel, const char *name,
                            const idb_sql_name *cols, int ncols, int view)
{
    idb_cg_scope *sc = g->sc, *outer = sc->outer;
    const idb_sql_with *with = sc->with;
    idb_cg_src *s = idb_cg_add_src(g, IDB_CG_SRC_ROWS);
    idb_cg_dest d;
    int idx, cur, n;

    if (!s)
        return NULL;
    idx = sc->nsrc - 1;
    cur = s->cur;
    memset(&d, 0, sizeof d);
    d.kind = IDB_CG_DEST_ROWS;
    d.cur = cur;
    /* Made the first time its loop is reached (SQLite's OP_Once around it), so a query whose
     * outer loops or constant WHERE end first never runs it: here only its done flag is
     * cleared (each run of the enclosing query), and the body is a subroutine plan.c calls. */
    int flag = idb_cg_reg(g, 1), ret = idb_cg_reg(g, 1), skip = idb_cg_label(g), body = idb_cg_label(g);
    idb_cg_op(g, IDB_OP_Integer, 0, flag, 0);
    idb_cg_op(g, IDB_OP_Goto, 0, skip, 0);
    idb_cg_here(g, body);
    idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, cur, 0, 0))->p4.z = "";
    sc->nsrc = 0; /* the body sees the scopes outside, never the FROM items beside it */
    if (view) { /* a view's body sees nothing of the statement: no columns, no CTEs */
        sc->outer = NULL;
        sc->with = NULL;
    }
    idb_cg_select_to(g, sel, &d);
    sc->nsrc = idx + 1;
    sc->outer = outer;
    sc->with = with;
    s = &sc->src[idx];
    idb_cg_op(g, IDB_OP_Return, ret, 0, 0);
    idb_cg_here(g, skip);
    s->mat_body = body;
    s->mat_ret = ret;
    s->mat_flag = flag;
    if (g->rc)
        return NULL;
    n = d.nres;
    if (cols && ncols != n) {
        if (view)
            idb_cg_error(g, IDB_SQL_ERROR, -1, "expected %d columns for '%s' but got %d", ncols, name, n);
        else
            idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s has %d values for %d columns", name, n, ncols);
        return NULL;
    }
    s->name = name;
    s->ncols = n;
    s->colnames = idb_cg_alloc(g, sizeof *s->colnames * (size_t)(n + 1));
    s->colaff = idb_cg_alloc(g, (size_t)n + 1);
    if (!s->colnames || !s->colaff)
        return NULL;
    for (int j = 0; j < n; j++)
        s->colnames[j] = unique_name(g, s->colnames, j, cols ? cols[j].z : d.names[j]);
    idb_cg_rows_affinity(g, sel, s->colaff, n);
    s->mixed = mixed_columns(g, sel, n);
    if (s->mixed)
        g->mixmap[g->nmixmap++] = (struct idb_cg_mixmap){s->cur, n, s->mixed};
    s->reg = idb_cg_reg(g, n ? n : 1);
    g->p->curs[cur].nkey = 0;
    g->p->curs[cur].npay = n;
    g->p->curs[cur].desc = "";
    return s;
}

/* The FROM names of s's arms, rightmost arm first, then the FROM subqueries of each, as
 * SQLite's selectExpander walks them; in_view: inside a view's text (tables are "main.x"). */
static int expand_names(idb_cg *g, const idb_sql_select *s, int in_view, int depth)
{
    if (depth > 64)
        return 0;
    for (const idb_sql_select *a = s; a && !g->rc; a = a->prior) {
        for (int i = 0; a->from && i < a->from->n && !g->rc; i++) {
            const idb_sql_src_item *it = &a->from->items[i];
            const idb_sql_with *w;
            const char *v;

            if (it->subquery || it->nested || it->has_args || !it->table.z)
                continue;
            if (it->schema.z && !idb_sql_ieq(it->schema.z, "main"))
                continue; /* the compile's own message */
            if (!it->schema.z && !in_view && find_cte(g, it->table.z, &w))
                continue;
            v = idb_sql_view_name(g->txn, it->table.z);
            if (v) {
                idb_sql_parsed p = {0};
                idb_sql_error e = {0};
                if (idb_sql_parse(idb_sql_view_text(g->txn, v), -1, NULL, &p, &e) == IDB_SQL_OK && p.stmt &&
                    p.stmt->kind == IDB_SQL_STMT_CREATE_VIEW)
                    expand_names(g, p.stmt->u.create_view.select, 1, depth + 1);
                idb_sql_parsed_free(&p);
                continue;
            }
            if (!idb_sql_table_name(g->txn, it->table.z) && !idb_sql_ieq(it->table.z, "sqlite_schema") &&
                !idb_sql_ieq(it->table.z, "sqlite_master") && !idb_sql_ieq(it->table.z, "sqlite_sequence"))
                return it->schema.z || in_view
                           ? idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: main.%s", it->table.z)
                           : idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s", it->table.z);
        }
        for (int i = 0; a->from && i < a->from->n && !g->rc; i++) {
            if (a->from->items[i].subquery)
                expand_names(g, a->from->items[i].subquery, in_view, depth + 1);
        }
    }
    return g->rc;
}

int idb_cg_compound_names(idb_cg *g, const idb_sql_select *s)
{
    return s->prior ? expand_names(g, s, g->in_view > 0, 0) : 0;
}

int idb_cg_from(idb_cg *g, const idb_sql_src *from)
{
    char name[64];

    if (!from)
        return 0;
    for (int i = 0; i < from->n && !g->rc; i++) {
        const idb_sql_src_item *it = &from->items[i];
        idb_cg_src *s = NULL;
        const char *alias = it->alias.z ? idb_cg_str(g, it->alias.z, strlen(it->alias.z)) : NULL;

        if (it->nested || (it->has_args && !idb_sql_ieq(it->table.z ? it->table.z : "", "pragma_table_info")) ||
            it->indexed_by.z || it->not_indexed)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this FROM clause");
        if (it->join & (IDB_SQL_JOIN_RIGHT | IDB_SQL_JOIN_NATURAL))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: RIGHT / FULL / NATURAL JOIN");
        if (i == 0 && (it->on || it->has_using))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "a JOIN clause is required before %s", it->on ? "ON" : "USING");
        if (it->subquery) {
            snprintf(name, sizeof name, "(subquery-%d)", g->p->ncurs);
            s = idb_cg_rows_src(g, it->subquery, alias ? alias : idb_cg_str(g, name, strlen(name)), NULL, 0, 0);
        } else {
            const idb_sql_with *w = NULL;
            const idb_sql_cte *cte = it->schema.z ? NULL : find_cte(g, it->table.z, &w);
            if (cte) {
                for (int k = 0; k < g->nbusy; k++) {
                    if (g->busy[k] == cte)
                        return idb_cg_error(g, IDB_SQL_ERROR, -1, "circular reference: %s", cte->name.z);
                }
                if (g->nbusy >= 64)
                    return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: CTEs nested this deep");
                g->busy[g->nbusy++] = cte;
                s = idb_cg_rows_src(g, cte->select, alias ? alias : idb_cg_str(g, cte->name.z, strlen(cte->name.z)),
                                    cte->has_columns ? cte->columns : NULL, cte->ncolumns, 0);
                g->nbusy--;
            } else if (idb_cg_view_src(g, it, alias, &s) != 0) {
                if (g->rc)
                    return g->rc;
            } else if (idb_cg_system_src(g, it, alias, &s) != 0) {
                if (g->rc)
                    return g->rc;
            } else {
                idb_sql_tabinfo *ti = idb_cg_alloc(g, sizeof *ti);
                if (!ti || idb_cg_load_table(g, &it->schema, &it->table, 0, ti))
                    return g->rc;
                s = idb_cg_add_src(g, IDB_CG_SRC_TABLE);
                if (!s)
                    return g->rc;
                s->ti = ti;
                s->ncols = ti->ncols;
                s->name = alias ? alias : ti->name;
                g->p->curs[s->cur].table = ti->name;
                g->p->curs[s->cur].ncols = ti->ncols + 1;
                if (ti->fts) { /* an fts5 table: its own cursor (vdbe_fts.c) */
                    g->p->curs[s->cur].kind = IDB_VC_FTS;
                    g->p->curs[s->cur].fts = ti->fts;
                }
                idb_cg_op(g, IDB_OP_OpenRead, s->cur, 0, 0);
            }
        }
        if (!s)
            return g->rc;
        s->join = it->join;
        s->on = it->on;
        s->using_names = it->using_names;
        s->nusing = it->has_using ? it->nusing : 0;
    }
    return g->rc;
}

/* A COLUMN node of item s (slot j, -1 = the rowid). */
static idb_sql_bx *col_node(idb_cg *g, const idb_cg_src *s, int j)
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

static int src_col(const idb_cg_src *s, const char *z)
{
    if (s->kind == IDB_CG_SRC_TABLE) {
        int j = idb_sql_tabinfo_column(s->ti, z);
        return j >= 0 ? j : -2;
    }
    for (int j = 0; j < s->ncols; j++) {
        if (idb_sql_ieq(s->colnames[j], z))
            return j;
    }
    return -2;
}

/* USING (a, ...) on item k: left.a = k.a AND ... (sqlite3ProcessJoin). */
static idb_sql_bx *using_terms(idb_cg *g, int k)
{
    idb_cg_src *r = &g->sc->src[k];
    idb_sql_bx *all = NULL;

    for (int u = 0; u < r->nusing && !g->rc; u++) {
        const char *z = r->using_names[u].z;
        int jr = src_col(r, z), jl = -2, left = -1;
        for (int i = 0; i < k && left < 0; i++) {
            if ((jl = src_col(&g->sc->src[i], z)) >= 0)
                left = i;
        }
        if (jr < 0 || left < 0) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "cannot join using column %s - column not present in both tables", z);
            return NULL;
        }
        idb_sql_bx *a = col_node(g, &g->sc->src[left], jl), *b = col_node(g, r, jr);
        idb_sql_bx *eq = idb_cg_alloc(g, sizeof *eq);
        if (!a || !b || !eq)
            return NULL;
        eq->kind = IDB_SQL_BX_COMPARE;
        eq->sub = IDB_SQL_CMP_EQ;
        eq->a = a;
        eq->b = b;
        eq->cur = -1;
        eq->coll = &idb_sql_coll_binary;
        eq->cmp_aff = (uint8_t)idb_sql_compare_affinity(a->aff, b->aff);
        if (!all) {
            all = eq;
            continue;
        }
        idb_sql_bx *and = idb_cg_alloc(g, sizeof *and);
        if (!and)
            return NULL;
        and->kind = IDB_SQL_BX_AND;
        and->a = all;
        and->b = eq;
        and->c = and;
        and->cur = -1;
        and->coll = &idb_sql_coll_binary;
        all = and;
    }
    return all;
}

int idb_cg_bind_joins(idb_cg *g)
{
    idb_cg_scope *sc = g->sc;

    for (int k = 0; k < sc->nsrc && !g->rc; k++) {
        idb_cg_src *s = &sc->src[k];
        if (s->on && idb_cg_bind(g, s->on, 0, &s->on_bx))
            return g->rc;
        if (s->on_bx && idb_cg_pushdown_check(g, s->on_bx, k))
            return g->rc;
        if (s->nusing)
            s->on_bx = using_terms(g, k);
    }
    return g->rc;
}
