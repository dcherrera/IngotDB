/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_value.c
 * @brief Property tests of the value layer (spec v2 §22), on IngotDB alone: every finite double
 *        renders to text that reads back to the same bits; value ordering is a total order
 *        (reflexive, antisymmetric, transitive) across the storage classes; INTEGER / REAL
 *        comparison is exact; applying an affinity twice equals applying it once; + and * are
 *        commutative over mixed operands; CAST to TEXT and back keeps INTEGERs.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * Seeded (--seed N); the seed is printed so a failure replays.
 */
#include <math.h>

#include "test_harness.h"

#include "sql/affinity.h"
#include "sql/compare.h"
#include "sql/fmt_real.h"
#include "sql/num.h"
#include "sql/value_ops.h"

static uint64_t rng_state;

static uint64_t next(void)
{
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15u);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}

static double random_double(void)
{
    uint64_t bits = next();
    double d;

    if (next() % 2) /* a short decimal: the cases where 15-16 digits suffice */
        return idb_sql_fp10_to_double(1 + next() % 100000, (int)(next() % 60) - 30);
    memcpy(&d, &bits, 8);
    return d;
}

static void random_value(idb_sql_value *v)
{
    static const char *const texts[] = {"", "a", "ab", "b", "1", "10", "9", "\xc3\x84", "a\0"};
    switch (next() % 6) {
    case 0: idb_sql_value_set_null(v); break;
    case 1: idb_sql_value_set_int(v, (int64_t)(next() >> (next() % 64)) * (next() % 2 ? 1 : -1)); break;
    case 2: idb_sql_value_set_real(v, random_double()); break;
    case 3: idb_sql_value_set_int(v, (int64_t)(next() % 7) - 3); break;
    case 4: {
        int k = (int)(next() % 9);
        idb_sql_value_set_text(v, texts[k], k == 8 ? 2 : (int64_t)strlen(texts[k]));
        break;
    }
    default: {
        char b[3] = {(char)next(), (char)next(), (char)next()};
        idb_sql_value_set_blob(v, b, (int64_t)(next() % 4));
        break;
    }
    }
}

static int sign(int c)
{
    return (c > 0) - (c < 0);
}

static void check_round_trip(long n)
{
    long bad = 0;

    for (long i = 0; i < n; i++) {
        double d = random_double(), back;
        char text[IDB_SQL_REAL_TEXT_MAX];
        if (!isfinite(d) || d == 0.0)
            continue;
        idb_sql_real_to_text(d, 17, text);
        idb_sql_atof(text, &back);
        if (memcmp(&d, &back, 8) != 0 && bad++ < 5)
            fprintf(stderr, "round trip: %a -> %s -> %a\n", d, text, back);
    }
    CHECK_EQ_INT(bad, 0);
}

static void check_order(long n)
{
    idb_sql_value a, b, c;
    long bad = 0;

    idb_sql_value_init(&a);
    idb_sql_value_init(&b);
    idb_sql_value_init(&c);
    for (long i = 0; i < n; i++) {
        random_value(&a);
        random_value(&b);
        random_value(&c);
        int ab = sign(idb_sql_value_compare(&a, &b, &idb_sql_coll_binary));
        int ba = sign(idb_sql_value_compare(&b, &a, &idb_sql_coll_binary));
        int bc = sign(idb_sql_value_compare(&b, &c, &idb_sql_coll_binary));
        int ac = sign(idb_sql_value_compare(&a, &c, &idb_sql_coll_binary));
        int aa = idb_sql_value_compare(&a, &a, &idb_sql_coll_binary);
        if (aa != 0 || ab != -ba || (ab <= 0 && bc <= 0 && ac > 0) || (ab >= 0 && bc >= 0 && ac < 0))
            bad++;
    }
    CHECK_EQ_INT(bad, 0);
    idb_sql_value_clear(&a);
    idb_sql_value_clear(&b);
    idb_sql_value_clear(&c);
}

/* INTEGER vs REAL ordering agrees with exact arithmetic on the double's integer and fraction. */
static void check_int_real(long n)
{
    long bad = 0;

    for (long i = 0; i < n; i++) {
        int64_t x = (int64_t)(next() >> (next() % 64)) * (next() % 2 ? 1 : -1);
        double r = next() % 2 ? (double)x + (double)((int)(next() % 5) - 2) : random_double();
        int got = sign(idb_sql_int_float_compare(x, r)), want;
        if (isnan(r))
            continue;
        if (r >= 9223372036854775808.0)
            want = -1;
        else if (r < -9223372036854775808.0)
            want = 1;
        else {
            double ip = trunc(r); /* exact; |ip| < 2^63 here */
            int64_t y = (int64_t)ip;
            want = x < y ? -1 : x > y ? 1 : r > ip ? -1 : r < ip ? 1 : 0;
        }
        bad += got != want;
    }
    CHECK_EQ_INT(bad, 0);
}

static int same(const idb_sql_value *a, const idb_sql_value *b)
{
    if (a->type != b->type)
        return 0;
    if (a->type == IDB_SQL_FLOAT)
        return memcmp(&a->r, &b->r, 8) == 0;
    if (a->type == IDB_SQL_INTEGER)
        return a->i == b->i;
    if (a->type == IDB_SQL_TEXT || a->type == IDB_SQL_BLOB)
        return a->n == b->n && (a->n == 0 || memcmp(a->z, b->z, (size_t)a->n) == 0);
    return 1;
}

static void check_affinity_idempotent(long n)
{
    static const int affs[] = {IDB_SQL_AFF_BLOB, IDB_SQL_AFF_TEXT, IDB_SQL_AFF_NUMERIC,
                               IDB_SQL_AFF_INTEGER, IDB_SQL_AFF_REAL};
    idb_sql_value v, w;
    long bad = 0;

    idb_sql_value_init(&v);
    idb_sql_value_init(&w);
    for (long i = 0; i < n; i++) {
        int aff = affs[next() % 5];
        random_value(&v);
        idb_sql_store_affinity(&v, aff);
        idb_sql_value_copy(&w, &v);
        idb_sql_store_affinity(&w, aff);
        bad += !same(&v, &w);
    }
    CHECK_EQ_INT(bad, 0);
    idb_sql_value_clear(&v);
    idb_sql_value_clear(&w);
}

static void check_commutative(long n)
{
    idb_sql_value a, b, x, y, t;
    long bad = 0;

    idb_sql_value_init(&a);
    idb_sql_value_init(&b);
    idb_sql_value_init(&x);
    idb_sql_value_init(&y);
    idb_sql_value_init(&t);
    for (long i = 0; i < n; i++) {
        random_value(&a);
        random_value(&b);
        int op = next() % 2 ? IDB_SQL_ARITH_ADD : IDB_SQL_ARITH_MUL;
        idb_sql_op_arith(op, &a, &b, &x);
        idb_sql_op_arith(op, &b, &a, &y);
        bad += !same(&x, &y);
        if (a.type == IDB_SQL_INTEGER) { /* CAST(CAST(i AS TEXT) AS INTEGER) == i */
            idb_sql_value_copy(&t, &a);
            idb_sql_cast(&t, IDB_SQL_AFF_TEXT);
            idb_sql_cast(&t, IDB_SQL_AFF_INTEGER);
            bad += !same(&t, &a);
        }
    }
    CHECK_EQ_INT(bad, 0);
    idb_sql_value_clear(&a);
    idb_sql_value_clear(&b);
    idb_sql_value_clear(&x);
    idb_sql_value_clear(&y);
    idb_sql_value_clear(&t);
}

IDB_TEST_MAIN("test_sql_value")
{
    unsigned long long seed = idb_test_arg_u64("--seed", 20261225);

    rng_state = seed;
    printf("value properties: seed %llu\n", seed);
    check_round_trip(300000);
    check_order(200000);
    check_int_real(200000);
    check_affinity_idempotent(200000);
    check_commutative(200000);
    return 0;
}
