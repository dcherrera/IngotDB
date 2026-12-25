/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_stub.c
 * @brief Not-implemented bodies for every ingotdb.h call whose phase has not landed yet.
 *
 * @status Every call returns IDB_ENOTIMPL (void calls do nothing). Each phase deletes the stubs
 *         it implements; the file goes once the last one is gone.
 * @issues None
 * @todo None
 */
#include "ingotdb.h"

#include <stddef.h>

/* out-pointers are cleared so a caller that ignores the error never reads garbage */

int idb_open(const char *dir, const idb_opts *o, idb **out, char *err, size_t errcap)
{
    (void)dir;
    (void)o;
    if (out)
        *out = NULL;
    if (err && errcap)
        err[0] = '\0';
    return IDB_ENOTIMPL;
}

void idb_close(idb *db)
{
    (void)db;
}

int idb_table_create(idb *db, const idb_table_def *def)
{
    (void)db;
    (void)def;
    return IDB_ENOTIMPL;
}

int idb_column_add(idb *db, const char *table, const idb_col_def *col)
{
    (void)db;
    (void)table;
    (void)col;
    return IDB_ENOTIMPL;
}

int idb_index_create(idb *db, const char *table, const char *name, const char *const *cols,
                     int ncols, int unique)
{
    (void)db;
    (void)table;
    (void)name;
    (void)cols;
    (void)ncols;
    (void)unique;
    return IDB_ENOTIMPL;
}

int idb_begin(idb *db, int mode, idb_txn **out)
{
    (void)db;
    (void)mode;
    if (out)
        *out = NULL;
    return IDB_ENOTIMPL;
}

int idb_commit(idb_txn *t, uint64_t *seq)
{
    (void)t;
    if (seq)
        *seq = 0;
    return IDB_ENOTIMPL;
}

void idb_rollback(idb_txn *t)
{
    (void)t;
}

int idb_get(idb_txn *t, const char *table, const idb_val *key, idb_val *row, int ncols)
{
    (void)t;
    (void)table;
    (void)key;
    (void)row;
    (void)ncols;
    return IDB_ENOTIMPL;
}

int idb_put(idb_txn *t, const char *table, const idb_val *row, int ncols)
{
    (void)t;
    (void)table;
    (void)row;
    (void)ncols;
    return IDB_ENOTIMPL;
}

int idb_put_new(idb_txn *t, const char *table, const idb_val *row, int ncols)
{
    (void)t;
    (void)table;
    (void)row;
    (void)ncols;
    return IDB_ENOTIMPL;
}

int idb_update(idb_txn *t, const char *table, const idb_val *key, const int *cols,
               const idb_val *vals, int n)
{
    (void)t;
    (void)table;
    (void)key;
    (void)cols;
    (void)vals;
    (void)n;
    return IDB_ENOTIMPL;
}

int idb_append(idb_txn *t, const char *table, const idb_val *key, int col, const void *p,
               size_t len)
{
    (void)t;
    (void)table;
    (void)key;
    (void)col;
    (void)p;
    (void)len;
    return IDB_ENOTIMPL;
}

int idb_delete(idb_txn *t, const char *table, const idb_val *key)
{
    (void)t;
    (void)table;
    (void)key;
    return IDB_ENOTIMPL;
}

int idb_next_id(idb_txn *t, const char *table, int64_t *id)
{
    (void)t;
    (void)table;
    if (id)
        *id = 0;
    return IDB_ENOTIMPL;
}

int idb_scan(idb_txn *t, const idb_range *r, idb_iter **out)
{
    (void)t;
    (void)r;
    if (out)
        *out = NULL;
    return IDB_ENOTIMPL;
}

int idb_iter_next(idb_iter *it, idb_val *row, int ncols)
{
    (void)it;
    (void)row;
    (void)ncols;
    return IDB_ENOTIMPL;
}

void idb_iter_free(idb_iter *it)
{
    (void)it;
}

int idb_count(idb_txn *t, const idb_range *r, uint64_t *n)
{
    (void)t;
    (void)r;
    if (n)
        *n = 0;
    return IDB_ENOTIMPL;
}

int idb_snapshot_copy(idb *db, const char *dst_dir)
{
    (void)db;
    (void)dst_dir;
    return IDB_ENOTIMPL;
}

int idb_check(const char *dir, int flags, char *report, size_t cap)
{
    (void)dir;
    (void)flags;
    if (report && cap)
        report[0] = '\0';
    return IDB_ENOTIMPL;
}
