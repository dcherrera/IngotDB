/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_manifest.c
 * @brief Implementation of the manifest format, its install order and loading through CURRENT.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_manifest.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_hash.h"
#include "ingotdb.h"

static const char MAN_MAGIC[8] = {'I', 'D', 'B', 'M', 'A', 'N', '0', '1'};

#define MAN_VERSION 1u
#define MAN_MAX_FILE (64u << 20) /* a manifest bigger than this is not one */
#define MAN_MAX_COUNT (1u << 24)
#define CURRENT_MAX 64
#define LOAD_RETRIES 8

/* ---- memory ---- */

void idb_manifest_clear(idb_manifest *m)
{
    for (int i = 0; i < m->nsegs; i++) {
        free(m->segs[i].key_lo);
        free(m->segs[i].key_hi);
    }
    free(m->ids);
    free(m->schema);
    free(m->logs);
    free(m->segs);
    free(m->blobs);
    free(m->dicts);
    memset(m, 0, sizeof(*m));
}

static void *dup_mem(const void *p, size_t n)
{
    void *q = malloc(n ? n : 1);

    if (q && n)
        memcpy(q, p, n);
    return q;
}

int idb_manifest_copy(idb_manifest *dst, const idb_manifest *src)
{
    int ok = 1;

    *dst = *src;
    dst->ids = dup_mem(src->ids, (size_t)src->nids * sizeof(*src->ids));
    dst->schema = dup_mem(src->schema, src->nschema);
    dst->logs = dup_mem(src->logs, (size_t)src->nlogs * sizeof(*src->logs));
    dst->segs = calloc((size_t)src->nsegs + 1, sizeof(*src->segs));
    dst->blobs = dup_mem(src->blobs, (size_t)src->nblobs * sizeof(*src->blobs));
    dst->dicts = dup_mem(src->dicts, (size_t)src->ndicts * sizeof(*src->dicts));
    ok = dst->ids && dst->schema && dst->logs && dst->segs && dst->blobs && dst->dicts;
    for (int i = 0; ok && i < src->nsegs; i++) {
        dst->segs[i] = src->segs[i];
        dst->segs[i].key_lo = dup_mem(src->segs[i].key_lo, src->segs[i].nkey_lo);
        dst->segs[i].key_hi = dup_mem(src->segs[i].key_hi, src->segs[i].nkey_hi);
        ok = dst->segs[i].key_lo && dst->segs[i].key_hi;
        if (!ok) {
            free(dst->segs[i].key_lo);
            free(dst->segs[i].key_hi);
            dst->nsegs = i;
        }
    }
    if (ok)
        return 0;
    if (!dst->segs)
        dst->nsegs = 0;
    idb_manifest_clear(dst);
    return IDB_ENOMEM;
}

int idb_manifest_add_log(idb_manifest *m, uint64_t number, uint64_t first_seq, int state)
{
    idb_man_log *l = realloc(m->logs, (size_t)(m->nlogs + 1) * sizeof(*l));

    if (!l)
        return IDB_ENOMEM;
    m->logs = l;
    l[m->nlogs].number = number;
    l[m->nlogs].first_seq = first_seq;
    l[m->nlogs].state = state;
    m->nlogs++;
    return 0;
}

/* ---- encoding ---- */

void idb_manifest_encode(const idb_manifest *m, idb_buf *b)
{
    size_t start = b->len;

    idb_buf_put(b, MAN_MAGIC, sizeof MAN_MAGIC);
    idb_buf_put_u32le(b, MAN_VERSION);
    idb_buf_put_u32le(b, 0);
    idb_buf_put_u64le(b, m->gen);
    idb_buf_put_u64le(b, m->next_seq);
    idb_buf_put(b, m->origin, sizeof m->origin);
    idb_buf_put_u64le(b, m->epoch);
    idb_buf_put_u32le(b, (uint32_t)m->nids);
    for (int i = 0; i < m->nids; i++) {
        idb_buf_put_u64le(b, m->ids[i].table_id);
        idb_buf_put_u64le(b, (uint64_t)m->ids[i].last);
    }
    idb_buf_put_u32le(b, (uint32_t)m->nschema);
    idb_buf_put(b, m->schema, m->nschema);
    idb_buf_put_u32le(b, (uint32_t)m->nlogs);
    for (int i = 0; i < m->nlogs; i++) {
        idb_buf_put_u64le(b, m->logs[i].number);
        idb_buf_put_u64le(b, m->logs[i].first_seq);
        idb_buf_put_u8(b, (uint8_t)m->logs[i].state);
    }
    idb_buf_put_u32le(b, (uint32_t)m->nsegs);
    for (int i = 0; i < m->nsegs; i++) {
        const idb_man_seg *s = &m->segs[i];

        idb_buf_put_u64le(b, s->number);
        idb_buf_put_u32le(b, s->level);
        idb_buf_put_u64le(b, s->seq_lo);
        idb_buf_put_u64le(b, s->seq_hi);
        idb_buf_put_u32le(b, (uint32_t)s->nkey_lo);
        idb_buf_put(b, s->key_lo, s->nkey_lo);
        idb_buf_put_u32le(b, (uint32_t)s->nkey_hi);
        idb_buf_put(b, s->key_hi, s->nkey_hi);
        idb_buf_put_u64le(b, s->bytes);
        idb_buf_put_u64le(b, s->xxh64);
    }
    idb_buf_put_u32le(b, (uint32_t)m->nblobs);
    for (int i = 0; i < m->nblobs; i++) {
        idb_buf_put_u64le(b, m->blobs[i].number);
        idb_buf_put_u64le(b, m->blobs[i].bytes);
        idb_buf_put_u64le(b, m->blobs[i].live);
    }
    idb_buf_put_u32le(b, (uint32_t)m->ndicts);
    for (int i = 0; i < m->ndicts; i++) {
        idb_buf_put(b, m->dicts[i].sha256, sizeof m->dicts[i].sha256);
        idb_buf_put_u64le(b, m->dicts[i].bytes);
    }
    if (!b->failed)
        idb_buf_put_u64le(b, idb_xxh64(b->p + start, b->len - start, 0));
}

/* ---- decoding ---- */

/* A count, bounded by what the remaining bytes could hold at min_size bytes per entry. */
static int rd_count(idb_rd *r, size_t min_size)
{
    uint32_t n = idb_rd_u32le(r);

    if (r->bad || n > MAN_MAX_COUNT || (size_t)n * min_size > idb_rd_left(r)) {
        r->bad = 1;
        return 0;
    }
    return (int)n;
}

static void *rd_dup(idb_rd *r, size_t n)
{
    const uint8_t *p = idb_rd_bytes(r, n);

    return p ? dup_mem(p, n) : NULL;
}

static int decode_lists(idb_rd *r, idb_manifest *m)
{
    m->nlogs = rd_count(r, 17);
    m->logs = calloc((size_t)m->nlogs + 1, sizeof(*m->logs));
    if (!m->logs)
        return IDB_ENOMEM;
    for (int i = 0; i < m->nlogs; i++) {
        m->logs[i].number = idb_rd_u64le(r);
        m->logs[i].first_seq = idb_rd_u64le(r);
        m->logs[i].state = idb_rd_u8(r);
    }
    m->nsegs = rd_count(r, 52);
    m->segs = calloc((size_t)m->nsegs + 1, sizeof(*m->segs));
    if (!m->segs)
        return IDB_ENOMEM;
    for (int i = 0; i < m->nsegs && !r->bad; i++) {
        idb_man_seg *s = &m->segs[i];

        s->number = idb_rd_u64le(r);
        s->level = idb_rd_u32le(r);
        s->seq_lo = idb_rd_u64le(r);
        s->seq_hi = idb_rd_u64le(r);
        s->nkey_lo = idb_rd_u32le(r);
        s->key_lo = rd_dup(r, s->nkey_lo);
        s->nkey_hi = idb_rd_u32le(r);
        s->key_hi = rd_dup(r, s->nkey_hi);
        s->bytes = idb_rd_u64le(r);
        s->xxh64 = idb_rd_u64le(r);
        if (!r->bad && (!s->key_lo || !s->key_hi))
            return IDB_ENOMEM;
    }
    m->nblobs = rd_count(r, 24);
    m->blobs = calloc((size_t)m->nblobs + 1, sizeof(*m->blobs));
    if (!m->blobs)
        return IDB_ENOMEM;
    for (int i = 0; i < m->nblobs; i++) {
        m->blobs[i].number = idb_rd_u64le(r);
        m->blobs[i].bytes = idb_rd_u64le(r);
        m->blobs[i].live = idb_rd_u64le(r);
    }
    m->ndicts = rd_count(r, 40);
    m->dicts = calloc((size_t)m->ndicts + 1, sizeof(*m->dicts));
    if (!m->dicts)
        return IDB_ENOMEM;
    for (int i = 0; i < m->ndicts; i++) {
        const uint8_t *sha = idb_rd_bytes(r, 32);

        if (sha)
            memcpy(m->dicts[i].sha256, sha, 32);
        m->dicts[i].bytes = idb_rd_u64le(r);
    }
    return 0;
}

/* The structural rules of idb_manifest_decode beyond the bytes themselves. */
static int check_rules(const idb_manifest *m)
{
    if (m->gen < 1 || m->next_seq < 1 || m->nlogs < 1)
        return IDB_ECORRUPT;
    if (m->logs[0].first_seq != m->next_seq)
        return IDB_ECORRUPT;
    for (int i = 0; i < m->nlogs; i++) {
        int last = i == m->nlogs - 1;

        if (m->logs[i].state != (last ? IDB_LOG_ACTIVE : IDB_LOG_FROZEN))
            return IDB_ECORRUPT;
        if (m->logs[i].number < 1 || m->logs[i].number > 999999999u)
            return IDB_ECORRUPT;
        if (i && (m->logs[i].number <= m->logs[i - 1].number ||
                  m->logs[i].first_seq < m->logs[i - 1].first_seq))
            return IDB_ECORRUPT;
    }
    for (int i = 1; i < m->nids; i++) {
        if (m->ids[i].table_id <= m->ids[i - 1].table_id)
            return IDB_ECORRUPT;
    }
    return 0;
}

int idb_manifest_decode(const uint8_t *p, size_t n, idb_manifest *m)
{
    idb_rd r = idb_rd_init(p, n);
    int rc;

    memset(m, 0, sizeof(*m));
    if (n < sizeof MAN_MAGIC + 8 || memcmp(p, MAN_MAGIC, sizeof MAN_MAGIC) != 0)
        return IDB_ECORRUPT;
    if (idb_load_u64le(p + n - 8) != idb_xxh64(p, n - 8, 0))
        return IDB_ECORRUPT;
    r.end -= 8; /* the hash */
    idb_rd_bytes(&r, sizeof MAN_MAGIC);
    if (idb_rd_u32le(&r) != MAN_VERSION || idb_rd_u32le(&r) != 0)
        return IDB_ECORRUPT;
    m->gen = idb_rd_u64le(&r);
    m->next_seq = idb_rd_u64le(&r);
    {
        const uint8_t *o = idb_rd_bytes(&r, sizeof m->origin);

        if (o)
            memcpy(m->origin, o, sizeof m->origin);
    }
    m->epoch = idb_rd_u64le(&r);
    m->nids = rd_count(&r, 16);
    m->ids = calloc((size_t)m->nids + 1, sizeof(*m->ids));
    if (!m->ids)
        return IDB_ENOMEM;
    for (int i = 0; i < m->nids; i++) {
        m->ids[i].table_id = idb_rd_u64le(&r);
        m->ids[i].last = (int64_t)idb_rd_u64le(&r);
    }
    m->nschema = (size_t)rd_count(&r, 1);
    m->schema = rd_dup(&r, m->nschema);
    rc = r.bad ? IDB_ECORRUPT : m->schema ? 0 : IDB_ENOMEM;
    if (rc == 0)
        rc = decode_lists(&r, m);
    if (rc == 0 && (r.bad || idb_rd_left(&r) != 0))
        rc = IDB_ECORRUPT;
    if (rc == 0)
        rc = check_rules(m);
    if (rc)
        idb_manifest_clear(m);
    return rc;
}

/* ---- files ---- */

void idb_manifest_name(char *out, size_t cap, uint64_t gen)
{
    snprintf(out, cap, "MANIFEST-%06llu", (unsigned long long)gen);
}

static int join(char *out, size_t cap, const char *dir, const char *name, const char *suffix)
{
    int n = snprintf(out, cap, "%s/%s%s", dir, name, suffix);

    return n > 0 && (size_t)n < cap ? 0 : IDB_EARG;
}

/* Create path afresh (a stale one is replaced), write p[0..n), sync, close. @return 0 or -errno */
static int write_synced(const struct idb_io *io, const char *path, const void *p, size_t n,
                        int full)
{
    int fd, rc;

    io->unlink(io->ctx, path);
    fd = io->open(io->ctx, path, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600);
    if (fd < 0)
        return fd;
    rc = idb_io_pwrite_all(io, fd, p, n, 0);
    if (rc == 0)
        rc = full ? io->full_fsync(io->ctx, fd) : io->fsync(io->ctx, fd);
    io->close(io->ctx, fd);
    return rc;
}

int idb_manifest_install(const struct idb_io *io, const char *dir, const idb_manifest *m, int full)
{
    char name[48], tmp[1024], path[1024], text[64];
    idb_buf b = {0};
    int rc;

    idb_manifest_name(name, sizeof name, m->gen);
    if (join(tmp, sizeof tmp, dir, name, ".tmp") || join(path, sizeof path, dir, name, ""))
        return IDB_EARG;
    idb_manifest_encode(m, &b);
    if (b.failed) {
        idb_buf_free(&b);
        return IDB_ENOMEM;
    }
    rc = write_synced(io, tmp, b.p, b.len, full);
    idb_buf_free(&b);
    if (rc == 0)
        rc = io->rename(io->ctx, tmp, path);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, dir); /* MANIFEST-<gen> is named before CURRENT names it */
    if (rc)
        return idb_io_err(rc);
    snprintf(text, sizeof text, "%s\n", name);
    if (join(tmp, sizeof tmp, dir, "CURRENT", ".tmp") || join(path, sizeof path, dir, "CURRENT", ""))
        return IDB_EARG;
    rc = write_synced(io, tmp, text, strlen(text), full);
    if (rc == 0)
        rc = io->rename(io->ctx, tmp, path);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, dir);
    if (rc)
        return idb_io_err(rc);
    if (m->gen > IDB_MANIFEST_KEEP) {
        idb_manifest_name(name, sizeof name, m->gen - IDB_MANIFEST_KEEP);
        if (join(path, sizeof path, dir, name, "") == 0)
            io->unlink(io->ctx, path); /* no sync: a leftover old manifest is harmless */
    }
    return 0;
}

/* Parse CURRENT's text: exactly "MANIFEST-<gen>\n" as idb_manifest_name writes it. */
static int parse_current(const char *text, size_t n, uint64_t *gen)
{
    char want[48];
    unsigned long long g = 0;
    size_t i = 9;

    if (n < 16 || memcmp(text, "MANIFEST-", 9) != 0 || text[n - 1] != '\n')
        return IDB_ECORRUPT;
    for (; i < n - 1; i++) {
        if (text[i] < '0' || text[i] > '9' || g > 99999999999ull)
            return IDB_ECORRUPT;
        g = g * 10 + (unsigned long long)(text[i] - '0');
    }
    idb_manifest_name(want, sizeof want, g);
    if (g < 1 || strlen(want) != n - 1 || memcmp(want, text, n - 1) != 0)
        return IDB_ECORRUPT;
    *gen = g;
    return 0;
}

static int read_fd_all(const struct idb_io *io, int fd, uint64_t size, uint8_t **out)
{
    uint8_t *p;
    int rc;

    *out = NULL;
    if (size > MAN_MAX_FILE)
        return IDB_ECORRUPT;
    p = malloc(size ? (size_t)size : 1);
    if (!p)
        return IDB_ENOMEM;
    rc = idb_io_pread_all(io, fd, p, (size_t)size, 0);
    if (rc) {
        free(p);
        return idb_io_err(rc);
    }
    *out = p;
    return 0;
}

/* One attempt. @return 0, IDB_E*, or 1 = the manifest vanished (retry) */
static int load_once(const struct idb_io *io, const char *dir, idb_manifest *m, int *cur_fd,
                     idb_io_stat_t *cur_st)
{
    char path[1024], name[48], text[CURRENT_MAX + 1];
    idb_io_stat_t st;
    uint8_t *buf = NULL;
    uint64_t gen = 0;
    int fd, rc;

    if (join(path, sizeof path, dir, "CURRENT", ""))
        return IDB_EARG;
    fd = io->open(io->ctx, path, IDB_IO_RDONLY, 0);
    if (fd < 0)
        return fd == -ENOENT ? IDB_ECORRUPT : idb_io_err(fd);
    rc = io->fstat(io->ctx, fd, cur_st);
    if (rc == 0 && (cur_st->size < 1 || cur_st->size > CURRENT_MAX))
        rc = -EBADMSG;
    if (rc == 0)
        rc = idb_io_pread_all(io, fd, text, (size_t)cur_st->size, 0);
    if (rc) {
        io->close(io->ctx, fd);
        return rc == -EBADMSG ? IDB_ECORRUPT : idb_io_err(rc);
    }
    rc = parse_current(text, (size_t)cur_st->size, &gen);
    if (rc) {
        io->close(io->ctx, fd);
        return rc;
    }
    idb_manifest_name(name, sizeof name, gen);
    join(path, sizeof path, dir, name, "");
    {
        int mfd = io->open(io->ctx, path, IDB_IO_RDONLY, 0);

        if (mfd < 0) {
            io->close(io->ctx, fd);
            return mfd == -ENOENT ? 1 : idb_io_err(mfd);
        }
        rc = io->fstat(io->ctx, mfd, &st);
        rc = rc ? idb_io_err(rc) : read_fd_all(io, mfd, st.size, &buf);
        io->close(io->ctx, mfd);
    }
    if (rc == 0)
        rc = idb_manifest_decode(buf, (size_t)st.size, m);
    free(buf);
    if (rc == 0 && m->gen != gen) {
        idb_manifest_clear(m);
        rc = IDB_ECORRUPT;
    }
    if (rc) {
        io->close(io->ctx, fd);
        return rc;
    }
    *cur_fd = fd;
    return 0;
}

int idb_manifest_load(const struct idb_io *io, const char *dir, idb_manifest *m, int *cur_fd,
                      idb_io_stat_t *cur_st)
{
    char path[1024];

    *cur_fd = -1;
    memset(m, 0, sizeof(*m));
    if (join(path, sizeof path, dir, "CURRENT", ""))
        return IDB_EARG;
    for (int i = 0; i < LOAD_RETRIES; i++) {
        idb_io_stat_t before = {0}, now;
        int rc = load_once(io, dir, m, cur_fd, &before);

        if (rc <= 0) {
            *cur_st = before;
            return rc;
        }
        /* the manifest CURRENT named is gone: fine only if CURRENT moved on meanwhile */
        if (io->stat(io->ctx, path, &now) != 0 || (now.ino == before.ino && now.dev == before.dev))
            return IDB_ECORRUPT;
    }
    return IDB_ECORRUPT;
}
