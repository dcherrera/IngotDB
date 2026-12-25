/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_key.c
 * @brief Property test of the key encoding: for 1,000,000 random tuple pairs (1-4 typed columns,
 *        NULLs, edge values, embedded 0x00/0xFF bytes) memcmp of the encodings orders exactly as
 *        the typed tuple compare does, and every encoding decodes back to its tuple. Also the
 *        ordered id varint (order, prefix-free, canonical) and the decoder's refusals.
 *
 * @status Active. Replay a failure with: test_idb_key --seed <printed seed>
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <float.h>
#include <math.h>
#include <stdint.h>

#include "idb_key.h"
#include "test_rng.h"

#define PAIRS 1000000
#define MAXC 4

typedef struct {
    int n;
    int types[MAXC];
    idb_val v[MAXC];
    uint8_t bytes[MAXC][48];
} tuple;

static const uint8_t ALPHA[] = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff, 'a', 'b'};

static int64_t gen_int(test_rng *r)
{
    static const int64_t edge[] = {INT64_MIN, INT64_MIN + 1, -1, 0, 1, INT64_MAX - 1, INT64_MAX};

    switch (rng_below(r, 3)) {
    case 0:
        return (int64_t)rng_below(r, 7) - 3;
    case 1:
        return edge[rng_below(r, sizeof edge / sizeof edge[0])];
    default:
        return (int64_t)rng_next(r);
    }
}

static double gen_real(test_rng *r)
{
    static const double edge[] = {-0.0, 0.0, 1.0, -1.0, DBL_MIN, -DBL_MIN, 5e-324, -5e-324,
                                  DBL_MAX, -DBL_MAX, 0.5, -0.5};
    uint64_t u;
    double d;

    switch (rng_below(r, 4)) {
    case 0:
        return (double)((int)rng_below(r, 7) - 3);
    case 1:
        return edge[rng_below(r, sizeof edge / sizeof edge[0])];
    case 2:
        return rng_below(r, 2) ? INFINITY : -INFINITY;
    default:
        do {
            u = rng_next(r);
            memcpy(&d, &u, sizeof d);
        } while (isnan(d));
        return d;
    }
}

static void gen_bytes(test_rng *r, uint8_t *out, size_t *len)
{
    size_t n = rng_below(r, 4) ? rng_below(r, 6) : rng_below(r, 40);

    for (size_t i = 0; i < n; i++)
        out[i] = rng_below(r, 4) ? ALPHA[rng_below(r, sizeof ALPHA)] : (uint8_t)rng_next(r);
    *len = n;
}

static void gen_col(test_rng *r, tuple *t, int c)
{
    idb_val *v = &t->v[c];

    memset(v, 0, sizeof(*v));
    if (rng_below(r, 8) == 0) {
        v->type = IDB_NULL;
        return;
    }
    v->type = t->types[c];
    if (v->type == IDB_INT)
        v->i = gen_int(r);
    else if (v->type == IDB_REAL)
        v->r = gen_real(r);
    else {
        gen_bytes(r, t->bytes[c], &v->len);
        v->p = t->bytes[c];
    }
}

/* b shares a's types; often a's leading columns too, so ties and prefixes are common. */
static void gen_pair(test_rng *r, tuple *a, tuple *b)
{
    a->n = 1 + (int)rng_below(r, MAXC);
    for (int c = 0; c < a->n; c++)
        a->types[c] = IDB_INT + (int)rng_below(r, 4);
    *b = *a;
    for (int c = 0; c < a->n; c++)
        gen_col(r, a, c);
    for (int c = 0; c < a->n; c++) {
        if (rng_below(r, 2)) {
            b->v[c] = a->v[c];
            if (a->v[c].p) {
                memcpy(b->bytes[c], a->bytes[c], a->v[c].len);
                b->v[c].p = b->bytes[c];
            }
            /* a text that is a's plus one more byte, or one byte shorter */
            if (a->v[c].p && rng_below(r, 4) == 0) {
                if (b->v[c].len < 47 && rng_below(r, 2))
                    b->bytes[c][b->v[c].len++] = ALPHA[rng_below(r, sizeof ALPHA)];
                else if (b->v[c].len)
                    b->v[c].len--;
            }
        } else {
            gen_col(r, b, c);
        }
    }
}

static int tuple_cmp(const tuple *a, const tuple *b)
{
    for (int c = 0; c < a->n; c++) {
        int k = idb_val_cmp(&a->v[c], &b->v[c]);

        if (k)
            return k;
    }
    return 0;
}

static int sign(int x)
{
    return (x > 0) - (x < 0);
}

static int same_val(const idb_val *x, const idb_val *y)
{
    if (x->type != y->type)
        return 0;
    if (x->type == IDB_REAL)
        return x->r == y->r && !(y->r == 0.0 && signbit(y->r)); /* -0.0 comes back +0.0 */
    return idb_val_cmp(x, y) == 0;
}

static int check_roundtrip(const tuple *t, const uint8_t *k, size_t n, idb_arena *a)
{
    idb_val out[MAXC];
    uint64_t id = 0;

    if (idb_key_decode(k, n, &id, t->types, out, t->n, a) != 0 || id != 7)
        return 0;
    for (int c = 0; c < t->n; c++) {
        if (!same_val(&t->v[c], &out[c]))
            return 0;
    }
    return 1;
}

static void property(uint64_t seed)
{
    test_rng r = {seed};
    idb_buf ka = {0}, kb = {0};
    idb_arena arena = {0};
    long bad_order = 0, bad_trip = 0, ties = 0;
    tuple a, b;

    for (long i = 0; i < PAIRS; i++) {
        int typed, coded;

        gen_pair(&r, &a, &b);
        ka.len = kb.len = 0;
        if (idb_key_encode(&ka, 7, a.v, a.n) != 0 || idb_key_encode(&kb, 7, b.v, b.n) != 0) {
            bad_order++;
            continue;
        }
        typed = sign(tuple_cmp(&a, &b));
        coded = sign(idb_key_cmp(ka.p, ka.len, kb.p, kb.len));
        ties += typed == 0;
        if (typed != coded && bad_order++ < 5)
            fprintf(stderr, "order mismatch at pair %ld (seed %llu): typed %d coded %d\n", i,
                    (unsigned long long)seed, typed, coded);
        if (!check_roundtrip(&a, ka.p, ka.len, &arena) && bad_trip++ < 5)
            fprintf(stderr, "round trip failed at pair %ld (seed %llu)\n", i,
                    (unsigned long long)seed);
        if ((i & 1023) == 0)
            idb_arena_reset(&arena);
    }
    printf("key property: %d pairs, %ld ties, seed %llu\n", PAIRS, ties, (unsigned long long)seed);
    CHECK_EQ_INT(bad_order, 0);
    CHECK_EQ_INT(bad_trip, 0);
    CHECK(ties > 1000); /* the generator really makes equal tuples */
    idb_buf_free(&ka);
    idb_buf_free(&kb);
    idb_arena_free(&arena);
}

static void ids(void)
{
    static const uint64_t edge[] = {0, 1, 0xF6, 0xF7, 0xF8, 0xF9, 0xFF, 0x100, 0xFFFF, 0x10000,
                                    UINT32_MAX, (uint64_t)UINT32_MAX + 1, UINT64_MAX - 1,
                                    UINT64_MAX};
    test_rng r = {99};
    idb_buf x = {0}, y = {0};
    size_t ne = sizeof edge / sizeof edge[0];

    for (int i = 0; i < 200000; i++) {
        size_t ui = (size_t)i;
        uint64_t a = ui < ne * ne ? edge[ui % ne] : rng_next(&r) >> rng_below(&r, 64);
        uint64_t b = ui < ne * ne ? edge[ui / ne] : rng_next(&r) >> rng_below(&r, 64);
        uint64_t da = 0;
        size_t used;
        int c;

        x.len = y.len = 0;
        idb_key_put_id(&x, a);
        idb_key_put_id(&y, b);
        c = sign(idb_key_cmp(x.p, x.len, y.p, y.len));
        CHECK(c == (a < b ? -1 : a > b));
        used = idb_key_get_id(x.p, x.len, &da);
        CHECK(used == x.len && da == a);
        /* prefix-free: one encoding never starts another */
        if (a != b && x.len < y.len)
            CHECK(memcmp(x.p, y.p, x.len) != 0);
        if (ui < ne * ne && ui % ne == 0 && x.len > 1) {
            CHECK(idb_key_get_id(x.p, x.len - 1, &da) == 0); /* truncated */
        }
    }
    /* non-canonical forms are refused: 5 written long, 0x100 with a leading zero byte */
    {
        static const uint8_t long5[] = {0xF8, 0x05};
        static const uint8_t lead0[] = {0xFA, 0x00, 0x01, 0x00};
        uint64_t v;

        CHECK(idb_key_get_id(long5, sizeof long5, &v) == 0);
        CHECK(idb_key_get_id(lead0, sizeof lead0, &v) == 0);
    }
    idb_buf_free(&x);
    idb_buf_free(&y);
}

static void refusals(void)
{
    idb_buf b = {0};
    idb_arena a = {0};
    idb_val v = {.type = IDB_REAL, .r = NAN}, out[2];
    int types[2] = {IDB_TEXT, IDB_INT};
    uint64_t id;
    static const uint8_t bad_tag[] = {0x07, 0x02};
    static const uint8_t no_end[] = {0x07, 0x01, 'a', 0x00};
    static const uint8_t bad_esc[] = {0x07, 0x01, 'a', 0x00, 0x01, 0x00, 0x00};
    static const uint8_t extra[] = {0x07, 0x01, 'a', 0x00, 0x00, 0x00, 0x01};

    CHECK_EQ_INT(idb_key_encode(&b, 7, &v, 1), IDB_EARG);
    CHECK_EQ_INT(idb_key_decode(bad_tag, sizeof bad_tag, &id, types, out, 1, &a), IDB_ECORRUPT);
    CHECK_EQ_INT(idb_key_decode(no_end, sizeof no_end, &id, types, out, 1, &a), IDB_ECORRUPT);
    CHECK_EQ_INT(idb_key_decode(bad_esc, sizeof bad_esc, &id, types, out, 1, &a), IDB_ECORRUPT);
    CHECK_EQ_INT(idb_key_decode(extra, sizeof extra, &id, types, out, 1, &a), IDB_ECORRUPT);
    CHECK_EQ_INT(idb_key_decode(extra, sizeof extra, &id, types, out, 2, &a), IDB_ECORRUPT);
    CHECK_EQ_INT(idb_key_decode(extra, 6, &id, types, out, 2, &a), 0); /* "a", NULL */
    CHECK(out[0].len == 1 && out[1].type == IDB_NULL);
    /* the documented bytes: int 1 in table 7 */
    v.type = IDB_INT;
    v.i = 1;
    b.len = 0;
    CHECK_EQ_INT(idb_key_encode(&b, 7, &v, 1), 0);
    CHECK(b.len == 10 && b.p[0] == 7 && b.p[1] == 1 && b.p[2] == 0x80 && b.p[9] == 0x01);
    /* an over-long key is refused */
    {
        static uint8_t big[IDB_KEY_MAX];
        idb_val t = {.type = IDB_BLOB, .p = big, .len = sizeof big};

        b.len = 0;
        CHECK_EQ_INT(idb_key_encode(&b, 7, &t, 1), IDB_EARG);
    }
    idb_buf_free(&b);
    idb_arena_free(&a);
}

IDB_TEST_MAIN("test_idb_key")
{
    property(idb_test_arg_u64("--seed", 20261225));
    ids();
    refusals();
    return 0;
}
