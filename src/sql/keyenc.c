/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file keyenc.c
 * @brief Implementation of the mixed-type key encoding (keyenc.h).
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "sql/keyenc.h"

#include <math.h>
#include <string.h>

/* The double's order-preserving 8 bytes. */
static void put_double(idb_buf *b, double d)
{
    uint64_t u;
    uint8_t o[8];

    if (d == 0.0)
        d = 0.0; /* -0.0 */
    memcpy(&u, &d, sizeof u);
    u = (u >> 63) ? ~u : u ^ (UINT64_C(1) << 63);
    for (int i = 0; i < 8; i++)
        o[i] = (uint8_t)(u >> (56 - 8 * i));
    idb_buf_put(b, o, sizeof o);
}

/* The largest double <= i, and i minus it. */
static void int_floor(int64_t i, double *d, uint16_t *tie)
{
    double x = (double)i; /* nearest; may be above i */

    if (x >= 9223372036854775808.0 || (int64_t)x > i)
        x = nextafter(x, -INFINITY);
    *d = x;
    *tie = (uint16_t)(i - (int64_t)x);
}

static void put_bytes(idb_buf *b, uint8_t tag, const uint8_t *p, size_t n)
{
    static const uint8_t esc[2] = {0x00, 0xFF}, end[2] = {0x00, 0x00};
    size_t run = 0;

    idb_buf_put_u8(b, tag);
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0)
            continue;
        idb_buf_put(b, p + run, i - run);
        idb_buf_put(b, esc, 2);
        run = i + 1;
    }
    if (n)
        idb_buf_put(b, p + run, n - run);
    idb_buf_put(b, end, 2);
}

int idb_sql_key_put(idb_buf *b, const idb_val *v)
{
    double d;
    uint16_t tie = 0;

    switch (v->type) {
    case IDB_NULL:
        idb_buf_put_u8(b, IDB_SQL_KEY_NULL);
        return 0;
    case IDB_INT:
        int_floor(v->i, &d, &tie);
        break;
    case IDB_REAL:
        if (isnan(v->r)) {
            idb_buf_put_u8(b, IDB_SQL_KEY_NULL);
            return 0;
        }
        d = v->r;
        break;
    case IDB_TEXT:
    case IDB_BLOB:
        if (v->len && !v->p)
            return IDB_EARG;
        put_bytes(b, v->type == IDB_TEXT ? IDB_SQL_KEY_TEXT : IDB_SQL_KEY_BLOB, v->p, v->len);
        return 0;
    default:
        return IDB_EARG;
    }
    idb_buf_put_u8(b, IDB_SQL_KEY_NUM);
    put_double(b, d);
    idb_buf_put_u8(b, (uint8_t)(tie >> 8));
    idb_buf_put_u8(b, (uint8_t)tie);
    return 0;
}
