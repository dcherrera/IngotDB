/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_buf.c
 * @brief Implementation of the byte buffer, fixed-width integers, varints and the bounded reader.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_buf.h"

#include <stdlib.h>
#include <string.h>

#include "ingotdb.h"

void idb_buf_free(idb_buf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
    b->failed = 0;
}

int idb_buf_reserve(idb_buf *b, size_t n)
{
    size_t cap;
    uint8_t *p;

    if (b->failed)
        return IDB_ENOMEM;
    if (n <= b->cap - b->len)
        return 0;
    if (n > SIZE_MAX / 2 - b->len) {
        b->failed = 1;
        return IDB_ENOMEM;
    }
    cap = b->cap ? b->cap : 64;
    while (cap - b->len < n)
        cap *= 2;
    p = realloc(b->p, cap);
    if (!p) {
        b->failed = 1;
        return IDB_ENOMEM;
    }
    b->p = p;
    b->cap = cap;
    return 0;
}

void idb_buf_put(idb_buf *b, const void *p, size_t n)
{
    if (n == 0 || idb_buf_reserve(b, n) != 0)
        return;
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

void idb_buf_put_u8(idb_buf *b, uint8_t v)
{
    idb_buf_put(b, &v, 1);
}

void idb_buf_put_u16le(idb_buf *b, uint16_t v)
{
    uint8_t t[2];

    idb_store_u16le(t, v);
    idb_buf_put(b, t, sizeof t);
}

void idb_buf_put_u32le(idb_buf *b, uint32_t v)
{
    uint8_t t[4];

    idb_store_u32le(t, v);
    idb_buf_put(b, t, sizeof t);
}

void idb_buf_put_u64le(idb_buf *b, uint64_t v)
{
    uint8_t t[8];

    idb_store_u64le(t, v);
    idb_buf_put(b, t, sizeof t);
}

void idb_buf_put_uvarint(idb_buf *b, uint64_t v)
{
    uint8_t t[10];
    size_t n = 0;

    while (v >= 0x80) {
        t[n++] = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    t[n++] = (uint8_t)v;
    idb_buf_put(b, t, n);
}

void idb_buf_put_str(idb_buf *b, const void *p, size_t n)
{
    idb_buf_put_uvarint(b, n);
    idb_buf_put(b, p, n);
}

uint16_t idb_load_u16le(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

uint32_t idb_load_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint64_t idb_load_u64le(const uint8_t *p)
{
    return (uint64_t)idb_load_u32le(p) | ((uint64_t)idb_load_u32le(p + 4) << 32);
}

void idb_store_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

void idb_store_u32le(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

void idb_store_u64le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

const uint8_t *idb_rd_bytes(idb_rd *r, size_t n)
{
    const uint8_t *p = r->p;

    if (r->bad || n > idb_rd_left(r)) {
        r->bad = 1;
        return NULL;
    }
    r->p += n;
    return p;
}

uint8_t idb_rd_u8(idb_rd *r)
{
    const uint8_t *p = idb_rd_bytes(r, 1);
    return p ? p[0] : 0;
}

uint16_t idb_rd_u16le(idb_rd *r)
{
    const uint8_t *p = idb_rd_bytes(r, 2);
    return p ? idb_load_u16le(p) : 0;
}

uint32_t idb_rd_u32le(idb_rd *r)
{
    const uint8_t *p = idb_rd_bytes(r, 4);
    return p ? idb_load_u32le(p) : 0;
}

uint64_t idb_rd_u64le(idb_rd *r)
{
    const uint8_t *p = idb_rd_bytes(r, 8);
    return p ? idb_load_u64le(p) : 0;
}

uint64_t idb_rd_uvarint(idb_rd *r)
{
    uint64_t v = 0;

    for (unsigned shift = 0, i = 0; i < 10; i++, shift += 7) {
        uint8_t c = idb_rd_u8(r);

        if (r->bad)
            return 0;
        /* the 10th byte may only carry the top bit of a u64 */
        if (i == 9 && c > 1)
            break;
        v |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80)) {
            if (c == 0 && i > 0)
                break; /* overlong: a trailing zero group */
            return v;
        }
    }
    r->bad = 1;
    return 0;
}

const uint8_t *idb_rd_str(idb_rd *r, size_t *n)
{
    uint64_t len = idb_rd_uvarint(r);

    if (r->bad || len > idb_rd_left(r)) {
        r->bad = 1;
        *n = 0;
        return NULL;
    }
    *n = (size_t)len;
    return idb_rd_bytes(r, (size_t)len);
}
