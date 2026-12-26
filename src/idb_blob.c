/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_blob.c
 * @brief Implementation of blob extents (idb_blob.h): ref codec, shuffle, shard writer with
 *        read-back of its own unsealed frames, sealed-shard reader, raw frame copy, and the
 *        schema-free walks over row values.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_blob.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "idb_file.h"
#include "idb_hash.h"
#include "idb_row.h"
#include "ingotdb.h"

/* ---- refs ---- */

void idb_extent_encode(idb_buf *b, const idb_extent *e)
{
    idb_buf_put_uvarint(b, e->shard);
    idb_buf_put_uvarint(b, e->first);
    idb_buf_put_uvarint(b, e->nblocks);
    idb_buf_put_uvarint(b, e->len);
    idb_buf_put_uvarint(b, e->stored);
    idb_buf_put_u8(b, (uint8_t)(e->xf | (e->text ? 0x80 : 0)));
    idb_buf_put_u64le(b, e->xxh64);
}

int idb_extent_decode(const uint8_t *p, size_t n, idb_extent *e)
{
    idb_rd r = idb_rd_init(p, n);
    uint64_t first, nblocks;

    e->shard = idb_rd_uvarint(&r);
    first = idb_rd_uvarint(&r);
    nblocks = idb_rd_uvarint(&r);
    e->len = idb_rd_uvarint(&r);
    e->stored = idb_rd_uvarint(&r);
    e->xf = idb_rd_u8(&r);
    e->text = e->xf >> 7;
    e->xf &= 0x7F;
    e->xxh64 = idb_rd_u64le(&r);
    if (r.bad || idb_rd_left(&r) || e->len == 0 || first > UINT32_MAX ||
        nblocks != (e->len + IDB_BLOB_FRAME - 1) / IDB_BLOB_FRAME ||
        first + nblocks > UINT32_MAX || IDB_FILE_TAG(e->shard) == 3 ||
        (e->xf != IDB_XF_NONE && e->xf != IDB_XF_SHUF2 && e->xf != IDB_XF_SHUF4))
        return IDB_ECORRUPT;
    e->first = (uint32_t)first;
    e->nblocks = (uint32_t)nblocks;
    return 0;
}

int idb_blob_path(char *out, size_t cap, const char *dir, uint64_t number)
{
    return idb_file_path(out, cap, dir, "blob", 'b', number) == 0 ? 0 : IDB_EARG;
}

/* ---- shuffle ---- */

void idb_shuffle(uint8_t *dst, const uint8_t *src, size_t n, int k)
{
    size_t ne = n / (size_t)k, tail = n - ne * (size_t)k;

    for (size_t e = 0; e < ne; e++) {
        for (int j = 0; j < k; j++)
            dst[(size_t)j * ne + e] = src[e * (size_t)k + (size_t)j];
    }
    memcpy(dst + ne * (size_t)k, src + ne * (size_t)k, tail);
}

void idb_unshuffle(uint8_t *dst, const uint8_t *src, size_t n, int k)
{
    size_t ne = n / (size_t)k, tail = n - ne * (size_t)k;

    for (size_t e = 0; e < ne; e++) {
        for (int j = 0; j < k; j++)
            dst[e * (size_t)k + (size_t)j] = src[(size_t)j * ne + e];
    }
    memcpy(dst + ne * (size_t)k, src + ne * (size_t)k, tail);
}

/* ---- writer ---- */

typedef struct {
    uint64_t off;
    uint32_t csize, usize;
} frame_t;

struct idb_blob_writer {
    const struct idb_io *io;
    char path[1024], bdir[1024];
    uint64_t number;
    idb_its_writer *its;
    frame_t *frames;
    uint32_t nframes, cap;
    uint64_t stored;
    uint8_t *tmp; /* one shuffled frame */
    int failed;
};

int idb_blob_writer_new(const struct idb_io *io, const char *dir, uint64_t number,
                        idb_blob_writer **out)
{
    idb_blob_writer *w = calloc(1, sizeof(*w));
    int rc;

    *out = NULL;
    if (!w)
        return IDB_ENOMEM;
    w->io = io;
    w->number = number;
    if (idb_blob_path(w->path, sizeof w->path, dir, number) != 0 ||
        snprintf(w->bdir, sizeof w->bdir, "%s/blob", dir) >= (int)sizeof w->bdir) {
        free(w);
        return IDB_EARG;
    }
    rc = io->mkdir(io->ctx, w->bdir, 0700);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, dir); /* the new blob/ entry is durable */
    if (rc && rc != -EEXIST) {
        free(w);
        return idb_io_err(rc);
    }
    io->unlink(io->ctx, w->path); /* a leftover: nothing names it (see idb_file.h) */
    rc = idb_its_create(w->path, IDB_BLOB_FRAME, NULL, 1, &w->its);
    if (rc) {
        free(w);
        return rc;
    }
    *out = w;
    return 0;
}

uint64_t idb_blob_writer_number(const idb_blob_writer *w)
{
    return w->number;
}

uint64_t idb_blob_writer_stored(const idb_blob_writer *w)
{
    return w->stored;
}

static int push_frame(idb_blob_writer *w, uint64_t off, uint32_t csize, uint32_t usize)
{
    if (w->nframes == w->cap) {
        uint32_t cap = w->cap ? w->cap * 2 : 16;
        frame_t *f = realloc(w->frames, (size_t)cap * sizeof(*f));

        if (!f)
            return IDB_ENOMEM;
        w->frames = f;
        w->cap = cap;
    }
    w->frames[w->nframes++] = (frame_t){off, csize, usize};
    w->stored += csize;
    return 0;
}

int idb_blob_writer_put(idb_blob_writer *w, const void *p, size_t len, int xf, idb_extent *e)
{
    const uint8_t *src = p;
    int rc = w->failed;

    if (rc)
        return rc;
    if (len == 0 || (xf != IDB_XF_NONE && xf != IDB_XF_SHUF2 && xf != IDB_XF_SHUF4))
        return IDB_EARG;
    if (xf && !w->tmp && !(w->tmp = malloc(IDB_BLOB_FRAME)))
        return IDB_ENOMEM;
    memset(e, 0, sizeof(*e));
    e->shard = w->number;
    e->first = w->nframes;
    e->len = len;
    e->xf = (uint8_t)xf;
    e->xxh64 = idb_xxh64(p, len, 0);
    for (size_t off = 0; off < len && rc == 0; off += IDB_BLOB_FRAME) {
        size_t n = len - off < IDB_BLOB_FRAME ? len - off : IDB_BLOB_FRAME;
        const uint8_t *blk = src + off;
        uint64_t foff = 0;
        uint32_t csize = 0;

        if (xf) {
            idb_shuffle(w->tmp, blk, n, xf);
            blk = w->tmp;
        }
        rc = idb_its_add(w->its, blk, n, &foff, &csize);
        if (rc == 0)
            rc = push_frame(w, foff, csize, (uint32_t)n);
        if (rc == 0) {
            e->nblocks++;
            e->stored += csize;
        }
    }
    if (rc)
        w->failed = rc;
    return rc;
}

/* Undo the transform of one decoded frame (in place through tmp) into dst. */
static void untransform(uint8_t *dst, uint8_t *frame, size_t n, int xf)
{
    if (xf)
        idb_unshuffle(dst, frame, n, xf);
    else if (dst != frame)
        memcpy(dst, frame, n);
}

int idb_blob_writer_read(idb_blob_writer *w, const idb_extent *e, void *dst)
{
    const struct idb_io *io = w->io;
    idb_its_dctx *d = idb_its_dctx_new();
    uint8_t *frame = NULL, *plain = NULL, *out = dst;
    int fd = -1, rc = d ? 0 : IDB_ENOMEM;

    if (rc == 0 && (e->shard != w->number || e->first + e->nblocks > w->nframes))
        rc = IDB_ECORRUPT;
    if (rc == 0 && (!(frame = malloc(IDB_BLOB_FRAME + 1024)) ||
                    !(plain = malloc(IDB_BLOB_FRAME))))
        rc = IDB_ENOMEM;
    if (rc == 0) {
        fd = io->open(io->ctx, w->path, IDB_IO_RDONLY, 0);
        rc = fd < 0 ? idb_io_err(fd) : 0;
    }
    for (uint32_t i = 0; rc == 0 && i < e->nblocks; i++) {
        const frame_t *f = &w->frames[e->first + i];
        size_t want = e->len - (uint64_t)i * IDB_BLOB_FRAME;

        if (want > IDB_BLOB_FRAME)
            want = IDB_BLOB_FRAME;
        if (f->usize != want || f->csize > IDB_BLOB_FRAME + 1024) {
            rc = IDB_ECORRUPT;
            break;
        }
        rc = idb_io_pread_all(io, fd, frame, f->csize, f->off);
        rc = rc ? idb_io_err(rc) : idb_its_decode_frame(d, frame, f->csize, plain, f->usize);
        if (rc == 0)
            untransform(out + (uint64_t)i * IDB_BLOB_FRAME, plain, want, e->xf);
    }
    if (fd >= 0)
        io->close(io->ctx, fd);
    if (rc == 0 && idb_xxh64(dst, e->len, 0) != e->xxh64)
        rc = IDB_ECORRUPT;
    free(frame);
    free(plain);
    idb_its_dctx_free(d);
    return rc == IDB_EARG ? IDB_ECORRUPT : rc;
}

static void writer_free(idb_blob_writer *w)
{
    free(w->frames);
    free(w->tmp);
    free(w);
}

int idb_blob_writer_finish(idb_blob_writer *w)
{
    const struct idb_io *io = w->io;
    int rc = w->failed;

    if (rc) {
        idb_blob_writer_abort(w);
        return rc;
    }
    rc = idb_its_seal(w->its); /* frees the IngotTS writer */
    w->its = NULL;
    if (rc == 0) {
        rc = io->sync_dir(io->ctx, w->bdir);
        rc = rc ? idb_io_err(rc) : 0;
    }
    if (rc)
        io->unlink(io->ctx, w->path);
    writer_free(w);
    return rc;
}

void idb_blob_writer_abort(idb_blob_writer *w)
{
    if (!w)
        return;
    idb_its_abandon(w->its);
    w->io->unlink(w->io->ctx, w->path);
    writer_free(w);
}

int idb_blob_writer_copy(idb_blob_writer *w, const idb_blobshard *s, const idb_extent *e,
                         idb_extent *out)
{
    int rc = w->failed;

    if (rc)
        return rc;
    *out = *e;
    out->shard = w->number;
    out->first = w->nframes;
    out->stored = 0;
    for (uint32_t i = 0; i < e->nblocks && rc == 0; i++) {
        const void *frame;
        size_t csize, usize;
        uint64_t off = 0;

        rc = idb_its_frame(s->its, e->first + i, &frame, &csize, &usize);
        if (rc == 0 && (csize > UINT32_MAX || usize > IDB_BLOB_FRAME))
            rc = IDB_ECORRUPT;
        if (rc == 0)
            rc = idb_its_append_frame(w->its, frame, csize, (uint32_t)usize, &off);
        if (rc == 0)
            rc = push_frame(w, off, (uint32_t)csize, (uint32_t)usize);
        if (rc == 0)
            out->stored += csize;
    }
    if (rc == IDB_EARG)
        rc = IDB_ECORRUPT; /* the ref names blocks the shard does not have */
    if (rc && rc != IDB_ECORRUPT)
        w->failed = rc;
    return rc;
}

/* ---- sealed shards ---- */

int idb_blobshard_open(const struct idb_io *io, const char *dir, uint64_t number,
                       idb_blobshard **out)
{
    idb_blobshard *s = calloc(1, sizeof(*s));
    idb_io_stat_t st;
    char path[1024];
    int rc;

    *out = NULL;
    if (!s)
        return IDB_ENOMEM;
    if (idb_blob_path(path, sizeof path, dir, number) != 0) {
        free(s);
        return IDB_EARG;
    }
    rc = io->stat(io->ctx, path, &st); /* a named shard that is missing is corruption */
    rc = rc == -ENOENT ? IDB_ECORRUPT : rc ? idb_io_err(rc) : 0;
    if (rc == 0)
        rc = idb_its_open(path, NULL, 0, &s->its); /* its_io: the shard's own open + mmap */
    if (rc) {
        free(s);
        return rc;
    }
    s->number = number;
    atomic_init(&s->refs, 1);
    *out = s;
    return 0;
}

void idb_blobshard_ref(idb_blobshard *s)
{
    atomic_fetch_add_explicit(&s->refs, 1, memory_order_relaxed);
}

void idb_blobshard_unref(idb_blobshard *s)
{
    if (!s || atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) != 1)
        return;
    idb_its_close(s->its);
    free(s);
}

/* Frames first, first + step, ... of extent e into dst. @return 0 or < 0 */
static int read_frames(const idb_blobshard *s, const idb_extent *e, uint8_t *out, uint32_t first,
                       uint32_t step)
{
    idb_its_dctx *d = idb_its_dctx_new();
    uint8_t *tmp = NULL;
    int rc = d ? 0 : IDB_ENOMEM;

    if (rc == 0 && e->xf && !(tmp = malloc(IDB_BLOB_FRAME)))
        rc = IDB_ENOMEM;
    for (uint32_t i = first; rc == 0 && i < e->nblocks; i += step) {
        size_t want = e->len - (uint64_t)i * IDB_BLOB_FRAME;
        uint8_t *at = out + (uint64_t)i * IDB_BLOB_FRAME;

        if (want > IDB_BLOB_FRAME)
            want = IDB_BLOB_FRAME;
        if (idb_its_block_size(s->its, e->first + i) != want) {
            rc = IDB_ECORRUPT;
            break;
        }
        rc = idb_its_decode(s->its, d, e->first + i, e->xf ? tmp : at, want);
        if (rc == 0 && e->xf)
            untransform(at, tmp, want, e->xf);
    }
    free(tmp);
    idb_its_dctx_free(d);
    return rc;
}

typedef struct {
    const idb_blobshard *s;
    const idb_extent *e;
    uint8_t *out;
    uint32_t first, step;
    int rc;
} read_job;

static void *read_main(void *arg)
{
    read_job *j = arg;

    j->rc = read_frames(j->s, j->e, j->out, j->first, j->step);
    return NULL;
}

/* Decoder threads for an extent of n frames: one per 8 frames, at most IDB_BLOB_THREADS and
 * the online CPUs (a fixed cap; frames decode alone, into disjoint parts of dst). */
static uint32_t read_threads(uint32_t n)
{
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t t = n / 8;

    if (cpus < 1)
        cpus = 1;
    if (t > IDB_BLOB_THREADS)
        t = IDB_BLOB_THREADS;
    if (t > (uint32_t)cpus)
        t = (uint32_t)cpus;
    return t ? t : 1;
}

int idb_blobshard_read(const idb_blobshard *s, const idb_extent *e, void *dst)
{
    read_job jobs[IDB_BLOB_THREADS];
    pthread_t th[IDB_BLOB_THREADS];
    int started[IDB_BLOB_THREADS] = {0};
    uint32_t nt = read_threads(e->nblocks);
    int rc = 0;

    if (e->shard != s->number || (uint64_t)e->first + e->nblocks > idb_its_nblocks(s->its))
        return IDB_ECORRUPT;
    for (uint32_t w = 0; w < nt; w++)
        jobs[w] = (read_job){s, e, dst, w, nt, 0};
    for (uint32_t w = 1; w < nt; w++)
        started[w] = pthread_create(&th[w], NULL, read_main, &jobs[w]) == 0;
    for (uint32_t w = 1; w < nt; w++) { /* a thread that did not start: its share runs here */
        if (!started[w])
            read_main(&jobs[w]);
    }
    read_main(&jobs[0]);
    for (uint32_t w = 0; w < nt; w++) {
        if (w > 0 && started[w])
            pthread_join(th[w], NULL);
        if (rc == 0)
            rc = jobs[w].rc;
    }
    if (rc == 0 && idb_xxh64(dst, e->len, 0) != e->xxh64)
        rc = IDB_ECORRUPT;
    return rc == IDB_EARG ? IDB_ECORRUPT : rc;
}

/* ---- walks over row values ---- */

/* One tagged value at r: its extent (tag 5) into *e and 1, 0 for other tags, < 0 bad. */
static int next_val(idb_rd *r, idb_extent *e, const uint8_t **start)
{
    uint8_t tag;
    size_t n;
    const uint8_t *p;

    *start = r->p;
    tag = idb_rd_u8(r);
    switch (tag) {
    case IDB_RTAG_NULL:
        return r->bad ? IDB_ECORRUPT : 0;
    case IDB_RTAG_INT:
        idb_rd_uvarint(r);
        return r->bad ? IDB_ECORRUPT : 0;
    case IDB_RTAG_REAL:
        idb_rd_u64le(r);
        return r->bad ? IDB_ECORRUPT : 0;
    case IDB_RTAG_TEXT:
    case IDB_RTAG_BLOB:
        idb_rd_str(r, &n);
        return r->bad ? IDB_ECORRUPT : 0;
    case IDB_RTAG_EXTENT:
        p = idb_rd_str(r, &n);
        if (r->bad || idb_extent_decode(p, n, e) != 0)
            return IDB_ECORRUPT;
        return 1;
    default:
        return IDB_ECORRUPT;
    }
}

int idb_row_extents(const uint8_t *v, size_t n, idb_extent_cb cb, void *arg)
{
    idb_rd r = idb_rd_init(v, n);
    uint64_t version = idb_rd_uvarint(&r);

    if (r.bad)
        return IDB_ECORRUPT;
    if (version == 0)
        return 0; /* an index entry */
    while (idb_rd_left(&r)) {
        idb_extent e;
        const uint8_t *start;
        int rc = next_val(&r, &e, &start);

        if (rc == 1)
            rc = cb(arg, &e);
        if (rc)
            return rc;
    }
    return 0;
}

int idb_row_remap(const uint8_t *v, size_t n, idb_extent_map map, void *arg, idb_buf *out)
{
    idb_rd r = idb_rd_init(v, n);
    uint64_t version = idb_rd_uvarint(&r);

    out->len = 0;
    if (r.bad)
        return IDB_ECORRUPT;
    if (version == 0) {
        idb_buf_put(out, v, n);
        return out->failed ? IDB_ENOMEM : 0;
    }
    idb_buf_put_uvarint(out, version);
    while (idb_rd_left(&r)) {
        idb_extent e;
        const uint8_t *start;
        int rc = next_val(&r, &e, &start);

        if (rc < 0)
            return rc;
        if (rc == 0) {
            idb_buf_put(out, start, (size_t)(r.p - start));
            continue;
        }
        rc = map(arg, &e);
        if (rc)
            return rc;
        {
            idb_buf ref = {0};

            idb_extent_encode(&ref, &e);
            idb_buf_put_u8(out, IDB_RTAG_EXTENT);
            idb_buf_put_str(out, ref.p, ref.len);
            rc = ref.failed ? IDB_ENOMEM : 0;
            idb_buf_free(&ref);
            if (rc)
                return rc;
        }
    }
    return out->failed ? IDB_ENOMEM : 0;
}

uint64_t idb_blobshard_stored(const idb_blobshard *s)
{
    uint64_t total = 0;

    for (uint32_t i = 0; i < idb_its_nblocks(s->its); i++) {
        const void *f;
        size_t csize, usize;

        if (idb_its_frame(s->its, i, &f, &csize, &usize) == 0)
            total += csize;
    }
    return total;
}

/* ---- sets and deltas ---- */

int idb_xset_has(const idb_xset *s, const idb_extent *e)
{
    for (int i = 0; i < s->n; i++) {
        if (s->v[i].shard == e->shard && s->v[i].first == e->first)
            return 1;
    }
    return 0;
}

int idb_xset_add(idb_xset *s, const idb_extent *e)
{
    if (idb_xset_has(s, e))
        return 0;
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 4;
        idb_extent *v = realloc(s->v, (size_t)cap * sizeof(*v));

        if (!v)
            return IDB_ENOMEM;
        s->v = v;
        s->cap = cap;
    }
    s->v[s->n++] = *e;
    return 0;
}

static int xset_cb(void *arg, const idb_extent *e)
{
    return idb_xset_add(arg, e);
}

int idb_xset_add_row(idb_xset *s, const uint8_t *v, size_t n)
{
    return idb_row_extents(v, n, xset_cb, s);
}

void idb_xset_free(idb_xset *s)
{
    free(s->v);
    memset(s, 0, sizeof(*s));
}

int idb_bdeltas_add(idb_bdeltas *d, uint64_t shard, int64_t delta)
{
    for (int i = 0; i < d->n; i++) {
        if (d->v[i].shard == shard) {
            d->v[i].delta += delta;
            return 0;
        }
    }
    if (d->n == d->cap) {
        int cap = d->cap ? d->cap * 2 : 8;
        idb_bdelta *v = realloc(d->v, (size_t)cap * sizeof(*v));

        if (!v)
            return IDB_ENOMEM;
        d->v = v;
        d->cap = cap;
    }
    d->v[d->n++] = (idb_bdelta){shard, delta};
    return 0;
}

int64_t idb_bdeltas_get(const idb_bdeltas *d, uint64_t shard)
{
    for (int i = 0; i < d->n; i++) {
        if (d->v[i].shard == shard)
            return d->v[i].delta;
    }
    return 0;
}

void idb_bdeltas_free(idb_bdeltas *d)
{
    free(d->v);
    memset(d, 0, sizeof(*d));
}
