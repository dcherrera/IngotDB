/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_buf.c
 * @brief Tests the byte helpers (varints, fixed-width, bounded reader), XXH64 (published vectors
 *        and IngotTS's copy) and the arena (alignment, stable pointers, reset).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "idb_hash.h"
#include "test_rng.h"

/* IngotTS's XXH64 (an internal symbol of libingotts.a), as a second opinion. */
uint64_t its_xxh64(const void *buf, size_t len, uint64_t seed);

static void test_varints(void)
{
    static const uint64_t vals[] = {0, 1, 127, 128, 300, 16383, 16384, UINT32_MAX,
                                    (uint64_t)1 << 56, UINT64_MAX};
    idb_buf b = {0};

    for (size_t i = 0; i < sizeof vals / sizeof vals[0]; i++) {
        idb_rd r;

        b.len = 0;
        idb_buf_put_uvarint(&b, vals[i]);
        r = idb_rd_init(b.p, b.len);
        CHECK(idb_rd_uvarint(&r) == vals[i]);
        CHECK(!r.bad && idb_rd_left(&r) == 0);
        /* every truncation is refused */
        for (size_t cut = 0; cut < b.len; cut++) {
            r = idb_rd_init(b.p, cut);
            idb_rd_uvarint(&r);
            CHECK(r.bad);
        }
    }
    /* overlong forms are refused: 0 as two bytes, and an 11-byte run */
    {
        static const uint8_t two_zero[] = {0x80, 0x00};
        static const uint8_t big10[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02};
        idb_rd r = idb_rd_init(two_zero, sizeof two_zero);

        idb_rd_uvarint(&r);
        CHECK(r.bad);
        r = idb_rd_init(big10, sizeof big10);
        idb_rd_uvarint(&r);
        CHECK(r.bad);
    }
    for (int64_t v = -300; v <= 300; v++)
        CHECK(idb_zigzag_dec(idb_zigzag_enc(v)) == v);
    CHECK(idb_zigzag_dec(idb_zigzag_enc(INT64_MIN)) == INT64_MIN);
    CHECK(idb_zigzag_dec(idb_zigzag_enc(INT64_MAX)) == INT64_MAX);
    b.len = 0;
    idb_buf_put_u64le(&b, 0x0102030405060708ULL);
    CHECK(b.len == 8 && b.p[0] == 0x08 && b.p[7] == 0x01);
    CHECK(idb_load_u64le(b.p) == 0x0102030405060708ULL);
    idb_buf_free(&b);
}

static void test_xxh64(void)
{
    uint8_t buf[300];
    test_rng rng = {42};

    /* published vectors (seed 0) */
    CHECK(idb_xxh64("", 0, 0) == 0xEF46DB3751D8E999ULL);
    CHECK(idb_xxh64("a", 1, 0) == 0xD24EC4F1A98C6E5BULL);
    CHECK(idb_xxh64("abc", 3, 0) == 0x44BC2CF5AD770999ULL);
    for (size_t i = 0; i < sizeof buf; i++)
        buf[i] = (uint8_t)rng_next(&rng);
    for (size_t len = 0; len <= sizeof buf; len++)
        CHECK(idb_xxh64(buf, len, 0) == its_xxh64(buf, len, 0));
    CHECK(idb_xxh64(buf, 100, 7) == its_xxh64(buf, 100, 7));
}

static void test_arena(void)
{
    idb_arena a = {.chunk_size = 256};
    uint8_t *ptrs[200];

    for (int i = 0; i < 200; i++) {
        size_t n = (size_t)(i % 13) * 7 + (i == 50 ? 5000 : 0);

        ptrs[i] = idb_arena_alloc(&a, n);
        CHECK(ptrs[i] != NULL);
        CHECK(((uintptr_t)ptrs[i] & 7) == 0);
        memset(ptrs[i], i, n);
    }
    /* nothing moved: every block still holds its own byte */
    for (int i = 0; i < 200; i++) {
        size_t n = (size_t)(i % 13) * 7 + (i == 50 ? 5000 : 0);

        for (size_t j = 0; j < n; j++) {
            if (ptrs[i][j] != (uint8_t)i) {
                CHECK(ptrs[i][j] == (uint8_t)i);
                break;
            }
        }
    }
    CHECK(memcmp(idb_arena_dup(&a, "abc", 3), "abc", 3) == 0);
    idb_arena_reset(&a);
    CHECK(idb_arena_alloc(&a, 16) != NULL);
    idb_arena_free(&a);
    CHECK(a.head == NULL && a.bytes == 0);
}

IDB_TEST_MAIN("test_idb_buf")
{
    test_varints();
    test_xxh64();
    test_arena();
    return 0;
}
