/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_seg_craft.h
 * @brief Hand-built segments for test_idb_seg.c: two row blocks and a directory written
 *        straight through the IngotTS seam, each case breaking one rule of the format
 *        (docs/format.md, "Segments"). Every hash is right, so only the rule can refuse it.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_SEG_CRAFT_H
#define IDB_TEST_SEG_CRAFT_H

enum {
    T_NONE, T_DIR_MAGIC, T_DIR_NBLOCKS, T_DIR_NREC, T_DIR_HASH, T_DIR_KEYS_DOWN, T_DIR_STATS,
    T_DIR_BLOOM_K, T_BLK_NREC, T_BLK_ORDER, T_BLK_FIRST_KEY, T_LAST_KEY, T_SEQ_RANGE,
    T_BLK_OFFSET, T_REC_TRAILING, T_REC_KIND, T_TOMB_VALUE, T_BLK_MAGIC, T_NCASES
};

typedef struct {
    const char *key;
    uint64_t seq;
    int kind;
    const char *val;
} crec;

static void put_rec(idb_buf *b, const crec *r, int tamper)
{
    uint8_t be[8];
    uint64_t inv = ~r->seq;
    size_t vlen = r->val ? strlen(r->val) : 0;

    for (int i = 0; i < 8; i++)
        be[i] = (uint8_t)(inv >> (56 - 8 * i));
    idb_buf_put_str(b, r->key, strlen(r->key));
    idb_buf_put(b, be, 8);
    idb_buf_put_u8(b, (uint8_t)(tamper == T_REC_KIND ? 9 : r->kind));
    if (tamper == T_TOMB_VALUE && r->kind == IDB_VK_TOMB)
        idb_buf_put_str(b, "x", 1);
    else
        idb_buf_put_str(b, r->val, vlen);
    if (tamper == T_REC_TRAILING)
        idb_buf_put_u8(b, 0);
}

static void put_block(idb_buf *b, const crec *recs, int n, int tamper)
{
    idb_buf body = {0};
    uint32_t offs[8];

    for (int i = 0; i < n; i++) {
        offs[i] = (uint32_t)body.len;
        put_rec(&body, &recs[i], tamper);
    }
    idb_buf_put(b, tamper == T_BLK_MAGIC ? "IDBRB2" : "IDBRB1", 6);
    idb_buf_put_u16le(b, 0);
    idb_buf_put_u32le(b, (uint32_t)n);
    for (int i = 0; i < n; i++)
        idb_buf_put_u32le(b, IDB_SEG_RB_HDR + 4u * (uint32_t)n + offs[i] +
                                 (tamper == T_BLK_OFFSET && i == 0 ? 1u : 0u));
    idb_buf_put(b, body.p, body.len);
    idb_buf_free(&body);
}

/* Write the crafted segment number 20 with one rule broken; *e = what its manifest says. */
static void craft(int t, idb_seg_expect *e, char *path, size_t cap)
{
    static const crec B0[] = {{"a", 5, IDB_VK_PUT, "x"}, {"b", 4, IDB_VK_PUT, "y"}};
    crec b1[] = {{"c", 3, IDB_VK_TOMB, NULL}, {"d", 2, IDB_VK_PUT, "z"}};
    static const char *const KEYS[] = {"a", "b", "c", "d"};
    idb_buf blk = {0}, dir = {0};
    idb_its_writer *w = NULL;
    uint8_t bloom[8] = {0};

    if (t == T_BLK_ORDER) {
        crec x = b1[0];

        b1[0] = b1[1];
        b1[1] = x;
    }
    if (t == T_SEQ_RANGE)
        b1[1].seq = 1; /* below seq_lo = 2 */
    seg_file(path, cap, 20);
    unlink(path);
    CHECK_EQ_INT(idb_its_create(path, IDB_SEG_BLOCK_TARGET, NULL, 1, NULL, 0, &w), 0);
    put_block(&blk, B0, 2, t == T_BLK_MAGIC || t == T_BLK_OFFSET ? t : T_NONE);
    CHECK_EQ_INT(idb_its_add(w, blk.p, blk.len, NULL, NULL), 0);
    blk.len = 0;
    put_block(&blk, b1, t == T_BLK_NREC ? 1 : 2,
              t == T_REC_TRAILING || t == T_REC_KIND || t == T_TOMB_VALUE ? t : T_NONE);
    CHECK_EQ_INT(idb_its_add(w, blk.p, blk.len, NULL, NULL), 0);
    for (int i = 0; i < 4; i++) {
        uint64_t h = idb_bloom_hash((const uint8_t *)KEYS[i], 1);

        for (int k = 0; k < IDB_BLOOM_K; k++) {
            uint32_t bit = idb_bloom_bit(h, k, 64);

            bloom[bit / 8] |= (uint8_t)(1u << (bit % 8));
        }
    }
    idb_buf_put(&dir, t == T_DIR_MAGIC ? "IDBSD2" : "IDBSD1", 6);
    idb_buf_put_u32le(&dir, 1);
    idb_buf_put_u64le(&dir, 2);
    idb_buf_put_u64le(&dir, 5);
    idb_buf_put_u64le(&dir, t == T_DIR_NREC ? 5 : 4);
    idb_buf_put_str(&dir, t == T_LAST_KEY ? "e" : "d", 1);
    idb_buf_put_u32le(&dir, t == T_DIR_NBLOCKS ? 3 : 2);
    idb_buf_put_str(&dir, t == T_BLK_FIRST_KEY ? "0" : "a", 1);
    idb_buf_put_u32le(&dir, 2);
    idb_buf_put_str(&dir, t == T_DIR_KEYS_DOWN ? "0" : b1[0].key, 1);
    idb_buf_put_u32le(&dir, 2);
    idb_buf_put_u32le(&dir, 64);
    idb_buf_put_u8(&dir, t == T_DIR_BLOOM_K ? 6 : IDB_BLOOM_K);
    idb_buf_put(&dir, bloom, 8);
    idb_buf_put_u32le(&dir, t == T_DIR_STATS ? 1 : 0);
    idb_buf_put_u8(&dir, 0);
    {
        static const uint8_t zero[32];

        idb_buf_put(&dir, zero, 32);
    }
    idb_buf_put_u64le(&dir, idb_xxh64(dir.p, dir.len, 0) ^ (t == T_DIR_HASH ? 1u : 0u));
    CHECK_EQ_INT(idb_its_add(w, dir.p, dir.len, NULL, NULL), 0);
    CHECK_EQ_INT(idb_its_seal(w), 0);
    idb_buf_free(&blk);
    idb_buf_free(&dir);
    {
        size_t n = 0;
        uint8_t *p = read_file(path, &n);

        *e = (idb_seg_expect){.number = 20, .seq_lo = 2, .seq_hi = 5,
                              .key_lo = (const uint8_t *)(t == T_BLK_FIRST_KEY ? "0" : "a"),
                              .nkey_lo = 1,
                              .key_hi = (const uint8_t *)(t == T_LAST_KEY ? "e" : "d"),
                              .nkey_hi = 1, .bytes = n, .xxh64 = p ? idb_xxh64(p, n, 0) : 0};
        free(p);
    }
}

static void crafted(void)
{
    idb_cache *cache = idb_cache_new(1);
    char path[800];
    int refused = 0;

    for (int t = 0; t < T_NCASES; t++) {
        idb_seg_expect e;
        idb_seg *s = NULL;
        int rc;

        craft(t, &e, path, sizeof path);
        rc = idb_seg_open(IO, DIR, &e, cache, &s);
        for (uint32_t b = 0; rc == 0 && b < s->nblocks; b++) {
            idb_cblock *blk = NULL;

            rc = idb_seg_block(s, b, &blk);
            idb_cache_release(cache, blk);
        }
        idb_seg_unref(s);
        if (t == T_NONE) {
            CHECK_EQ_INT(rc, 0); /* the builder itself is right */
        } else {
            if (rc != IDB_ECORRUPT)
                fprintf(stderr, "crafted case %d: rc %d\n", t, rc);
            CHECK_EQ_INT(rc, IDB_ECORRUPT);
            refused += rc == IDB_ECORRUPT;
        }
    }
    printf("seg: %d hand-built rule breaks, %d refused\n", T_NCASES - 1, refused);
    idb_cache_free(cache);
}

#endif /* IDB_TEST_SEG_CRAFT_H */
