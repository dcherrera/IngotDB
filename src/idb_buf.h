/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_buf.h
 * @brief Byte-level helpers shared by the encoders: a growable byte buffer, little-endian
 *        fixed-width integers, LEB128 varints, zigzag, and a bounds-checked reader.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Every on-disk integer that is not part of a sort key is little-endian (fixed width) or an
 * unsigned LEB128 varint (lengths, counts). Sort-key integers are big-endian and live in
 * idb_key.c, because their byte order is their sort order.
 */
#ifndef IDB_BUF_H
#define IDB_BUF_H

#include <stddef.h>
#include <stdint.h>

/** A growable byte buffer. Zero-initialise ({0}); free with idb_buf_free. */
typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
    int failed; /* an allocation failed: every later put is a no-op; check before use */
} idb_buf;

void idb_buf_free(idb_buf *b);
/** Make room for n more bytes. @return 0 or IDB_ENOMEM (and b->failed is set) */
int idb_buf_reserve(idb_buf *b, size_t n);
void idb_buf_put(idb_buf *b, const void *p, size_t n);
void idb_buf_put_u8(idb_buf *b, uint8_t v);
void idb_buf_put_u16le(idb_buf *b, uint16_t v);
void idb_buf_put_u32le(idb_buf *b, uint32_t v);
void idb_buf_put_u64le(idb_buf *b, uint64_t v);
void idb_buf_put_uvarint(idb_buf *b, uint64_t v);
/** A length-prefixed byte string: uvarint length, then the bytes. */
void idb_buf_put_str(idb_buf *b, const void *p, size_t n);

/** Fixed-width little-endian loads and stores on raw memory (no bounds check). */
uint16_t idb_load_u16le(const uint8_t *p);
uint32_t idb_load_u32le(const uint8_t *p);
uint64_t idb_load_u64le(const uint8_t *p);
void idb_store_u16le(uint8_t *p, uint16_t v);
void idb_store_u32le(uint8_t *p, uint32_t v);
void idb_store_u64le(uint8_t *p, uint64_t v);

static inline uint64_t idb_zigzag_enc(int64_t v)
{
    return ((uint64_t)v << 1) ^ (uint64_t)(v >> 63);
}

static inline int64_t idb_zigzag_dec(uint64_t v)
{
    return (int64_t)(v >> 1) ^ -(int64_t)(v & 1);
}

/** A bounds-checked cursor over input bytes. Any read past the end sets bad and returns 0. */
typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    int bad;
} idb_rd;

static inline idb_rd idb_rd_init(const void *p, size_t n)
{
    idb_rd r = {(const uint8_t *)p, (const uint8_t *)p + n, 0};
    return r;
}

static inline size_t idb_rd_left(const idb_rd *r)
{
    return (size_t)(r->end - r->p);
}

uint8_t idb_rd_u8(idb_rd *r);
uint16_t idb_rd_u16le(idb_rd *r);
uint32_t idb_rd_u32le(idb_rd *r);
uint64_t idb_rd_u64le(idb_rd *r);
/** A canonical LEB128 varint (at most 10 bytes, no overlong encodings). */
uint64_t idb_rd_uvarint(idb_rd *r);
/** n raw bytes (pointer into the input), or NULL and bad. */
const uint8_t *idb_rd_bytes(idb_rd *r, size_t n);
/** A length-prefixed string; *n gets its length. */
const uint8_t *idb_rd_str(idb_rd *r, size_t *n);

#endif /* IDB_BUF_H */
