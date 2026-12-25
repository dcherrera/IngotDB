/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_key.h
 * @brief The order-preserving key encoding: a key is an object id (table or index) followed by
 *        typed column values, encoded so that plain memcmp order is the typed tuple order.
 *
 * @status Complete for the v1 column types (int, real, text, blob, null).
 * @issues None
 * @todo None
 *
 * Layout (docs/format.md, "Keys"):
 *   key    = id(ordered varint) ‖ col*
 *   col    = 0x00 (NULL) | 0x01 value
 *   int    = 8 bytes big-endian, sign bit flipped
 *   real   = IEEE-754 bits big-endian; non-negative: sign bit flipped; negative: all bits flipped
 *            (-0.0 is stored as +0.0; NaN is refused)
 *   text, blob = bytes with 0x00 written as 0x00 0xFF, then 0x00 0x00
 * Ordered varint: v < 0xF8 is one byte; otherwise one byte 0xF7 + n (n = 1..8) then v in n
 * big-endian bytes, the fewest that hold it. Prefix-free and order-preserving.
 */
#ifndef IDB_KEY_H
#define IDB_KEY_H

#include <stddef.h>
#include <stdint.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "ingotdb.h"

/** The largest encoded key (bytes). Longer keys are IDB_EARG. */
#define IDB_KEY_MAX 65536
/** The most columns in one key (primary key + index columns). */
#define IDB_KEY_MAXCOLS 64

/** Typed compare (the order the encoding must reproduce): NULL first; int and real numeric;
 *  text and blob bytewise, then shorter first. a and b are NULL or the same type. */
int idb_val_cmp(const idb_val *a, const idb_val *b);

/** memcmp order of two encoded keys (shorter first on a common prefix). */
int idb_key_cmp(const void *a, size_t alen, const void *b, size_t blen);

void idb_key_put_id(idb_buf *b, uint64_t id);
/** Append one column. @return 0, or IDB_EARG (NaN, or an unknown type) */
int idb_key_put_val(idb_buf *b, const idb_val *v);
/** Encode id ‖ vals[0..n). @return 0, IDB_EARG (bad value, or longer than IDB_KEY_MAX) or
 *  IDB_ENOMEM */
int idb_key_encode(idb_buf *b, uint64_t id, const idb_val *vals, int n);

/** Read the id at the start of key k. @return bytes used, or 0 if malformed */
size_t idb_key_get_id(const uint8_t *k, size_t n, uint64_t *id);

/**
 * Decode an encoded key whose columns have types types[0..nvals).
 * @param scratch  text/blob values are unescaped into it; vals[] point into it
 * @return 0, IDB_ECORRUPT (malformed, a type mismatch, or bytes left over) or IDB_ENOMEM
 */
int idb_key_decode(const uint8_t *k, size_t n, uint64_t *id, const int *types, idb_val *vals,
                   int nvals, idb_arena *scratch);

#endif /* IDB_KEY_H */
