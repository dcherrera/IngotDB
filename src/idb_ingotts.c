/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_ingotts.c
 * @brief Implementation of the IngotTS seam: segment shards through IngotTS v2's public API
 *        (its_shard_create/add/seal/open/decode, its_enc, its_zstd_ctx).
 *
 * @status Complete
 * @issues IngotTS's own file I/O bypasses idb_io (see idb_ingotts.h).
 * @todo None
 */
#include "idb_ingotts.h"

#include <stdlib.h>

#include "ingot/ingotts/ingotts.h"
#include "ingotdb.h"

struct idb_its_writer {
    its_wshard *w;
    its_enc *enc;
    size_t enc_max; /* the largest block enc takes */
};

struct idb_its_reader {
    its_shard *s;
    uint32_t n;
};

struct idb_its_dctx {
    its_zstd_ctx *z;
};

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

int idb_its_create(const char *path, uint32_t block_target, idb_its_writer **out)
{
    idb_its_writer *w = calloc(1, sizeof(*w));
    int rc;

    *out = NULL;
    if (!w)
        return IDB_ENOMEM;
    rc = its_shard_create(path, ITS_SEP_NONE, NULL, block_target, &w->w);
    if (rc) {
        free(w);
        return write_err(rc);
    }
    *out = w;
    return 0;
}

int idb_its_add(idb_its_writer *w, const void *src, size_t len)
{
    if (len == 0 || len > IDB_ITS_BLOCK_MAX)
        return IDB_EARG;
    if (len > w->enc_max) { /* sized to the largest block so far (most are ~16 KiB) */
        size_t max = len < (64u << 10) ? (64u << 10) : len;

        its_enc_free(w->enc);
        w->enc = its_enc_new(ITS_LEVEL_FAST, max);
        w->enc_max = w->enc ? max : 0;
        if (!w->enc)
            return IDB_ENOMEM;
    }
    return write_err(its_shard_add(w->w, w->enc, src, len, ITS_LEVEL_FAST, ITS_SYNC_NONE, NULL,
                                   NULL));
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

int idb_its_open(const char *path, idb_its_reader **out)
{
    idb_its_reader *r = calloc(1, sizeof(*r));
    its_shard_meta m;
    int rc;

    *out = NULL;
    if (!r)
        return IDB_ENOMEM;
    rc = its_shard_open(path, NULL, 0, &r->s, NULL, 0);
    if (rc) {
        free(r);
        return read_err(rc);
    }
    its_shard_info(r->s, &m);
    if (m.major != 2 || m.sep != ITS_SEP_NONE || m.dict_kind != ITS_DICT_NONE) {
        its_shard_close(r->s);
        free(r);
        return IDB_ECORRUPT; /* not a segment this version writes */
    }
    r->n = m.n_blocks;
    *out = r;
    return 0;
}

uint32_t idb_its_nblocks(const idb_its_reader *r)
{
    return r->n;
}

size_t idb_its_block_size(const idb_its_reader *r, uint32_t i)
{
    its_block_ref b;

    return its_shard_block(r->s, i, &b) == 0 ? b.usize : 0;
}

int idb_its_decode(const idb_its_reader *r, idb_its_dctx *d, uint32_t i, void *dst, size_t cap)
{
    int rc = its_shard_decode(r->s, d->z, i, dst, cap);

    return rc == ITS_EARG || rc == ITS_EDST ? IDB_EARG : read_err(rc);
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
