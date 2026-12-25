/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_cache.c
 * @brief The decoded-block cache (spec D-M3): hits and misses, least-recently-used eviction
 *        under the byte cap, pinned entries never freed or evicted, drop by segment, a
 *        loader error, and 4 threads hammering one small cache (every block's bytes checked).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "idb_cache.h"
#include "ingotdb.h"
#include "test_rng.h"

static int LOADS;

/* Block (uid, blk) is 1000 bytes of (uid * 31 + blk) & 0xFF; blk 999 fails. */
typedef struct {
    uint64_t uid;
    uint32_t blk;
} key_t_;

static int load(void *arg, idb_its_dctx *d, uint8_t **data, size_t *len)
{
    key_t_ *k = arg;

    (void)d;
    __atomic_fetch_add(&LOADS, 1, __ATOMIC_RELAXED);
    if (k->blk == 999)
        return IDB_ECORRUPT;
    *data = malloc(1000);
    if (!*data)
        return IDB_ENOMEM;
    memset(*data, (int)((k->uid * 31 + k->blk) & 0xFF), 1000);
    *len = 1000;
    return 0;
}

static idb_cblock *get(idb_cache *c, uint64_t uid, uint32_t blk)
{
    key_t_ k = {uid, blk};
    idb_cblock *b = NULL;

    CHECK_EQ_INT(idb_cache_get(c, uid, blk, load, &k, &b), 0);
    return b;
}

static int bytes_ok(const idb_cblock *b)
{
    for (size_t i = 0; i < b->len; i++) {
        if (b->data[i] != (uint8_t)((b->uid * 31 + b->blk) & 0xFF))
            return 0;
    }
    return b->len == 1000;
}

static void lru(void)
{
    size_t one = 1000 + sizeof(idb_cblock);
    idb_cache *c = idb_cache_new(3 * one);
    idb_cache_stats st;
    idb_cblock *b;

    LOADS = 0;
    for (uint32_t i = 0; i < 3; i++)
        idb_cache_release(c, get(c, 1, i));
    CHECK_EQ_INT(LOADS, 3);
    idb_cache_release(c, get(c, 1, 0)); /* hit; 0 is now the newest */
    CHECK_EQ_INT(LOADS, 3);
    idb_cache_release(c, get(c, 1, 3)); /* evicts 1 (the least recent) */
    idb_cache_get_stats(c, &st);
    CHECK_EQ_INT(st.entries, 3);
    CHECK_EQ_INT(st.evictions, 1);
    CHECK(st.bytes <= 3 * one);
    idb_cache_release(c, get(c, 1, 0));
    CHECK_EQ_INT(LOADS, 4); /* 0 stayed */
    idb_cache_release(c, get(c, 1, 1));
    CHECK_EQ_INT(LOADS, 5); /* 1 had gone */

    /* pinned entries are never evicted or freed; the cap gives way until they are released */
    b = get(c, 2, 0);
    {
        idb_cblock *pins[4];

        for (uint32_t i = 0; i < 4; i++)
            pins[i] = get(c, 3, i);
        idb_cache_get_stats(c, &st);
        CHECK(st.entries >= 5 && st.bytes > 3 * one);
        CHECK(bytes_ok(b));
        for (int i = 0; i < 4; i++) {
            CHECK(bytes_ok(pins[i]));
            idb_cache_release(c, pins[i]);
        }
    }
    idb_cache_get_stats(c, &st);
    CHECK(st.bytes <= 3 * one + one); /* back under the cap, b still pinned */
    /* drop: b's segment goes; b stays readable until released */
    idb_cache_drop(c, 2);
    CHECK(bytes_ok(b));
    idb_cache_release(c, b);
    LOADS = 0;
    idb_cache_release(c, get(c, 2, 0));
    CHECK_EQ_INT(LOADS, 1);
    {
        key_t_ k = {5, 999};

        b = NULL;
        CHECK_EQ_INT(idb_cache_get(c, 5, 999, load, &k, &b), IDB_ECORRUPT);
        CHECK(b == NULL);
    }
    idb_cache_get_stats(c, &st);
    CHECK(st.hits >= 2 && st.misses >= 8);
    idb_cache_free(c);
    CHECK(idb_cache_new_uid() != idb_cache_new_uid());
}

typedef struct {
    idb_cache *c;
    uint64_t seed;
    int bad;
} worker;

static void *hammer(void *arg)
{
    worker *w = arg;
    test_rng r = {w->seed};

    for (int i = 0; i < 20000; i++) {
        uint64_t uid = 1 + rng_below(&r, 4);
        uint32_t blk = (uint32_t)rng_below(&r, 64);
        key_t_ k = {uid, blk};
        idb_cblock *b = NULL;

        if (idb_cache_get(w->c, uid, blk, load, &k, &b) != 0 || !b || b->uid != uid ||
            b->blk != blk || !bytes_ok(b))
            w->bad++;
        if (rng_below(&r, 500) == 0)
            idb_cache_drop(w->c, uid);
        idb_cache_release(w->c, b);
    }
    return NULL;
}

static void threads(void)
{
    idb_cache *c = idb_cache_new(16 * (1000 + sizeof(idb_cblock)));
    pthread_t th[4];
    worker w[4];
    idb_cache_stats st;

    for (int i = 0; i < 4; i++) {
        w[i] = (worker){c, 100 + (uint64_t)i, 0};
        CHECK_EQ_INT(pthread_create(&th[i], NULL, hammer, &w[i]), 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK_EQ_INT(w[i].bad, 0);
    }
    idb_cache_get_stats(c, &st);
    CHECK(st.bytes <= 16 * (1000 + sizeof(idb_cblock)));
    CHECK(st.hits > 0 && st.misses > 0 && st.evictions > 0);
    printf("cache: 4 threads x 20000 gets, %llu hits, %llu misses, %llu evictions\n",
           (unsigned long long)st.hits, (unsigned long long)st.misses,
           (unsigned long long)st.evictions);
    idb_cache_free(c);
}

IDB_TEST_MAIN("test_idb_cache")
{
    lru();
    threads();
    return 0;
}
