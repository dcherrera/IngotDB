/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file affinity.c
 * @brief Affinity rules (affinity.h): sqlite3AffinityType, applyAffinity, sqlite3VdbeMemCast and
 *        sqlite3CompareAffinity from SQLite 3.54.0.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include "sql/affinity.h"
#include "sql/num.h"
#include "sql/parse.h"

static uint32_t lower_ascii(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (uint32_t)(c + 32) : c;
}

#define W4(a, b, c, d) (((uint32_t)(a) << 24) + ((uint32_t)(b) << 16) + ((uint32_t)(c) << 8) + (d))

int idb_sql_affinity_of_type(const char *z)
{
    uint32_t h = 0;
    int aff = IDB_SQL_AFF_NUMERIC;

    for (; *z; z++) {
        h = (h << 8) + lower_ascii((unsigned char)*z);
        if (h == W4('c', 'h', 'a', 'r') || h == W4('c', 'l', 'o', 'b') || h == W4('t', 'e', 'x', 't')) {
            aff = IDB_SQL_AFF_TEXT;
        } else if (h == W4('b', 'l', 'o', 'b') &&
                   (aff == IDB_SQL_AFF_NUMERIC || aff == IDB_SQL_AFF_REAL)) {
            aff = IDB_SQL_AFF_BLOB;
        } else if ((h == W4('r', 'e', 'a', 'l') || h == W4('f', 'l', 'o', 'a') ||
                    h == W4('d', 'o', 'u', 'b')) &&
                   aff == IDB_SQL_AFF_NUMERIC) {
            aff = IDB_SQL_AFF_REAL;
        } else if ((h & 0x00ffffff) == (('i' << 16) + ('n' << 8) + 't')) {
            return IDB_SQL_AFF_INTEGER;
        }
    }
    return aff;
}

int idb_sql_column_affinity(const char *decl)
{
    return decl && decl[0] ? idb_sql_affinity_of_type(decl) : IDB_SQL_AFF_BLOB;
}

/* sqlite3VdbeIntegerAffinity: a REAL with an exact integer value (not i64 min/max) -> INTEGER. */
static void integer_affinity(idb_sql_value *v)
{
    int64_t ix = idb_sql_real_to_i64(v->r);

    if (v->r == (double)ix && ix > IDB_SQL_I64_MIN && ix < IDB_SQL_I64_MAX)
        idb_sql_value_set_int(v, ix);
}

/* applyNumericAffinity(v, 1): a TEXT that looks numeric becomes INTEGER or REAL. */
static void numeric_affinity_try_int(idb_sql_value *v)
{
    if (idb_sql_value_numeric_type(v) == IDB_SQL_FLOAT)
        integer_affinity(v);
}

void idb_sql_apply_affinity(idb_sql_value *v, int aff)
{
    if (aff >= IDB_SQL_AFF_NUMERIC) {
        if (v->type == IDB_SQL_TEXT)
            numeric_affinity_try_int(v);
        else if (v->type == IDB_SQL_FLOAT && aff <= IDB_SQL_AFF_REAL)
            integer_affinity(v);
    } else if (aff == IDB_SQL_AFF_TEXT) {
        idb_sql_value_stringify(v);
    }
}

void idb_sql_store_affinity(idb_sql_value *v, int aff)
{
    idb_sql_apply_affinity(v, aff);
    if (aff == IDB_SQL_AFF_REAL && v->type == IDB_SQL_INTEGER)
        idb_sql_value_set_real(v, (double)v->i);
}

int idb_sql_cast(idb_sql_value *v, int aff)
{
    int rc = IDB_SQL_OK;

    if (v->type == IDB_SQL_NULL)
        return IDB_SQL_OK;
    switch (aff) {
    case IDB_SQL_AFF_BLOB:
        if (v->type != IDB_SQL_BLOB) {
            rc = idb_sql_value_stringify(v);
            if (v->type == IDB_SQL_TEXT)
                v->type = IDB_SQL_BLOB;
            v->subtype = 0; /* MemSetTypeFlag clears MEM_Subtype */
        }
        break;
    case IDB_SQL_AFF_NUMERIC:
        idb_sql_value_numerify(v);
        break;
    case IDB_SQL_AFF_INTEGER:
        idb_sql_value_integerify(v);
        break;
    case IDB_SQL_AFF_REAL:
        idb_sql_value_realify(v);
        break;
    default:
        if (v->type == IDB_SQL_BLOB) {
            rc = idb_sql_value_expand(v);
            v->type = IDB_SQL_TEXT;
        } else {
            rc = idb_sql_value_stringify(v);
        }
        break;
    }
    return rc;
}

int idb_sql_compare_affinity(int aff1, int aff2)
{
    if (aff1 > IDB_SQL_AFF_NONE && aff2 > IDB_SQL_AFF_NONE) {
        if (idb_sql_aff_is_numeric(aff1) || idb_sql_aff_is_numeric(aff2))
            return IDB_SQL_AFF_NUMERIC;
        return IDB_SQL_AFF_BLOB;
    }
    return (aff1 <= IDB_SQL_AFF_NONE ? aff2 : aff1) | IDB_SQL_AFF_NONE;
}
