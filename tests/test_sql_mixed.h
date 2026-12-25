/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_mixed.h
 * @brief Random mixed-class SQL values for the key-encoding tests (test_sql_keyenc and the
 *        oracle check): ints near 2^53 and the i64 ends, reals with and without integral
 *        values, ±Inf, -0.0, NaN, short text and blobs with NULs and shared prefixes.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * Draws from the file-scope generator R (seed it with R.s = seed).
 */
#ifndef IDB_TEST_SQL_MIXED_H
#define IDB_TEST_SQL_MIXED_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "ingotdb.h"
#include "test_rng.h"

static test_rng R;

typedef struct {
    idb_val v;
    uint8_t bytes[12];
} mixed;

static int64_t gen_int(void)
{
    static const int64_t base[] = {0, 1, -1, 9007199254740992LL, -9007199254740992LL,
                                   INT64_MAX, INT64_MIN, 4611686018427387904LL, 1000};

    switch (rng_below(&R, 5)) {
    case 0:
        return (int64_t)rng_below(&R, 21) - 10;
    case 1:
    { /* near a base value, wrapping past the i64 ends (unsigned: no overflow) */
        uint64_t at = (uint64_t)base[rng_below(&R, sizeof base / sizeof base[0])];
        int64_t off = ((int64_t)rng_below(&R, 4097) - 2048) / (rng_below(&R, 2) ? 1 : 512);

        return (int64_t)(at + (uint64_t)off);
    }
    case 2:
        return (int64_t)rng_next(&R);
    default:
        return (int64_t)(rng_next(&R) >> rng_below(&R, 63));
    }
}

static double gen_real(void)
{
    uint64_t u;
    double d;

    switch (rng_below(&R, 7)) {
    case 0:
        return (double)gen_int(); /* often equal to an int */
    case 1:
        return (double)gen_int() + (rng_below(&R, 2) ? 0.5 : -0.25);
    case 2:
        return rng_below(&R, 2) ? INFINITY : -INFINITY;
    case 3:
        return rng_below(&R, 3) == 0 ? NAN : rng_below(&R, 2) ? -0.0 : 0.0;
    case 4:
        u = rng_next(&R);
        memcpy(&d, &u, sizeof d);
        return d;
    default:
        return ((double)rng_below(&R, 2001) - 1000.0) / 7.0;
    }
}

static void gen(mixed *m)
{
    m->v = (idb_val){.type = IDB_NULL};
    switch (rng_below(&R, 9)) {
    case 0:
        break;
    case 1:
    case 2:
        m->v.type = IDB_INT;
        m->v.i = gen_int();
        break;
    case 3:
    case 4:
        m->v.type = IDB_REAL;
        m->v.r = gen_real();
        break;
    default: { /* text or blob, short, from a tiny alphabet so prefixes are shared */
        static const uint8_t alpha[] = {0x00, 0x01, 'a', 'b', 0xFE, 0xFF};
        size_t n = rng_below(&R, sizeof m->bytes + 1);

        for (size_t i = 0; i < n; i++)
            m->bytes[i] = alpha[rng_below(&R, sizeof alpha)];
        m->v.type = rng_below(&R, 2) ? IDB_TEXT : IDB_BLOB;
        m->v.p = m->bytes;
        m->v.len = n;
        break;
    }
    }
}

#endif /* IDB_TEST_SQL_MIXED_H */
