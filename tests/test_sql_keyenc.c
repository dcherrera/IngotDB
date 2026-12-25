/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_keyenc.c
 * @brief The mixed-type key encoding (spec v2 §23.5) against SQLite's value order as Phase 12a
 *        built it (idb_sql_value_compare, itself checked against the oracle): 10^6 random pairs
 *        of mixed values (ints near 2^53 and the i64 ends, reals with and without integral
 *        values, ±Inf, -0.0, NaN, text and blobs with NULs and shared prefixes), a sorted run,
 *        and fixed edge cases. make difftest checks the same order against SQLite itself.
 *
 * @status Active. test_sql_keyenc --seed S --n N replays or widens the run.
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "sql/compare.h"
#include "sql/keyenc.h"
#include "test_rng.h"

typedef struct {
    idb_val v;
    uint8_t bytes[12];
} mixed;

static test_rng R;

static int64_t gen_int(void)
{
    static const int64_t base[] = {0, 1, -1, 9007199254740992LL, -9007199254740992LL,
                                   INT64_MAX, INT64_MIN, 4611686018427387904LL, 1000};

    switch (rng_below(&R, 5)) {
    case 0:
        return (int64_t)rng_below(&R, 21) - 10;
    case 1:
        return base[rng_below(&R, sizeof base / sizeof base[0])] +
               ((int64_t)rng_below(&R, 4097) - 2048) / (rng_below(&R, 2) ? 1 : 512);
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

/* The value as Phase 12a's comparator sees it (TEXT/BLOB need a NUL after the bytes). */
static void to_sql(const idb_val *v, idb_sql_value *out, char *z)
{
    idb_sql_value_init(out);
    switch (v->type) {
    case IDB_INT:
        idb_sql_value_set_int(out, v->i);
        break;
    case IDB_REAL:
        idb_sql_value_set_real(out, v->r); /* NaN: NULL */
        break;
    case IDB_TEXT:
    case IDB_BLOB:
        memcpy(z, v->len ? v->p : "", v->len);
        z[v->len] = '\0';
        idb_sql_value_set_static(out, v->type == IDB_TEXT ? IDB_SQL_TEXT : IDB_SQL_BLOB, z,
                                 (int)v->len);
        break;
    default:
        break;
    }
}

static int sign(int x)
{
    return (x > 0) - (x < 0);
}

static int sql_cmp(const idb_val *a, const idb_val *b)
{
    idb_sql_value x, y;
    char za[16], zb[16];

    to_sql(a, &x, za);
    to_sql(b, &y, zb);
    return sign(idb_sql_value_compare(&x, &y, NULL));
}

static int enc_cmp(const idb_val *a, const idb_val *b, idb_buf *ea, idb_buf *eb)
{
    ea->len = eb->len = 0;
    if (idb_sql_key_put(ea, a) || idb_sql_key_put(eb, b))
        return 99;
    return sign(idb_key_cmp(ea->p, ea->len, eb->p, eb->len));
}

static void report(const char *what, const idb_val *a, const idb_val *b, int want, int got)
{
    fprintf(stderr, "%s: types %d/%d i %lld/%lld r %.17g/%.17g len %zu/%zu: sqlite %d, keys %d\n",
            what, a->type, b->type, (long long)a->i, (long long)b->i, a->r, b->r, a->len, b->len,
            want, got);
}

static void edges(idb_buf *ea, idb_buf *eb)
{
    const idb_val v[] = {
        {.type = IDB_NULL},
        {.type = IDB_REAL, .r = NAN},
        {.type = IDB_REAL, .r = -INFINITY},
        {.type = IDB_INT, .i = INT64_MIN},
        {.type = IDB_REAL, .r = -9223372036854775808.0},
        {.type = IDB_INT, .i = -9007199254740993LL},
        {.type = IDB_REAL, .r = -9007199254740992.0},
        {.type = IDB_INT, .i = -1},
        {.type = IDB_REAL, .r = -0.0},
        {.type = IDB_INT, .i = 0},
        {.type = IDB_REAL, .r = 0.5},
        {.type = IDB_INT, .i = 1},
        {.type = IDB_REAL, .r = 1.0},
        {.type = IDB_INT, .i = 9007199254740992LL},
        {.type = IDB_INT, .i = 9007199254740993LL},
        {.type = IDB_REAL, .r = 9007199254740994.0},
        {.type = IDB_INT, .i = INT64_MAX - 1},
        {.type = IDB_INT, .i = INT64_MAX},
        {.type = IDB_REAL, .r = 9223372036854775808.0},
        {.type = IDB_REAL, .r = INFINITY},
        {.type = IDB_TEXT, .p = "", .len = 0},
        {.type = IDB_TEXT, .p = "\0", .len = 1},
        {.type = IDB_TEXT, .p = "\0\0", .len = 2},
        {.type = IDB_TEXT, .p = "\x01", .len = 1},
        {.type = IDB_TEXT, .p = "a", .len = 1},
        {.type = IDB_TEXT, .p = "a\0", .len = 2},
        {.type = IDB_TEXT, .p = "ab", .len = 2},
        {.type = IDB_TEXT, .p = "\xff", .len = 1},
        {.type = IDB_BLOB, .p = "", .len = 0},
        {.type = IDB_BLOB, .p = "\0", .len = 1},
        {.type = IDB_BLOB, .p = "a", .len = 1},
    };
    int n = (int)(sizeof v / sizeof v[0]), bad = 0;

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            int want = sql_cmp(&v[i], &v[j]), got = enc_cmp(&v[i], &v[j], ea, eb);

            if (want != got && bad++ < 5)
                report("edge", &v[i], &v[j], want, got);
        }
    }
    CHECK_EQ_INT(bad, 0);
    /* the order written above is SQLite's, with these ties */
    CHECK_EQ_INT(enc_cmp(&v[0], &v[1], ea, eb), 0);   /* NaN is NULL */
    CHECK_EQ_INT(enc_cmp(&v[3], &v[4], ea, eb), 0);   /* INT64_MIN == -2^63 */
    CHECK_EQ_INT(enc_cmp(&v[8], &v[9], ea, eb), 0);   /* -0.0 == 0 */
    CHECK_EQ_INT(enc_cmp(&v[11], &v[12], ea, eb), 0); /* 1 == 1.0 */
    CHECK_EQ_INT(enc_cmp(&v[16], &v[17], ea, eb), -1); /* exact above 2^53 */
    CHECK_EQ_INT(idb_sql_key_put(ea, &(idb_val){.type = 9}), IDB_EARG);
}

#define SORTED 100000
static idb_buf *SK; /* the sorted run's keys, by value index */

static int by_key(const void *a, const void *b)
{
    const idb_buf *x = &SK[*(const int *)a], *y = &SK[*(const int *)b];

    return idb_key_cmp(x->p, x->len, y->p, y->len);
}

IDB_TEST_MAIN("test_sql_keyenc")
{
    uint64_t seed = idb_test_arg_u64("--seed", 20261225);
    long n = (long)idb_test_arg_u64("--n", 1000000), bad = 0, ties = 0;
    idb_buf ea = {0}, eb = {0};
    mixed a, b;

    R.s = seed;
    edges(&ea, &eb);
    for (long i = 0; i < n; i++) {
        int want, got;

        gen(&a);
        gen(&b);
        if (rng_below(&R, 8) == 0)
            b = a, b.v.p = b.v.p ? b.bytes : NULL; /* equal values, often across INT/REAL */
        if (rng_below(&R, 8) == 0 && a.v.type == IDB_INT)
            b.v = (idb_val){.type = IDB_REAL, .r = (double)a.v.i};
        want = sql_cmp(&a.v, &b.v);
        got = enc_cmp(&a.v, &b.v, &ea, &eb);
        ties += want == 0;
        if (want != got && bad++ < 5)
            report("pair", &a.v, &b.v, want, got);
    }
    CHECK_EQ_INT(bad, 0);
    CHECK(ties > n / 20);
    { /* a sorted run of 100,000: neighbours in key order are in SQLite order */
        mixed *m = calloc(SORTED, sizeof(*m));
        int *ord = calloc(SORTED, sizeof(*ord));
        long sbad = 0;

        SK = calloc(SORTED, sizeof(*SK));
        CHECK(m && ord && SK);
        for (int i = 0; m && ord && SK && i < SORTED; i++) {
            gen(&m[i]);
            if (m[i].v.p)
                m[i].v.p = m[i].bytes;
            idb_sql_key_put(&SK[i], &m[i].v);
            ord[i] = i;
        }
        if (m && ord && SK) {
            qsort(ord, SORTED, sizeof(*ord), by_key);
            for (int i = 1; i < SORTED; i++) {
                if (sql_cmp(&m[ord[i - 1]].v, &m[ord[i]].v) > 0 && sbad++ < 5)
                    report("sorted", &m[ord[i - 1]].v, &m[ord[i]].v, 1, -1);
            }
        }
        CHECK_EQ_INT(sbad, 0);
        for (int i = 0; SK && i < SORTED; i++)
            idb_buf_free(&SK[i]);
        free(SK);
        free(ord);
        free(m);
    }
    printf("keyenc: seed %llu, %ld pairs (%ld ties), %ld mismatches\n", (unsigned long long)seed,
           n, ties, bad);
    idb_buf_free(&ea);
    idb_buf_free(&eb);
    return 0;
}
