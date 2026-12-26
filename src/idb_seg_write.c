/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_seg_write.c
 * @brief Implementation of the segment writer: version records into row blocks cut at the
 *        block target, each encoded by IngotTS at level 1 as it fills; then the directory block
 *        (first keys, bloom filter) and the seal; then the file's size and xxh64.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_seg.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_buf.h"
#include "idb_dict.h"
#include "idb_file.h"
#include "idb_hash.h"
#include "idb_ingotts.h"
#include "idb_key.h"
#include "ingotdb.h"

struct idb_seg_writer {
    char path[1024];
    idb_its_writer *its;
    uint32_t target;
    idb_buf recs;        /* records of the open block */
    uint32_t *offs;      /* their offsets within recs */
    uint32_t noffs, capoffs;
    idb_buf block;       /* the assembled block (reused) */
    idb_buf dir;         /* (uvarint len ‖ first key ‖ u32 nrec)* so far */
    uint32_t nblocks;
    uint64_t *hashes;    /* bloom hash of each distinct key */
    uint64_t nhash, caphash;
    idb_buf last;        /* the previous record's key */
    uint64_t last_seq;
    uint8_t *key_lo;
    size_t nkey_lo;
    uint64_t seq_lo, seq_hi, nrec;
    int failed;
    int has_dict;
    uint8_t dict_sha[32];
};

uint64_t idb_bloom_hash(const uint8_t *key, size_t klen)
{
    return idb_xxh64(key, klen, 0x1DB5EEDULL);
}

uint32_t idb_bloom_bit(uint64_t h, int i, uint32_t nbits)
{
    uint32_t h1 = (uint32_t)h, h2 = (uint32_t)(h >> 32) | 1u;

    return (uint32_t)(((uint64_t)h1 + (uint64_t)(uint32_t)i * h2) % nbits);
}

int idb_seg_path(char *out, size_t cap, const char *dir, uint64_t number)
{
    return IDB_FILE_TAG(number) == 1 || idb_file_path(out, cap, dir, "seg", 's', number) != 0
               ? IDB_EARG
               : 0;
}

int idb_seg_writer_new(const char *path, uint32_t block_target, idb_seg_writer **out)
{
    idb_seg_wopts o = {.block_target = block_target, .level = 1};

    return idb_seg_writer_open(path, &o, out);
}

int idb_seg_writer_open(const char *path, const idb_seg_wopts *o, idb_seg_writer **out)
{
    idb_seg_writer *w = calloc(1, sizeof(*w));
    int rc;

    *out = NULL;
    if (!w)
        return IDB_ENOMEM;
    if (strlen(path) >= sizeof w->path) {
        free(w);
        return IDB_EARG;
    }
    strcpy(w->path, path);
    w->target = o->block_target ? o->block_target : IDB_SEG_BLOCK_TARGET;
    if (o->dict) {
        w->has_dict = 1;
        memcpy(w->dict_sha, o->dict->sha, 32);
    }
    rc = idb_its_create(path, w->target, o->dict ? o->dict->its : NULL, o->level ? o->level : 1,
                        o->io, o->full_sync, &w->its);
    if (rc) {
        free(w);
        return rc;
    }
    *out = w;
    return 0;
}

static void writer_free(idb_seg_writer *w)
{
    idb_buf_free(&w->recs);
    idb_buf_free(&w->block);
    idb_buf_free(&w->dir);
    idb_buf_free(&w->last);
    free(w->offs);
    free(w->hashes);
    free(w->key_lo);
    free(w);
}

/* Encode the open block and append it to the shard. */
static int cut_block(idb_seg_writer *w)
{
    idb_buf *b = &w->block;
    uint32_t base = IDB_SEG_RB_HDR + 4u * w->noffs;
    int rc;

    if (w->noffs == 0)
        return 0;
    b->len = 0;
    idb_buf_put(b, "IDBRB1", 6);
    idb_buf_put_u16le(b, 0);
    idb_buf_put_u32le(b, w->noffs);
    for (uint32_t i = 0; i < w->noffs; i++)
        idb_buf_put_u32le(b, base + w->offs[i]);
    idb_buf_put(b, w->recs.p, w->recs.len);
    if (b->failed || w->dir.failed)
        return IDB_ENOMEM;
    idb_buf_put_u32le(&w->dir, w->noffs); /* the first key went in at the block's first add */
    rc = idb_its_add(w->its, b->p, b->len, NULL, NULL);
    if (rc)
        return rc;
    w->nblocks++;
    w->noffs = 0;
    w->recs.len = 0;
    return w->dir.failed ? IDB_ENOMEM : 0;
}

int idb_seg_writer_add(idb_seg_writer *w, const uint8_t *key, size_t klen, uint64_t seq,
                       int kind, const uint8_t *val, size_t vlen)
{
    size_t reclen = 10 + klen + 9 + 10 + vlen;
    int same_key = 0, rc;

    if (w->failed)
        return w->failed;
    if ((kind != IDB_VK_PUT && kind != IDB_VK_TOMB) || klen == 0 || klen > IDB_KEY_MAX ||
        reclen > IDB_SEG_REC_MAX || (kind == IDB_VK_TOMB && vlen))
        return IDB_EARG;
    if (w->nrec) {
        int c = idb_key_cmp(w->last.p, w->last.len, key, klen);

        if (c > 0 || (c == 0 && seq >= w->last_seq))
            return IDB_EARG; /* (key asc, seq desc) only */
        same_key = c == 0;
    }
    if (w->noffs && w->recs.len + reclen + 4u * (w->noffs + 1) + IDB_SEG_RB_HDR > w->target) {
        rc = cut_block(w);
        if (rc)
            return w->failed = rc;
    }
    if (w->noffs == w->capoffs) {
        uint32_t cap = w->capoffs ? w->capoffs * 2 : 256;
        uint32_t *o = realloc(w->offs, cap * sizeof(*o));

        if (!o)
            return w->failed = IDB_ENOMEM;
        w->offs = o;
        w->capoffs = cap;
    }
    if (w->noffs == 0)
        idb_buf_put_str(&w->dir, key, klen); /* this block's first key */
    w->offs[w->noffs++] = (uint32_t)w->recs.len;
    idb_buf_put_str(&w->recs, key, klen);
    {
        uint8_t be[8];
        uint64_t inv = ~seq;

        for (int i = 0; i < 8; i++)
            be[i] = (uint8_t)(inv >> (56 - 8 * i));
        idb_buf_put(&w->recs, be, 8);
    }
    idb_buf_put_u8(&w->recs, (uint8_t)kind);
    idb_buf_put_str(&w->recs, val, vlen);
    if (!same_key) {
        if (w->nhash == w->caphash) {
            uint64_t cap = w->caphash ? w->caphash * 2 : 1024;
            uint64_t *h = realloc(w->hashes, (size_t)cap * sizeof(*h));

            if (!h)
                return w->failed = IDB_ENOMEM;
            w->hashes = h;
            w->caphash = cap;
        }
        w->hashes[w->nhash++] = idb_bloom_hash(key, klen);
    }
    if (w->nrec == 0) {
        w->key_lo = malloc(klen);
        if (!w->key_lo)
            return w->failed = IDB_ENOMEM;
        memcpy(w->key_lo, key, klen);
        w->nkey_lo = klen;
        w->seq_lo = w->seq_hi = seq;
    }
    if (seq < w->seq_lo)
        w->seq_lo = seq;
    if (seq > w->seq_hi)
        w->seq_hi = seq;
    w->last.len = 0;
    idb_buf_put(&w->last, key, klen);
    w->last_seq = seq;
    w->nrec++;
    return w->recs.failed || w->last.failed || w->dir.failed ? (w->failed = IDB_ENOMEM) : 0;
}

/* The directory block (idb_seg.h). */
static int build_dir(idb_seg_writer *w, idb_buf *b)
{
    uint64_t want = w->nhash * IDB_BLOOM_BITS_PER_KEY;
    uint32_t nbits = (uint32_t)((want < 64 ? 64 : want + 7) / 8 * 8);
    uint8_t *bloom;

    if (want > (uint64_t)UINT32_MAX - 8)
        return IDB_EARG;
    bloom = calloc(nbits / 8, 1);
    if (!bloom)
        return IDB_ENOMEM;
    for (uint64_t i = 0; i < w->nhash; i++) {
        for (int k = 0; k < IDB_BLOOM_K; k++) {
            uint32_t bit = idb_bloom_bit(w->hashes[i], k, nbits);

            bloom[bit / 8] |= (uint8_t)(1u << (bit % 8));
        }
    }
    b->len = 0;
    idb_buf_put(b, "IDBSD1", 6);
    idb_buf_put_u32le(b, 1);
    idb_buf_put_u64le(b, w->seq_lo);
    idb_buf_put_u64le(b, w->seq_hi);
    idb_buf_put_u64le(b, w->nrec);
    idb_buf_put_str(b, w->last.p, w->last.len);
    idb_buf_put_u32le(b, w->nblocks);
    idb_buf_put(b, w->dir.p, w->dir.len);
    idb_buf_put_u32le(b, nbits);
    idb_buf_put_u8(b, IDB_BLOOM_K);
    idb_buf_put(b, bloom, nbits / 8);
    idb_buf_put_u32le(b, 0); /* per-block int column min/max: none yet */
    idb_buf_put_u8(b, (uint8_t)w->has_dict); /* 1 = the shard's dictionary, named here */
    idb_buf_put(b, w->dict_sha, sizeof w->dict_sha);
    free(bloom);
    if (b->failed)
        return IDB_ENOMEM;
    idb_buf_put_u64le(b, idb_xxh64(b->p, b->len, 0));
    return b->failed ? IDB_ENOMEM : 0;
}

/* Size and xxh64 of the whole file, read through io. */
static int hash_file(const struct idb_io *io, const char *path, uint64_t *bytes, uint64_t *h)
{
    idb_io_stat_t st;
    const void *map = NULL;
    int fd = io->open(io->ctx, path, IDB_IO_RDONLY, 0), rc;

    if (fd < 0)
        return idb_io_err(fd);
    rc = io->fstat(io->ctx, fd, &st);
    if (rc == 0 && (st.size == 0 || st.size > (uint64_t)SIZE_MAX))
        rc = -EIO;
    if (rc == 0)
        rc = io->mmap(io->ctx, fd, (size_t)st.size, &map);
    io->close(io->ctx, fd);
    if (rc)
        return idb_io_err(rc);
    *bytes = st.size;
    *h = idb_xxh64(map, (size_t)st.size, 0);
    io->munmap(io->ctx, map, (size_t)st.size);
    return 0;
}

int idb_seg_writer_finish(idb_seg_writer *w, const struct idb_io *io, idb_seg_info *info)
{
    idb_buf dir = {0};
    int rc = w->failed ? w->failed : w->nrec ? cut_block(w) : IDB_EARG;

    memset(info, 0, sizeof(*info));
    if (rc == 0)
        rc = build_dir(w, &dir);
    if (rc == 0)
        rc = idb_its_add(w->its, dir.p, dir.len, NULL, NULL);
    idb_buf_free(&dir);
    if (rc) {
        idb_seg_writer_abort(w, io);
        return rc;
    }
    rc = idb_its_seal(w->its); /* frees the IngotTS writer, also on failure */
    w->its = NULL;
    if (rc == 0)
        rc = hash_file(io, w->path, &info->bytes, &info->xxh64);
    if (rc == 0) {
        info->key_hi = malloc(w->last.len);
        rc = info->key_hi ? 0 : IDB_ENOMEM;
    }
    if (rc) {
        io->unlink(io->ctx, w->path);
        idb_seg_info_clear(info);
        writer_free(w);
        return rc;
    }
    memcpy(info->key_hi, w->last.p, w->last.len);
    info->nkey_hi = w->last.len;
    info->key_lo = w->key_lo;
    info->nkey_lo = w->nkey_lo;
    w->key_lo = NULL;
    info->seq_lo = w->seq_lo;
    info->seq_hi = w->seq_hi;
    info->nrec = w->nrec;
    info->nblocks = w->nblocks;
    writer_free(w);
    return 0;
}

void idb_seg_writer_abort(idb_seg_writer *w, const struct idb_io *io)
{
    if (!w)
        return;
    idb_its_abandon(w->its);
    io->unlink(io->ctx, w->path);
    writer_free(w);
}

void idb_seg_info_clear(idb_seg_info *info)
{
    free(info->key_lo);
    free(info->key_hi);
    memset(info, 0, sizeof(*info));
}
