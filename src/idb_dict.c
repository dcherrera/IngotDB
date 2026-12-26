/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_dict.c
 * @brief Implementation of table dictionaries (idb_dict.h): files under dict/, loading with a
 *        sha256 check, cutting a dictionary from records, and the replacement trial.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_dict.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ingotdb.h"

int idb_dict_path(char *out, size_t cap, const char *dir, const uint8_t sha[32])
{
    char hex[65];
    int n;

    for (int i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02x", sha[i]);
    n = snprintf(out, cap, "%s/dict/%s.dict", dir, hex);
    return n > 0 && (size_t)n < cap ? 0 : IDB_EARG;
}

int idb_dict_new(const void *content, size_t n, int max_level, idb_dict **out)
{
    idb_dict *d = calloc(1, sizeof(*d));
    int rc;

    *out = NULL;
    if (!d)
        return IDB_ENOMEM;
    rc = idb_its_dict_new(content, n, max_level, &d->its);
    if (rc) {
        free(d);
        return rc;
    }
    memcpy(d->sha, idb_its_dict_sha256(d->its), 32);
    d->bytes = n;
    atomic_init(&d->refs, 1);
    *out = d;
    return 0;
}

void idb_dict_ref(idb_dict *d)
{
    atomic_fetch_add_explicit(&d->refs, 1, memory_order_relaxed);
}

void idb_dict_unref(idb_dict *d)
{
    if (!d || atomic_fetch_sub_explicit(&d->refs, 1, memory_order_acq_rel) != 1)
        return;
    idb_its_dict_free(d->its);
    free(d);
}

int idb_dict_load(const struct idb_io *io, const char *dir, const uint8_t sha[32], size_t bytes,
                  int max_level, idb_dict **out)
{
    char path[1024];
    idb_io_stat_t st;
    uint8_t *buf = NULL, got[32];
    int fd, rc;

    *out = NULL;
    if (idb_dict_path(path, sizeof path, dir, sha) != 0)
        return IDB_EARG;
    fd = io->open(io->ctx, path, IDB_IO_RDONLY, 0);
    if (fd < 0)
        return fd == -ENOENT ? IDB_ECORRUPT : idb_io_err(fd);
    rc = io->fstat(io->ctx, fd, &st);
    if (rc == 0 && (st.size != bytes || bytes == 0 || bytes > IDB_ITS_DICT_MAX))
        rc = 1;
    if (rc == 0 && !(buf = malloc(bytes)))
        rc = -ENOMEM;
    if (rc == 0)
        rc = idb_io_pread_all(io, fd, buf, bytes, 0);
    io->close(io->ctx, fd);
    if (rc == 0) {
        idb_its_sha256(buf, bytes, got);
        rc = memcmp(got, sha, 32) == 0 ? 0 : 1;
    }
    if (rc == 0) {
        rc = idb_dict_new(buf, bytes, max_level, out);
        if (rc == IDB_EARG)
            rc = IDB_ECORRUPT;
    } else {
        rc = rc == 1 || rc == -EIO ? IDB_ECORRUPT : idb_io_err(rc);
    }
    free(buf);
    return rc;
}

int idb_dict_write(const struct idb_io *io, const char *dir, const void *content, size_t n,
                   uint8_t sha[32])
{
    char path[1024], tmp[1040], ddir[1024];
    idb_io_stat_t st;
    int fd, rc;

    idb_its_sha256(content, n, sha);
    if (idb_dict_path(path, sizeof path, dir, sha) != 0 ||
        snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp ||
        snprintf(ddir, sizeof ddir, "%s/dict", dir) >= (int)sizeof ddir)
        return IDB_EARG;
    rc = io->mkdir(io->ctx, ddir, 0700);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, dir); /* the new dict/ entry is durable */
    if (rc && rc != -EEXIST)
        return idb_io_err(rc);
    if (io->stat(io->ctx, path, &st) == 0 && st.size == n)
        return 0; /* written before (a crashed compaction's, or another table's) */
    io->unlink(io->ctx, tmp);
    fd = io->open(io->ctx, tmp, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600);
    if (fd < 0)
        return idb_io_err(fd);
    rc = idb_io_pwrite_all(io, fd, content, n, 0);
    if (rc == 0)
        rc = io->fsync(io->ctx, fd);
    io->close(io->ctx, fd);
    if (rc == 0)
        rc = io->rename(io->ctx, tmp, path);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, ddir);
    if (rc) {
        io->unlink(io->ctx, tmp);
        return idb_io_err(rc);
    }
    return 0;
}

uint64_t idb_dict_trial(const void *sample, size_t n, const idb_dict *dict)
{
    const uint8_t *p = sample;
    uint64_t total = 0;

    for (size_t off = 0; off < n; off += 65536u) {
        size_t len = n - off < 65536u ? n - off : 65536u;
        int64_t c = idb_its_trial(p + off, len, dict ? dict->its : NULL, 1);

        if (c <= 0)
            return 0;
        total += (uint64_t)c;
    }
    return total;
}

/* ---- samples ---- */

static void heap_swap(idb_dsamp_item *h, size_t a, size_t b)
{
    idb_dsamp_item x = h[a];

    h[a] = h[b];
    h[b] = x;
}

static void heap_down(idb_dsamp_item *h, size_t n, size_t i)
{
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;

        if (l < n && h[l].seq < h[m].seq)
            m = l;
        if (r < n && h[r].seq < h[m].seq)
            m = r;
        if (m == i)
            return;
        heap_swap(h, i, m);
        i = m;
    }
}

static void heap_pop(idb_dict_sample *s)
{
    s->held -= s->h[0].n;
    free(s->h[0].p);
    s->h[0] = s->h[--s->nh];
    heap_down(s->h, s->nh, 0);
}

int idb_dict_sample_add(idb_dict_sample *s, uint64_t seq, const uint8_t *key, size_t klen,
                        const uint8_t *val, size_t vlen)
{
    size_t n = klen + vlen, i;
    uint8_t *p;

    s->bytes += n;
    if (n == 0 || n > s->limit)
        return 0; /* whole records only */
    while (s->nh && s->held + n > s->limit && s->h[0].seq < seq)
        heap_pop(s);
    if (s->held + n > s->limit)
        return 0; /* older than everything kept */
    if (s->nh == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 64;
        idb_dsamp_item *h = realloc(s->h, cap * sizeof(*h));

        if (!h)
            return IDB_ENOMEM;
        s->h = h;
        s->cap = cap;
    }
    p = malloc(n);
    if (!p)
        return IDB_ENOMEM;
    memcpy(p, key, klen);
    if (vlen)
        memcpy(p + klen, val, vlen);
    i = s->nh++;
    s->h[i] = (idb_dsamp_item){seq, p, n};
    s->held += n;
    while (i > 0 && s->h[(i - 1) / 2].seq > s->h[i].seq) {
        heap_swap(s->h, i, (i - 1) / 2);
        i = (i - 1) / 2;
    }
    return 0;
}

static int by_seq(const void *a, const void *b)
{
    const idb_dsamp_item *x = a, *y = b;

    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

int idb_dict_sample_content(const idb_dict_sample *s, idb_buf *out)
{
    idb_dsamp_item *v = s->nh ? malloc(s->nh * sizeof(*v)) : NULL;

    out->len = 0;
    if (s->nh && !v)
        return IDB_ENOMEM;
    if (s->nh) {
        memcpy(v, s->h, s->nh * sizeof(*v));
        qsort(v, s->nh, sizeof(*v), by_seq);
    }
    for (size_t i = 0; i < s->nh; i++)
        idb_buf_put(out, v[i].p, v[i].n);
    free(v);
    return out->failed ? IDB_ENOMEM : 0;
}

void idb_dict_sample_free(idb_dict_sample *s)
{
    for (size_t i = 0; i < s->nh; i++)
        free(s->h[i].p);
    free(s->h);
    memset(s, 0, sizeof(*s));
}
