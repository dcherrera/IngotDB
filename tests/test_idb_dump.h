/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_dump.h
 * @brief A canonical text dump of every visible row of a store's tables (via the internal row
 *        walk), so tests can compare whole stores byte for byte.
 *
 * @status Used by the recovery and differential tests.
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_DUMP_H
#define IDB_TEST_DUMP_H

#include <stdio.h>

#include "idb_buf.h"
#include "idb_internal.h"

static inline void dump_val(idb_buf *b, const idb_val *v)
{
    char t[64];
    int n = 0;

    switch (v->type) {
    case IDB_NULL:
        n = snprintf(t, sizeof t, "N");
        break;
    case IDB_INT:
        n = snprintf(t, sizeof t, "i%lld", (long long)v->i);
        break;
    case IDB_REAL:
        n = snprintf(t, sizeof t, "r%a", v->r);
        break;
    default:
        n = snprintf(t, sizeof t, "%c%zu:", v->type == IDB_TEXT ? 't' : 'b', v->len);
        idb_buf_put(b, t, (size_t)n);
        idb_buf_put(b, v->p, v->len);
        n = 0;
        break;
    }
    idb_buf_put(b, t, (size_t)n);
    idb_buf_put_u8(b, '|');
}

static inline int dump_row_cb(void *arg, const idb_val *row, int ncols)
{
    idb_buf *b = arg;

    for (int c = 0; c < ncols; c++)
        dump_val(b, &row[c]);
    idb_buf_put_u8(b, '\n');
    return 0;
}

/* Dump the named tables (missing tables dump as "-") at a fresh read snapshot, each followed by
 * its id counter (auto tables). */
static inline int dump_store(idb *db, const char *const *tables, int n, idb_buf *out)
{
    idb_txn *t;
    int rc = idb_begin(db, IDB_READ, &t);

    out->len = 0;
    if (rc)
        return rc;
    for (int i = 0; i < n && rc == 0; i++) {
        idb_buf_put(out, tables[i], strlen(tables[i]));
        idb_buf_put_u8(out, '\n');
        rc = idb_txn_rows(t, tables[i], dump_row_cb, out);
        if (rc == IDB_ENOTFOUND) {
            idb_buf_put(out, "-\n", 2);
            rc = 0;
        } else if (rc == 0) {
            const idb_stable *tab = idb_schema_table(t->schema, tables[i]);
            int64_t *ctr = idb_counter_find(&db->counters, tab->id);
            char line[48];
            int len = snprintf(line, sizeof line, "next_id %lld\n", ctr ? (long long)*ctr : 0LL);

            idb_buf_put(out, line, (size_t)len);
        }
    }
    idb_rollback(t);
    return rc ? rc : out->failed ? IDB_ENOMEM : 0;
}

#endif /* IDB_TEST_DUMP_H */
