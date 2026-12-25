/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_index.c
 * @brief Implementation of secondary indexes (spec §5): idb_index_create (the definition and
 *        every entry, built from a scan, in one write transaction) and the upkeep every row
 *        write does in the same transaction as the base row.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * An index entry is the key index_id ‖ indexed columns ‖ primary key columns (docs/format.md,
 * "Keys") with the one-byte value 0x00. Entries are ordinary versions in the keyspace: logged,
 * sealed and read like rows. A unique index refuses a second row with the same indexed values
 * (IDB_EEXIST), except when one of them is NULL (NULLs never conflict, as in SQLite).
 * IDB_TABLE_SQL tables encode the indexed columns with the mixed-type encoding (sql/keyenc.h),
 * so 1 and 1.0 are one value for uniqueness and order, as in SQLite.
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "sql/keyenc.h"

const uint8_t idb_index_value[1] = {0};

/* The entry key of row for ix into b; *plen = the length up to the indexed columns' end.
 * *has_null = an indexed column is NULL. */
static int entry_key(idb_txn *t, idb_buf *b, const idb_stable *tab, const idb_sidx *ix,
                     const idb_val *row, size_t *plen, int *has_null)
{
    idb_blob_src bs = idb_txn_blob_src(t);
    int rc = 0, sql = (tab->flags & IDB_TABLE_SQL) != 0;

    b->len = 0;
    *has_null = 0;
    idb_key_put_id(b, ix->id);
    for (int c = 0; c < ix->ncols && rc == 0; c++) {
        idb_val v = row[ix->cols[c]];

        *has_null |= v.type == IDB_NULL || (sql && v.type == IDB_REAL && v.r != v.r);
        rc = idb_blob_load(&bs, &v, &t->work); /* a value kept in a blob extent (a small limit) */
        if (rc == 0)
            rc = sql ? idb_sql_key_put(b, &v) : idb_key_put_val(b, &v);
    }
    *plen = b->len;
    for (int k = 0; k < tab->nkey && rc == 0; k++)
        rc = idb_key_put_val(b, &row[k]);
    if (rc)
        return rc;
    if (b->failed)
        return IDB_ENOMEM;
    return b->len > IDB_KEY_MAX ? IDB_EARG : 0;
}

/* 1 when another row already has newk's indexed values (newk[0..plen)). */
static int unique_taken(idb_txn *t, const idb_buf *newk, size_t plen)
{
    uint8_t *hi = malloc(plen);
    size_t nhi;
    int rc;

    if (!hi)
        return IDB_ENOMEM;
    nhi = idb_key_successor(newk->p, plen, hi);
    rc = idb_iter_any(t, newk->p, plen, hi, nhi);
    free(hi);
    return rc;
}

int idb_index_update(idb_txn *t, const idb_stable *tab, const idb_val *old_row,
                     const idb_val *new_row)
{
    idb_buf *oldk, *newk;
    int n = tab->nidx, rc = 0;

    if (n == 0)
        return 0;
    oldk = calloc((size_t)n, sizeof(*oldk));
    newk = calloc((size_t)n, sizeof(*newk));
    if (!oldk || !newk) {
        free(oldk);
        free(newk);
        return IDB_ENOMEM;
    }
    /* every key and every unique check first, so a conflict changes nothing */
    for (int x = 0; x < n && rc == 0; x++) {
        const idb_sidx *ix = &tab->idx[x];
        size_t plen = 0;
        int has_null = 0;

        if (old_row)
            rc = entry_key(t, &oldk[x], tab, ix, old_row, &plen, &has_null);
        if (rc == 0 && new_row)
            rc = entry_key(t, &newk[x], tab, ix, new_row, &plen, &has_null);
        if (rc == 0 && old_row && new_row && oldk[x].len == newk[x].len &&
            memcmp(oldk[x].p, newk[x].p, oldk[x].len) == 0) {
            oldk[x].len = newk[x].len = 0; /* unchanged: nothing to write */
            continue;
        }
        if (rc == 0 && new_row && ix->unique && !has_null) {
            rc = unique_taken(t, &newk[x], plen);
            if (rc == 1)
                rc = IDB_EEXIST;
        }
    }
    for (int x = 0; x < n && rc == 0; x++) {
        if (oldk[x].len)
            rc = idb_overlay_add(t, oldk[x].p, oldk[x].len, IDB_VK_TOMB, NULL, 0);
        if (rc == 0 && newk[x].len)
            rc = idb_overlay_add(t, newk[x].p, newk[x].len, IDB_VK_PUT, idb_index_value,
                                 sizeof idb_index_value);
    }
    for (int x = 0; x < n; x++) {
        idb_buf_free(&oldk[x]);
        idb_buf_free(&newk[x]);
    }
    free(oldk);
    free(newk);
    return rc;
}

int idb_index_build(idb_txn *t, const idb_stable *tab, const idb_sidx *ix)
{
    idb_range r = {.table = tab->name};
    idb_iter *it;
    idb_val *row = malloc((size_t)tab->ncols * sizeof(*row));
    idb_buf k = {0};
    int rc = row ? idb_scan(t, &r, &it) : IDB_ENOMEM;

    if (rc) {
        free(row);
        return rc;
    }
    while ((rc = idb_iter_next(it, row, tab->ncols)) == 1) {
        size_t plen;
        int has_null;

        rc = entry_key(t, &k, tab, ix, row, &plen, &has_null);
        if (rc == 0 && ix->unique && !has_null) {
            rc = unique_taken(t, &k, plen);
            if (rc == 1)
                rc = IDB_EEXIST;
        }
        if (rc == 0)
            rc = idb_overlay_add(t, k.p, k.len, IDB_VK_PUT, idb_index_value,
                                 sizeof idb_index_value);
        if (rc)
            break;
    }
    idb_iter_free(it);
    idb_buf_free(&k);
    free(row);
    return rc < 0 ? rc : 0;
}

int idb_index_create(idb *db, const char *table, const char *name, const char *const *cols,
                     int ncols, int unique)
{
    const idb_stable *tab;
    idb_schema *s;
    idb_txn *t;
    int rc;

    if (!db || !table || !name || !cols)
        return IDB_EARG;
    rc = idb_begin(db, IDB_WRITE, &t);
    if (rc)
        return rc;
    rc = idb_txn_schema_edit(t, &s);
    if (rc == 0) {
        rc = idb_schema_add_index(s, table, name, cols, ncols, unique != 0);
        rc = rc ? (idb_schema_free(s), rc) : idb_txn_schema_set(t, s);
    }
    if (rc == 0) {
        tab = idb_schema_table(t->schema, table);
        rc = idb_index_build(t, tab, &tab->idx[tab->nidx - 1]);
    }
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}
