/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_expr.c
 * @brief Compiling bound expressions (expr.h) to VM code (vdbe.h): value code as SQLite's
 *        sqlite3ExprCodeTarget, condition code as sqlite3ExprIfTrue / sqlite3ExprIfFalse.
 *
 * @status Complete for every 12a expression node.
 * @issues None
 * @todo Phase 15: subqueries, EXISTS, IN (SELECT ...).
 *
 * Each function here mirrors its counterpart in expr_eval.c (the tree evaluator, which matched
 * SQLite over the 12a differential): the same operands in the same order, the same laziness
 * (CASE, coalesce, the jump forms of AND / OR / BETWEEN), the same eager IN lists. The
 * evaluator stays the reference: tests/test_sql_vdbe.c runs every 12a case and the fuzz stream
 * both ways. Subqueries (which the evaluator has not) go last: an operator with one on one side
 * evaluates the other side first and skips the subquery when that side decides (SQLite's
 * exprEvalRhsFirst, exprComputeOperands, exprCodeTargetAndOr).
 */
#include <string.h>

#include "sql/codegen.h"
#include "sql/value_ops.h"

static int cmp_op(int sub)
{
    switch (sub) {
    case IDB_SQL_CMP_EQ: return IDB_OP_Eq;
    case IDB_SQL_CMP_NE: return IDB_OP_Ne;
    case IDB_SQL_CMP_LT: return IDB_OP_Lt;
    case IDB_SQL_CMP_LE: return IDB_OP_Le;
    case IDB_SQL_CMP_GT: return IDB_OP_Gt;
    default: return IDB_OP_Ge;
    }
}

/* r[target] = the three-valued result of a <op> b (both already in registers). */
static void compare_store(idb_cg *g, int sub, int ra, int rb, int target, int aff,
                          const idb_sql_collation *coll, int nulleq)
{
    int a = idb_cg_op(g, cmp_op(sub), ra, rb, target);
    idb_vop *o = idb_cg_at(g, a);

    o->p5 = IDB_CMP_STORE | (nulleq ? IDB_CMP_NULLEQ : 0);
    o->aff = (uint8_t)aff;
    o->coll = coll;
}

/* Jump to label on the three-valued r[reg] as jump_of(v, on_true, jnull). */
static void tri_jump(idb_cg *g, int reg, int label, int on_true, int jnull)
{
    int a = idb_cg_op(g, IDB_OP_TriJump, reg, label, 0);

    idb_cg_at(g, a)->p5 = (uint16_t)((on_true ? IDB_CMP_ONTRUE : 0) | (jnull ? IDB_CMP_JNULL : 0));
}

void idb_cg_column(idb_cg *g, int cur, int slot, int target, uint32_t off)
{
    idb_cg_scope *sc = g->sc;
    const idb_cg_src *s;

    for (int k = 0; k < sc->nmap; k++) {
        if (sc->map[k].cur == cur && sc->map[k].slot == slot) {
            idb_cg_op(g, IDB_OP_Copy, sc->map[k].reg, target, 1);
            return;
        }
    }
    s = idb_cg_src_of(g, cur);
    if (s && s->kind == IDB_CG_SRC_ROWS) {
        idb_cg_op(g, IDB_OP_Copy, s->reg + slot, target, 1);
        return;
    }
    if (s && s->kind == IDB_CG_SRC_REG) {
        idb_cg_op(g, IDB_OP_Copy, slot == IDB_CG_ROWID_SLOT || slot == s->ti->ipk ? s->reg : s->reg + 1 + slot, target, 1);
        return;
    }
    if (s) {
        if (slot == IDB_CG_ROWID_SLOT || slot == s->ti->ipk)
            idb_cg_op(g, IDB_OP_Rowid, cur, target, 0);
        else
            idb_cg_op(g, IDB_OP_Column, cur, slot + 1, target);
        return;
    }
    for (const idb_cg_scope *b = sc; b; b = b->outer) { /* the nearest boundary's parameter */
        for (int k = 0; b->boundary && k < b->nparams; k++) {
            if (b->params[k].cur == cur && b->params[k].slot == slot) {
                idb_cg_op(g, IDB_OP_Copy, b->params[k].reg, target, 1);
                return;
            }
        }
        if (b->boundary)
            break;
    }
    for (const idb_cg_scope *b = sc->outer; b; b = b->outer) { /* a row in registers (NEW / OLD) */
        for (int i = 0; i < b->nsrc; i++) {
            const idb_cg_src *x = &b->src[i];
            if (x->cur == cur && x->kind == IDB_CG_SRC_REG) {
                idb_cg_op(g, IDB_OP_Copy, slot == IDB_CG_ROWID_SLOT || slot == x->ti->ipk ? x->reg : x->reg + 1 + slot,
                          target, 1);
                return;
            }
        }
    }
    idb_cg_error(g, IDB_SQL_ERROR, (int)off, "no such column");
}

static void code_column(idb_cg *g, const idb_sql_bx *e, int target)
{
    int slot = e->index;

    if (slot >= IDB_CG_ALIAS_SLOT) {
        idb_cg_expr(g, g->sc->res[slot - IDB_CG_ALIAS_SLOT], target);
        return;
    }
    idb_cg_column(g, e->cur, slot, target, e->off);
}

/* SQLite's sqlite3ExprCanBeNull, for operand order: a literal other than NULL (under a unary minus)
 * cannot be. It also excepts NOT NULL columns; reading a column first or second is the same. */
static int can_be_null(const idb_sql_bx *e)
{
    while (e->kind == IDB_SQL_BX_NEG)
        e = e->a;
    return e->kind != IDB_SQL_BX_LITERAL || e->lit.type == IDB_SQL_NULL;
}

/* The left side of a binary operator into r, the right into r + 1, as SQLite's exprComputeOperands:
 * with a subquery on the left only, the right side first; a NULL on the side without the subquery
 * jumps to null before the subquery runs. Returns 1 when that jump exists. */
static int operands(idb_cg *g, const idb_sql_bx *e, int r, int null)
{
    int lsub = idb_cg_has_subquery(e->a), rsub = idb_cg_has_subquery(e->b), skip = 0;

    if (lsub && !rsub && can_be_null(e->b)) {
        idb_cg_expr(g, e->b, r + 1);
        idb_cg_op(g, IDB_OP_IsNull, r + 1, null, 0);
        idb_cg_expr(g, e->a, r);
        return 1;
    }
    idb_cg_expr(g, e->a, r);
    if (rsub && can_be_null(e->a)) {
        idb_cg_op(g, IDB_OP_IsNull, r, null, 0);
        skip = 1;
    }
    idb_cg_expr(g, e->b, r + 1);
    return skip;
}

/* The end of a value whose operands() may have jumped to null: target is NULL there. */
static void null_skip(idb_cg *g, int skipped, int null, int target)
{
    if (skipped) {
        int end = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
        idb_cg_here(g, null);
        idb_cg_op(g, IDB_OP_Null, 0, target, target);
        idb_cg_here(g, end);
    }
}

/* The side of AND / OR that goes first is the right one when only the left holds a subquery
 * (SQLite's exprEvalRhsFirst), so the subquery is skipped when the other side decides. */
static int rhs_first(const idb_sql_bx *e)
{
    return idb_cg_has_subquery(e->a) && !idb_cg_has_subquery(e->b);
}

/* a AND b / a OR b as a value into target (r, r + 1 the operands), as SQLite's
 * exprCodeTargetAndOr: both sides, unless one holds a subquery. Then the other side goes first
 * (the right one when only the left holds one), and when it decides the result (false for AND,
 * true for OR) the subquery's side is not evaluated. */
static void code_andor(idb_cg *g, const idb_sql_bx *e, int r, int target)
{
    int skipop = e->kind == IDB_SQL_BX_AND ? IDB_OP_IfNot : IDB_OP_If;
    int skip = 0, decided = 0;

    if (rhs_first(e)) {
        idb_cg_expr(g, e->b, r + 1);
        skip = idb_cg_label(g);
        decided = r + 1;
        idb_cg_op(g, skipop, r + 1, skip, 0);
        idb_cg_expr(g, e->a, r);
    } else {
        idb_cg_expr(g, e->a, r);
        if (idb_cg_has_subquery(e->b)) {
            skip = idb_cg_label(g);
            decided = r;
            idb_cg_op(g, skipop, r, skip, 0);
        }
        idb_cg_expr(g, e->b, r + 1);
    }
    idb_cg_op(g, e->kind == IDB_SQL_BX_AND ? IDB_OP_And : IDB_OP_Or, r, r + 1, target);
    if (skip) {
        int end = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
        idb_cg_here(g, skip);
        idb_cg_op(g, IDB_OP_Truth, decided, target, 0);
        idb_cg_here(g, end);
    }
}

/* x BETWEEN y AND z (value form: z always evaluated once y is). */
static void code_between(idb_cg *g, const idb_sql_bx *e, int target, int lazy, int jnull_first)
{
    int r = idb_cg_reg(g, 5), skip = idb_cg_label(g), comb = idb_cg_label(g);

    idb_cg_expr(g, e->a, r);
    idb_cg_expr(g, e->b, r + 1);
    compare_store(g, IDB_SQL_CMP_GE, r, r + 1, r + 3, e->cmp_aff, e->coll, 0);
    if (lazy) {
        int a = idb_cg_op(g, IDB_OP_BetweenSkip, r + 3, skip, 0);
        idb_cg_at(g, a)->p5 = (uint16_t)jnull_first;
    }
    idb_cg_expr(g, e->c, r + 2);
    compare_store(g, IDB_SQL_CMP_LE, r, r + 2, r + 4, e->cmp_aff2, e->coll, 0);
    if (lazy) {
        idb_cg_op(g, IDB_OP_Goto, 0, comb, 0);
        idb_cg_here(g, skip);
        idb_cg_op(g, IDB_OP_Integer, 1, r + 4, 0); /* not evaluated: c1 decides */
        idb_cg_here(g, comb);
    }
    idb_cg_op(g, IDB_OP_And, r + 3, r + 4, target);
}

/* x IN (list) into r[target] (1, 0 or NULL). */
static void code_in(idb_cg *g, const idb_sql_bx *e, int target)
{
    int n = e->nargs, rx = idb_cg_reg(g, 1), base = e->eager ? idb_cg_reg(g, n ? n : 1) : 0;
    int one = e->eager ? 0 : idb_cg_reg(g, 1), end = idb_cg_label(g), acc = idb_cg_reg(g, 1);

    if (e->eager) { /* SQLite fills an ephemeral index with the list first */
        for (int i = 0; i < n; i++)
            idb_cg_expr(g, e->args[i], base + i);
    }
    idb_cg_expr(g, e->a, rx);
    idb_cg_op(g, IDB_OP_Integer, 0, acc, 0);
    for (int i = 0; i < n; i++) {
        int elem = e->eager ? base + i : one, a;
        if (!e->eager)
            idb_cg_expr(g, e->args[i], one);
        a = idb_cg_op(g, IDB_OP_InCmp, rx, elem, acc);
        idb_vop *o = idb_cg_at(g, a);
        o->aff = e->cmp_aff;
        o->coll = e->coll;
        o->p4.i = end;
    }
    idb_cg_op(g, IDB_OP_InEnd, rx, acc, 0);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Copy, acc, target, 1);
}

static void code_case(idb_cg *g, const idb_sql_bx *e, int target)
{
    int end = idb_cg_label(g), rx = 0;

    if (e->a) {
        rx = idb_cg_reg(g, 1);
        idb_cg_expr(g, e->a, rx);
    }
    for (int i = 0; i + 1 < e->nargs; i += 2) {
        int next = idb_cg_label(g);
        if (e->a) {
            int rw = idb_cg_reg(g, 1), a;
            idb_cg_expr(g, e->args[i], rw);
            a = idb_cg_op(g, IDB_OP_Ne, rx, rw, next); /* not TRUE: next WHEN */
            idb_vop *o = idb_cg_at(g, a);
            o->p5 = IDB_CMP_ONTRUE | IDB_CMP_JNULL;
            o->aff = e->case_aff[i / 2];
            o->coll = e->coll;
        } else {
            idb_cg_if_false(g, e->args[i], next, 1);
        }
        idb_cg_expr(g, e->args[i + 1], target);
        idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
        idb_cg_here(g, next);
    }
    if (e->b)
        idb_cg_expr(g, e->b, target);
    else
        idb_cg_op(g, IDB_OP_Null, 0, target, target);
    idb_cg_here(g, end);
}

void idb_cg_expr(idb_cg *g, const idb_sql_bx *e, int target)
{
    int r;

    if (g->rc || !e)
        return;
    switch (e->kind) {
    case IDB_SQL_BX_LITERAL:
        idb_cg_value(g, &e->lit, target);
        return;
    case IDB_SQL_BX_RAISE: /* sqlite3ExprCodeTarget TK_RAISE */
        if (!g->trig_ti) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "RAISE() may only be used within a trigger-program");
            return;
        }
        r = idb_cg_reg(g, 1);
        if (e->sub != IDB_SQL_RAISE_IGNORE)
            idb_cg_expr(g, e->a, r);
        idb_cg_op(g, IDB_OP_Raise, e->sub, r, 0);
        idb_cg_op(g, IDB_OP_Null, 0, target, target);
        return;
    case IDB_SQL_BX_COLUMN:
        code_column(g, e, target);
        return;
    case IDB_SQL_BX_VARIABLE:
        idb_cg_op(g, IDB_OP_Variable, e->index, target, 0);
        return;
    case IDB_SQL_BX_NEG:
        r = idb_cg_reg(g, 2);
        idb_cg_expr(g, e->a, r + 1);
        idb_cg_op(g, IDB_OP_Integer, 0, r, 0);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Arith, r, r + 1, target))->p5 = IDB_SQL_ARITH_SUB;
        return;
    case IDB_SQL_BX_NOT:
    case IDB_SQL_BX_BITNOT:
        r = idb_cg_reg(g, 1);
        idb_cg_expr(g, e->a, r);
        idb_cg_op(g, e->kind == IDB_SQL_BX_NOT ? IDB_OP_Not : IDB_OP_BitNot, r, target, 0);
        return;
    case IDB_SQL_BX_ISNULL:
    case IDB_SQL_BX_NOTNULL:
        r = idb_cg_reg(g, 1);
        idb_cg_expr(g, e->a, r);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_IsNullValue, r, target, 0))->p5 = e->kind == IDB_SQL_BX_NOTNULL;
        return;
    case IDB_SQL_BX_TRUTH:
        r = idb_cg_reg(g, 1);
        idb_cg_expr(g, e->a, r);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_IsTrue, r, target, e->is_true))->p5 = e->is_not;
        return;
    case IDB_SQL_BX_CAST:
        idb_cg_expr(g, e->a, target);
        idb_cg_op(g, IDB_OP_Cast, target, e->cast_aff, 0);
        return;
    case IDB_SQL_BX_ARITH:
    case IDB_SQL_BX_BIT:
    case IDB_SQL_BX_CONCAT: {
        int op = e->kind == IDB_SQL_BX_ARITH ? IDB_OP_Arith : e->kind == IDB_SQL_BX_BIT ? IDB_OP_Bit : IDB_OP_Concat;
        int null = idb_cg_label(g), skipped;
        r = idb_cg_reg(g, 2);
        skipped = operands(g, e, r, null);
        idb_cg_at(g, idb_cg_op(g, op, r, r + 1, target))->p5 = e->sub;
        null_skip(g, skipped, null, target);
        return;
    }
    case IDB_SQL_BX_COMPARE: {
        int null = idb_cg_label(g), skipped = 0;
        r = idb_cg_reg(g, 2);
        if (e->nulleq) { /* IS / IS NOT: both sides, in order */
            idb_cg_expr(g, e->a, r);
            idb_cg_expr(g, e->b, r + 1);
        } else {
            skipped = operands(g, e, r, null);
        }
        compare_store(g, e->sub, r, r + 1, target, e->cmp_aff, e->coll, e->nulleq);
        null_skip(g, skipped, null, target);
        return;
    }
    case IDB_SQL_BX_BETWEEN:
        code_between(g, e, target, 0, 0);
        return;
    case IDB_SQL_BX_IN:
        code_in(g, e, target);
        return;
    case IDB_SQL_BX_AND:
    case IDB_SQL_BX_OR:
        r = idb_cg_reg(g, 2);
        if (e->c && e->c != e) { /* simplified: the truth of the alternative */
            idb_cg_expr(g, e->c, r);
            idb_cg_op(g, IDB_OP_Truth, r, target, 0);
            return;
        }
        code_andor(g, e, r, target);
        return;
    case IDB_SQL_BX_CASE:
        code_case(g, e, target);
        return;
    case IDB_SQL_BX_FUNCTION: {
        int n = e->nargs;
        if (idb_cg_fts_call(g, e, target)) /* bm25(f, ...) on an fts5 table */
            return;
        r = idb_cg_reg(g, n ? n : 1);
        for (int i = 0; i < n; i++)
            idb_cg_expr(g, e->args[i], r + i);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Function, r, n, target))->p4.bx = e;
        return;
    }
    case IDB_SQL_BX_COALESCE: {
        int end = idb_cg_label(g);
        for (int i = 0; i < e->nargs; i++) {
            idb_cg_expr(g, e->args[i], target);
            if (i + 1 < e->nargs)
                idb_cg_op(g, IDB_OP_NotNull, target, end, 0);
        }
        if (e->nargs == 0)
            idb_cg_op(g, IDB_OP_Null, 0, target, target);
        idb_cg_here(g, end);
        return;
    }
    case IDB_SQL_BX_AGG:
        if (!g->sc->agg_reg || e->index < 0 || e->index >= g->sc->nagg_reg) {
            idb_cg_error(g, IDB_SQL_ERROR, (int)e->off, "misuse of aggregate: %s()", e->name ? e->name : "");
            return;
        }
        idb_cg_op(g, IDB_OP_Copy, g->sc->agg_reg[e->index], target, 1);
        return;
    case IDB_SQL_BX_SUBQUERY:
        idb_cg_subquery_code(g, e, target);
        return;
    default:
        idb_cg_error(g, IDB_SQL_ERROR, (int)e->off, "unsupported expression");
        return;
    }
}

/* ---- conditions ---- */

/* OP_If / OP_IfNot on the value of e, unless e is an always-literal. */
static void jump_default(idb_cg *g, const idb_sql_bx *e, int label, int jnull, int sense)
{
    int r;

    if (e->always) {
        if ((e->always == 1) == sense)
            idb_cg_op(g, IDB_OP_Goto, 0, label, 0);
        return;
    }
    r = idb_cg_reg(g, 1);
    idb_cg_expr(g, e, r);
    idb_cg_op(g, sense ? IDB_OP_If : IDB_OP_IfNot, r, label, jnull != 0);
}

static void cond_compare(idb_cg *g, const idb_sql_bx *e, int label, int on_true, int jnull)
{
    int r = idb_cg_reg(g, 2), a, after = idb_cg_label(g);

    if (e->nulleq) {
        idb_cg_expr(g, e->a, r);
        idb_cg_expr(g, e->b, r + 1);
    } else {
        operands(g, e, r, jnull ? label : after); /* a NULL side: the comparison's NULL outcome */
    }
    a = idb_cg_op(g, cmp_op(e->sub), r, r + 1, label);
    idb_vop *o = idb_cg_at(g, a);
    o->p5 = (uint16_t)((on_true ? IDB_CMP_ONTRUE : 0) | (jnull ? IDB_CMP_JNULL : 0) |
                       (e->nulleq ? IDB_CMP_NULLEQ : 0));
    o->aff = e->cmp_aff;
    o->coll = e->coll;
    idb_cg_here(g, after);
}

static void cond_null(idb_cg *g, const idb_sql_bx *e, int label, int on_null)
{
    int r = idb_cg_reg(g, 1);

    idb_cg_expr(g, e->a, r);
    idb_cg_op(g, on_null ? IDB_OP_IsNull : IDB_OP_NotNull, r, label, 0);
}

static const idb_sql_bx *first(const idb_sql_bx *e)
{
    return rhs_first(e) ? e->b : e->a;
}

static const idb_sql_bx *second(const idb_sql_bx *e)
{
    return rhs_first(e) ? e->a : e->b;
}

void idb_cg_if_true(idb_cg *g, const idb_sql_bx *e, int label, int jnull)
{
    int r;

    if (g->rc)
        return;
    if (e->opaque) {
        jump_default(g, e, label, jnull, 1);
        return;
    }
    switch (e->kind) {
    case IDB_SQL_BX_AND:
    case IDB_SQL_BX_OR:
        if (e->c && e->c != e) {
            idb_cg_if_true(g, e->c, label, jnull);
        } else if (e->kind == IDB_SQL_BX_AND) {
            int skip = idb_cg_label(g);
            idb_cg_if_false(g, first(e), skip, !jnull);
            idb_cg_if_true(g, second(e), label, jnull);
            idb_cg_here(g, skip);
        } else {
            idb_cg_if_true(g, first(e), label, jnull);
            idb_cg_if_true(g, second(e), label, jnull);
        }
        return;
    case IDB_SQL_BX_NOT:
        idb_cg_if_false(g, e->a, label, jnull);
        return;
    case IDB_SQL_BX_TRUTH:
        if (e->is_true ^ e->is_not)
            idb_cg_if_true(g, e->a, label, e->is_not);
        else
            idb_cg_if_false(g, e->a, label, e->is_not);
        return;
    case IDB_SQL_BX_COMPARE:
        cond_compare(g, e, label, 1, jnull);
        return;
    case IDB_SQL_BX_BETWEEN:
        r = idb_cg_reg(g, 1);
        code_between(g, e, r, 1, !jnull);
        tri_jump(g, r, label, 1, jnull);
        return;
    case IDB_SQL_BX_IN:
        r = idb_cg_reg(g, 1);
        code_in(g, e, r);
        tri_jump(g, r, label, 1, jnull);
        return;
    case IDB_SQL_BX_ISNULL:
    case IDB_SQL_BX_NOTNULL:
        cond_null(g, e, label, e->kind == IDB_SQL_BX_ISNULL);
        return;
    default:
        jump_default(g, e, label, jnull, 1);
        return;
    }
}

void idb_cg_if_false(idb_cg *g, const idb_sql_bx *e, int label, int jnull)
{
    int r;

    if (g->rc)
        return;
    if (e->opaque) {
        jump_default(g, e, label, jnull, 0);
        return;
    }
    switch (e->kind) {
    case IDB_SQL_BX_AND:
    case IDB_SQL_BX_OR:
        if (e->c && e->c != e) {
            idb_cg_if_false(g, e->c, label, jnull);
        } else if (e->kind == IDB_SQL_BX_AND) {
            idb_cg_if_false(g, first(e), label, jnull);
            idb_cg_if_false(g, second(e), label, jnull);
        } else {
            int skip = idb_cg_label(g);
            idb_cg_if_true(g, first(e), skip, !jnull);
            idb_cg_if_false(g, second(e), label, jnull);
            idb_cg_here(g, skip);
        }
        return;
    case IDB_SQL_BX_NOT:
        idb_cg_if_true(g, e->a, label, jnull);
        return;
    case IDB_SQL_BX_TRUTH:
        if (e->is_true ^ e->is_not)
            idb_cg_if_false(g, e->a, label, !e->is_not);
        else
            idb_cg_if_true(g, e->a, label, !e->is_not);
        return;
    case IDB_SQL_BX_COMPARE:
        cond_compare(g, e, label, 0, jnull);
        return;
    case IDB_SQL_BX_BETWEEN:
        r = idb_cg_reg(g, 1);
        code_between(g, e, r, 1, jnull);
        tri_jump(g, r, label, 0, jnull);
        return;
    case IDB_SQL_BX_IN:
        r = idb_cg_reg(g, 1);
        code_in(g, e, r);
        tri_jump(g, r, label, 0, jnull);
        return;
    case IDB_SQL_BX_ISNULL:
    case IDB_SQL_BX_NOTNULL:
        cond_null(g, e, label, e->kind != IDB_SQL_BX_ISNULL);
        return;
    default:
        jump_default(g, e, label, jnull, 0);
        return;
    }
}

/* ---- tree tests ---- */

int idb_cg_has_agg(const idb_sql_bx *e)
{
    if (!e)
        return 0;
    if (e->kind == IDB_SQL_BX_AGG)
        return 1;
    if (e->kind == IDB_SQL_BX_COLUMN)
        return 0;
    if (idb_cg_has_agg(e->a) || idb_cg_has_agg(e->b) || (e->c != e && idb_cg_has_agg(e->c)))
        return 1;
    for (int i = 0; i < e->nargs; i++) {
        if (idb_cg_has_agg(e->args[i]))
            return 1;
    }
    return 0;
}

int idb_cg_same(const idb_sql_bx *a, const idb_sql_bx *b)
{
    if (a == b)
        return 1;
    if (!a || !b || a->kind != b->kind || a->sub != b->sub || a->index != b->index ||
        a->nargs != b->nargs || a->func != b->func || a->distinct != b->distinct ||
        a->is_true != b->is_true || a->is_not != b->is_not || a->nulleq != b->nulleq ||
        a->cast_aff != b->cast_aff || a->cur != b->cur || a->ext != b->ext)
        return 0;
    if (a->kind == IDB_SQL_BX_LITERAL) {
        const idb_sql_value *x = &a->lit, *y = &b->lit;
        if (x->type != y->type)
            return 0;
        if (x->type == IDB_SQL_INTEGER)
            return x->i == y->i;
        if (x->type == IDB_SQL_FLOAT)
            return memcmp(&x->r, &y->r, sizeof x->r) == 0;
        if (x->type == IDB_SQL_TEXT || x->type == IDB_SQL_BLOB)
            return x->n == y->n && (x->n == 0 || memcmp(x->z, y->z, (size_t)x->n) == 0);
        return 1;
    }
    if (a->kind == IDB_SQL_BX_FUNCTION && a->func && !(a->func->flags & IDB_SQL_FUNC_CONST))
        return 0; /* random() twice is two values */
    if (!idb_cg_same(a->a, b->a) || !idb_cg_same(a->b, b->b))
        return 0;
    if ((a->c != a) != (b->c != b) || (a->c != a && !idb_cg_same(a->c, b->c)))
        return 0;
    for (int i = 0; i < a->nargs; i++) {
        if (!idb_cg_same(a->args[i], b->args[i]))
            return 0;
    }
    return 1;
}

uint64_t idb_cg_deps(const idb_cg *g, const idb_sql_bx *e, int *ok)
{
    uint64_t m = 0;
    int i;

    if (!e)
        return 0;
    switch (e->kind) {
    case IDB_SQL_BX_COLUMN:
        if (e->index >= IDB_CG_ALIAS_SLOT) {
            *ok = 0; /* a result alias: evaluated where the results are */
            return 0;
        }
        i = idb_cg_src_index(g, e->cur);
        return i >= 0 ? (uint64_t)1 << i : 0;
    case IDB_SQL_BX_AGG:
        *ok = 0;
        return 0;
    case IDB_SQL_BX_FUNCTION:
        if (!e->func || !(e->func->flags & IDB_SQL_FUNC_CONST))
            *ok = 0;
        break;
    case IDB_SQL_BX_SUBQUERY: {
        int n;
        const idb_cg_ref *r = idb_cg_subquery_params(e, &n);
        for (int k = 0; k < n; k++) {
            i = idb_cg_src_index(g, r[k].cur);
            if (i >= 0)
                m |= (uint64_t)1 << i;
        }
        break;
    }
    default:
        break;
    }
    m |= idb_cg_deps(g, e->a, ok) | idb_cg_deps(g, e->b, ok);
    if (e->c != e)
        m |= idb_cg_deps(g, e->c, ok);
    for (i = 0; i < e->nargs; i++)
        m |= idb_cg_deps(g, e->args[i], ok);
    return m;
}

void idb_cg_walk_columns(const idb_sql_bx *e, int with_aggs, void (*f)(void *, int, int), void *user)
{
    if (!e)
        return;
    if (e->kind == IDB_SQL_BX_COLUMN) {
        if (e->index < IDB_CG_ALIAS_SLOT)
            f(user, e->cur, e->index);
        return;
    }
    if (e->kind == IDB_SQL_BX_AGG && !with_aggs)
        return;
    if (e->kind == IDB_SQL_BX_SUBQUERY) {
        int n;
        const idb_cg_ref *r = idb_cg_subquery_params(e, &n);
        for (int k = 0; k < n; k++)
            f(user, r[k].cur, r[k].slot);
    }
    idb_cg_walk_columns(e->a, with_aggs, f, user);
    idb_cg_walk_columns(e->b, with_aggs, f, user);
    if (e->c != e)
        idb_cg_walk_columns(e->c, with_aggs, f, user);
    for (int i = 0; i < e->nargs; i++)
        idb_cg_walk_columns(e->args[i], with_aggs, f, user);
}
