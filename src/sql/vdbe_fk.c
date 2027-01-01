/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_fk.c
 * @brief The foreign key ops (vdbe.h): FkParent (SQLite 3.54.0 fkey.c fkLookupParent) and
 *        FkChildren (fkScanChildren). The code generator (codegen_fk.c) puts the counter
 *        updates around them, as SQLite's generated code does.
 *
 * @status Complete for Phase 16.
 * @issues None
 * @todo The child scan reads the whole child table; an index on the child key would only be
 *       faster (the count is the same).
 *
 * FkParent: a NULL in the child key satisfies the constraint. A rowid parent takes the child
 * value through MustBeInt (a value that is no integer has no parent); a new row that is its own
 * parent (same table, p5) counts as found. An index parent takes the index's affinity on copies
 * and looks the key up. FkChildren counts the child rows whose key equals the parent row's under
 * SQLite's comparison (the parent column's affinity against the child column's, BINARY).
 */
#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "sql/affinity.h"
#include "sql/compare.h"
#include "sql/vdbe.h"

static int nomem(idb_vm *vm)
{
    return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
}

/* OP_MustBeInt: numeric affinity, then an INTEGER or not. */
static int must_be_int(idb_sql_value *v)
{
    if (v->type != IDB_SQL_INTEGER)
        idb_sql_apply_affinity(v, IDB_SQL_AFF_NUMERIC);
    return v->type == IDB_SQL_INTEGER;
}

static int by_rowid(idb_vm *vm, const idb_vfkey *fk, const idb_sql_value *base, int may_self, int *found)
{
    idb_sql_value v;
    idb_val kv = {.type = IDB_INT}, one;
    int rc;

    idb_sql_value_init(&v);
    if (idb_sql_value_copy(&v, &base[fk->ccols[0]]))
        return nomem(vm);
    if (!must_be_int(&v)) {
        idb_sql_value_clear(&v);
        return 0;
    }
    kv.i = v.i;
    idb_sql_value_clear(&v);
    if (may_self && fk->self && base[0].type == IDB_SQL_INTEGER && base[0].i == kv.i) {
        *found = 1; /* the new row is its own parent */
        return 0;
    }
    rc = idb_get(vm->txn, fk->parent, &kv, &one, 1);
    if (rc == 0)
        *found = 1;
    else if (rc != IDB_ENOTFOUND)
        return idb_vm_storage_error(vm, rc);
    return 0;
}

static int by_index(idb_vm *vm, const idb_vfkey *fk, const idb_sql_value *base, int may_self, int *found)
{
    idb_sql_value v[IDB_KEY_MAXCOLS];
    idb_val key[IDB_KEY_MAXCOLS], got[1];
    idb_range r = {0};
    idb_iter *it;
    int rc = 0, n, same = may_self && fk->self;

    for (int i = 0; i < fk->ncols; i++)
        idb_sql_value_init(&v[i]);
    /* a new row of the same table: its own parent when each child value equals (no affinity,
     * BINARY, no NULL) its parent key value */
    for (int i = 0; same && i < fk->ncols; i++) {
        int cr = 0, t = idb_sql_compare_op(IDB_SQL_CMP_NE, &base[fk->ccols[i]], &base[fk->pcols[i]],
                                           IDB_SQL_AFF_BLOB, NULL, 0, &cr);
        if (t < 0)
            return nomem(vm);
        same = t == IDB_SQL_FALSE;
    }
    if (same) {
        *found = 1;
        return 0;
    }
    for (int i = 0; i < fk->ncols && rc == 0; i++) {
        if (idb_sql_value_copy(&v[i], &base[fk->ccols[i]]))
            rc = IDB_ENOMEM;
        else
            idb_sql_apply_affinity(&v[i], (unsigned char)fk->paff[i]);
        if (rc == 0 && idb_sql_value_expand(&v[i]))
            rc = IDB_ENOMEM;
        if (rc == 0)
            idb_vc_to_val(&v[i], &key[i]);
    }
    if (rc == 0) {
        r.table = fk->parent;
        r.index = fk->pindex;
        r.lo = key;
        r.nlo = fk->ncols;
        r.flags = IDB_RANGE_PREFIX;
        r.limit = 1;
        rc = idb_scan(vm->txn, &r, &it);
        if (rc == 0) {
            n = idb_iter_next(it, got, 1);
            idb_iter_free(it);
            if (n < 0)
                rc = n;
            else
                *found = n == 1;
        }
    }
    for (int i = 0; i < fk->ncols; i++)
        idb_sql_value_clear(&v[i]);
    return rc == IDB_ENOMEM ? nomem(vm) : rc ? idb_vm_storage_error(vm, rc) : 0;
}

int idb_vfk_parent(idb_vm *vm, const idb_vfkey *fk, const idb_sql_value *base, int may_self, int *found)
{
    *found = 0;
    for (int i = 0; i < fk->ncols; i++) {
        if (base[fk->ccols[i]].type == IDB_SQL_NULL) {
            *found = 1; /* a NULL child key satisfies the constraint */
            return 0;
        }
    }
    return fk->pindex ? by_index(vm, fk, base, may_self, found) : by_rowid(vm, fk, base, may_self, found);
}

int idb_vfk_children(idb_vm *vm, const idb_vfkey *fk, const idb_sql_value *base, int not_self, int64_t *n)
{
    idb_range r = {0};
    idb_iter *it;
    idb_val *row = calloc((size_t)fk->cncols, sizeof *row);
    idb_sql_value cv;
    int rc;

    *n = 0;
    if (!row)
        return nomem(vm);
    idb_sql_value_init(&cv);
    r.table = fk->child;
    rc = idb_scan(vm->txn, &r, &it);
    if (rc) {
        free(row);
        return idb_vm_storage_error(vm, rc);
    }
    while ((rc = idb_iter_next(it, row, fk->cncols)) == 1) {
        int match = 1;
        if (not_self && base[0].type == IDB_SQL_INTEGER && row[0].i == base[0].i)
            continue; /* the parent row itself (a self-referencing table) */
        for (int i = 0; i < fk->ncols && match; i++) {
            int cr = 0, t;
            if (idb_vc_from_val(&row[fk->ccols[i]], &cv)) {
                rc = IDB_ENOMEM;
                break;
            }
            t = idb_sql_compare_op(IDB_SQL_CMP_EQ, &base[fk->pcols[i]], &cv, (unsigned char)fk->cmpaff[i], NULL, 0,
                                   &cr);
            if (t < 0) {
                rc = IDB_ENOMEM;
                break;
            }
            match = t == IDB_SQL_TRUE;
        }
        if (rc == IDB_ENOMEM)
            break;
        *n += match;
    }
    idb_iter_free(it);
    idb_sql_value_clear(&cv);
    free(row);
    if (rc == IDB_ENOMEM)
        return nomem(vm);
    return rc < 0 ? idb_vm_storage_error(vm, rc) : 0;
}
