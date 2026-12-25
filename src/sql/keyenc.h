/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file keyenc.h
 * @brief The mixed-type key encoding of SQL index columns (spec v2 §23.5): any storage class in
 *        one column, encoded so that memcmp order is SQLite's value order (§22.3, BINARY).
 *
 * @status Complete for the BINARY collation.
 * @issues None
 * @todo None
 *
 * Layout (docs/format.md, "SQL tables"):
 *   NULL    0x05
 *   numeric 0x15 ‖ d (8 bytes: IEEE bits big-endian, sign bit flipped when >= 0, all bits flipped
 *           when < 0) ‖ tie (u16 big-endian)
 *           d = the largest double <= the value (an INTEGER is rounded toward -inf), tie =
 *           i - (int64)d for an INTEGER (< 2^11), 0 for a REAL. -0.0 is written as 0.0.
 *   TEXT    0x25 ‖ bytes with 0x00 written as 0x00 0xFF ‖ 0x00 0x00
 *   BLOB    0x35 ‖ the same
 * So 1 and 1.0 encode the same (SQLite treats them as one value), INTEGERs above 2^53 keep their
 * exact order, and NULL < numbers < TEXT < BLOB. Every encoding is prefix-free, so a tuple of
 * them (then the rowid) orders as the tuple. Not decodable: 1 and 1.0 are one encoding; values
 * are read from the row.
 */
#ifndef IDB_SQL_KEYENC_H
#define IDB_SQL_KEYENC_H

#include "idb_buf.h"
#include "ingotdb.h"

enum { IDB_SQL_KEY_NULL = 0x05, IDB_SQL_KEY_NUM = 0x15, IDB_SQL_KEY_TEXT = 0x25,
       IDB_SQL_KEY_BLOB = 0x35 };

/** Append v (a NaN REAL is a NULL, as SQLite stores it). @return 0 or IDB_EARG (bad type) */
int idb_sql_key_put(idb_buf *b, const idb_val *v);

#endif /* IDB_SQL_KEYENC_H */
