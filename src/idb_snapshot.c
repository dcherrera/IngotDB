/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_snapshot.c
 * @brief Implementation of idb_snapshot_copy: a consistent copy of a live store (spec §13,
 *        export_session's backup use) while writers keep committing.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * How it stays consistent: SEAL and COMPACT are held for the copy (with the handle's own
 * sealer and compactor threads kept out by their mutexes), so no named file is unlinked or
 * replaced meanwhile; writers only append to the active log. The copy is the manifest as this
 * handle last loaded it, every file it names, the frozen logs whole, the active log up to the
 * end of the last transaction this handle read, and the commit blob shards those logs name;
 * CURRENT goes last. The copy is the store as of that last transaction. Every file and
 * directory of the copy is synced.
 */
#include "idb_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_file.h"

#define COPY_CHUNK (1u << 20)

/* Copy src[0..len) (len UINT64_MAX = the whole file) to dst (created), synced. */
static int copy_file(const struct idb_io *io, const char *src, const char *dst, uint64_t len)
{
    uint8_t *buf = malloc(COPY_CHUNK);
    idb_io_stat_t st;
    int in = io->open(io->ctx, src, IDB_IO_RDONLY, 0), out = -1, rc = buf ? 0 : -ENOMEM;

    if (in < 0)
        rc = in;
    if (rc == 0)
        rc = io->fstat(io->ctx, in, &st);
    if (rc == 0 && len == UINT64_MAX)
        len = st.size;
    if (rc == 0 && len > st.size)
        rc = -EIO;
    if (rc == 0) {
        out = io->open(io->ctx, dst, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600);
        rc = out < 0 ? out : 0;
    }
    for (uint64_t off = 0; rc == 0 && off < len; off += COPY_CHUNK) {
        size_t n = len - off < COPY_CHUNK ? (size_t)(len - off) : COPY_CHUNK;

        rc = idb_io_pread_all(io, in, buf, n, off);
        if (rc == 0)
            rc = idb_io_pwrite_all(io, out, buf, n, off);
    }
    if (rc == 0)
        rc = io->fsync(io->ctx, out);
    if (in >= 0)
        io->close(io->ctx, in);
    if (out >= 0)
        io->close(io->ctx, out);
    free(buf);
    return rc ? (rc == -ENOENT ? IDB_ECORRUPT : idb_io_err(rc)) : 0;
}

static int write_file(const struct idb_io *io, const char *path, const void *p, size_t n)
{
    int fd = io->open(io->ctx, path, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600), rc;

    if (fd < 0)
        return idb_io_err(fd);
    rc = idb_io_pwrite_all(io, fd, p, n, 0);
    if (rc == 0)
        rc = io->fsync(io->ctx, fd);
    io->close(io->ctx, fd);
    return rc ? idb_io_err(rc) : 0;
}

typedef struct {
    const struct idb_io *io;
    const char *from, *to;
} copier;

static int cp(const copier *c, const char *rel, uint64_t len)
{
    char a[1100], b[1100];

    if (snprintf(a, sizeof a, "%s/%s", c->from, rel) >= (int)sizeof a ||
        snprintf(b, sizeof b, "%s/%s", c->to, rel) >= (int)sizeof b)
        return IDB_EARG;
    return copy_file(c->io, a, b, len);
}

/* rel of a store path built by a path helper for dir `from` */
static const char *rel_of(const char *path, const char *from)
{
    size_t n = strlen(from);

    return strncmp(path, from, n) == 0 && path[n] == '/' ? path + n + 1 : NULL;
}

static int copy_named(const copier *c, const idb_manifest *m, const idb_log_slot *logs,
                      int nlogs, uint64_t last_seq)
{
    char path[1024];
    const char *rel;
    int rc = cp(c, "STORE", UINT64_MAX);

    for (int i = 0; rc == 0 && i < m->nsegs; i++) {
        rc = idb_seg_path(path, sizeof path, c->from, m->segs[i].number);
        rc = rc ? rc : (rel = rel_of(path, c->from)) ? cp(c, rel, UINT64_MAX) : IDB_EARG;
    }
    for (int i = 0; rc == 0 && i < m->nblobs; i++) {
        rc = idb_blob_path(path, sizeof path, c->from, m->blobs[i].number);
        rc = rc ? rc : (rel = rel_of(path, c->from)) ? cp(c, rel, UINT64_MAX) : IDB_EARG;
    }
    for (int i = 0; rc == 0 && i < m->ndicts; i++) {
        rc = idb_dict_path(path, sizeof path, c->from, m->dicts[i].sha256);
        rc = rc ? rc : (rel = rel_of(path, c->from)) ? cp(c, rel, UINT64_MAX) : IDB_EARG;
    }
    for (uint64_t s = m->next_seq; rc == 0 && s <= last_seq; s++) { /* the logs' commit shards */
        idb_io_stat_t st;

        rc = idb_blob_path(path, sizeof path, c->from, s);
        if (rc == 0 && c->io->stat(c->io->ctx, path, &st) == 0)
            rc = (rel = rel_of(path, c->from)) ? cp(c, rel, UINT64_MAX) : IDB_EARG;
    }
    for (int i = 0; rc == 0 && i < nlogs; i++) {
        rc = idb_log_path(path, sizeof path, c->from, logs[i].number);
        rc = rc ? rc
                : (rel = rel_of(path, c->from))
                      ? cp(c, rel, logs[i].frozen ? UINT64_MAX : logs[i].end)
                      : IDB_EARG;
    }
    return rc;
}

static int make_dirs(const struct idb_io *io, const char *dst)
{
    static const char *const subs[] = {"seg", "blob", "dict", "log"};
    char path[1100];
    int rc = io->mkdir(io->ctx, dst, 0700);

    if (rc)
        return rc == -EEXIST ? IDB_EEXIST : idb_io_err(rc);
    for (int i = 0; i < 4; i++) {
        if (snprintf(path, sizeof path, "%s/%s", dst, subs[i]) >= (int)sizeof path)
            return IDB_EARG;
        rc = io->mkdir(io->ctx, path, 0700);
        if (rc)
            return idb_io_err(rc);
    }
    return 0;
}

static int sync_dirs(const struct idb_io *io, const char *dst)
{
    static const char *const subs[] = {"seg", "blob", "dict", "log"};
    char path[1100];

    for (int i = 0; i < 4; i++) {
        if (snprintf(path, sizeof path, "%s/%s", dst, subs[i]) >= (int)sizeof path)
            return IDB_EARG;
        if (io->sync_dir(io->ctx, path) != 0)
            return IDB_EIO;
    }
    return io->sync_dir(io->ctx, dst) == 0 ? 0 : IDB_EIO;
}

/* SEAL and COMPACT for the copy: this handle's (and its threads' mutexes), or opened. */
static int hold(idb *db, int which, int *fd, int *opened)
{
    int64_t deadline = idb_lock_deadline(db->lock_timeout_ms);

    *opened = 0;
    *fd = db->lock_fd[which];
    if (*fd < 0) { /* a read-only handle: the store's lock files exist (writers made them) */
        char path[1100];

        if (snprintf(path, sizeof path, "%s/%s", db->dir, idb_lock_name(which)) >=
            (int)sizeof path)
            return IDB_EARG;
        *fd = db->io->open(db->io->ctx, path, IDB_IO_RDONLY, 0);
        if (*fd < 0)
            return *fd == -ENOENT ? 0 : idb_io_err(*fd); /* never written to: nothing moves */
        *opened = 1;
    }
    return idb_lock_take(db->io, *fd, deadline);
}

static void unhold(idb *db, int fd, int opened)
{
    if (fd < 0)
        return;
    idb_lock_release(db->io, fd);
    if (opened)
        db->io->close(db->io->ctx, fd);
}

int idb_snapshot_copy(idb *db, const char *dst_dir)
{
    int sfd = -1, cfd = -1, sopen = 0, copen = 0, nlogs = 0, rc;
    idb_manifest m = {0};
    idb_log_slot *logs = NULL;
    uint64_t last_seq = 0;
    copier c;

    if (!db || !dst_dir)
        return IDB_EARG;
    c = (copier){db->io, db->dir, dst_dir};
    pthread_mutex_lock(&db->sealmu);
    pthread_mutex_lock(&db->compactmu);
    rc = hold(db, IDB_LOCK_SEAL, &sfd, &sopen);
    if (rc == 0)
        rc = hold(db, IDB_LOCK_COMPACT, &cfd, &copen);
    if (rc == 0)
        rc = idb_refresh(db, 0);
    if (rc == 0) {
        pthread_mutex_lock(&db->rmu);
        rc = idb_manifest_copy(&m, &db->man);
        logs = malloc((size_t)db->nlogs * sizeof(*logs) + 1);
        if (rc == 0 && !logs)
            rc = IDB_ENOMEM;
        if (rc == 0) {
            memcpy(logs, db->logs, (size_t)db->nlogs * sizeof(*logs));
            nlogs = db->nlogs;
            last_seq = db->last_seq;
        }
        pthread_mutex_unlock(&db->rmu);
    }
    if (rc == 0)
        rc = make_dirs(db->io, dst_dir);
    if (rc == 0)
        rc = copy_named(&c, &m, logs, nlogs, last_seq);
    if (rc == 0) { /* the manifest, then CURRENT naming it */
        idb_buf b = {0};
        char name[64], path[1100];

        idb_manifest_encode(&m, &b);
        idb_manifest_name(name, sizeof name, m.gen);
        rc = b.failed || snprintf(path, sizeof path, "%s/%s", dst_dir, name) >= (int)sizeof path
                 ? IDB_ENOMEM
                 : write_file(db->io, path, b.p, b.len);
        if (rc == 0)
            rc = sync_dirs(db->io, dst_dir);
        if (rc == 0 && snprintf(path, sizeof path, "%s/CURRENT", dst_dir) < (int)sizeof path) {
            size_t n = strlen(name);

            name[n] = '\n';
            rc = write_file(db->io, path, name, n + 1);
        }
        if (rc == 0)
            rc = db->io->sync_dir(db->io->ctx, dst_dir) == 0 ? 0 : IDB_EIO;
        idb_buf_free(&b);
    }
    unhold(db, cfd, copen);
    unhold(db, sfd, sopen);
    pthread_mutex_unlock(&db->compactmu);
    pthread_mutex_unlock(&db->sealmu);
    idb_manifest_clear(&m);
    free(logs);
    return rc;
}
