/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_bind_call.c
 * @brief Binding the list-shaped expressions (expr.h): function calls and aggregates
 *        (resolveExprStep's TK_FUNCTION checks, in its order), LIKE / GLOB as the like() and
 *        glob() calls they are, BETWEEN, IN (with parse.y's empty-list and one-constant
 *        rewrites) and CASE.
 *
 * @status Complete for 12a.
 * @issues None
 * @todo None
 */
#include <string.h>

#include "sql/affinity.h"
#include "sql/compare.h"
#include "sql/expr_int.h"
#include "sql/features.h"
#include "sql/num.h"

static int name_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if ((x >= 'A' && x <= 'Z' ? x + 32 : x) != (y >= 'A' && y <= 'Z' ? y + 32 : y))
            return 0;
    }
    return *a == *b;
}

static idb_sql_bx **new_args(bind_state *s, int n)
{
    idb_sql_bx **a = idb_sql_arena_alloc(s->b->arena, sizeof *a * (size_t)(n ? n : 1));
    if (!a)
        s->oom = 1;
    return a;
}

static idb_sql_bx *negate(bind_state *s, uint32_t off, idb_sql_bx *x, int negated)
{
    if (!negated || !x)
        return x;
    idb_sql_bx *n = idb_sql_bind_new(s, IDB_SQL_BX_NOT, off);
    if (n) {
        n->a = x;
        n->constant = x->constant;
    }
    return n;
}

static int all_constant(idb_sql_bx **a, int n)
{
    for (int i = 0; i < n; i++)
        if (!a[i] || !a[i]->constant)
            return 0;
    return 1;
}

/* The checks resolveExprStep makes at a call, before its arguments; *is_agg says whether the
 * call aggregates. Returns the definition (NULL after an error). */
static const idb_sql_func_def *check_call(bind_state *s, const char *name, int nargs,
                                          const idb_sql_expr *prob_arg, uint32_t off, int *is_agg)
{
    int known = 0;
    const idb_sql_func_def *def = idb_sql_func_lookup(name, nargs, &known);

    *is_agg = 0;
    if (def && !def->fn) {
        idb_sql_bind_error(s->b, off, "unsupported: %s()", name);
        s->fatal = 1;
        return NULL;
    }
    if (def && (def->flags & IDB_SQL_FUNC_UNLIKELY) && nargs == 2) {
        double r = -1.0;
        if (prob_arg->kind == IDB_SQL_E_FLOAT)
            idb_sql_atof(prob_arg->text, &r);
        if (prob_arg->kind != IDB_SQL_E_FLOAT || r > 1.0)
            idb_sql_bind_error(s->b, off,
                               "second argument to %s() must be a constant between 0.0 and 1.0",
                               name);
    }
    if (def && (def->flags & IDB_SQL_FUNC_AGG)) {
        if (!s->allow_agg) {
            idb_sql_bind_error(s->b, off, "misuse of aggregate function %s()", name);
            return NULL;
        }
        *is_agg = 1;
    } else if (!def && !known) {
        idb_sql_bind_error(s->b, off, "no such function: %s", name);
    } else if (!def) {
        idb_sql_bind_error(s->b, off, "wrong number of arguments to function %s()", name);
    }
    return def;
}

/* Bind the arguments (aggregates are not allowed inside an aggregate's arguments). An abort in
 * an argument stops the list and ends there (the call returns WRC_Prune). */
static int bind_args(bind_state *s, const idb_sql_expr *const *in, int n, int is_agg,
                     idb_sql_bx **out)
{
    int saved = s->allow_agg;

    if (is_agg)
        s->allow_agg = 0;
    for (int i = 0; i < n && !s->fatal && !s->oom; i++) {
        out[i] = idb_sql_bind_node(s, in[i]);
        if (s->abort) {
            s->abort = 0;
            break;
        }
    }
    s->allow_agg = saved;
    return !s->fatal && !s->oom;
}

static int add_agg(bind_state *s, idb_sql_bx *x)
{
    idb_sql_binder *b = s->b;

    if (b->naggs == b->cap_aggs) {
        int cap = b->cap_aggs ? b->cap_aggs * 2 : 8;
        idb_sql_bx **a = idb_sql_arena_alloc(b->arena, sizeof *a * (size_t)cap);
        if (!a) {
            s->oom = 1;
            return 0;
        }
        if (b->naggs)
            memcpy(a, b->aggs, sizeof *a * (size_t)b->naggs);
        b->aggs = a;
        b->cap_aggs = cap;
    }
    x->index = b->naggs;
    b->aggs[b->naggs++] = x;
    return 1;
}

/* A call node from a definition and bound arguments (inline functions become their forms). */
static idb_sql_bx *make_call(bind_state *s, const idb_sql_func_def *def, const char *name,
                             uint32_t off, idb_sql_bx **args, int n, int is_agg, int distinct)
{
    unsigned f = def ? def->flags : 0;
    int kind = is_agg                          ? IDB_SQL_BX_AGG
               : (f & IDB_SQL_FUNC_COALESCE)   ? IDB_SQL_BX_COALESCE
               : (f & IDB_SQL_FUNC_IIF)        ? IDB_SQL_BX_CASE
                                               : IDB_SQL_BX_FUNCTION;

    if (def && (f & IDB_SQL_FUNC_UNLIKELY))
        return idb_sql_bind_strip(s, args[0]);
    idb_sql_bx *x = idb_sql_bind_new(s, kind, off);
    if (!x)
        return NULL;
    x->func = def;
    x->name = name;
    x->args = args;
    x->nargs = n;
    if (kind == IDB_SQL_BX_CASE) {
        x->nargs = n & ~1; /* iif(c1, v1, ..., else): CASE WHEN c1 THEN v1 ... ELSE else END */
        x->b = (n & 1) ? args[n - 1] : NULL;
    }
    x->constant = (uint8_t)(def && (f & IDB_SQL_FUNC_CONST) && !is_agg && all_constant(args, n));
    if (kind == IDB_SQL_BX_AGG) {
        x->distinct = (uint8_t)distinct;
        if (!add_agg(s, x))
            return NULL;
    }
    return x;
}

idb_sql_bx *idb_sql_bind_function(bind_state *s, const idb_sql_expr *e)
{
    int n = e->list ? e->list->n : 0, is_agg;
    const char *name = e->names[0].z;

    if (e->window && !e->window->is_filter_only)
        return idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_WINDOW_FUNCTION, e->off), NULL;
    if (e->filter || (e->window && e->window->is_filter_only))
        return idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_FILTER, e->off), NULL;
    if (e->order_by)
        return idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_ORDERED_AGGREGATE, e->off), NULL;
    const idb_sql_func_def *def =
        check_call(s, name, n, n == 2 ? e->list->items[1].expr : NULL, e->off, &is_agg);
    if (s->fatal)
        return NULL;
    int distinct = (e->flags & IDB_SQL_F_DISTINCT) != 0;
    if (is_agg && distinct && idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_DISTINCT_AGGREGATE, e->off))
        return NULL;
    idb_sql_bx **args = new_args(s, n);
    const idb_sql_expr **in = idb_sql_arena_alloc(s->b->arena, sizeof *in * (size_t)(n ? n : 1));
    if (!args || !in) {
        s->oom = 1;
        return NULL;
    }
    for (int i = 0; i < n; i++)
        in[i] = e->list->items[i].expr;
    if (!bind_args(s, in, n, is_agg, args))
        return NULL;
    if (s->b->err.code)
        return idb_sql_bind_new(s, IDB_SQL_BX_FUNCTION, e->off); /* already an error */
    return make_call(s, def, name, e->off, args, n, is_agg, distinct);
}

/* The LIKE / GLOB keyword as written (just before the pattern operand), and its offset. */
static const char *op_spelling(bind_state *s, const idb_sql_expr *e, uint32_t *off)
{
    const char *w = e->names[0].z;
    size_t n = strlen(w);
    long i = (long)e->right->off;

    *off = e->off;
    if (!s->b->sql)
        return w;
    while (i > 0 && (s->b->sql[i - 1] == ' ' || s->b->sql[i - 1] == '\t' ||
                     s->b->sql[i - 1] == '\n' || s->b->sql[i - 1] == '\r' || s->b->sql[i - 1] == '('))
        i--;
    if (i < (long)n)
        return w;
    char *z = idb_sql_arena_strndup(s->b->arena, s->b->sql + i - (long)n, n);
    if (!z || !name_ieq(z, w))
        return w;
    *off = (uint32_t)(i - (long)n);
    return z;
}

idb_sql_bx *idb_sql_bind_like(bind_state *s, const idb_sql_expr *e)
{
    const char *w = e->names[0].z;
    int n = e->third ? 3 : 2, is_agg;
    uint32_t off;

    if (strcmp(w, "REGEXP") == 0)
        return idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_REGEXP, e->off), NULL;
    /* x MATCH y is match(y, x): an fts5 constraint (codegen_fts.c) or, anywhere else, an error */
    int match = strcmp(w, "MATCH") == 0;
    if (!match && (idb_sql_bind_unsupported(s, strcmp(w, "GLOB") == 0 ? IDB_SQL_FEAT_EXPR_GLOB
                                                                        : IDB_SQL_FEAT_EXPR_LIKE, e->off) ||
                   (e->third && idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_ESCAPE, e->off))))
        return NULL;
    if ((e->flags & IDB_SQL_F_NEGATED) && s->b->err.code) { /* the NOT node, visited first */
        s->abort = 1;
        return NULL;
    }
    const char *name = op_spelling(s, e, &off);
    const idb_sql_func_def *def = check_call(s, name, n, NULL, off, &is_agg);
    if (s->fatal)
        return NULL;
    /* x LIKE y [ESCAPE z] is like(y, x [, z]) */
    const idb_sql_expr *in[3] = {e->right, e->left, e->third};
    idb_sql_bx **args = new_args(s, n);
    if (!args || !bind_args(s, in, n, 0, args))
        return NULL;
    if (s->b->err.code)
        return idb_sql_bind_new(s, IDB_SQL_BX_FUNCTION, off);
    return negate(s, e->off, make_call(s, def, name, off, args, n, 0, 0),
                  (e->flags & IDB_SQL_F_NEGATED) != 0);
}

idb_sql_bx *idb_sql_bind_between(bind_state *s, const idb_sql_expr *e)
{
    idb_sql_bx *a = idb_sql_bind_node(s, e->left);
    idb_sql_bx *lo = s->abort ? NULL : idb_sql_bind_node(s, e->right);
    idb_sql_bx *hi = s->abort ? NULL : idb_sql_bind_node(s, e->third);

    if (s->abort || !a || !lo || !hi)
        return NULL;
    idb_sql_bx *x = idb_sql_bind_new(s, IDB_SQL_BX_BETWEEN, e->off);
    if (!x)
        return NULL;
    x->a = a;
    x->b = lo;
    x->c = hi;
    x->cmp_aff = (uint8_t)idb_sql_compare_affinity(a->aff, lo->aff);
    x->cmp_aff2 = (uint8_t)idb_sql_compare_affinity(a->aff, hi->aff);
    x->constant = a->constant && lo->constant && hi->constant;
    return negate(s, e->off, x, (e->flags & IDB_SQL_F_NEGATED) != 0);
}

/* sqlite3ExprIsConstant on the parse tree (before names are resolved): literals, parameters,
 * TRUE / FALSE, and deterministic non-aggregate calls of the right arity, all the way down. */
static int parse_constant(const idb_sql_expr *e)
{
    int n;

    if (!e)
        return 1;
    switch (e->kind) {
    case IDB_SQL_E_INTEGER: case IDB_SQL_E_FLOAT: case IDB_SQL_E_STRING: case IDB_SQL_E_BLOB:
    case IDB_SQL_E_NULL: case IDB_SQL_E_VARIABLE:
        return 1;
    case IDB_SQL_E_ID:
        return e->nnames == 1 && e->names[0].quote == 0 &&
               (name_ieq(e->names[0].z, "true") || name_ieq(e->names[0].z, "false"));
    case IDB_SQL_E_SUBQUERY: case IDB_SQL_E_EXISTS: case IDB_SQL_E_RAISE: case IDB_SQL_E_STAR:
        return 0;
    case IDB_SQL_E_FUNCTION:
    case IDB_SQL_E_LIKE: {
        if (e->kind == IDB_SQL_E_FUNCTION && (e->window || e->filter))
            return 0;
        n = e->kind == IDB_SQL_E_LIKE ? (e->third ? 3 : 2) : e->list ? e->list->n : 0;
        const char *name = e->kind == IDB_SQL_E_LIKE ? e->names[0].z : e->names[0].z;
        const idb_sql_func_def *d = idb_sql_func_lookup(name, n, NULL);
        if (!d || (d->flags & IDB_SQL_FUNC_AGG) || !(d->flags & IDB_SQL_FUNC_CONST))
            return 0;
        break;
    }
    default:
        break;
    }
    if (e->select || !parse_constant(e->left) || !parse_constant(e->right) ||
        !parse_constant(e->third))
        return 0;
    for (int i = 0; e->list && i < e->list->n; i++)
        if (!parse_constant(e->list->items[i].expr))
            return 0;
    return 1;
}

int idb_sql_calls_function(const idb_sql_expr *e)
{
    if (!e)
        return 0;
    if (e->kind == IDB_SQL_E_FUNCTION || e->kind == IDB_SQL_E_LIKE)
        return 1;
    if (idb_sql_calls_function(e->left) || idb_sql_calls_function(e->right) || idb_sql_calls_function(e->third))
        return 1;
    for (int i = 0; e->list && i < e->list->n; i++)
        if (idb_sql_calls_function(e->list->items[i].expr))
            return 1;
    return 0;
}

idb_sql_bx *idb_sql_bind_in(bind_state *s, const idb_sql_expr *e)
{
    int negated = (e->flags & IDB_SQL_F_NEGATED) != 0;

    if (e->select) {
        if (!s->b->subquery)
            return idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_IN_SELECT, e->off), NULL;
        idb_sql_bx *l = idb_sql_bind_node(s, e->left);
        if (s->abort || s->fatal || !l)
            return NULL;
        return negate(s, e->off, idb_sql_bind_subquery(s, e, IDB_SQL_SUBQ_IN, l), negated);
    }
    if (e->flags & IDB_SQL_F_IN_TABLE)
        return idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_IN_TABLE, e->off), NULL;
    int n = e->list ? e->list->n : 0;
    if (n == 0) {
        /* x IN () is FALSE, x NOT IN () TRUE (parse.y); x is dropped unless it calls a function,
         * then the form is FALSE AND x / TRUE OR x, which resolves x but evaluates only the
         * constant */
        idb_sql_bx *k = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, e->off);
        if (!k)
            return NULL;
        idb_sql_value_set_int(&k->lit, negated);
        k->always = (uint8_t)(negated ? 1 : 2);
        k->constant = 1;
        if (!idb_sql_calls_function(e->left))
            return k;
        idb_sql_bx *a = idb_sql_bind_node(s, e->left);
        idb_sql_bx *x = idb_sql_bind_new(s, negated ? IDB_SQL_BX_OR : IDB_SQL_BX_AND, e->off);
        if (!a || !x || s->abort)
            return NULL;
        x->a = k;
        x->b = a;
        x->c = k; /* the simplified form */
        x->constant = a->constant;
        return x;
    }
    idb_sql_bx *a = idb_sql_bind_node(s, e->left);
    if (s->abort || s->fatal || !a)
        return NULL;
    if (n == 1 && parse_constant(e->list->items[0].expr) && e->left->kind != IDB_SQL_E_VECTOR) {
        /* parse.y: x IN (c) is x = +c (the + node is visited before c) */
        if (s->b->err.code) {
            s->abort = 1;
            return NULL;
        }
        idb_sql_bx *c = idb_sql_bind_node(s, e->list->items[0].expr);
        if (s->abort || !c)
            return NULL;
        return negate(s, e->off,
                      idb_sql_bind_compare(s, IDB_SQL_CMP_EQ, e->off, a,
                                           idb_sql_bind_strip(s, c), 0),
                      negated);
    }
    idb_sql_bx **args = new_args(s, n);
    for (int i = 0; args && i < n && !s->abort && !s->fatal; i++)
        args[i] = idb_sql_bind_node(s, e->list->items[i].expr);
    if (s->abort || s->fatal || !args) /* an argument failed: args holds NULLs */
        return NULL;
    idb_sql_bx *x = idb_sql_bind_new(s, IDB_SQL_BX_IN, e->off);
    if (!x)
        return NULL;
    x->a = a;
    x->args = args;
    x->nargs = n;
    x->cmp_aff = a->aff; /* exprINAffinity: the left side's affinity alone */
    x->eager = (uint8_t)(n > 2 && all_constant(args, n));
    x->constant = a->constant && all_constant(args, n);
    return negate(s, e->off, x, negated);
}

idb_sql_bx *idb_sql_bind_case(bind_state *s, const idb_sql_expr *e)
{
    int n = e->list ? e->list->n : 0;

    if (idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_CASE, e->off))
        return NULL;
    idb_sql_bx *x = idb_sql_bind_new(s, IDB_SQL_BX_CASE, e->off);
    idb_sql_bx **args = new_args(s, n);
    if (!x || !args)
        return NULL;
    if (e->left)
        x->a = idb_sql_bind_node(s, e->left);
    for (int i = 0; i < n && !s->abort && !s->fatal; i++)
        args[i] = idb_sql_bind_node(s, e->list->items[i].expr);
    if (e->right && !s->abort && !s->fatal)
        x->b = idb_sql_bind_node(s, e->right);
    if (s->abort || s->fatal || s->oom) /* an argument failed: args holds NULLs */
        return NULL;
    x->args = args;
    x->nargs = n;
    x->constant = (uint8_t)((!x->a || x->a->constant) && all_constant(args, n) &&
                            (!x->b || x->b->constant));
    if (x->a) {
        x->case_aff = idb_sql_arena_alloc(s->b->arena, (size_t)(n / 2 + 1));
        if (!x->case_aff) {
            s->oom = 1;
            return NULL;
        }
        for (int i = 0; i + 1 < n; i += 2)
            x->case_aff[i / 2] = (uint8_t)idb_sql_compare_affinity(x->a->aff, args[i]->aff);
    }
    return x;
}

idb_sql_bx *idb_sql_bind_arrow(bind_state *s, const idb_sql_expr *e)
{
    const char *name = e->op == IDB_SQL_OP_PTR ? "->" : "->>";
    const idb_sql_expr *in[2] = {e->left, e->right};
    int is_agg;

    if (idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_JSON_ARROW, e->off))
        return NULL;
    const idb_sql_func_def *def = check_call(s, name, 2, NULL, e->off, &is_agg);
    if (s->fatal)
        return NULL;
    idb_sql_bx **args = new_args(s, 2);
    if (!args) {
        s->oom = 1;
        return NULL;
    }
    if (!bind_args(s, in, 2, 0, args))
        return NULL;
    if (s->b->err.code)
        return idb_sql_bind_new(s, IDB_SQL_BX_FUNCTION, e->off); /* already an error */
    return make_call(s, def, name, e->off, args, 2, 0, 0);
}
