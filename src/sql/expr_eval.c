/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_eval.c
 * @brief The expression evaluator (expr.h): values the way SQLite 3.54.0's generated code
 *        computes them (sqlite3ExprCodeTarget) and conditions the way its jump code tests them
 *        (sqlite3ExprIfTrue / sqlite3ExprIfFalse), so evaluation order, laziness and which error
 *        is raised all match.
 *
 * @status Complete for 12a.
 * @issues Recursive: depth is bounded by the parser's expression-height limit (1000).
 * @todo None
 */
#include <stdlib.h>

#include "sql/affinity.h"
#include "sql/compare.h"
#include "sql/expr_int.h"
#include "sql/value_ops.h"

static int fail(idb_sql_eval *ev, int rc, const char *msg)
{
    if (!ev->rc) {
        ev->rc = rc;
        ev->errmsg = msg;
    }
    return ev->rc;
}

void idb_sql_eval_free(idb_sql_eval *ev)
{
    free(ev->errbuf);
    ev->errbuf = NULL;
}

static int eval_tmp(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *t)
{
    idb_sql_value_init(t);
    return idb_sql_eval_expr(ev, e, t);
}

/* A comparison's three-valued result (-1 on error). */
static int compare(idb_sql_eval *ev, int op, const idb_sql_value *l, const idb_sql_value *r,
                   int aff, const idb_sql_collation *coll, int nulleq)
{
    int rc = 0;
    int v = idb_sql_compare_op(op, l, r, aff, coll, nulleq, &rc);

    if (v < 0)
        fail(ev, rc, "out of memory");
    return v;
}

static int eval_compare(idb_sql_eval *ev, const idb_sql_bx *e)
{
    idb_sql_value l, r;
    int v = -1;

    if (eval_tmp(ev, e->a, &l) == 0 && eval_tmp(ev, e->b, &r) == 0) {
        v = compare(ev, e->sub, &l, &r, e->cmp_aff, e->coll, e->nulleq);
        idb_sql_value_clear(&r);
    }
    idb_sql_value_clear(&l);
    return v;
}

/* x BETWEEN y AND z as x >= y AND x <= z (x once); lazy = the jump form's short circuit. */
static int eval_between(idb_sql_eval *ev, const idb_sql_bx *e, int lazy, int jnull_first)
{
    idb_sql_value x, y, z;
    int c1 = -1, c2 = -1;

    if (eval_tmp(ev, e->a, &x) == 0 && eval_tmp(ev, e->b, &y) == 0) {
        c1 = compare(ev, IDB_SQL_CMP_GE, &x, &y, e->cmp_aff, e->coll, 0);
        idb_sql_value_clear(&y);
        int skip = lazy && (c1 == IDB_SQL_FALSE || (c1 == IDB_SQL_UNKNOWN && jnull_first));
        if (c1 >= 0 && !skip && eval_tmp(ev, e->c, &z) == 0) {
            c2 = compare(ev, IDB_SQL_CMP_LE, &x, &z, e->cmp_aff2, e->coll, 0);
            idb_sql_value_clear(&z);
        } else if (skip) {
            c2 = IDB_SQL_TRUE; /* not evaluated: the AND is decided by c1 */
        }
    }
    idb_sql_value_clear(&x);
    if (c1 < 0 || c2 < 0)
        return -1;
    if (c1 == IDB_SQL_FALSE || c2 == IDB_SQL_FALSE)
        return IDB_SQL_FALSE;
    return c1 == IDB_SQL_UNKNOWN || c2 == IDB_SQL_UNKNOWN ? IDB_SQL_UNKNOWN : IDB_SQL_TRUE;
}

/* x IN (list): TRUE at the first equal element; else UNKNOWN when x or an element is NULL. */
static int eval_in(idb_sql_eval *ev, const idb_sql_bx *e)
{
    idb_sql_value x, one, *rhs = NULL;
    int saw_null = 0, result = IDB_SQL_FALSE, n = e->nargs;

    if (e->eager) { /* SQLite fills an ephemeral index with the list first */
        rhs = malloc(sizeof *rhs * (size_t)n);
        if (!rhs)
            return fail(ev, IDB_SQL_NOMEM, "out of memory"), -1;
        for (int i = 0; i < n; i++)
            idb_sql_value_init(&rhs[i]);
        for (int i = 0; i < n && !ev->rc; i++)
            idb_sql_eval_expr(ev, e->args[i], &rhs[i]);
    }
    if (!ev->rc)
        eval_tmp(ev, e->a, &x);
    else
        idb_sql_value_init(&x);
    for (int i = 0; i < n && !ev->rc; i++) {
        const idb_sql_value *v = rhs ? &rhs[i] : &one;
        if (!rhs && eval_tmp(ev, e->args[i], &one))
            break;
        int c = compare(ev, IDB_SQL_CMP_EQ, &x, v, e->cmp_aff, e->coll, 0);
        if (!rhs)
            idb_sql_value_clear(&one);
        if (c == IDB_SQL_TRUE) {
            result = IDB_SQL_TRUE;
            break;
        }
        saw_null |= c == IDB_SQL_UNKNOWN;
    }
    if (result != IDB_SQL_TRUE && (saw_null || x.type == IDB_SQL_NULL))
        result = IDB_SQL_UNKNOWN;
    idb_sql_value_clear(&x);
    for (int i = 0; rhs && i < n; i++)
        idb_sql_value_clear(&rhs[i]);
    free(rhs);
    return ev->rc ? -1 : result;
}

static void set_tristate(idb_sql_value *out, int v)
{
    if (v == IDB_SQL_UNKNOWN)
        idb_sql_value_set_null(out);
    else
        idb_sql_value_set_int(out, v);
}

/* AND / OR in value context: both sides, then OP_And / OP_Or's three-valued table. */
static int eval_andor(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out)
{
    static const unsigned char and_logic[] = {0, 0, 0, 0, 1, 2, 0, 2, 2};
    static const unsigned char or_logic[] = {0, 1, 2, 1, 1, 1, 2, 1, 2};
    idb_sql_value l, r;

    if (e->c && e->c != e) { /* simplified: the truth of the alternative (OP_And r, r) */
        if (eval_tmp(ev, e->c, &l) == 0)
            set_tristate(out, idb_sql_value_truth(&l, 2));
        idb_sql_value_clear(&l);
        return ev->rc;
    }
    if (eval_tmp(ev, e->a, &l) == 0 && eval_tmp(ev, e->b, &r) == 0) {
        int v1 = idb_sql_value_truth(&l, 2), v2 = idb_sql_value_truth(&r, 2);
        set_tristate(out, (e->kind == IDB_SQL_BX_AND ? and_logic : or_logic)[v1 * 3 + v2]);
        idb_sql_value_clear(&r);
    }
    idb_sql_value_clear(&l);
    return ev->rc;
}

static int eval_case(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out)
{
    idb_sql_value x, w;

    idb_sql_value_init(&x);
    if (e->a && idb_sql_eval_expr(ev, e->a, &x))
        return ev->rc;
    for (int i = 0; i + 1 < e->nargs; i += 2) {
        int take;
        if (e->a) {
            if (eval_tmp(ev, e->args[i], &w))
                break;
            take = compare(ev, IDB_SQL_CMP_EQ, &x, &w, e->case_aff[i / 2], e->coll, 0);
            idb_sql_value_clear(&w);
            if (take < 0)
                break;
            take = take == IDB_SQL_TRUE;
        } else {
            take = idb_sql_eval_if_false(ev, e->args[i], 1);
            if (take < 0)
                break;
            take = !take;
        }
        if (take) {
            idb_sql_value_clear(&x);
            return idb_sql_eval_expr(ev, e->args[i + 1], out);
        }
    }
    idb_sql_value_clear(&x);
    if (ev->rc)
        return ev->rc;
    if (e->b)
        return idb_sql_eval_expr(ev, e->b, out);
    idb_sql_value_set_null(out);
    return IDB_SQL_OK;
}

static int eval_function(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out)
{
    idb_sql_value small[8], *vals = e->nargs <= 8 ? small : malloc(sizeof *vals * (size_t)e->nargs);
    idb_sql_value *argvs[8], **argv = e->nargs <= 8 ? argvs : malloc(sizeof *argv * (size_t)e->nargs);
    int i;

    if (!vals || !argv) {
        if (vals != small)
            free(vals);
        if (argv != argvs)
            free(argv);
        return fail(ev, IDB_SQL_NOMEM, "out of memory");
    }
    for (i = 0; i < e->nargs; i++) {
        argv[i] = &vals[i];
        if (eval_tmp(ev, e->args[i], &vals[i])) {
            i++;
            break;
        }
    }
    if (!ev->rc) {
        idb_sql_func_ctx c = {0};
        c.def = e->func;
        c.result = out;
        c.coll = e->coll;
        c.env = ev->env;
        idb_sql_value_set_null(out);
        e->func->fn(&c, e->nargs, argv);
        if (c.rc) {
            idb_sql_value_set_null(out);
            if (c.errfree) { /* ev->rc is 0 here: this error is the first */
                free(ev->errbuf);
                ev->errbuf = c.errfree;
                c.errfree = NULL;
            }
            fail(ev, c.rc, c.errmsg);
        }
        free(c.errfree);
    }
    while (i-- > 0)
        idb_sql_value_clear(&vals[i]);
    if (vals != small)
        free(vals);
    if (argv != argvs)
        free(argv);
    return ev->rc;
}

static int eval_unary(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out)
{
    idb_sql_value a, zero;

    if (eval_tmp(ev, e->a, &a) == 0) {
        switch (e->kind) {
        case IDB_SQL_BX_NEG:
            idb_sql_value_init(&zero);
            idb_sql_value_set_int(&zero, 0);
            idb_sql_op_arith(IDB_SQL_ARITH_SUB, &zero, &a, out);
            break;
        case IDB_SQL_BX_NOT:
            idb_sql_op_not(&a, out);
            break;
        case IDB_SQL_BX_BITNOT:
            idb_sql_op_bitnot(&a, out);
            break;
        case IDB_SQL_BX_ISNULL:
            idb_sql_value_set_int(out, a.type == IDB_SQL_NULL);
            break;
        case IDB_SQL_BX_NOTNULL:
            idb_sql_value_set_int(out, a.type != IDB_SQL_NULL);
            break;
        case IDB_SQL_BX_TRUTH: /* OP_IsTrue: truth (NULL -> !is_true), xor (is_true ^ IS) */
            idb_sql_value_set_int(out, idb_sql_value_truth(&a, !e->is_true) ^ (e->is_true ^ !e->is_not));
            break;
        default: /* CAST */
            idb_sql_value_move(out, &a);
            if (idb_sql_cast(out, e->cast_aff))
                fail(ev, IDB_SQL_NOMEM, "out of memory");
            break;
        }
    }
    idb_sql_value_clear(&a);
    return ev->rc;
}

static int eval_binary(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out)
{
    idb_sql_value l, r;

    if (eval_tmp(ev, e->a, &l) == 0 && eval_tmp(ev, e->b, &r) == 0) {
        if (e->kind == IDB_SQL_BX_ARITH) {
            idb_sql_op_arith(e->sub, &l, &r, out);
        } else if (e->kind == IDB_SQL_BX_BIT) {
            idb_sql_op_bit(e->sub, &l, &r, out);
        } else {
            int rc = idb_sql_op_concat(&l, &r, out);
            if (rc)
                fail(ev, rc, rc == IDB_SQL_TOOBIG ? "string or blob too big" : "out of memory");
        }
        idb_sql_value_clear(&r);
    }
    idb_sql_value_clear(&l);
    return ev->rc;
}

int idb_sql_eval_expr(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out)
{
    int v;

    if (ev->rc)
        return ev->rc;
    switch (e->kind) {
    case IDB_SQL_BX_LITERAL:
        return idb_sql_value_copy(out, &e->lit) ? fail(ev, IDB_SQL_NOMEM, "out of memory") : 0;
    case IDB_SQL_BX_COLUMN:
        if (!ev->row || e->index < 0 || e->index >= ev->ncols)
            return fail(ev, IDB_SQL_ERROR, "no row");
        return idb_sql_value_copy(out, &ev->row[e->index]) ? fail(ev, IDB_SQL_NOMEM, "out of memory") : 0;
    case IDB_SQL_BX_VARIABLE:
        if (e->index < 1 || e->index > ev->nparams) {
            idb_sql_value_set_null(out);
            return 0;
        }
        return idb_sql_value_copy(out, &ev->params[e->index - 1]) ? fail(ev, IDB_SQL_NOMEM, "out of memory") : 0;
    case IDB_SQL_BX_NEG: case IDB_SQL_BX_NOT: case IDB_SQL_BX_BITNOT: case IDB_SQL_BX_ISNULL:
    case IDB_SQL_BX_NOTNULL: case IDB_SQL_BX_TRUTH: case IDB_SQL_BX_CAST:
        return eval_unary(ev, e, out);
    case IDB_SQL_BX_ARITH: case IDB_SQL_BX_BIT: case IDB_SQL_BX_CONCAT:
        return eval_binary(ev, e, out);
    case IDB_SQL_BX_COMPARE:
        v = eval_compare(ev, e);
        break;
    case IDB_SQL_BX_BETWEEN:
        v = eval_between(ev, e, 0, 0);
        break;
    case IDB_SQL_BX_IN:
        v = eval_in(ev, e);
        break;
    case IDB_SQL_BX_AND: case IDB_SQL_BX_OR:
        return eval_andor(ev, e, out);
    case IDB_SQL_BX_CASE:
        return eval_case(ev, e, out);
    case IDB_SQL_BX_FUNCTION:
        return eval_function(ev, e, out);
    case IDB_SQL_BX_COALESCE:
        for (int i = 0; i < e->nargs; i++)
            if (idb_sql_eval_expr(ev, e->args[i], out) || out->type != IDB_SQL_NULL)
                break;
        return ev->rc;
    case IDB_SQL_BX_AGG:
        if (!ev->agg)
            return fail(ev, IDB_SQL_ERROR, "misuse of aggregate");
        return idb_sql_value_copy(out, &ev->agg[e->index]) ? fail(ev, IDB_SQL_NOMEM, "out of memory") : 0;
    default:
        return fail(ev, IDB_SQL_ERROR, "unsupported expression");
    }
    if (v < 0)
        return ev->rc;
    set_tristate(out, v);
    return IDB_SQL_OK;
}

/* ---- conditions (jump code) ---- */

/* The jump a three-valued result takes: TRUE -> on_true, FALSE -> on_false, NULL -> jnull. */
static int jump_of(int v, int on_true, int jnull)
{
    if (v < 0)
        return -1;
    if (v == IDB_SQL_UNKNOWN)
        return jnull ? 1 : 0;
    return v == IDB_SQL_TRUE ? on_true : !on_true;
}

/* OP_If (sense 1) / OP_IfNot (sense 0) on the value of e, unless e is an always-literal. */
static int jump_default(idb_sql_eval *ev, const idb_sql_bx *e, int jnull, int sense)
{
    idb_sql_value v;

    if (e->always)
        return (e->always == 1) == sense;
    if (eval_tmp(ev, e, &v)) {
        idb_sql_value_clear(&v);
        return -1;
    }
    int r = v.type == IDB_SQL_NULL ? (jnull != 0) : idb_sql_value_truth(&v, 0) == sense;
    idb_sql_value_clear(&v);
    return r;
}

int idb_sql_eval_if_true(idb_sql_eval *ev, const idb_sql_bx *e, int jnull)
{
    int r;

    if (ev->rc)
        return -1;
    if (e->opaque)
        return jump_default(ev, e, jnull, 1);
    switch (e->kind) {
    case IDB_SQL_BX_AND:
    case IDB_SQL_BX_OR:
        if (e->c && e->c != e)
            return idb_sql_eval_if_true(ev, e->c, jnull);
        if (e->kind == IDB_SQL_BX_AND) {
            r = idb_sql_eval_if_false(ev, e->a, !jnull);
            return r ? (r < 0 ? -1 : 0) : idb_sql_eval_if_true(ev, e->b, jnull);
        }
        r = idb_sql_eval_if_true(ev, e->a, jnull);
        return r ? r : idb_sql_eval_if_true(ev, e->b, jnull);
    case IDB_SQL_BX_NOT:
        return idb_sql_eval_if_false(ev, e->a, jnull);
    case IDB_SQL_BX_TRUTH:
        if (e->is_true ^ e->is_not)
            return idb_sql_eval_if_true(ev, e->a, e->is_not);
        return idb_sql_eval_if_false(ev, e->a, e->is_not);
    case IDB_SQL_BX_COMPARE:
        return jump_of(eval_compare(ev, e), 1, jnull);
    case IDB_SQL_BX_BETWEEN:
        return jump_of(eval_between(ev, e, 1, !jnull), 1, jnull);
    case IDB_SQL_BX_IN:
        return jump_of(eval_in(ev, e), 1, jnull);
    case IDB_SQL_BX_ISNULL:
    case IDB_SQL_BX_NOTNULL: {
        idb_sql_value v;
        if (eval_tmp(ev, e->a, &v))
            return idb_sql_value_clear(&v), -1;
        r = (v.type == IDB_SQL_NULL) == (e->kind == IDB_SQL_BX_ISNULL);
        idb_sql_value_clear(&v);
        return r;
    }
    default:
        return jump_default(ev, e, jnull, 1);
    }
}

int idb_sql_eval_if_false(idb_sql_eval *ev, const idb_sql_bx *e, int jnull)
{
    int r;

    if (ev->rc)
        return -1;
    if (e->opaque)
        return jump_default(ev, e, jnull, 0);
    switch (e->kind) {
    case IDB_SQL_BX_AND:
    case IDB_SQL_BX_OR:
        if (e->c && e->c != e)
            return idb_sql_eval_if_false(ev, e->c, jnull);
        if (e->kind == IDB_SQL_BX_AND) {
            r = idb_sql_eval_if_false(ev, e->a, jnull);
            return r ? r : idb_sql_eval_if_false(ev, e->b, jnull);
        }
        r = idb_sql_eval_if_true(ev, e->a, !jnull);
        return r ? (r < 0 ? -1 : 0) : idb_sql_eval_if_false(ev, e->b, jnull);
    case IDB_SQL_BX_NOT:
        return idb_sql_eval_if_true(ev, e->a, jnull);
    case IDB_SQL_BX_TRUTH:
        if (e->is_true ^ e->is_not)
            return idb_sql_eval_if_false(ev, e->a, !e->is_not);
        return idb_sql_eval_if_true(ev, e->a, !e->is_not);
    case IDB_SQL_BX_COMPARE:
        return jump_of(eval_compare(ev, e), 0, jnull);
    case IDB_SQL_BX_BETWEEN:
        return jump_of(eval_between(ev, e, 1, jnull), 0, jnull);
    case IDB_SQL_BX_IN:
        return jump_of(eval_in(ev, e), 0, jnull);
    case IDB_SQL_BX_ISNULL:
    case IDB_SQL_BX_NOTNULL: {
        idb_sql_value v;
        if (eval_tmp(ev, e->a, &v))
            return idb_sql_value_clear(&v), -1;
        r = (v.type == IDB_SQL_NULL) != (e->kind == IDB_SQL_BX_ISNULL);
        idb_sql_value_clear(&v);
        return r;
    }
    default:
        return jump_default(ev, e, jnull, 0);
    }
}
