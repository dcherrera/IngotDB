/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_seg_read.c
 * @brief Implementation of the segment reader: open (file size and xxh64 against the
 *        manifest, the IngotTS shard, the directory), bloom checks, block loads through the
 *        cache (each block's structure and order checked once, when it is decoded), binary
 *        searches over the directory and inside blocks, and cursors.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_seg.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "idb_buf.h"
#include "idb_hash.h"
#include "idb_ingotts.h"
#include "idb_key.h"
#include "ingotdb.h"

/* ---- records ---- */

static uint64_t load_inv_seq(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return ~v;
}

/* Parse the record at p[0..n) exactly. @return 0 or IDB_ECORRUPT */
static int parse_rec(const uint8_t *p, size_t n, idb_mem_rec *r)
{
    idb_rd rd = idb_rd_init(p, n);
    const uint8_t *seq;

    r->key = idb_rd_str(&rd, &r->klen);
    seq = idb_rd_bytes(&rd, 8);
    r->kind = idb_rd_u8(&rd);
    r->val = idb_rd_str(&rd, &r->vlen);
    if (rd.bad || idb_rd_left(&rd) || r->klen == 0 ||
        (r->kind != IDB_VK_PUT && r->kind != IDB_VK_TOMB) ||
        (r->kind == IDB_VK_TOMB && r->vlen))
        return IDB_ECORRUPT;
    r->seq = load_inv_seq(seq);
    return 0;
}

/* (key, seq) order: key ascending, seq descending. */
static int rec_cmp(const uint8_t *k, size_t kl, uint64_t s, const uint8_t *k2, size_t kl2,
                   uint64_t s2)
{
    int c = idb_key_cmp(k, kl, k2, kl2);

    return c ? c : s > s2 ? -1 : s < s2;
}

uint32_t idb_seg_block_nrec(const idb_cblock *b)
{
    return idb_load_u32le(b->data + 8);
}

static uint32_t rec_off(const idb_cblock *b, uint32_t i)
{
    return idb_load_u32le(b->data + IDB_SEG_RB_HDR + 4u * i);
}

static size_t rec_end(const idb_cblock *b, uint32_t i)
{
    return i + 1 < idb_seg_block_nrec(b) ? rec_off(b, i + 1) : b->len;
}

void idb_seg_block_rec(const idb_cblock *b, uint32_t i, idb_mem_rec *r)
{
    uint32_t off = rec_off(b, i);

    (void)parse_rec(b->data + off, rec_end(b, i) - off, r); /* checked at load */
}

uint32_t idb_seg_block_seek(const idb_cblock *b, const uint8_t *key, size_t klen, uint64_t seq)
{
    uint32_t lo = 0, hi = idb_seg_block_nrec(b);

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        idb_mem_rec r;

        idb_seg_block_rec(b, mid, &r);
        if (rec_cmp(r.key, r.klen, r.seq, key, klen, seq) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* ---- loading a row block ---- */

typedef struct {
    idb_seg *s;
    uint32_t blk;
} load_arg;

/* A decoded row block's structure: magic, nrec as the directory says, offsets, every record
 * whole and in order, the first key as the directory says, seqs in the segment's range. */
static int check_block(const idb_seg *s, uint32_t blk, const uint8_t *p, size_t n)
{
    const idb_seg_blockdir *d = &s->dir[blk];
    uint32_t nrec;
    idb_mem_rec prev = {0}, r;

    if (n < IDB_SEG_RB_HDR || memcmp(p, "IDBRB1", 6) != 0 || idb_load_u16le(p + 6) != 0)
        return IDB_ECORRUPT;
    nrec = idb_load_u32le(p + 8);
    if (nrec != d->nrec || nrec == 0 || (n - IDB_SEG_RB_HDR) / 4 < nrec)
        return IDB_ECORRUPT;
    for (uint32_t i = 0; i < nrec; i++) {
        uint32_t off = idb_load_u32le(p + IDB_SEG_RB_HDR + 4u * i);
        size_t end = i + 1 < nrec ? idb_load_u32le(p + IDB_SEG_RB_HDR + 4u * (i + 1)) : n;

        if ((i == 0 && off != IDB_SEG_RB_HDR + 4u * nrec) || end <= off || end > n)
            return IDB_ECORRUPT;
        if (parse_rec(p + off, end - off, &r) != 0 || r.seq < s->seq_lo || r.seq > s->seq_hi)
            return IDB_ECORRUPT;
        if (i == 0 && idb_key_cmp(r.key, r.klen, d->key, d->klen) != 0)
            return IDB_ECORRUPT;
        if (i > 0 && rec_cmp(prev.key, prev.klen, prev.seq, r.key, r.klen, r.seq) >= 0)
            return IDB_ECORRUPT;
        prev = r;
    }
    if (blk + 1 < s->nblocks &&
        idb_key_cmp(r.key, r.klen, s->dir[blk + 1].key, s->dir[blk + 1].klen) > 0)
        return IDB_ECORRUPT;
    if (blk + 1 == s->nblocks && idb_key_cmp(r.key, r.klen, s->key_hi, s->nkey_hi) != 0)
        return IDB_ECORRUPT;
    return 0;
}

static int load_block(void *arg, idb_its_dctx *d, uint8_t **data, size_t *len)
{
    load_arg *a = arg;
    size_t n = idb_its_block_size(a->s->its, a->blk);
    uint8_t *p = n ? malloc(n) : NULL;
    int rc;

    if (!p)
        return n ? IDB_ENOMEM : IDB_ECORRUPT;
    rc = idb_its_decode(a->s->its, d, a->blk, p, n);
    if (rc == 0)
        rc = check_block(a->s, a->blk, p, n);
    if (rc) {
        free(p);
        return rc == IDB_EARG ? IDB_ECORRUPT : rc;
    }
    *data = p;
    *len = n;
    return 0;
}

int idb_seg_block(idb_seg *s, uint32_t i, idb_cblock **out)
{
    load_arg a = {s, i};

    if (i >= s->nblocks)
        return IDB_EARG;
    return idb_cache_get(s->cache, s->uid, i, load_block, &a, out);
}

/* ---- the directory ---- */

static int parse_dir(idb_seg *s, const uint8_t *p, size_t n)
{
    idb_rd r = idb_rd_init(p, n);
    const uint8_t *k;
    size_t kl;
    uint64_t total = 0;
    uint32_t nbits;

    if (n < 8 + 6 || idb_xxh64(p, n - 8, 0) != idb_load_u64le(p + n - 8))
        return IDB_ECORRUPT;
    r.end -= 8;
    k = idb_rd_bytes(&r, 6);
    if (!k || memcmp(k, "IDBSD1", 6) != 0 || idb_rd_u32le(&r) != 1)
        return IDB_ECORRUPT;
    s->seq_lo = idb_rd_u64le(&r);
    s->seq_hi = idb_rd_u64le(&r);
    s->nrec = idb_rd_u64le(&r);
    k = idb_rd_str(&r, &kl);
    s->nblocks = idb_rd_u32le(&r);
    if (r.bad || kl == 0 || s->seq_lo > s->seq_hi || s->nblocks == 0 ||
        s->nblocks != idb_its_nblocks(s->its) - 1 || s->nblocks > idb_rd_left(&r) / 6)
        return IDB_ECORRUPT;
    s->key_hi = malloc(kl);
    s->dir = calloc(s->nblocks, sizeof(*s->dir));
    if (!s->key_hi || !s->dir)
        return IDB_ENOMEM;
    memcpy(s->key_hi, k, kl);
    s->nkey_hi = kl;
    for (uint32_t b = 0; b < s->nblocks; b++) {
        idb_seg_blockdir *d = &s->dir[b];

        k = idb_rd_str(&r, &kl);
        d->nrec = idb_rd_u32le(&r);
        if (r.bad || kl == 0 || d->nrec == 0)
            return IDB_ECORRUPT;
        if (b > 0 && idb_key_cmp(s->dir[b - 1].key, s->dir[b - 1].klen, k, kl) > 0)
            return IDB_ECORRUPT;
        d->key = malloc(kl);
        if (!d->key)
            return IDB_ENOMEM;
        memcpy(d->key, k, kl);
        d->klen = kl;
        total += d->nrec;
    }
    nbits = idb_rd_u32le(&r);
    s->bloom_k = idb_rd_u8(&r);
    k = idb_rd_bytes(&r, nbits / 8);
    if (r.bad || total != s->nrec || nbits < 64 || nbits % 8 || s->bloom_k != IDB_BLOOM_K ||
        !k || idb_key_cmp(s->dir[s->nblocks - 1].key, s->dir[s->nblocks - 1].klen, s->key_hi,
                          s->nkey_hi) > 0)
        return IDB_ECORRUPT;
    s->bloom = malloc(nbits / 8);
    if (!s->bloom)
        return IDB_ENOMEM;
    memcpy(s->bloom, k, nbits / 8);
    s->bloom_bits = nbits;
    if (idb_rd_u32le(&r) != 0) /* no column stats yet */
        return IDB_ECORRUPT;
    {
        uint8_t has = idb_rd_u8(&r), sha[32] = {0};
        int shard_has = idb_its_dict_of(s->its, sha);

        k = idb_rd_bytes(&r, 32);
        if (r.bad || !k || has > 1 || has != shard_has || memcmp(k, sha, 32) != 0)
            return IDB_ECORRUPT; /* the directory names the dictionary the shard was made with */
    }
    return r.bad || idb_rd_left(&r) ? IDB_ECORRUPT : 0;
}

static int read_dir(idb_seg *s)
{
    uint32_t last = idb_its_nblocks(s->its) - 1;
    size_t n = idb_its_block_size(s->its, last);
    idb_its_dctx *d = idb_its_dctx_new();
    uint8_t *p = n ? malloc(n) : NULL;
    int rc = !d || (n && !p) ? IDB_ENOMEM : n ? 0 : IDB_ECORRUPT;

    if (rc == 0)
        rc = idb_its_decode(s->its, d, last, p, n);
    if (rc == 0)
        rc = parse_dir(s, p, n);
    free(p);
    idb_its_dctx_free(d);
    return rc == IDB_EARG ? IDB_ECORRUPT : rc;
}

/* The file is the one the manifest names: its size and xxh64 (read through io). */
static int check_file(const struct idb_io *io, const char *path, const idb_seg_expect *e)
{
    idb_io_stat_t st;
    const void *map = NULL;
    int fd = io->open(io->ctx, path, IDB_IO_RDONLY, 0), rc;

    if (fd < 0)
        return fd == -ENOENT ? IDB_ECORRUPT : idb_io_err(fd);
    rc = io->fstat(io->ctx, fd, &st);
    if (rc == 0 && (st.size != e->bytes || st.size == 0 || st.size > (uint64_t)SIZE_MAX))
        rc = 1;
    if (rc == 0)
        rc = io->mmap(io->ctx, fd, (size_t)st.size, &map);
    io->close(io->ctx, fd);
    if (rc)
        return rc == 1 ? IDB_ECORRUPT : idb_io_err(rc);
    rc = idb_xxh64(map, (size_t)st.size, 0) == e->xxh64 ? 0 : IDB_ECORRUPT;
    io->munmap(io->ctx, map, (size_t)st.size);
    return rc;
}

static void seg_free(idb_seg *s)
{
    if (s->cache)
        idb_cache_drop(s->cache, s->uid);
    for (uint32_t b = 0; s->dir && b < s->nblocks; b++)
        free(s->dir[b].key);
    free(s->dir);
    free(s->bloom);
    free(s->key_lo);
    free(s->key_hi);
    idb_its_close(s->its);
    idb_dict_unref(s->dict);
    free(s);
}

int idb_seg_open(const struct idb_io *io, const char *dir, const idb_seg_expect *e,
                 idb_cache *cache, idb_seg **out)
{
    char path[1024];
    idb_seg *s;
    int rc;

    *out = NULL;
    if (idb_seg_path(path, sizeof path, dir, e->number) != 0)
        return IDB_EARG;
    rc = check_file(io, path, e);
    if (rc)
        return rc;
    s = calloc(1, sizeof(*s));
    if (!s)
        return IDB_ENOMEM;
    s->number = e->number;
    s->level = e->level;
    atomic_init(&s->refs, 1);
    {
        const idb_its_dict *ds[64];
        int nd = e->ndicts < 64 ? e->ndicts : 64;
        uint8_t sha[32];

        for (int i = 0; i < nd; i++)
            ds[i] = e->dicts[i]->its;
        rc = idb_its_open(path, ds, nd, &s->its); /* its_io: the shard's own open + mmap */
        for (int i = 0; rc == 0 && i < nd && !s->dict && idb_its_dict_of(s->its, sha); i++) {
            if (memcmp(e->dicts[i]->sha, sha, 32) == 0) {
                s->dict = e->dicts[i]; /* the shard reads it: it must outlive the mapping */
                idb_dict_ref(s->dict);
            }
        }
    }
    if (rc == 0)
        rc = idb_its_nblocks(s->its) >= 2 ? read_dir(s) : IDB_ECORRUPT;
    if (rc == 0 && (s->seq_lo != e->seq_lo || s->seq_hi != e->seq_hi ||
                    idb_key_cmp(s->dir[0].key, s->dir[0].klen, e->key_lo, e->nkey_lo) != 0 ||
                    idb_key_cmp(s->key_hi, s->nkey_hi, e->key_hi, e->nkey_hi) != 0))
        rc = IDB_ECORRUPT; /* the directory disagrees with the manifest */
    if (rc == 0) {
        s->key_lo = malloc(s->dir[0].klen);
        rc = s->key_lo ? 0 : IDB_ENOMEM;
    }
    if (rc) {
        seg_free(s);
        return rc;
    }
    memcpy(s->key_lo, s->dir[0].key, s->dir[0].klen);
    s->nkey_lo = s->dir[0].klen;
    s->uid = idb_cache_new_uid();
    s->cache = cache;
    *out = s;
    return 0;
}

void idb_seg_ref(idb_seg *s)
{
    atomic_fetch_add_explicit(&s->refs, 1, memory_order_relaxed);
}

void idb_seg_unref(idb_seg *s)
{
    if (s && atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) == 1)
        seg_free(s);
}

int idb_seg_may_contain(const idb_seg *s, const uint8_t *key, size_t klen)
{
    uint64_t h = idb_bloom_hash(key, klen);

    for (int k = 0; k < s->bloom_k; k++) {
        uint32_t bit = idb_bloom_bit(h, k, s->bloom_bits);

        if (!(s->bloom[bit / 8] & (1u << (bit % 8))))
            return 0;
    }
    return 1;
}

int idb_seg_find_block(const idb_seg *s, const uint8_t *key, size_t klen)
{
    uint32_t lo = 0, hi = s->nblocks;

    /* blocks whose first key < key; a key's versions may start in the last of them */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (idb_key_cmp(s->dir[mid].key, s->dir[mid].klen, key, klen) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo > 0)
        return (int)lo - 1;
    return idb_key_cmp(s->dir[0].key, s->dir[0].klen, key, klen) == 0 ? 0 : -1;
}

/* ---- cursors ---- */

static int cur_load(idb_seg_cur *c, uint32_t blk)
{
    idb_cache_release(c->s->cache, c->b);
    c->b = NULL;
    c->blk = blk;
    return blk < c->s->nblocks ? idb_seg_block(c->s, blk, &c->b) : 0;
}

int idb_seg_cur_seek(idb_seg_cur *c, idb_seg *s, const uint8_t *key, size_t klen, uint64_t seq)
{
    int blk = key ? idb_seg_find_block(s, key, klen) : 0, rc;

    idb_seg_cur_close(c);
    c->s = s;
    rc = cur_load(c, blk < 0 ? 0 : (uint32_t)blk);
    if (rc || !c->b)
        return rc;
    /* a key's versions can span blocks (several may even start with it): search on until
     * a block holds a record at or past (key, seq) */
    while ((c->i = key ? idb_seg_block_seek(c->b, key, klen, seq) : 0) ==
           idb_seg_block_nrec(c->b)) {
        rc = cur_load(c, c->blk + 1);
        if (rc || !c->b)
            break;
    }
    return rc;
}

int idb_seg_cur_last(idb_seg_cur *c, idb_seg *s)
{
    int rc;

    idb_seg_cur_close(c);
    c->s = s;
    rc = cur_load(c, s->nblocks - 1);
    if (rc == 0 && c->b)
        c->i = idb_seg_block_nrec(c->b) - 1;
    return rc;
}

int idb_seg_cur_next(idb_seg_cur *c)
{
    if (!c->b)
        return 0;
    if (++c->i < idb_seg_block_nrec(c->b))
        return 0;
    c->i = 0;
    return cur_load(c, c->blk + 1);
}

int idb_seg_cur_prev(idb_seg_cur *c)
{
    int rc;

    if (!c->b)
        return 0;
    if (c->i > 0) {
        c->i--;
        return 0;
    }
    if (c->blk == 0) {
        idb_seg_cur_close(c);
        return 0;
    }
    rc = cur_load(c, c->blk - 1);
    if (rc == 0 && c->b)
        c->i = idb_seg_block_nrec(c->b) - 1;
    return rc;
}

void idb_seg_cur_rec(const idb_seg_cur *c, idb_mem_rec *r)
{
    idb_seg_block_rec(c->b, c->i, r);
}

void idb_seg_cur_close(idb_seg_cur *c)
{
    if (c->s && c->b)
        idb_cache_release(c->s->cache, c->b);
    c->b = NULL;
}
