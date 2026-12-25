/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file compare.c
 * @brief Value ordering and comparison operators (compare.h), from SQLite 3.54.0's
 *        sqlite3MemCompare, sqlite3BlobCompare, sqlite3IntFloatCompare and OP_Eq.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <string.h>

#include "sql/affinity.h"
#include "sql/compare.h"
#include "sql/num.h"
#include "sql/parse.h"

static int binary_cmp(void *user, int n1, const void *z1, int n2, const void *z2)
{
    int n = n1 < n2 ? n1 : n2;
    int rc = n ? memcmp(z1, z2, (size_t)n) : 0;

    (void)user;
    return rc ? rc : n1 - n2;
}

const idb_sql_collation idb_sql_coll_binary = {"BINARY", binary_cmp, NULL};

static int ascii_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if ((x >= 'A' && x <= 'Z' ? x + 32 : x) != (y >= 'A' && y <= 'Z' ? y + 32 : y))
            return 0;
    }
    return *a == *b;
}

const idb_sql_collation *idb_sql_collation_find(const char *name)
{
    return ascii_ieq(name, "BINARY") ? &idb_sql_coll_binary : NULL;
}

int idb_sql_int_float_compare(int64_t i, double r)
{
    if (idb_sql_is_nan(r))
        return 1;
    if (r < -9223372036854775808.0)
        return 1;
    if (r >= 9223372036854775808.0)
        return -1;
    int64_t y = (int64_t)r;
    if (i < y)
        return -1;
    if (i > y)
        return 1;
    return ((double)i < r) ? -1 : ((double)i > r);
}

static int all_zero(const char *z, int n)
{
    for (int i = 0; i < n; i++)
        if (z[i])
            return 0;
    return 1;
}

/* sqlite3BlobCompare, with unmaterialized zeroblobs. */
static int blob_compare(const idb_sql_value *a, const idb_sql_value *b)
{
    if (a->zero || b->zero) {
        if (a->zero && b->zero)
            return a->n - b->n;
        if (a->zero)
            return all_zero(b->z, b->n) ? a->n - b->n : -1;
        return all_zero(a->z, a->n) ? a->n - b->n : 1;
    }
    return binary_cmp(NULL, a->n, a->z, b->n, b->z);
}

static int is_number(const idb_sql_value *v)
{
    return v->type == IDB_SQL_INTEGER || v->type == IDB_SQL_FLOAT;
}

static int compare_numbers(const idb_sql_value *a, const idb_sql_value *b)
{
    if (a->type == IDB_SQL_INTEGER) {
        if (b->type == IDB_SQL_INTEGER)
            return a->i < b->i ? -1 : a->i > b->i;
        if (b->type == IDB_SQL_FLOAT)
            return idb_sql_int_float_compare(a->i, b->r);
        return -1;
    }
    if (a->type == IDB_SQL_FLOAT) {
        if (b->type == IDB_SQL_FLOAT)
            return a->r < b->r ? -1 : a->r > b->r;
        if (b->type == IDB_SQL_INTEGER)
            return -idb_sql_int_float_compare(b->i, a->r);
        return -1;
    }
    return 1;
}

int idb_sql_value_compare(const idb_sql_value *a, const idb_sql_value *b,
                          const idb_sql_collation *coll)
{
    if (a->type == IDB_SQL_NULL || b->type == IDB_SQL_NULL)
        return (b->type == IDB_SQL_NULL) - (a->type == IDB_SQL_NULL);
    if (is_number(a) || is_number(b))
        return compare_numbers(a, b);
    if (a->type == IDB_SQL_TEXT || b->type == IDB_SQL_TEXT) {
        if (a->type != IDB_SQL_TEXT)
            return 1;
        if (b->type != IDB_SQL_TEXT)
            return -1;
        if (coll)
            return coll->cmp(coll->user, a->n, a->z, b->n, b->z);
    }
    return blob_compare(a, b);
}

/* The comparison affinity applied to borrowed copies of the operands (OP_Eq's conversions). */
static int compare_with_affinity(const idb_sql_value *l, const idb_sql_value *r, int aff,
                                 const idb_sql_collation *coll, int *rc)
{
    idb_sql_value a = *l, b = *r;
    int res;

    a.own = b.own = 0;
    if (aff >= IDB_SQL_AFF_NUMERIC) {
        if (a.type == IDB_SQL_TEXT || b.type == IDB_SQL_TEXT) {
            idb_sql_value_numeric_type(&a);
            idb_sql_value_numeric_type(&b);
        }
    } else if (aff == IDB_SQL_AFF_TEXT && (a.type == IDB_SQL_TEXT || b.type == IDB_SQL_TEXT)) {
        if (idb_sql_value_stringify(&a) || idb_sql_value_stringify(&b)) {
            *rc = IDB_SQL_NOMEM;
            idb_sql_value_clear(&a);
            idb_sql_value_clear(&b);
            return 0;
        }
    }
    res = idb_sql_value_compare(&a, &b, coll);
    idb_sql_value_clear(&a);
    idb_sql_value_clear(&b);
    return res;
}

int idb_sql_compare_op(int op, const idb_sql_value *left, const idb_sql_value *right, int aff,
                       const idb_sql_collation *coll, int nulleq, int *rc)
{
    int res, e = IDB_SQL_OK;

    if (left->type == IDB_SQL_INTEGER && right->type == IDB_SQL_INTEGER) {
        res = left->i < right->i ? -1 : left->i > right->i;
    } else if (left->type == IDB_SQL_NULL || right->type == IDB_SQL_NULL) {
        if (!nulleq)
            return IDB_SQL_UNKNOWN;
        res = left->type == right->type ? 0 : left->type == IDB_SQL_NULL ? -1 : 1;
    } else {
        res = compare_with_affinity(left, right, aff, coll, &e);
        if (e) {
            *rc = e;
            return -1;
        }
    }
    switch (op) {
    case IDB_SQL_CMP_EQ: return res == 0;
    case IDB_SQL_CMP_NE: return res != 0;
    case IDB_SQL_CMP_LT: return res < 0;
    case IDB_SQL_CMP_LE: return res <= 0;
    case IDB_SQL_CMP_GT: return res > 0;
    default: return res >= 0;
    }
}
