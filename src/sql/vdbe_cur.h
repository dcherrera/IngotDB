/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_cur.h
 * @brief A VM cursor's run state, shared by vdbe_cursor.c and vdbe_fts.c. Internal.
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_VDBE_CUR_H
#define IDB_SQL_VDBE_CUR_H

#include "sql/vdbe.h"

struct idb_vcursor {
    idb_vtemp *vt;          /* SORTER / SET / ROWSET */
    idb_iter *it;
    idb_val *row;           /* storage row buffer (TABLE) */
    idb_sql_value *vals;    /* the current row, decoded (TABLE after first use, PSEUDO, FTS) */
    int ncols;
    int open;
    int valid;              /* stands on a row */
    int decoded;
    int64_t rowid;
    void *fts;              /* FTS: vdbe_fts.c's state */
};

/* vdbe_fts.c: the fts cursor (kind IDB_VC_FTS). Each returns 0 or the error (vm->rc set). */
int idb_vc_fts_filter(idb_vm *vm, const idb_vop *o, int *empty);
int idb_vc_fts_next(idb_vm *vm, int c, int *more);
/** The current row's columns into k->vals[1..] (vals[0] = the rowid). */
int idb_vc_fts_decode(idb_vm *vm, int c);
/** Hidden columns: col = ncols (the table's own) or ncols + 1 (rank). */
int idb_vc_fts_hidden(idb_vm *vm, int c, int col, idb_sql_value *out);
int idb_vc_fts_bm25(idb_vm *vm, int c, const idb_sql_value *w, int nw, idb_sql_value *out);
int idb_vc_fts_write(idb_vm *vm, const idb_vop *o);
void idb_vc_fts_close(idb_vm *vm, int c);

#endif /* IDB_SQL_VDBE_CUR_H */
