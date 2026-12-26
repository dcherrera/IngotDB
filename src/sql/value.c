/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file value.c
 * @brief SQL values: lifetime, accessors and conversions (value.h), following SQLite 3.54.0's
 *        vdbemem.c (sqlite3VdbeIntValue, RealValue, MemNumerify, MemStringify) and vdbe.c
 *        (applyNumericAffinity).
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/num.h"
#include "sql/parse.h"
#include "sql/value.h"

#define FP_DIGITS 17 /* SQLite's default nFpDigit */

void idb_sql_value_init(idb_sql_value *v)
{
    memset(v, 0, sizeof *v);
    v->type = IDB_SQL_NULL;
}

static void release(idb_sql_value *v)
{
    if (v->own)
        free(v->z);
    v->z = NULL;
    v->own = 0;
    v->cap = 0;
    v->n = 0;
    v->zero = 0;
    v->numtext = 0;
    v->subtype = 0;
}

void idb_sql_value_clear(idb_sql_value *v)
{
    release(v);
    v->type = IDB_SQL_NULL;
}

void idb_sql_value_set_null(idb_sql_value *v)
{
    idb_sql_value_clear(v);
}

void idb_sql_value_set_int(idb_sql_value *v, int64_t i)
{
    release(v);
    v->type = IDB_SQL_INTEGER;
    v->i = i;
}

void idb_sql_value_set_real(idb_sql_value *v, double r)
{
    release(v);
    if (idb_sql_is_nan(r)) {
        v->type = IDB_SQL_NULL;
        return;
    }
    v->type = IDB_SQL_FLOAT;
    v->r = r;
}

/* Room for n bytes + NUL in v's own buffer, keeping nothing. */
static int reserve(idb_sql_value *v, int64_t n)
{
    if (n > IDB_SQL_MAX_LENGTH)
        return IDB_SQL_TOOBIG;
    if (v->own && v->cap > n) {
        v->zero = 0;
        v->numtext = 0;
        v->subtype = 0;
        return IDB_SQL_OK;
    }
    release(v);
    v->z = malloc((size_t)n + 1);
    if (!v->z) {
        v->type = IDB_SQL_NULL;
        return IDB_SQL_NOMEM;
    }
    v->own = 1;
    v->cap = (int)n + 1;
    return IDB_SQL_OK;
}

static int set_bytes(idb_sql_value *v, int type, const void *z, int64_t n)
{
    if (z && v->own && (const char *)z >= v->z && (const char *)z < v->z + v->cap) {
        /* copying a part of v into v (substr, trim on their own argument) */
        memmove(v->z, z, (size_t)n);
        v->z[n] = 0;
        v->n = (int)n;
        v->type = (uint8_t)type;
        v->zero = 0;
        v->numtext = 0;
        v->subtype = 0;
        return IDB_SQL_OK;
    }
    int rc = reserve(v, n);
    if (rc) {
        idb_sql_value_clear(v);
        return rc;
    }
    if (n)
        memcpy(v->z, z, (size_t)n);
    v->z[n] = 0;
    v->n = (int)n;
    v->type = (uint8_t)type;
    return IDB_SQL_OK;
}

int idb_sql_value_set_text(idb_sql_value *v, const char *z, int64_t n)
{
    return set_bytes(v, IDB_SQL_TEXT, z, n);
}

int idb_sql_value_set_blob(idb_sql_value *v, const void *z, int64_t n)
{
    return set_bytes(v, IDB_SQL_BLOB, z, n);
}

void idb_sql_value_set_static(idb_sql_value *v, int type, const char *z, int n)
{
    release(v);
    v->type = (uint8_t)type;
    v->z = (char *)z;
    v->n = n;
}

int idb_sql_value_take(idb_sql_value *v, int type, char *z, int64_t n)
{
    release(v);
    if (n > IDB_SQL_MAX_LENGTH) {
        free(z);
        v->type = IDB_SQL_NULL;
        return IDB_SQL_TOOBIG;
    }
    z[n] = 0;
    v->type = (uint8_t)type;
    v->z = z;
    v->n = (int)n;
    v->own = 1;
    v->cap = (int)n + 1;
    return IDB_SQL_OK;
}

int idb_sql_value_set_zeroblob(idb_sql_value *v, int64_t n)
{
    release(v);
    if (n > IDB_SQL_MAX_LENGTH) {
        v->type = IDB_SQL_NULL;
        return IDB_SQL_TOOBIG;
    }
    v->type = IDB_SQL_BLOB;
    v->zero = 1;
    v->n = n < 0 ? 0 : (int)n;
    return IDB_SQL_OK;
}

int idb_sql_value_expand(idb_sql_value *v)
{
    if (!v->zero)
        return IDB_SQL_OK;
    int n = v->n;
    char *z = calloc((size_t)n + 1, 1);
    if (!z)
        return IDB_SQL_NOMEM;
    v->zero = 0;
    v->z = z;
    v->own = 1;
    v->cap = n + 1;
    return IDB_SQL_OK;
}

int idb_sql_value_copy(idb_sql_value *dst, const idb_sql_value *src)
{
    if (dst == src)
        return IDB_SQL_OK;
    if (src->own && (src->type == IDB_SQL_TEXT || src->type == IDB_SQL_BLOB)) {
        int rc = set_bytes(dst, src->type, src->z, src->n);
        if (!rc)
            dst->subtype = src->subtype;
        return rc;
    }
    release(dst);
    *dst = *src;
    dst->own = 0;
    dst->cap = 0;
    return IDB_SQL_OK;
}

void idb_sql_value_move(idb_sql_value *dst, idb_sql_value *src)
{
    if (dst == src)
        return;
    release(dst);
    *dst = *src;
    src->own = 0;
    idb_sql_value_clear(src);
}

/* ---- text forms of numbers ---- */

static void render_number(idb_sql_value *v)
{
    if (v->numtext)
        return;
    if (v->type == IDB_SQL_INTEGER)
        v->numlen = idb_sql_i64_to_text(v->i, v->num);
    else
        v->numlen = idb_sql_real_to_text(v->r, FP_DIGITS, v->num);
    v->numtext = 1;
}

const char *idb_sql_value_text(idb_sql_value *v, int *rc)
{
    switch (v->type) {
    case IDB_SQL_INTEGER:
    case IDB_SQL_FLOAT:
        render_number(v);
        return v->num;
    case IDB_SQL_TEXT:
    case IDB_SQL_BLOB:
        if (v->zero) {
            int e = idb_sql_value_expand(v);
            if (e) {
                if (rc)
                    *rc = e;
                return NULL;
            }
        }
        return v->z ? v->z : "";
    default:
        return NULL;
    }
}

int idb_sql_value_bytes(idb_sql_value *v)
{
    switch (v->type) {
    case IDB_SQL_INTEGER:
    case IDB_SQL_FLOAT:
        render_number(v);
        return v->numlen;
    case IDB_SQL_TEXT:
    case IDB_SQL_BLOB:
        return v->n;
    default:
        return 0;
    }
}

int idb_sql_value_stringify(idb_sql_value *v)
{
    if (v->type != IDB_SQL_INTEGER && v->type != IDB_SQL_FLOAT)
        return IDB_SQL_OK;
    char buf[IDB_SQL_REAL_TEXT_MAX];
    int n = v->type == IDB_SQL_INTEGER ? idb_sql_i64_to_text(v->i, buf)
                                       : idb_sql_real_to_text(v->r, FP_DIGITS, buf);
    return idb_sql_value_set_text(v, buf, n);
}

/* ---- numbers of texts ---- */

int idb_sql_value_text_to_real(const idb_sql_value *v, double *out)
{
    if (!v->z) {
        *out = 0.0;
        return 0;
    }
    return idb_sql_atof(v->z, out);
}

int idb_sql_value_text_to_i64(const idb_sql_value *v, int64_t *out)
{
    *out = 0;
    if (!v->z)
        return -1;
    return idb_sql_atoi64(v->z, v->n, out);
}

int64_t idb_sql_value_int64(const idb_sql_value *v)
{
    int64_t i;

    switch (v->type) {
    case IDB_SQL_INTEGER:
        return v->i;
    case IDB_SQL_FLOAT:
        return idb_sql_real_to_i64(v->r);
    case IDB_SQL_TEXT:
    case IDB_SQL_BLOB:
        idb_sql_value_text_to_i64(v, &i);
        return i;
    default:
        return 0;
    }
}

double idb_sql_value_double(const idb_sql_value *v)
{
    double r;

    switch (v->type) {
    case IDB_SQL_FLOAT:
        return v->r;
    case IDB_SQL_INTEGER:
        return (double)v->i;
    case IDB_SQL_TEXT:
    case IDB_SQL_BLOB:
        idb_sql_value_text_to_real(v, &r);
        return r;
    default:
        return 0.0;
    }
}

/* SQLite's alsoAnInt: the integer a text that looks integral (no '.', no 'e') stands for. */
static int also_an_int(const idb_sql_value *v, double r, int64_t *out)
{
    int64_t i = idb_sql_real_to_i64(r);

    if (idb_sql_real_same_as_int(r, i)) {
        *out = i;
        return 1;
    }
    return idb_sql_value_text_to_i64(v, out) == 0;
}

int idb_sql_value_numeric_type(idb_sql_value *v)
{
    double r;
    int64_t i;

    if (v->type != IDB_SQL_TEXT)
        return v->type;
    int rc = idb_sql_value_text_to_real(v, &r);
    if (rc <= 0)
        return v->type;
    if ((rc & 2) == 0 && also_an_int(v, r, &i))
        idb_sql_value_set_int(v, i);
    else
        idb_sql_value_set_real(v, r);
    return v->type;
}

void idb_sql_value_integerify(idb_sql_value *v)
{
    if (v->type != IDB_SQL_NULL)
        idb_sql_value_set_int(v, idb_sql_value_int64(v));
}

void idb_sql_value_realify(idb_sql_value *v)
{
    if (v->type != IDB_SQL_NULL)
        idb_sql_value_set_real(v, idb_sql_value_double(v));
}

void idb_sql_value_numerify(idb_sql_value *v)
{
    double r;
    int64_t ix = 0;

    if (v->type != IDB_SQL_TEXT && v->type != IDB_SQL_BLOB)
        return;
    int rc = idb_sql_value_text_to_real(v, &r);
    if (((rc & 2) == 0 && idb_sql_value_text_to_i64(v, &ix) < 2) ||
        idb_sql_real_same_as_int(r, (ix = idb_sql_real_to_i64(r))))
        idb_sql_value_set_int(v, ix);
    else
        idb_sql_value_set_real(v, r);
}
