/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file value_ops.c
 * @brief Value operators (value_ops.h), from SQLite 3.54.0's OP_Add / OP_BitAnd / OP_Concat /
 *        OP_Not / OP_BitNot and computeNumericType.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/num.h"
#include "sql/parse.h"
#include "sql/value_ops.h"

/*
 * computeNumericType: INTEGER (with *i) or REAL for a TEXT/BLOB operand. A text is INTEGER when
 * it has no '.'/'e' and its integer prefix fits (only a prefix may be numeric: '12abc' is 12).
 */
static int numeric_type(const idb_sql_value *v, int64_t *i)
{
    double r;
    int64_t ix;

    if (v->type == IDB_SQL_INTEGER) {
        *i = v->i;
        return IDB_SQL_INTEGER;
    }
    if (v->type != IDB_SQL_TEXT && v->type != IDB_SQL_BLOB)
        return v->type;
    if (v->zero) {
        *i = 0;
        return IDB_SQL_INTEGER;
    }
    int rc = idb_sql_value_text_to_real(v, &r);
    if (rc <= 0) {
        if ((rc & 2) == 0 && idb_sql_value_text_to_i64(v, &ix) <= 1) {
            *i = ix;
            return IDB_SQL_INTEGER;
        }
        return IDB_SQL_FLOAT;
    }
    if ((rc & 2) == 0 && idb_sql_value_text_to_i64(v, &ix) == 0) {
        *i = ix;
        return IDB_SQL_INTEGER;
    }
    return IDB_SQL_FLOAT;
}

/* Integer math; returns 0 when the result is NULL or needs REAL math (*fp set). */
static int int_math(int op, int64_t a, int64_t b, int64_t *res, int *fp)
{
    *fp = 0;
    switch (op) {
    case IDB_SQL_ARITH_ADD: *fp = idb_sql_add_i64(&a, b); break;
    case IDB_SQL_ARITH_SUB: *fp = idb_sql_sub_i64(&a, b); break;
    case IDB_SQL_ARITH_MUL: *fp = idb_sql_mul_i64(&a, b); break;
    case IDB_SQL_ARITH_DIV:
        if (b == 0)
            return 0;
        if (b == -1 && a == IDB_SQL_I64_MIN) {
            *fp = 1;
            return 0;
        }
        a /= b;
        break;
    default:
        if (b == 0)
            return 0;
        if (b == -1)
            b = 1;
        a %= b;
        break;
    }
    *res = a;
    return !*fp;
}

static void fp_math(int op, const idb_sql_value *left, const idb_sql_value *right,
                    idb_sql_value *out)
{
    double a = idb_sql_value_double(left), b = idb_sql_value_double(right);

    switch (op) {
    case IDB_SQL_ARITH_ADD: a += b; break;
    case IDB_SQL_ARITH_SUB: a -= b; break;
    case IDB_SQL_ARITH_MUL: a *= b; break;
    case IDB_SQL_ARITH_DIV:
        if (b == 0.0) {
            idb_sql_value_set_null(out);
            return;
        }
        a /= b;
        break;
    default: {
        int64_t ia = idb_sql_value_int64(left), ib = idb_sql_value_int64(right);
        if (ib == 0) {
            idb_sql_value_set_null(out);
            return;
        }
        if (ib == -1)
            ib = 1;
        a = (double)(ia % ib);
        break;
    }
    }
    idb_sql_value_set_real(out, a); /* NaN (Inf - Inf, ...) becomes NULL */
}

void idb_sql_op_arith(int op, const idb_sql_value *left, const idb_sql_value *right,
                      idb_sql_value *out)
{
    int64_t a, b, res;
    int fp;

    if (left->type == IDB_SQL_NULL || right->type == IDB_SQL_NULL) {
        idb_sql_value_set_null(out);
        return;
    }
    if (numeric_type(left, &a) == IDB_SQL_INTEGER && numeric_type(right, &b) == IDB_SQL_INTEGER) {
        if (int_math(op, a, b, &res, &fp)) {
            idb_sql_value_set_int(out, res);
            return;
        }
        if (!fp) {
            idb_sql_value_set_null(out);
            return;
        }
    }
    fp_math(op, left, right, out);
}

void idb_sql_op_bit(int op, const idb_sql_value *left, const idb_sql_value *right,
                    idb_sql_value *out)
{
    if (left->type == IDB_SQL_NULL || right->type == IDB_SQL_NULL) {
        idb_sql_value_set_null(out);
        return;
    }
    int64_t a = idb_sql_value_int64(left), b = idb_sql_value_int64(right);
    uint64_t ua;

    if (op == IDB_SQL_BIT_AND) {
        a &= b;
    } else if (op == IDB_SQL_BIT_OR) {
        a |= b;
    } else if (b != 0) {
        if (b < 0) {
            op = op == IDB_SQL_BIT_LSHIFT ? IDB_SQL_BIT_RSHIFT : IDB_SQL_BIT_LSHIFT;
            b = b > -64 ? -b : 64;
        }
        if (b >= 64) {
            a = (a >= 0 || op == IDB_SQL_BIT_LSHIFT) ? 0 : -1;
        } else {
            memcpy(&ua, &a, sizeof ua);
            if (op == IDB_SQL_BIT_LSHIFT) {
                ua <<= b;
            } else {
                ua >>= b;
                if (a < 0)
                    ua |= UINT64_MAX << (64 - b);
            }
            memcpy(&a, &ua, sizeof a);
        }
    }
    idb_sql_value_set_int(out, a);
}

int idb_sql_op_concat(const idb_sql_value *left, const idb_sql_value *right, idb_sql_value *out)
{
    idb_sql_value a = *left, b = *right;
    const char *za, *zb;
    int rc = IDB_SQL_OK;

    if (left->type == IDB_SQL_NULL || right->type == IDB_SQL_NULL) {
        idb_sql_value_set_null(out);
        return IDB_SQL_OK;
    }
    a.own = b.own = 0;
    za = idb_sql_value_text(&a, &rc);
    zb = za ? idb_sql_value_text(&b, &rc) : NULL;
    if (!za || !zb) {
        idb_sql_value_clear(&a);
        idb_sql_value_clear(&b);
        idb_sql_value_set_null(out);
        return rc ? rc : IDB_SQL_NOMEM;
    }
    int64_t na = idb_sql_value_bytes(&a), nb = idb_sql_value_bytes(&b);
    if (na + nb > IDB_SQL_MAX_LENGTH) {
        rc = IDB_SQL_TOOBIG;
    } else {
        char *z = malloc((size_t)(na + nb) + 1);
        if (!z) {
            rc = IDB_SQL_NOMEM;
        } else {
            memcpy(z, za, (size_t)na);
            memcpy(z + na, zb, (size_t)nb);
            rc = idb_sql_value_take(out, IDB_SQL_TEXT, z, na + nb);
        }
    }
    idb_sql_value_clear(&a);
    idb_sql_value_clear(&b);
    if (rc)
        idb_sql_value_set_null(out);
    return rc;
}

int idb_sql_value_truth(const idb_sql_value *v, int if_null)
{
    if (v->type == IDB_SQL_INTEGER)
        return v->i != 0;
    if (v->type == IDB_SQL_NULL)
        return if_null;
    return idb_sql_value_double(v) != 0.0;
}

void idb_sql_op_not(const idb_sql_value *v, idb_sql_value *out)
{
    if (v->type == IDB_SQL_NULL)
        idb_sql_value_set_null(out);
    else
        idb_sql_value_set_int(out, !idb_sql_value_truth(v, 0));
}

void idb_sql_op_bitnot(const idb_sql_value *v, idb_sql_value *out)
{
    if (v->type == IDB_SQL_NULL)
        idb_sql_value_set_null(out);
    else
        idb_sql_value_set_int(out, ~idb_sql_value_int64(v));
}
