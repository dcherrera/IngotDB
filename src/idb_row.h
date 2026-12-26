/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_row.h
 * @brief Row values (the non-key columns of a row, tagged, with the table version that wrote
 *        them), the type check every write runs, and append records (streaming text).
 *
 * @status Complete: inline values and blob extent refs (tag 5).
 * @issues None
 * @todo None
 *
 * Row value (docs/format.md, "Rows"):
 *   uvarint table_version ‖ per non-key column that existed at that version, in order:
 *   tag(1) ‖ payload    tag 0 NULL | 1 int: zigzag uvarint | 2 real: 8 bytes LE IEEE |
 *                       3 text, 4 blob: uvarint length ‖ bytes |
 *                       5 blob extent: uvarint length ‖ extent ref (idb_blob.h)
 * Columns added after table_version are absent and read as their default.
 *
 * Append record (the value of an append version and of an append frame):
 *   uvarint npieces ‖ (uvarint column ‖ uvarint length ‖ bytes)*   pieces in write order
 */
#ifndef IDB_ROW_H
#define IDB_ROW_H

#include <stddef.h>
#include <stdint.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "idb_schema.h"

enum { IDB_RTAG_NULL = 0, IDB_RTAG_INT = 1, IDB_RTAG_REAL = 2, IDB_RTAG_TEXT = 3,
       IDB_RTAG_BLOB = 4, IDB_RTAG_EXTENT = 5 };

/** Internal value type bit: type = IDB_TEXT/IDB_BLOB | IDB_VAL_EXTENT, p/len = an encoded extent
 *  ref (idb_blob.h), not the value. Decoded rows carry these until a read loads them
 *  (idb_blob_load); writes that keep a column unchanged re-encode the ref as it is. Never
 *  handed to a caller of the public API. */
#define IDB_VAL_EXTENT 0x100


/** One tagged value (also used for column defaults in the schema record). */
void idb_row_put_val(idb_buf *b, const idb_val *v);
/** @return 0 or IDB_ECORRUPT; text/blob point into the reader's input */
int idb_row_get_val(idb_rd *r, idb_val *v);
/** A tag-5 value at r: v->type = IDB_VAL_EXTENT | IDB_TEXT or IDB_BLOB (the ref's text bit),
 *  p/len = the ref. @return 0 or IDB_ECORRUPT */
int idb_row_get_extent(idb_rd *r, idb_val *v);

/** Check a full or leading row[0..n) against t: types (a type 0 column takes any), NOT NULL,
 *  n <= ncols.
 *  @return 0, IDB_ETYPE or IDB_EARG */
int idb_row_check(const idb_stable *t, const idb_val *row, int n);
/** The same check for one value of column c. */
int idb_row_check_col(const idb_stable *t, int c, const idb_val *v);

/** Encode the non-key columns of row[0..t->ncols) at t's current version. */
void idb_row_encode(idb_buf *b, const idb_stable *t, const idb_val *row);

/** Decode a row value into row[t->nkey .. t->ncols); text/blob point into v.
 *  @return 0 or IDB_ECORRUPT */
int idb_row_decode(const idb_stable *t, const uint8_t *v, size_t n, idb_val *row);

typedef struct {
    int col;
    const void *p;
    size_t len;
} idb_append_piece;

void idb_append_encode(idb_buf *b, const idb_append_piece *pieces, int n);

/**
 * Apply append records recs[0..nrec) (oldest first) to a decoded row (row[0..t->ncols)): each
 * piece's bytes go on the end of its column (a NULL column becomes the bytes alone). New values
 * are built in arena a. @return 0, IDB_ECORRUPT (a bad record, or a piece on a key or
 * non-text/blob column) or IDB_ENOMEM
 */
int idb_row_apply_appends(const idb_stable *t, idb_val *row, const uint8_t *const *recs,
                          const size_t *lens, int nrec, idb_arena *a);

#endif /* IDB_ROW_H */
