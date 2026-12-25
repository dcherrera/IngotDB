/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_stub.c
 * @brief Not-implemented bodies for the ingotdb.h calls not built yet: snapshot copy and check
 *        (Phase 5).
 *
 * @status Every call returns IDB_ENOTIMPL (void calls do nothing). Each stub is deleted when its
 *         call is built; the file goes once the last one is gone.
 * @issues None
 * @todo None
 */
#include "ingotdb.h"

#include <stddef.h>

/* out-pointers are cleared so a caller that ignores the error never reads garbage */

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
