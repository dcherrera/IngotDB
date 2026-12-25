/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_mem.c
 * @brief Tests the memtable skiplist against a sorted array: random (key, seq) versions with
 *        replacements, full-order walk, and seek to (key, seq) for present and absent keys.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>
#include <stdlib.h>

#include "idb_key.h"
#include "idb_mem.h"
#include "test_rng.h"

#define N 20000

typedef struct {
    uint8_t key[6];
    size_t klen;
    uint64_t seq;
    int kind;
    uint8_t val;
} ref_rec;

static int ref_cmp(const void *pa, const void *pb)
{
    const ref_rec *a = pa, *b = pb;
    int c = idb_key_cmp(a->key, a->klen, b->key, b->klen);

    if (c)
        return c;
    return a->seq > b->seq ? -1 : a->seq < b->seq;
}

static void gen_key(test_rng *r, ref_rec *x)
{
    x->klen = 1 + rng_below(r, 5);
    for (size_t i = 0; i < x->klen; i++)
        x->key[i] = (uint8_t)("\x00\x01\x7f\xff"[rng_below(r, 4)]);
}

IDB_TEST_MAIN("test_idb_mem")
{
    test_rng r = {11};
    idb_mem *m = idb_mem_new();
    ref_rec *ref = calloc(N, sizeof(*ref));
    size_t n = 0;
    int wrong = 0;
    idb_mem_it it;
    const idb_mem_rec *rec;

    CHECK(m && ref);
    for (int i = 0; i < N; i++) {
        ref_rec x = {0};
        size_t j;

        gen_key(&r, &x);
        x.seq = 1 + rng_below(&r, 8);
        x.kind = IDB_VK_PUT + (int)rng_below(&r, 3);
        x.val = (uint8_t)rng_next(&r);
        CHECK_EQ_INT(idb_mem_add(m, x.key, x.klen, x.seq, x.kind, &x.val,
                                 x.kind == IDB_VK_TOMB ? 0 : 1), 0);
        for (j = 0; j < n && ref_cmp(&ref[j], &x) != 0; j++)
            ;
        if (j == n)
            n++;
        ref[j] = x; /* the same (key, seq) replaces */
    }
    qsort(ref, n, sizeof(*ref), ref_cmp);
    CHECK_EQ_INT(idb_mem_count(m), (long long)n);
    idb_mem_seek(m, &it, NULL, 0, 0);
    for (size_t j = 0; j < n; j++, idb_mem_next(&it)) {
        rec = idb_mem_rec_at(&it);
        if (!rec || idb_key_cmp(rec->key, rec->klen, ref[j].key, ref[j].klen) != 0 ||
            rec->seq != ref[j].seq || rec->kind != ref[j].kind ||
            rec->vlen != (ref[j].kind == IDB_VK_TOMB ? 0u : 1u) ||
            (rec->vlen && rec->val[0] != ref[j].val))
            wrong++;
    }
    CHECK(idb_mem_rec_at(&it) == NULL);
    /* seek: the first record >= (key, seq) */
    for (int i = 0; i < 5000; i++) {
        ref_rec q = {0};
        size_t j = 0;

        gen_key(&r, &q);
        q.seq = rng_below(&r, 10);
        while (j < n && ref_cmp(&ref[j], &q) < 0)
            j++;
        idb_mem_seek(m, &it, q.key, q.klen, q.seq);
        rec = idb_mem_rec_at(&it);
        if (j == n ? rec != NULL
                   : !rec || rec->seq != ref[j].seq ||
                         idb_key_cmp(rec->key, rec->klen, ref[j].key, ref[j].klen) != 0)
            wrong++;
    }
    CHECK_EQ_INT(wrong, 0);
    CHECK(idb_mem_bytes(m) > 0);
    idb_mem_free(m);
    free(ref);
    return 0;
}
