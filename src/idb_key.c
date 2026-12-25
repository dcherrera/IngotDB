/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_key.c
 * @brief Implementation of the order-preserving key encoding, its decoder and the typed compare
 *        it reproduces.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_key.h"

#include <math.h>
#include <string.h>

#define TAG_NULL 0x00
#define TAG_VALUE 0x01
#define SIGN64 0x8000000000000000ULL

static int cmp_bytes(const void *a, size_t alen, const void *b, size_t blen)
{
    size_t n = alen < blen ? alen : blen;
    int c = n ? memcmp(a, b, n) : 0;

    if (c)
        return c < 0 ? -1 : 1;
    return alen < blen ? -1 : alen > blen;
}

int idb_val_cmp(const idb_val *a, const idb_val *b)
{
    if (a->type == IDB_NULL || b->type == IDB_NULL)
        return (b->type == IDB_NULL) - (a->type == IDB_NULL);
    switch (a->type) {
    case IDB_INT:
        return a->i < b->i ? -1 : a->i > b->i;
    case IDB_REAL:
        return a->r < b->r ? -1 : a->r > b->r;
    default:
        return cmp_bytes(a->p, a->len, b->p, b->len);
    }
}

int idb_key_cmp(const void *a, size_t alen, const void *b, size_t blen)
{
    return cmp_bytes(a, alen, b, blen);
}

void idb_key_put_id(idb_buf *b, uint64_t id)
{
    uint8_t t[9];
    unsigned n = 0;

    if (id < 0xF8) {
        idb_buf_put_u8(b, (uint8_t)id);
        return;
    }
    for (uint64_t v = id; v; v >>= 8)
        n++;
    t[0] = (uint8_t)(0xF7 + n);
    for (unsigned i = 0; i < n; i++)
        t[1 + i] = (uint8_t)(id >> (8 * (n - 1 - i)));
    idb_buf_put(b, t, 1 + n);
}

size_t idb_key_get_id(const uint8_t *k, size_t n, uint64_t *id)
{
    unsigned len;
    uint64_t v = 0;

    if (n == 0)
        return 0;
    if (k[0] < 0xF8) {
        *id = k[0];
        return 1;
    }
    len = (unsigned)k[0] - 0xF7u;
    if (n < 1 + (size_t)len || k[1] == 0)
        return 0; /* truncated, or not the fewest bytes */
    for (unsigned i = 0; i < len; i++)
        v = (v << 8) | k[1 + i];
    if (len == 1 && v < 0xF8)
        return 0; /* fits in the one-byte form */
    *id = v;
    return 1 + len;
}

static void put_be64(idb_buf *b, uint64_t v)
{
    uint8_t t[8];

    for (int i = 0; i < 8; i++)
        t[i] = (uint8_t)(v >> (56 - 8 * i));
    idb_buf_put(b, t, sizeof t);
}

static uint64_t real_bits(double r)
{
    uint64_t u;

    if (r == 0.0)
        r = 0.0; /* -0.0 == 0.0: one encoding for both */
    memcpy(&u, &r, sizeof u);
    return (u & SIGN64) ? ~u : u ^ SIGN64;
}

static void put_escaped(idb_buf *b, const uint8_t *p, size_t n)
{
    static const uint8_t esc[2] = {0x00, 0xFF};
    size_t run = 0;

    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0x00)
            continue;
        idb_buf_put(b, p + run, i - run);
        idb_buf_put(b, esc, 2);
        run = i + 1;
    }
    idb_buf_put(b, p + run, n - run);
    idb_buf_put_u8(b, 0x00);
    idb_buf_put_u8(b, 0x00);
}

int idb_key_put_val(idb_buf *b, const idb_val *v)
{
    switch (v->type) {
    case IDB_NULL:
        idb_buf_put_u8(b, TAG_NULL);
        return 0;
    case IDB_INT:
        idb_buf_put_u8(b, TAG_VALUE);
        put_be64(b, (uint64_t)v->i ^ SIGN64);
        return 0;
    case IDB_REAL:
        if (isnan(v->r))
            return IDB_EARG;
        idb_buf_put_u8(b, TAG_VALUE);
        put_be64(b, real_bits(v->r));
        return 0;
    case IDB_TEXT:
    case IDB_BLOB:
        if (v->len && !v->p)
            return IDB_EARG;
        idb_buf_put_u8(b, TAG_VALUE);
        put_escaped(b, v->p, v->len);
        return 0;
    default:
        return IDB_EARG;
    }
}

int idb_key_encode(idb_buf *b, uint64_t id, const idb_val *vals, int n)
{
    size_t start = b->len;
    int rc;

    idb_key_put_id(b, id);
    for (int i = 0; i < n; i++) {
        rc = idb_key_put_val(b, &vals[i]);
        if (rc)
            return rc;
    }
    if (b->failed)
        return IDB_ENOMEM;
    if (b->len - start > IDB_KEY_MAX)
        return IDB_EARG;
    return 0;
}

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 0; i < 8; i++)
        v = (v << 8) | p[i];
    return v;
}

/* Length of an escaped string at p (up to and including its 0x00 0x00 end) and its unescaped
 * length. @return 0 if malformed */
static size_t scan_escaped(const uint8_t *p, size_t n, size_t *raw)
{
    size_t out = 0;

    for (size_t i = 0; i + 1 < n; i++) {
        if (p[i] != 0x00) {
            out++;
            continue;
        }
        if (p[i + 1] == 0x00) {
            *raw = out;
            return i + 2;
        }
        if (p[i + 1] != 0xFF)
            return 0;
        out++;
        i++;
    }
    return 0;
}

static void unescape(uint8_t *dst, const uint8_t *p, size_t enc_len)
{
    for (size_t i = 0; i + 2 < enc_len; i++) {
        *dst++ = p[i];
        if (p[i] == 0x00)
            i++; /* skip the 0xFF */
    }
}

/* Decode one non-NULL column of type type at p. *used = bytes consumed. Text/blob bytes are
 * measured (*raw) here and copied by the caller's second pass. */
static int decode_col(const uint8_t *p, size_t n, int type, idb_val *v, size_t *used,
                      size_t *raw)
{
    uint64_t u;

    switch (type) {
    case IDB_INT:
        if (n < 8)
            return IDB_ECORRUPT;
        v->i = (int64_t)(get_be64(p) ^ SIGN64);
        *used = 8;
        return 0;
    case IDB_REAL:
        if (n < 8)
            return IDB_ECORRUPT;
        u = get_be64(p);
        u = (u & SIGN64) ? u ^ SIGN64 : ~u;
        memcpy(&v->r, &u, sizeof v->r);
        if (isnan(v->r))
            return IDB_ECORRUPT;
        *used = 8;
        return 0;
    case IDB_TEXT:
    case IDB_BLOB:
        *used = scan_escaped(p, n, raw);
        return *used ? 0 : IDB_ECORRUPT;
    default:
        return IDB_ECORRUPT;
    }
}

int idb_key_decode(const uint8_t *k, size_t n, uint64_t *id, const int *types, idb_val *vals,
                   int nvals, idb_arena *scratch)
{
    size_t pos = idb_key_get_id(k, n, id), raw_total = 0;
    size_t start[IDB_KEY_MAXCOLS];
    uint8_t *dst;
    int rc = 0;

    if (pos == 0)
        return IDB_ECORRUPT;
    if (nvals > IDB_KEY_MAXCOLS)
        return IDB_EARG;
    /* pass 1: parse, measure the text/blob bytes */
    for (int i = 0; i < nvals; i++) {
        size_t used = 0, raw = 0;

        memset(&vals[i], 0, sizeof vals[i]);
        if (pos >= n)
            return IDB_ECORRUPT;
        if (k[pos] == TAG_NULL) {
            vals[i].type = IDB_NULL;
            pos++;
            continue;
        }
        if (k[pos] != TAG_VALUE)
            return IDB_ECORRUPT;
        pos++;
        vals[i].type = types[i];
        rc = decode_col(k + pos, n - pos, types[i], &vals[i], &used, &raw);
        if (rc)
            return rc;
        start[i] = pos;
        vals[i].len = raw;
        raw_total += raw;
        pos += used;
    }
    if (pos != n)
        return IDB_ECORRUPT;
    /* pass 2: unescape text/blob into the arena */
    dst = raw_total ? idb_arena_alloc(scratch, raw_total) : NULL;
    if (raw_total && !dst)
        return IDB_ENOMEM;
    for (int i = 0; i < nvals; i++) {
        size_t enc_len, raw = 0;

        if (vals[i].type != IDB_TEXT && vals[i].type != IDB_BLOB)
            continue;
        enc_len = scan_escaped(k + start[i], n - start[i], &raw);
        if (!raw) {
            vals[i].p = "";
            continue;
        }
        unescape(dst, k + start[i], enc_len);
        vals[i].p = dst;
        dst += raw;
    }
    return 0;
}
