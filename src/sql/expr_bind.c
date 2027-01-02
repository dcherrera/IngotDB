/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_bind.c
 * @brief The expression binder (expr.h): names, literals, functions, affinities and SQLite
 *        3.54.0's rewrites (resolve.c's resolveExprStep / lookupName, parse.y's IN rewrites,
 *        expr.c's codeInteger and sqlite3ExprSimplifiedAndOr).
 *
 * @status Complete for 12a.
 * @issues None
 * @todo None
 *
 * The walk is SQLite's resolveExprStep walk, so the same error wins: nodes are visited before
 * their children (left, right, then the list; a LIKE's pattern before its subject; IS's right
 * side first when it is a name). A function call raises its own error and still walks its
 * arguments; any other node, visited once an error exists, aborts the walk up to the nearest
 * enclosing call, which swallows the abort and stops its remaining arguments. "no such column"
 * aborts the same way. The last error raised is the one reported.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/compare.h"
#include "sql/expr.h"
#include "sql/expr_int.h"
#include "sql/features.h"
#include "sql/num.h"
#include "sql/value_ops.h"

#define BUILT_PHASE 13 /* Phases 12a and 13 (the JSON arrows) */

void idb_sql_binder_init(idb_sql_binder *b, idb_sql_arena *arena, const char *sql,
                         idb_sql_resolve_fn resolve, void *resolve_user, int allow_agg)
{
    memset(b, 0, sizeof *b);
    b->arena = arena;
    b->sql = sql;
    b->resolve = resolve;
    b->resolve_user = resolve_user;
    b->allow_agg = allow_agg;
    b->built_phase = BUILT_PHASE;
    b->err.offset = -1;
}

/* An error that lets binding go on (a later one replaces it, as sqlite3ErrorMsg does). */
void idb_sql_bind_error(idb_sql_binder *b, long off, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b->msg, sizeof b->msg, fmt, ap);
    va_end(ap);
    b->err.code = IDB_SQL_ERROR;
    b->err.offset = (int)off;
    b->err.msg = b->msg;
}

idb_sql_bx *idb_sql_bind_new(bind_state *s, int kind, uint32_t off)
{
    idb_sql_bx *x = idb_sql_arena_alloc(s->b->arena, sizeof *x);

    if (!x) {
        s->oom = 1;
        return NULL;
    }
    x->kind = (uint8_t)kind;
    x->off = off;
    x->cur = -1;
    x->lit.type = IDB_SQL_NULL;
    x->coll = &idb_sql_coll_binary;
    return x;
}

int idb_sql_bind_unsupported(bind_state *s, int feature, uint32_t off)
{
    if (idb_sql_feature_phase(feature) <= s->b->built_phase)
        return 0;
    idb_sql_bind_error(s->b, off, "unsupported: %s", idb_sql_feature_name(feature));
    s->fatal = 1;
    return 1;
}

/* ---- literals ---- */

static idb_sql_bx *lit_int(bind_state *s, uint32_t off, int64_t v)
{
    idb_sql_bx *x = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, off);
    if (x) {
        idb_sql_value_set_int(&x->lit, v);
        x->constant = 1;
    }
    return x;
}

static idb_sql_bx *lit_real(bind_state *s, uint32_t off, double r)
{
    idb_sql_bx *x = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, off);
    if (x) {
        idb_sql_value_set_real(&x->lit, r);
        x->constant = 1;
    }
    return x;
}

/* A QNUMBER (written with '_' separators) is not EP_IntValue-flagged by SQLite's parser. */
static int literal_has_separator(const bind_state *s, uint32_t off)
{
    const char *z = s->b->sql ? s->b->sql + off : "";

    for (; (*z >= '0' && *z <= '9') || (*z >= 'a' && *z <= 'z') || (*z >= 'A' && *z <= 'Z') ||
           *z == '_' || *z == '.';
         z++)
        if (*z == '_')
            return 1;
    return 0;
}

/* codeInteger: an INTEGER literal (neg: under a unary minus). */
static idb_sql_bx *bind_integer(bind_state *s, const idb_sql_expr *e, int neg, uint32_t off)
{
    int64_t v;
    int c = idb_sql_dec_or_hex_to_i64(e->text, &v);

    if ((c == 3 && !neg) || c == 2 || (neg && v == IDB_SQL_I64_MIN)) {
        if (e->text[0] == '0' && (e->text[1] == 'x' || e->text[1] == 'X')) {
            snprintf(s->b->late_msg, sizeof s->b->late_msg, "hex literal too big: %s%s",
                     neg ? "-" : "", e->text);
            s->b->late_off = e->off; /* the last one wins, as sqlite3ErrorMsg does */
            s->b->late_set = 1;
            return lit_int(s, off, 0);
        }
        double r;
        idb_sql_atof(e->text, &r);
        return lit_real(s, off, neg ? -r : r);
    }
    if (neg)
        v = c == 3 ? IDB_SQL_I64_MIN : -v;
    idb_sql_bx *x = lit_int(s, off, v);
    int i32;
    if (x && !neg && !literal_has_separator(s, e->off) && idb_sql_get_int32(e->text, &i32))
        x->always = (uint8_t)(i32 ? 1 : 2);
    return x;
}

static idb_sql_bx *bind_literal(bind_state *s, const idb_sql_expr *e)
{
    idb_sql_bx *x;
    double r;

    switch (e->kind) {
    case IDB_SQL_E_INTEGER:
        return bind_integer(s, e, 0, e->off);
    case IDB_SQL_E_FLOAT:
        idb_sql_atof(e->text, &r);
        return lit_real(s, e->off, r);
    case IDB_SQL_E_STRING:
        x = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, e->off);
        if (x) {
            idb_sql_value_set_static(&x->lit, IDB_SQL_TEXT, e->text, (int)strlen(e->text));
            x->constant = 1;
        }
        return x;
    case IDB_SQL_E_BLOB: {
        size_t n = strlen(e->text) / 2;
        char *z = idb_sql_arena_alloc(s->b->arena, n + 1);
        x = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, e->off);
        if (!x || !z) {
            s->oom = 1;
            return NULL;
        }
        for (size_t i = 0; i < n; i++)
            z[i] = (char)((idb_sql_hex_to_int(e->text[2 * i]) << 4) |
                          idb_sql_hex_to_int(e->text[2 * i + 1]));
        idb_sql_value_set_static(&x->lit, IDB_SQL_BLOB, z, (int)n);
        x->constant = 1;
        return x;
    }
    default:
        x = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, e->off);
        if (x)
            x->constant = 1;
        return x;
    }
}

/* ---- names ---- */

static int is_word(const char *z, const char *w)
{
    for (; *z && *w; z++, w++) {
        int c = (unsigned char)*z;
        if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != *w)
            return 0;
    }
    return *z == *w;
}

/* lookupName: a column, else a double-quoted string (DQS), else TRUE / FALSE, else an error. */
static idb_sql_bx *bind_id(bind_state *s, const idb_sql_expr *e)
{
    int slot, aff, cur = -1;
    idb_sql_bx *x;

    if (s->b->resolve && s->b->resolve(s->b->resolve_user, e, &slot, &aff, &cur)) {
        x = idb_sql_bind_new(s, IDB_SQL_BX_COLUMN, e->off);
        if (x) {
            x->index = slot;
            x->aff = (uint8_t)aff;
            x->cur = cur;
        }
        return x;
    }
    if (e->nnames == 1 && e->names[0].quote == '"') {
        x = idb_sql_bind_new(s, IDB_SQL_BX_LITERAL, e->off);
        if (x) {
            idb_sql_value_set_static(&x->lit, IDB_SQL_TEXT, e->names[0].z,
                                     (int)strlen(e->names[0].z));
            x->constant = 1;
        }
        return x;
    }
    if (e->nnames == 1 && e->names[0].quote == 0 &&
        (is_word(e->names[0].z, "true") || is_word(e->names[0].z, "false"))) {
        int t = is_word(e->names[0].z, "true");
        x = lit_int(s, e->off, t);
        if (x)
            x->always = (uint8_t)(t ? 1 : 2);
        return x;
    }
    if (e->nnames == 3)
        idb_sql_bind_error(s->b, e->off, "no such column: %s.%s.%s", e->names[0].z,
                           e->names[1].z, e->names[2].z);
    else if (e->nnames == 2)
        idb_sql_bind_error(s->b, e->off, "no such column: %s.%s", e->names[0].z, e->names[1].z);
    else
        idb_sql_bind_error(s->b, e->off, "no such column: %s", e->names[0].z);
    s->abort = 1;
    return NULL;
}

/* ---- operators ---- */

idb_sql_bx *idb_sql_bind_strip(bind_state *s, idb_sql_bx *x)
{
    if (!x)
        return x;
    idb_sql_bx *y = idb_sql_bind_new(s, x->kind, x->off);
    if (y) {
        *y = *x;
        y->aff = 0;
        y->always = 0;
        y->opaque = 1; /* jump code evaluates the TK_UPLUS / likely() node as a value */
    }
    return y;
}

static idb_sql_bx *unary(bind_state *s, int kind, uint32_t off, idb_sql_bx *a)
{
    idb_sql_bx *x = idb_sql_bind_new(s, kind, off);
    if (x && a) {
        x->a = a;
        x->constant = a->constant;
    }
    return x;
}

static idb_sql_bx *binary(bind_state *s, int kind, int sub, uint32_t off, idb_sql_bx *a,
                          idb_sql_bx *b)
{
    idb_sql_bx *x = idb_sql_bind_new(s, kind, off);
    if (x && a && b) {
        x->sub = (uint8_t)sub;
        x->a = a;
        x->b = b;
        x->constant = a->constant && b->constant;
    }
    return x;
}

idb_sql_bx *idb_sql_bind_compare(bind_state *s, int op, uint32_t off, idb_sql_bx *l,
                                 idb_sql_bx *r, int nulleq)
{
    idb_sql_bx *x = binary(s, IDB_SQL_BX_COMPARE, op, off, l, r);
    if (x && l && r) {
        x->cmp_aff = (uint8_t)idb_sql_compare_affinity(l->aff, r->aff);
        x->nulleq = (uint8_t)nulleq;
    }
    return x;
}

/* sqlite3ExprSimplifiedAndOr over bound nodes. */
static idb_sql_bx *simplified(idb_sql_bx *x)
{
    if (!x || (x->kind != IDB_SQL_BX_AND && x->kind != IDB_SQL_BX_OR))
        return x;
    idb_sql_bx *r = simplified(x->b), *l = simplified(x->a);
    if (!l || !r)
        return x;
    int is_and = x->kind == IDB_SQL_BX_AND;
    if (l->always == 1 || r->always == 2)
        return is_and ? r : l;
    if (r->always == 1 || l->always == 2)
        return is_and ? l : r;
    return x;
}

static idb_sql_bx *bind_andor(bind_state *s, const idb_sql_expr *e)
{
    if (idb_sql_fold_and(e) == 0) /* the parser's 0: neither side is resolved (sqlite3ExprAnd) */
        return lit_int(s, e->off, 0);
    idb_sql_bx *l = idb_sql_bind_node(s, e->left);
    idb_sql_bx *r = s->abort ? NULL : idb_sql_bind_node(s, e->right);
    idb_sql_bx *x = binary(s, e->op == IDB_SQL_OP_AND ? IDB_SQL_BX_AND : IDB_SQL_BX_OR, 0, e->off,
                           l, r);
    if (x && l && r)
        x->c = simplified(x); /* the alternative the code generator evaluates instead */
    return x;
}

/* x ISNULL / NOTNULL: resolveExprStep walks x itself and returns WRC_Prune, so an error in x
 * does not abort the walk (and the node is not aborted when visited after one). */
static idb_sql_bx *bind_null_test(bind_state *s, int kind, const idb_sql_expr *e)
{
    const idb_sql_expr *operand = e->left;

    /* sqlite3PExprIsNull: a literal (under unary + / -) is never NULL, so the test is folded to
     * the integer 0 / 1 at parse time and its operand is never resolved */
    while (operand->kind == IDB_SQL_E_UNARY &&
           (operand->op == IDB_SQL_OP_POS || operand->op == IDB_SQL_OP_NEG))
        operand = operand->left;
    if (operand->kind == IDB_SQL_E_INTEGER || operand->kind == IDB_SQL_E_STRING ||
        operand->kind == IDB_SQL_E_FLOAT || operand->kind == IDB_SQL_E_BLOB) {
        if (s->b->err.code) {
            s->abort = 1;
            return NULL;
        }
        idb_sql_bx *k = lit_int(s, e->off, kind == IDB_SQL_BX_NOTNULL);
        if (k)
            k->always = (uint8_t)(kind == IDB_SQL_BX_NOTNULL ? 1 : 2);
        return k;
    }
    idb_sql_bx *a = idb_sql_bind_node(s, e->left);

    s->abort = 0;
    if (s->fatal || s->oom)
        return NULL;
    if (s->b->err.code)
        return idb_sql_bind_new(s, kind, e->off); /* already an error */
    idb_sql_bx *x = idb_sql_bind_new(s, kind, e->off);
    if (x && a) {
        x->a = a;
        x->constant = a->constant;
    }
    return x;
}

/* x IS [NOT] y: a name on the right is resolved first; when it is TRUE or FALSE the node is a
 * truth test (TK_TRUTH). (SQLite skips COLLATE and likely() wrappers there, but a likely() call is
 * only marked EP_Unlikely once resolved, which has not happened yet: "x IS likely(TRUE)" stays a
 * comparison.) */
static idb_sql_bx *bind_is(bind_state *s, const idb_sql_expr *e)
{
    const idb_sql_expr *inner = e->right;
    int is_not = e->op == IDB_SQL_OP_ISNOT, tv = -1;
    idb_sql_bx *r = NULL;

    if (e->right->kind == IDB_SQL_E_NULL) /* binaryToUnaryIfNull: x IS [NOT] NULL */
        return bind_null_test(s, is_not ? IDB_SQL_BX_NOTNULL : IDB_SQL_BX_ISNULL, e);
    if (inner->kind == IDB_SQL_E_IN && inner->list && inner->list->n == 0 && !inner->select &&
        !(inner->flags & IDB_SQL_F_IN_TABLE) && !idb_sql_calls_function(inner->left))
        tv = (inner->flags & IDB_SQL_F_NEGATED) != 0; /* parse.y made it TRUE / FALSE */
    if (inner->kind == IDB_SQL_E_ID) {
        r = idb_sql_bind_node(s, inner);
        if (s->abort || s->fatal || !r)
            return NULL;
        if (r->kind == IDB_SQL_BX_LITERAL && r->always)
            tv = r->always == 1;
    }
    if (tv < 0 && s->b->err.code) { /* the comparison's own visit, after an error */
        s->abort = 1;
        return NULL;
    }
    idb_sql_bx *l = idb_sql_bind_node(s, e->left);
    if (s->abort)
        return NULL;
    if ((tv >= 0 || r) && s->b->err.code) { /* the walk visits the resolved right side again */
        s->abort = 1;
        return NULL;
    }
    if (tv >= 0) {
        idb_sql_bx *x = unary(s, IDB_SQL_BX_TRUTH, e->off, l);
        if (x) {
            x->is_true = (uint8_t)tv;
            x->is_not = (uint8_t)is_not;
        }
        return x;
    }
    if (!r || inner != e->right)
        r = idb_sql_bind_node(s, e->right);
    if (s->abort)
        return NULL;
    return idb_sql_bind_compare(s, is_not ? IDB_SQL_CMP_NE : IDB_SQL_CMP_EQ, e->off, l, r, 1);
}

static idb_sql_bx *bind_binary(bind_state *s, const idb_sql_expr *e)
{
    static const struct { uint8_t kind, sub; } map[] = {
        [IDB_SQL_OP_EQ] = {IDB_SQL_BX_COMPARE, IDB_SQL_CMP_EQ},
        [IDB_SQL_OP_NE] = {IDB_SQL_BX_COMPARE, IDB_SQL_CMP_NE},
        [IDB_SQL_OP_LT] = {IDB_SQL_BX_COMPARE, IDB_SQL_CMP_LT},
        [IDB_SQL_OP_LE] = {IDB_SQL_BX_COMPARE, IDB_SQL_CMP_LE},
        [IDB_SQL_OP_GT] = {IDB_SQL_BX_COMPARE, IDB_SQL_CMP_GT},
        [IDB_SQL_OP_GE] = {IDB_SQL_BX_COMPARE, IDB_SQL_CMP_GE},
        [IDB_SQL_OP_BITAND] = {IDB_SQL_BX_BIT, IDB_SQL_BIT_AND},
        [IDB_SQL_OP_BITOR] = {IDB_SQL_BX_BIT, IDB_SQL_BIT_OR},
        [IDB_SQL_OP_LSHIFT] = {IDB_SQL_BX_BIT, IDB_SQL_BIT_LSHIFT},
        [IDB_SQL_OP_RSHIFT] = {IDB_SQL_BX_BIT, IDB_SQL_BIT_RSHIFT},
        [IDB_SQL_OP_ADD] = {IDB_SQL_BX_ARITH, IDB_SQL_ARITH_ADD},
        [IDB_SQL_OP_SUB] = {IDB_SQL_BX_ARITH, IDB_SQL_ARITH_SUB},
        [IDB_SQL_OP_MUL] = {IDB_SQL_BX_ARITH, IDB_SQL_ARITH_MUL},
        [IDB_SQL_OP_DIV] = {IDB_SQL_BX_ARITH, IDB_SQL_ARITH_DIV},
        [IDB_SQL_OP_REM] = {IDB_SQL_BX_ARITH, IDB_SQL_ARITH_REM},
        [IDB_SQL_OP_CONCAT] = {IDB_SQL_BX_CONCAT, 0},
    };

    if (e->op == IDB_SQL_OP_AND || e->op == IDB_SQL_OP_OR)
        return bind_andor(s, e);
    if (e->op == IDB_SQL_OP_IS || e->op == IDB_SQL_OP_ISNOT)
        return bind_is(s, e);
    if (e->op == IDB_SQL_OP_PTR || e->op == IDB_SQL_OP_PTR2)
        return idb_sql_bind_arrow(s, e);
    idb_sql_bx *l = idb_sql_bind_node(s, e->left);
    idb_sql_bx *r = s->abort ? NULL : idb_sql_bind_node(s, e->right);
    if (s->abort || e->op >= sizeof map / sizeof map[0] || !map[e->op].kind)
        return NULL;
    if (map[e->op].kind == IDB_SQL_BX_COMPARE)
        return idb_sql_bind_compare(s, map[e->op].sub, e->off, l, r, 0);
    return binary(s, map[e->op].kind, map[e->op].sub, e->off, l, r);
}

static idb_sql_bx *bind_unary(bind_state *s, const idb_sql_expr *e)
{
    const idb_sql_expr *operand = e->left;

    /* parse.y: a unary + or - written over a unary + replaces it ("-(+x)" is "-x") */
    if (e->op == IDB_SQL_OP_NEG || e->op == IDB_SQL_OP_POS)
        while (operand->kind == IDB_SQL_E_UNARY && operand->op == IDB_SQL_OP_POS)
            operand = operand->left;
    if (e->op == IDB_SQL_OP_NEG &&
        (operand->kind == IDB_SQL_E_INTEGER || operand->kind == IDB_SQL_E_FLOAT)) {
        if (operand->kind == IDB_SQL_E_INTEGER)
            return bind_integer(s, operand, 1, e->off);
        double r;
        idb_sql_atof(operand->text, &r);
        return lit_real(s, e->off, -r);
    }
    idb_sql_bx *a = idb_sql_bind_node(s, operand);
    if (s->abort)
        return NULL;
    switch (e->op) {
    case IDB_SQL_OP_POS:
        return idb_sql_bind_strip(s, a);
    case IDB_SQL_OP_NEG:
        return unary(s, IDB_SQL_BX_NEG, e->off, a);
    case IDB_SQL_OP_NOT:
        return unary(s, IDB_SQL_BX_NOT, e->off, a);
    default:
        return unary(s, IDB_SQL_BX_BITNOT, e->off, a);
    }
}

/* ---- the walk ---- */

idb_sql_bx *idb_sql_bind_subquery(bind_state *s, const idb_sql_expr *e, int kind, idb_sql_bx *left)
{
    static const int feature[] = {0, IDB_SQL_FEAT_EXPR_SUBQUERY, IDB_SQL_FEAT_EXPR_EXISTS, IDB_SQL_FEAT_EXPR_IN_SELECT};
    idb_sql_bx *x;

    if (!s->b->subquery) {
        idb_sql_bind_unsupported(s, feature[kind], e->off);
        return NULL;
    }
    x = idb_sql_bind_new(s, IDB_SQL_BX_SUBQUERY, e->off);
    if (!x)
        return NULL;
    x->sub = (uint8_t)kind;
    x->a = left;
    if (s->b->subquery(s->b->subquery_user, e, x)) {
        if (!s->b->err.code) /* the hook keeps its own message; this only stops the walk */
            idb_sql_bind_error(s->b, e->off, "subquery");
        s->fatal = 1;
        return NULL;
    }
    return x;
}


static int is_call(const idb_sql_expr *e)
{
    return e->kind == IDB_SQL_E_FUNCTION || e->kind == IDB_SQL_E_LIKE;
}

idb_sql_bx *idb_sql_bind_node(bind_state *s, const idb_sql_expr *e)
{
    if (s->abort || s->fatal || s->oom || !e)
        return NULL;
    /* resolveExprStep returns WRC_Abort from any node but a call or a name once there is an
     * error (IS checks after resolving its right side) */
    if (s->b->err.code && !is_call(e) && e->kind != IDB_SQL_E_ID && e->kind != IDB_SQL_E_ISNULL &&
        e->kind != IDB_SQL_E_NOTNULL &&
        !(e->kind == IDB_SQL_E_BINARY && (e->op == IDB_SQL_OP_IS || e->op == IDB_SQL_OP_ISNOT))) {
        s->abort = 1;
        return NULL;
    }
    switch (e->kind) {
    case IDB_SQL_E_INTEGER: case IDB_SQL_E_FLOAT: case IDB_SQL_E_STRING: case IDB_SQL_E_BLOB:
    case IDB_SQL_E_NULL:
        return bind_literal(s, e);
    case IDB_SQL_E_VARIABLE: {
        if (e->text[0] != '?' && idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_NAMED_PARAM, e->off))
            return NULL;
        idb_sql_bx *x = idb_sql_bind_new(s, IDB_SQL_BX_VARIABLE, e->off);
        if (x) {
            x->index = e->var_index;
            x->constant = 1;
        }
        return x;
    }
    case IDB_SQL_E_ID:
        return bind_id(s, e);
    case IDB_SQL_E_UNARY:
        return bind_unary(s, e);
    case IDB_SQL_E_BINARY:
        return bind_binary(s, e);
    case IDB_SQL_E_ISNULL:
    case IDB_SQL_E_NOTNULL:
        return bind_null_test(s, e->kind == IDB_SQL_E_ISNULL ? IDB_SQL_BX_ISNULL : IDB_SQL_BX_NOTNULL, e);
    case IDB_SQL_E_CAST: {
        if (idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_CAST, e->off))
            return NULL;
        idb_sql_bx *x = unary(s, IDB_SQL_BX_CAST, e->off, idb_sql_bind_node(s, e->left));
        if (x) {
            x->cast_aff = (uint8_t)idb_sql_affinity_of_type(e->text);
            x->aff = x->cast_aff;
        }
        return s->abort ? NULL : x;
    }
    case IDB_SQL_E_LIKE:
        return idb_sql_bind_like(s, e);
    case IDB_SQL_E_BETWEEN:
        return idb_sql_bind_between(s, e);
    case IDB_SQL_E_IN:
        return idb_sql_bind_in(s, e);
    case IDB_SQL_E_CASE:
        return idb_sql_bind_case(s, e);
    case IDB_SQL_E_FUNCTION:
        return idb_sql_bind_function(s, e);
    case IDB_SQL_E_SUBQUERY:
    case IDB_SQL_E_EXISTS:
        return idb_sql_bind_subquery(s, e, e->kind == IDB_SQL_E_EXISTS ? IDB_SQL_SUBQ_EXISTS : IDB_SQL_SUBQ_SCALAR, NULL);
    case IDB_SQL_E_COLLATE:
        idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_COLLATE, e->off);
        return NULL;
    case IDB_SQL_E_VECTOR:
        idb_sql_bind_unsupported(s, IDB_SQL_FEAT_EXPR_ROW_VALUE, e->off);
        return NULL;
    case IDB_SQL_E_RAISE: { /* the code generator refuses it outside a trigger program */
        idb_sql_bx *m = e->left ? idb_sql_bind_node(s, e->left) : NULL;
        idb_sql_bx *x = s->abort || (e->left && !m) ? NULL : idb_sql_bind_new(s, IDB_SQL_BX_RAISE, e->off);
        if (x) {
            x->sub = e->op; /* IDB_SQL_RAISE_* */
            x->a = m;
        }
        return x;
    }
    default:
        idb_sql_bind_error(s->b, e->off, "unsupported: this expression");
        s->abort = 1;
        return NULL;
    }
}

int idb_sql_bind_expr(idb_sql_binder *b, const idb_sql_expr *e, idb_sql_bx **out)
{
    bind_state s;

    memset(&s, 0, sizeof s);
    s.b = b;
    s.allow_agg = b->allow_agg;
    b->err.code = IDB_SQL_OK;
    b->err.offset = -1;
    b->err.msg = NULL;
    *out = idb_sql_bind_node(&s, e);
    if (!b->err.code && !*out && !s.oom)
        idb_sql_bind_error(b, e->off, "unsupported: this expression");
    if (s.oom || b->arena->oom) {
        b->err.code = IDB_SQL_NOMEM;
        b->err.msg = "out of memory";
        return IDB_SQL_NOMEM;
    }
    return b->err.code;
}

int idb_sql_bind_finish(idb_sql_binder *b)
{
    for (int i = 0; i < b->naggs; i++) {
        if (b->aggs[i]->distinct && b->aggs[i]->nargs != 1) {
            idb_sql_bind_error(b, -1, "DISTINCT aggregates must have exactly one argument");
            return b->err.code;
        }
    }
    if (b->late_set) {
        idb_sql_bind_error(b, b->late_off, "%s", b->late_msg);
        return b->err.code;
    }
    return IDB_SQL_OK;
}

/* ---- what SQLite's parser folds (expr.h) ---- */

int idb_sql_fold_isnull(const idb_sql_expr *e)
{
    const idb_sql_expr *l;
    int notnull;

    if (!e)
        return -1;
    if (e->kind == IDB_SQL_E_ISNULL || e->kind == IDB_SQL_E_NOTNULL) {
        l = e->left;
        notnull = e->kind == IDB_SQL_E_NOTNULL;
    } else if (e->kind == IDB_SQL_E_BINARY && (e->op == IDB_SQL_OP_IS || e->op == IDB_SQL_OP_ISNOT) && e->right &&
               e->right->kind == IDB_SQL_E_NULL) {
        l = e->left;
        notnull = e->op == IDB_SQL_OP_ISNOT;
    } else {
        return -1;
    }
    while (l && l->kind == IDB_SQL_E_UNARY && (l->op == IDB_SQL_OP_POS || l->op == IDB_SQL_OP_NEG))
        l = l->left;
    if (!l || (l->kind != IDB_SQL_E_INTEGER && l->kind != IDB_SQL_E_FLOAT && l->kind != IDB_SQL_E_STRING &&
               l->kind != IDB_SQL_E_BLOB))
        return -1;
    return notnull;
}

/* The literal 0 as SQLite's parser reads an integer token (EP_IsFalse): decimal or hex zeros. */
static int literal_zero(const idb_sql_expr *e)
{
    const char *t;

    if (!e || e->kind != IDB_SQL_E_INTEGER || !e->text)
        return 0;
    t = e->text;
    if (t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
        t += 2;
    if (!*t)
        return 0;
    for (; *t; t++) {
        if (*t != '0')
            return 0;
    }
    return 1;
}

/* A function call in e outside its subqueries (EP_HasFunc; LIKE and GLOB are calls to SQLite). */
static int has_call(const idb_sql_expr *e)
{
    if (!e)
        return 0;
    if (e->kind == IDB_SQL_E_FUNCTION || e->kind == IDB_SQL_E_LIKE)
        return 1;
    if (has_call(e->left) || has_call(e->right) || has_call(e->third))
        return 1;
    for (int i = 0; e->list && i < e->list->n; i++) {
        if (has_call(e->list->items[i].expr))
            return 1;
    }
    return 0;
}

int idb_sql_fold_and(const idb_sql_expr *e)
{
    if (!e || e->kind != IDB_SQL_E_BINARY || e->op != IDB_SQL_OP_AND || !e->left || !e->right)
        return -1;
    int lf = literal_zero(e->left) || idb_sql_fold_isnull(e->left) == 0 || idb_sql_fold_and(e->left) == 0;
    int rf = literal_zero(e->right) || idb_sql_fold_isnull(e->right) == 0 || idb_sql_fold_and(e->right) == 0;
    return (lf || rf) && !has_call(e->left) && !has_call(e->right) ? 0 : -1;
}
