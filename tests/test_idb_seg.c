/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_seg.c
 * @brief Segments (spec §7.5): writer + reader round trip (many versions per key, tombstones,
 *        records bigger than a block, keys spanning blocks), cursor walks both ways and
 *        seeks against a sorted array, the bloom filter (no false negatives, ~1% false
 *        positives), the writer's refusals, open against the manifest's size and xxh64, every
 *        bit flip of a small segment (rehashed, so the inner checks must catch it), and
 *        hand-built shards that break each directory and row-block rule.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "idb_hash.h"
#include "idb_ingotts.h"
#include "idb_key.h"
#include "idb_seg.h"
#include "test_rng.h"

static char DIR[600];
static const struct idb_io *IO;

typedef struct {
    uint8_t key[24];
    size_t klen;
    uint64_t seq;
    int kind;
    uint8_t *val;
    size_t vlen;
} rec_t;

static int rec_order(const void *a, const void *b)
{
    const rec_t *x = a, *y = b;
    int c = idb_key_cmp(x->key, x->klen, y->key, y->klen);

    return c ? c : x->seq > y->seq ? -1 : x->seq < y->seq;
}

static void seg_file(char *out, size_t cap, uint64_t number)
{
    CHECK_EQ_INT(idb_seg_path(out, cap, DIR, number), 0);
}

static idb_seg_expect expect_of(uint64_t number, const idb_seg_info *in)
{
    idb_seg_expect e = {.number = number, .seq_lo = in->seq_lo, .seq_hi = in->seq_hi,
                        .key_lo = in->key_lo, .key_hi = in->key_hi, .nkey_lo = in->nkey_lo,
                        .nkey_hi = in->nkey_hi, .bytes = in->bytes, .xxh64 = in->xxh64};
    return e;
}

/* Write recs[0..n) as segment number. */
static int write_seg(uint64_t number, const rec_t *recs, int n, idb_seg_info *info)
{
    char path[800];
    idb_seg_writer *w;
    int rc;

    seg_file(path, sizeof path, number);
    unlink(path);
    rc = idb_seg_writer_new(path, IDB_SEG_BLOCK_TARGET, &w);
    for (int i = 0; rc == 0 && i < n; i++)
        rc = idb_seg_writer_add(w, recs[i].key, recs[i].klen, recs[i].seq, recs[i].kind,
                                recs[i].val, recs[i].vlen);
    if (rc) {
        idb_seg_writer_abort(w, IO);
        return rc;
    }
    return idb_seg_writer_finish(w, IO, info);
}

static int same_rec(const idb_mem_rec *r, const rec_t *x)
{
    return r->klen == x->klen && memcmp(r->key, x->key, x->klen) == 0 && r->seq == x->seq &&
           r->kind == x->kind && r->vlen == x->vlen && (!x->vlen || memcmp(r->val, x->val, x->vlen) == 0);
}

/* ---- round trip ---- */

static void make_recs(rec_t *recs, int n, test_rng *r)
{
    for (int i = 0; i < n; i++) {
        rec_t *x = &recs[i];
        idb_buf b = {0};
        idb_val v = {.type = IDB_INT, .i = (int64_t)rng_below(r, (uint64_t)n / 3 + 1)};
        uint64_t big = rng_below(r, 40);

        idb_key_encode(&b, 1 + rng_below(r, 2), &v, 1);
        memcpy(x->key, b.p, b.len);
        x->klen = b.len;
        idb_buf_free(&b);
        x->seq = 1 + rng_below(r, 1000000);
        x->kind = rng_below(r, 6) == 0 ? IDB_VK_TOMB : IDB_VK_PUT;
        x->vlen = x->kind == IDB_VK_TOMB ? 0 : big == 0 ? 20000 + rng_below(r, 20000)
                                                         : 1 + rng_below(r, 300);
        if (i == n / 2 && x->kind == IDB_VK_PUT)
            x->vlen = 1u << 20; /* one record far over the block target */
        x->val = x->vlen ? malloc(x->vlen) : NULL;
        for (size_t j = 0; j < x->vlen; j++)
            x->val[j] = (uint8_t)rng_next(r);
    }
    qsort(recs, (size_t)n, sizeof(*recs), rec_order);
    for (int i = 1; i < n; i++) { /* (key, seq) pairs are unique */
        if (rec_order(&recs[i - 1], &recs[i]) == 0)
            recs[i].seq = recs[i - 1].seq - 1;
    }
    qsort(recs, (size_t)n, sizeof(*recs), rec_order);
}

static void round_trip(void)
{
    enum { N = 3000 };
    rec_t *recs = calloc(N, sizeof(*recs));
    test_rng r = {77};
    idb_seg_info info;
    idb_cache *cache = idb_cache_new(64 << 10);
    idb_seg *s = NULL;
    idb_seg_cur c = {0};
    idb_mem_rec m;
    int i, bad = 0, fp = 0;

    make_recs(recs, N, &r);
    CHECK_EQ_INT(write_seg(7, recs, N, &info), 0);
    CHECK_EQ_INT(info.nrec, N);
    CHECK(info.nblocks > 20);
    {
        idb_seg_expect e = expect_of(7, &info);

        CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), 0);
    }
    if (!s)
        return;
    CHECK_EQ_INT(s->nblocks, info.nblocks);
    /* forward and backward walks */
    CHECK_EQ_INT(idb_seg_cur_seek(&c, s, NULL, 0, 0), 0);
    for (i = 0; c.b; i++) {
        idb_seg_cur_rec(&c, &m);
        bad += i >= N || !same_rec(&m, &recs[i]);
        CHECK_EQ_INT(idb_seg_cur_next(&c), 0);
    }
    CHECK_EQ_INT(i, N);
    CHECK_EQ_INT(idb_seg_cur_last(&c, s), 0);
    for (i = N - 1; c.b; i--) {
        idb_seg_cur_rec(&c, &m);
        bad += i < 0 || !same_rec(&m, &recs[i]);
        CHECK_EQ_INT(idb_seg_cur_prev(&c), 0);
    }
    CHECK_EQ_INT(i, -1);
    /* seeks: the first record >= (key, seq), as a lower bound over the array says */
    for (int q = 0; q < 4000; q++) {
        rec_t probe = recs[rng_below(&r, N)];
        int lo = 0, hi = N;

        probe.seq = rng_below(&r, 3) ? probe.seq : rng_below(&r, 1000002);
        if (q % 7 == 0)
            probe.key[probe.klen - 1] ^= 1; /* often absent */
        while (lo < hi) {
            int mid = (lo + hi) / 2;

            if (rec_order(&recs[mid], &probe) < 0)
                lo = mid + 1;
            else
                hi = mid;
        }
        CHECK_EQ_INT(idb_seg_cur_seek(&c, s, probe.key, probe.klen, probe.seq), 0);
        if (lo == N)
            bad += c.b != NULL;
        else if (!c.b)
            bad++;
        else {
            idb_seg_cur_rec(&c, &m);
            bad += !same_rec(&m, &recs[lo]);
        }
    }
    idb_seg_cur_close(&c);
    /* bloom: every key present; few false positives */
    for (i = 0; i < N; i++)
        bad += !idb_seg_may_contain(s, recs[i].key, recs[i].klen);
    for (i = 0; i < 20000; i++) {
        idb_buf b = {0};
        idb_val v = {.type = IDB_INT, .i = 1000000 + i};

        idb_key_encode(&b, 1, &v, 1);
        fp += idb_seg_may_contain(s, b.p, b.len);
        idb_buf_free(&b);
    }
    CHECK_EQ_INT(bad, 0);
    CHECK(fp < 20000 * 3 / 100);
    printf("seg: %d records, %u blocks, %llu bytes, bloom %.2f%% false positives\n", N,
           info.nblocks, (unsigned long long)info.bytes, 100.0 * fp / 20000);
    idb_seg_unref(s);
    idb_cache_free(cache);
    idb_seg_info_clear(&info);
    for (i = 0; i < N; i++)
        free(recs[i].val);
    free(recs);
}

/* ---- refusals ---- */

static void refusals(void)
{
    char path[800];
    idb_seg_writer *w;
    uint8_t k1[] = {1, 1, 5}, k2[] = {1, 1, 6};
    idb_seg_info info;
    idb_cache *cache = idb_cache_new(0);
    idb_seg *s = NULL;
    rec_t one = {.key = {1, 1, 5}, .klen = 3, .seq = 9, .kind = IDB_VK_PUT,
                 .val = (uint8_t *)"v", .vlen = 1};
    idb_seg_expect e;

    seg_file(path, sizeof path, 8);
    unlink(path);
    CHECK_EQ_INT(idb_seg_writer_new(path, 0, &w), 0);
    CHECK_EQ_INT(idb_seg_writer_add(w, k2, 3, 5, IDB_VK_PUT, (const uint8_t *)"a", 1), 0);
    CHECK_EQ_INT(idb_seg_writer_add(w, k1, 3, 5, IDB_VK_PUT, (const uint8_t *)"a", 1), IDB_EARG);
    CHECK_EQ_INT(idb_seg_writer_add(w, k2, 3, 5, IDB_VK_PUT, (const uint8_t *)"a", 1), IDB_EARG);
    CHECK_EQ_INT(idb_seg_writer_add(w, k2, 3, 4, IDB_VK_APPEND, (const uint8_t *)"a", 1),
                 IDB_EARG);
    CHECK_EQ_INT(idb_seg_writer_add(w, k2, 3, 4, IDB_VK_TOMB, (const uint8_t *)"a", 1), IDB_EARG);
    CHECK_EQ_INT(idb_seg_writer_add(w, k2, 3, 4, IDB_VK_PUT, k1, IDB_SEG_REC_MAX), IDB_EARG);
    idb_seg_writer_abort(w, IO);
    CHECK(access(path, F_OK) != 0);
    CHECK_EQ_INT(idb_seg_writer_new(path, 0, &w), 0);
    CHECK_EQ_INT(idb_seg_writer_finish(w, IO, &info), IDB_EARG); /* empty */
    CHECK(access(path, F_OK) != 0);

    CHECK_EQ_INT(write_seg(8, &one, 1, &info), 0);
    e = expect_of(8, &info);
    CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), 0);
    idb_seg_unref(s);
    e.bytes++;
    CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), IDB_ECORRUPT);
    e = expect_of(8, &info);
    e.xxh64 ^= 1;
    CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), IDB_ECORRUPT);
    e = expect_of(8, &info);
    e.seq_hi++;
    CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), IDB_ECORRUPT);
    e = expect_of(8, &info);
    e.nkey_hi--;
    CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), IDB_ECORRUPT);
    e = expect_of(8, &info);
    e.number = 99;
    CHECK_EQ_INT(idb_seg_open(IO, DIR, &e, cache, &s), IDB_ECORRUPT); /* no such file */
    idb_seg_info_clear(&info);
    idb_cache_free(cache);
}

/* ---- every bit flip, rehashed: IngotTS's checks and the segment's own must catch it ---- */

static uint8_t *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *p = NULL;
    long len;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    p = malloc((size_t)len);
    if (p && fread(p, 1, (size_t)len, f) != (size_t)len) {
        free(p);
        p = NULL;
    }
    fclose(f);
    *n = (size_t)len;
    return p;
}

static void write_file(const char *path, const uint8_t *p, size_t n)
{
    FILE *f = fopen(path, "wb");

    if (f) {
        fwrite(p, 1, n, f);
        fclose(f);
    }
}

/* 1 = refused somewhere, 0 = read back exactly recs, -1 = wrong data. */
static int read_all(const idb_seg_expect *e, const rec_t *recs, int n, idb_cache *cache)
{
    idb_seg *s = NULL;
    idb_seg_cur c = {0};
    idb_mem_rec m;
    int i = 0, rc = idb_seg_open(IO, DIR, e, cache, &s);

    if (rc)
        return rc == IDB_ECORRUPT ? 1 : -1;
    rc = idb_seg_cur_seek(&c, s, NULL, 0, 0);
    while (rc == 0 && c.b) {
        idb_seg_cur_rec(&c, &m);
        if (i >= n || !same_rec(&m, &recs[i])) {
            rc = -1;
            break;
        }
        i++;
        rc = idb_seg_cur_next(&c);
    }
    idb_seg_cur_close(&c);
    idb_seg_unref(s);
    if (rc == IDB_ECORRUPT)
        return 1;
    return rc == 0 && i == n ? 0 : -1;
}

static void bit_flips(void)
{
    rec_t recs[6];
    idb_seg_info info;
    idb_cache *cache = idb_cache_new(1); /* every read decodes again */
    char path[800];
    uint8_t *orig;
    size_t n = 0;
    long refused = 0, same = 0, wrong = 0;

    memset(recs, 0, sizeof recs);
    for (int i = 0; i < 6; i++) {
        recs[i].key[0] = 1;
        recs[i].key[1] = 1;
        recs[i].key[2] = (uint8_t)('a' + i);
        recs[i].klen = 3;
        recs[i].seq = 10 + (uint64_t)i;
        recs[i].kind = i == 3 ? IDB_VK_TOMB : IDB_VK_PUT;
        recs[i].val = i == 3 ? NULL : (uint8_t *)"value bytes";
        recs[i].vlen = i == 3 ? 0 : 11;
    }
    CHECK_EQ_INT(write_seg(9, recs, 6, &info), 0);
    seg_file(path, sizeof path, 9);
    orig = read_file(path, &n);
    CHECK(orig && n == info.bytes);
    if (!orig)
        return;
    {
        idb_seg_expect e = expect_of(9, &info);

        CHECK_EQ_INT(read_all(&e, recs, 6, cache), 0); /* the test can tell good from bad */
    }
    for (size_t bit = 0; bit < n * 8; bit++) {
        idb_seg_expect e = expect_of(9, &info);
        int r;

        orig[bit / 8] ^= (uint8_t)(1u << (bit % 8));
        write_file(path, orig, n);
        e.xxh64 = idb_xxh64(orig, n, 0); /* past the whole-file hash: the inner checks */
        r = read_all(&e, recs, 6, cache);
        refused += r == 1;
        same += r == 0;
        wrong += r == -1;
        orig[bit / 8] ^= (uint8_t)(1u << (bit % 8));
    }
    write_file(path, orig, n);
    CHECK_EQ_INT(wrong, 0);
    printf("seg: %zu-byte segment, %zu flips: %ld refused, %ld read back unchanged, %ld wrong\n",
           n, n * 8, refused, same, wrong);
    free(orig);
    idb_seg_info_clear(&info);
    idb_cache_free(cache);
}

#include "test_idb_seg_craft.h"

IDB_TEST_MAIN("test_idb_seg")
{
    char segdir[700];

    IO = idb_io_posix();
    snprintf(DIR, sizeof DIR, "%s", idb_test_dir("test_idb_seg"));
    snprintf(segdir, sizeof segdir, "%s/seg", DIR);
    mkdir(segdir, 0700);
    round_trip();
    refusals();
    bit_flips();
    crafted();
    return 0;
}
