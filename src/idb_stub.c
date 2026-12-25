/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_stub.c
 * @brief Not-implemented bodies for the ingotdb.h calls not built yet: indexes, scans, counts,
 *        snapshot copy and check.
 *
 * @status Every call returns IDB_ENOTIMPL (void calls do nothing). Each stub is deleted when its
 *         call is built; the file goes once the last one is gone.
 * @issues None
 * @todo None
 */
#include "ingotdb.h"

#include <stddef.h>

/* out-pointers are cleared so a caller that ignores the error never reads garbage */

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
