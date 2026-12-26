/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file str.h
 * @brief A growable result string with SQLite 3.54.0's StrAccum limit rules (printf(), format(),
 *        strftime(), timediff()): every append that would make the text plus its NUL exceed the
 *        limit sets a sticky TOOBIG error and drops the text, as sqlite3StrAccumEnlarge does.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_STR_H
#define IDB_SQL_STR_H

#include <stdint.h>

#include "sql/func.h"

typedef struct {
    char *z;        /* the text (NULL until the first byte) */
    int64_t n;      /* bytes */
    int64_t cap;    /* bytes allocated at z */
    int64_t limit;  /* SQLite's mxAlloc: n + 1 may never exceed it */
    int err;        /* 0, IDB_SQL_TOOBIG or IDB_SQL_NOMEM (sticky; the text is gone) */
} idb_sql_str;

/** An empty string whose limit is the connection's SQLITE_LIMIT_LENGTH (c->env->max_length, or
 *  IDB_SQL_MAX_LENGTH when unset or c is NULL). */
void idb_sql_str_init(idb_sql_str *s, const idb_sql_func_ctx *c);

/** Room for n more bytes past s->n (plus a NUL). 0, or the error (also set in s->err). */
int idb_sql_str_reserve(idb_sql_str *s, int64_t n);

/** Raise an error without appending (SQLite's sqlite3StrAccumSetError): the text is dropped. */
void idb_sql_str_fail(idb_sql_str *s, int err);

void idb_sql_str_append(idb_sql_str *s, const char *z, int64_t n);
void idb_sql_str_appendchar(idb_sql_str *s, int64_t n, char c);

void idb_sql_str_free(idb_sql_str *s);

/**
 * s as a function's TEXT result (sqlite3_result_str): "" when empty, the error when s failed
 * ("string or blob too big" / "out of memory"). s is emptied either way.
 */
void idb_sql_str_result(idb_sql_func_ctx *c, idb_sql_str *s);

#endif /* IDB_SQL_STR_H */
