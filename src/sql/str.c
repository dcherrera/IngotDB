/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file str.c
 * @brief The result string (str.h). SQLite's buffer may hold more than it was asked for, but
 *        never more than mxAlloc, so "fits in the buffer" and "n + N + 1 <= limit" give the same
 *        answer: only the limit is modelled, the growth policy is ours.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/parse.h"
#include "sql/str.h"
#include "sql/value.h"

void idb_sql_str_init(idb_sql_str *s, const idb_sql_func_ctx *c)
{
    memset(s, 0, sizeof *s);
    s->limit = c && c->env && c->env->max_length > 0 ? c->env->max_length : IDB_SQL_MAX_LENGTH;
}

void idb_sql_str_fail(idb_sql_str *s, int err)
{
    free(s->z);
    s->z = NULL;
    s->n = s->cap = 0;
    s->err = err;
}

int idb_sql_str_reserve(idb_sql_str *s, int64_t n)
{
    if (s->err)
        return s->err;
    if (n < 0 || s->n + n + 1 > s->limit) {
        idb_sql_str_fail(s, IDB_SQL_TOOBIG);
        return s->err;
    }
    if (s->n + n + 1 <= s->cap)
        return 0;
    int64_t want = s->n + n + 1;
    if (want + s->n <= s->limit)
        want += s->n; /* grow geometrically while the limit allows */
    if (want < 64)
        want = 64;
    char *z = realloc(s->z, (size_t)want);
    if (!z) {
        idb_sql_str_fail(s, IDB_SQL_NOMEM);
        return s->err;
    }
    s->z = z;
    s->cap = want;
    return 0;
}

void idb_sql_str_append(idb_sql_str *s, const char *z, int64_t n)
{
    if (idb_sql_str_reserve(s, n))
        return;
    if (n)
        memcpy(s->z + s->n, z, (size_t)n);
    s->n += n;
    s->z[s->n] = 0;
}

void idb_sql_str_appendchar(idb_sql_str *s, int64_t n, char c)
{
    if (n <= 0 || idb_sql_str_reserve(s, n))
        return;
    memset(s->z + s->n, c, (size_t)n);
    s->n += n;
    s->z[s->n] = 0;
}

void idb_sql_str_free(idb_sql_str *s)
{
    free(s->z);
    s->z = NULL;
    s->n = s->cap = 0;
}

void idb_sql_str_result(idb_sql_func_ctx *c, idb_sql_str *s)
{
    if (s->err) {
        idb_sql_func_result_rc(c, s->err);
    } else if (s->n == 0) {
        idb_sql_value_set_static(c->result, IDB_SQL_TEXT, "", 0);
    } else {
        idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, s->z, s->n));
        s->z = NULL;
    }
    idb_sql_str_free(s);
    s->err = 0;
}
