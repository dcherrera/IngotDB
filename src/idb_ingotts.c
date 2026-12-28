/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_ingotts.c
 * @brief Implementation of the IngotTS seam: shards through IngotTS v2's public API
 *        (its_shard_create_io/add/append/seal/open_io/block/decode, its_block_decode, its_enc,
 *        its_dict, its_zstd_ctx), with IngotTS's its_io mapped onto idb_io.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_ingotts.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "idb_io.h"
#include "ingot/ingotts/ingotts.h"
#include "ingotdb.h"

/* its_io over idb_io. Each writer and reader holds one, so it outlives its shard. */
typedef struct {
    its_io its; /* its.ctx = this */
    const struct idb_io *io;
    int full;   /* fsync and fdatasync are full_fsync */
    int gone;   /* a read-only open found no file */
} idb_its_io;

struct idb_its_writer {
    idb_its_io io;
    its_wshard *w;
    its_enc *enc;
    size_t enc_max; /* the largest block enc takes */
    int level;
};

struct idb_its_reader {
    idb_its_io io;
    its_shard *s;
    uint32_t n;
    int has_dict;
    uint8_t dict[32];
};

struct idb_its_dctx {
    its_zstd_ctx *z;
};

struct idb_its_dict {
    its_dict *d;
};

/* IngotTS opens with O_RDONLY (a sealed shard, or the parent directory it syncs after a
 * create), O_RDWR (reopen) or O_RDWR | O_CREAT | O_EXCL (create); any other flag is refused so
 * a new one can't be dropped unseen. A directory is opened as one (IDB_IO_DIR). */
static int io_open(void *ctx, const char *path, int flags, int mode)
{
    idb_its_io *x = ctx;
    int acc = flags & O_ACCMODE, fd;
    uint32_t f = 0;

    (void)mode; /* new shards are 0600, like the store's other files */
    if (flags & ~(O_ACCMODE | O_CREAT | O_EXCL))
        return -EINVAL;
    if (acc == O_RDONLY) {
        idb_io_stat_t st;
        int rc = x->io->stat(x->io->ctx, path, &st);

        if (rc < 0) {
            x->gone |= rc == -ENOENT;
            return rc;
        }
        f = S_ISDIR(st.mode) ? IDB_IO_DIR : IDB_IO_RDONLY;
    } else {
        f = IDB_IO_RDWR;
    }
    f |= (flags & O_CREAT ? IDB_IO_CREATE : 0u) | (flags & O_EXCL ? IDB_IO_EXCL : 0u);
    fd = x->io->open(x->io->ctx, path, f, 0600);
    x->gone |= acc == O_RDONLY && fd == -ENOENT;
    return fd;
}

static int io_close(void *ctx, int fd)
{
    const idb_its_io *x = ctx;

    return x->io->close(x->io->ctx, fd);
}

static int64_t io_pwrite(void *ctx, int fd, const void *buf, size_t len, uint64_t off)
{
    const idb_its_io *x = ctx;

    return (int64_t)x->io->pwrite(x->io->ctx, fd, buf, len, off);
}

static int io_fsync(void *ctx, int fd)
{
    const idb_its_io *x = ctx;

    return x->full ? x->io->full_fsync(x->io->ctx, fd) : x->io->fsync(x->io->ctx, fd);
}

static int io_fdatasync(void *ctx, int fd)
{
    const idb_its_io *x = ctx;

    return x->full ? x->io->full_fsync(x->io->ctx, fd) : x->io->fdatasync(x->io->ctx, fd);
}

static int io_ftruncate(void *ctx, int fd, uint64_t len)
{
    const idb_its_io *x = ctx;

    return x->io->ftruncate(x->io->ctx, fd, len);
}

static int io_fsize(void *ctx, int fd, uint64_t *size)
{
    const idb_its_io *x = ctx;
    idb_io_stat_t st;
    int rc = x->io->fstat(x->io->ctx, fd, &st);

    if (rc == 0)
        *size = st.size;
    return rc;
}

static int io_mmap_ro(void *ctx, int fd, size_t len, const void **out)
{
    const idb_its_io *x = ctx;

    return x->io->mmap(x->io->ctx, fd, len, out);
}

static int io_munmap(void *ctx, const void *addr, size_t len)
{
    const idb_its_io *x = ctx;

    return x->io->munmap(x->io->ctx, addr, len);
}

static int io_unlink(void *ctx, const char *path)
{
    const idb_its_io *x = ctx;

    return x->io->unlink(x->io->ctx, path);
}

static void io_init(idb_its_io *x, const struct idb_io *io, int full)
{
    x->its = (its_io){.ctx = x,
                      .open = io_open,
                      .close = io_close,
                      .pwrite = io_pwrite,
                      .fsync = io_fsync,
                      .fdatasync = io_fdatasync,
                      .ftruncate = io_ftruncate,
                      .fsize = io_fsize,
                      .mmap_ro = io_mmap_ro,
                      .munmap = io_munmap,
                      .unlink = io_unlink};
    x->io = io ? io : idb_io_posix();
    x->full = full;
    x->gone = 0;
}

static int write_err(int rc)
{
    switch (rc) {
    case ITS_OK:
        return 0;
    case ITS_ENOMEM:
        return IDB_ENOMEM;
    case ITS_EARG:
    case ITS_ETOOBIG:
        return IDB_EARG;
    default:
        return IDB_EIO;
    }
}

static int read_err(int rc)
{
    return rc == ITS_OK ? 0 : rc == ITS_EIO ? IDB_EIO : rc == ITS_ENOMEM ? IDB_ENOMEM
                                                                          : IDB_ECORRUPT;
}

void idb_its_sha256(const void *buf, size_t len, uint8_t out[32])
{
    its_sha256(buf, len, out);
}

int idb_its_dict_new(const void *buf, size_t len, int max_level, idb_its_dict **out)
{
    idb_its_dict *d = calloc(1, sizeof(*d));
    int rc;

    *out = NULL;
    if (!d)
        return IDB_ENOMEM;
    rc = its_dict_new(buf, len, ITS_DICT_RAW, max_level, &d->d);
    if (rc) {
        free(d);
        return rc == ITS_ENOMEM ? IDB_ENOMEM : IDB_EARG;
    }
    *out = d;
    return 0;
}

const uint8_t *idb_its_dict_sha256(const idb_its_dict *d)
{
    return its_dict_sha256(d->d);
}

void idb_its_dict_free(idb_its_dict *d)
{
    if (!d)
        return;
    its_dict_free(d->d);
    free(d);
}

int idb_its_create(const char *path, uint32_t block_target, const idb_its_dict *dict, int level,
                   const struct idb_io *io, int full_sync, idb_its_writer **out)
{
    idb_its_writer *w = calloc(1, sizeof(*w));
    int rc;

    *out = NULL;
    if (!w)
        return IDB_ENOMEM;
    if (level != ITS_LEVEL_FAST && level != ITS_LEVEL_HIGH) {
        free(w);
        return IDB_EARG;
    }
    w->level = level;
    io_init(&w->io, io, full_sync);
    rc = its_shard_create_io(path, ITS_SEP_NONE, dict ? dict->d : NULL, block_target, &w->io.its,
                             &w->w);
    if (rc) {
        free(w);
        return write_err(rc);
    }
    *out = w;
    return 0;
}

int idb_its_add(idb_its_writer *w, const void *src, size_t len, uint64_t *off, uint32_t *csize)
{
    if (len == 0 || len > IDB_ITS_BLOCK_MAX)
        return IDB_EARG;
    if (len > w->enc_max) { /* sized to the largest block so far (most are 16 KiB - 1 MiB) */
        size_t max = len < (64u << 10) ? (64u << 10) : len;

        its_enc_free(w->enc);
        w->enc = its_enc_new(w->level, max);
        w->enc_max = w->enc ? max : 0;
        if (!w->enc)
            return IDB_ENOMEM;
    }
    return write_err(its_shard_add(w->w, w->enc, src, len, w->level, ITS_SYNC_NONE, off, csize));
}

int idb_its_append_frame(idb_its_writer *w, const void *frame, size_t csize, uint32_t usize,
                         uint64_t *off)
{
    int rc = its_shard_append(w->w, frame, csize, usize, 0, ITS_SYNC_NONE, off);

    return rc == ITS_EFRAME || rc == ITS_EDICT_MISSING || rc == ITS_EDICT_WRONG ? IDB_ECORRUPT
                                                                                 : write_err(rc);
}

int idb_its_seal(idb_its_writer *w)
{
    int rc = write_err(its_shard_seal(w->w));

    its_enc_free(w->enc);
    free(w);
    return rc;
}

void idb_its_abandon(idb_its_writer *w)
{
    if (!w)
        return;
    its_shard_abandon(w->w);
    its_enc_free(w->enc);
    free(w);
}

int idb_its_open(const char *path, const idb_its_dict *const *dicts, int n,
                 const struct idb_io *io, idb_its_reader **out)
{
    idb_its_reader *r = calloc(1, sizeof(*r));
    its_dict *ds[64];
    its_shard_meta m;
    int rc;

    *out = NULL;
    if (!r || n < 0 || n > 64) {
        free(r);
        return r ? IDB_EARG : IDB_ENOMEM;
    }
    for (int i = 0; i < n; i++)
        ds[i] = dicts[i]->d;
    io_init(&r->io, io, 0);
    rc = its_shard_open_io(path, ds, n, &r->io.its, &r->s, NULL, 0);
    if (rc) {
        /* gone since the caller's check: a seal or compaction installed and cleanup unlinked it */
        rc = r->io.gone ? IDB_ECORRUPT : read_err(rc);
        free(r);
        return rc;
    }
    its_shard_info(r->s, &m);
    if (m.major != 2 || m.sep != ITS_SEP_NONE ||
        (m.dict_kind != ITS_DICT_NONE && m.dict_kind != ITS_DICT_RAW)) {
        its_shard_close(r->s);
        free(r);
        return IDB_ECORRUPT; /* not a shard this version writes */
    }
    r->n = m.n_blocks;
    r->has_dict = m.dict_kind == ITS_DICT_RAW;
    if (r->has_dict)
        memcpy(r->dict, m.dict_sha256, 32);
    *out = r;
    return 0;
}

uint32_t idb_its_nblocks(const idb_its_reader *r)
{
    return r->n;
}

int idb_its_dict_of(const idb_its_reader *r, uint8_t sha[32])
{
    if (r->has_dict)
        memcpy(sha, r->dict, 32);
    return r->has_dict;
}

size_t idb_its_block_size(const idb_its_reader *r, uint32_t i)
{
    its_block_ref b;

    return its_shard_block(r->s, i, &b) == 0 ? b.usize : 0;
}

int idb_its_frame(const idb_its_reader *r, uint32_t i, const void **frame, size_t *csize,
                  size_t *usize)
{
    its_block_ref b;

    if (its_shard_block(r->s, i, &b) != 0)
        return IDB_EARG;
    *frame = b.frame;
    *csize = b.csize;
    *usize = b.usize;
    return 0;
}

int idb_its_decode(const idb_its_reader *r, idb_its_dctx *d, uint32_t i, void *dst, size_t cap)
{
    int rc = its_shard_decode(r->s, d->z, i, dst, cap);

    return rc == ITS_EARG || rc == ITS_EDST ? IDB_EARG : read_err(rc);
}

int idb_its_decode_frame(idb_its_dctx *d, const void *src, size_t csize, void *dst, size_t usize)
{
    int rc = its_block_decode(d->z, src, csize, NULL, dst, usize);

    return rc == ITS_EARG ? IDB_EARG : read_err(rc);
}

void idb_its_close(idb_its_reader *r)
{
    if (!r)
        return;
    its_shard_close(r->s);
    free(r);
}

idb_its_dctx *idb_its_dctx_new(void)
{
    idb_its_dctx *d = calloc(1, sizeof(*d));

    if (d && !(d->z = its_zstd_ctx_new())) {
        free(d);
        d = NULL;
    }
    return d;
}

void idb_its_dctx_free(idb_its_dctx *d)
{
    if (!d)
        return;
    its_zstd_ctx_free(d->z);
    free(d);
}

int64_t idb_its_trial(const void *src, size_t len, const idb_its_dict *dict, int level)
{
    its_enc *e = len ? its_enc_new(level, len) : NULL;
    size_t cap = its_enc_bound(len);
    void *dst = e ? malloc(cap) : NULL;
    int64_t n = IDB_ENOMEM;

    if (len == 0 || len > IDB_ITS_BLOCK_MAX)
        n = IDB_EARG;
    else if (dst)
        n = its_enc_block(e, src, len, dict ? dict->d : NULL, level, dst, cap);
    free(dst);
    its_enc_free(e);
    return n > 0 ? n : n == IDB_ENOMEM || n == IDB_EARG ? n : IDB_EARG;
}
