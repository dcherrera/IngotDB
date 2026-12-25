/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_refresh.c
 * @brief Implementation of refresh (spec §9.2) and write catch-up (§8.1 step 2): stat stamps,
 *        manifest reload, log-tail reads; and the log freeze a commit triggers (new log +
 *        manifest install, §9.3 step 1).
 *
 * @status Complete for stores without segments (sealing is Phase 4: frozen logs are kept and
 *         replayed until then).
 * @issues None
 * @todo None
 *
 * Cost when nothing changed: one stat of CURRENT and one fstat of the active log. CURRENT's
 * (dev, ino) is compared with the pinned fd's (idb_manifest_load), so a replaced CURRENT is
 * always seen, even when the new inode would reuse a freed number within the file system's
 * timestamp granularity.
 *
 * Why a commit and a refresh never apply one transaction twice: both run under rmu, and both
 * apply only a transaction whose seq is last_seq + 1 (the log scan expects exactly that seq; a
 * commit skips its apply when a reader thread's refresh read its frames first).
 */
#include "idb_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int path_in(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s/%s", dir, name);

    return n > 0 && (size_t)n < cap ? 0 : IDB_EARG;
}

static int apply_cb(void *arg, const idb_log_txn *txn)
{
    idb *db = arg;
    int rc;

    pthread_rwlock_wrlock(&db->rw);
    rc = txn->seq == db->last_seq + 1 ? idb_apply_txn(db, txn) : IDB_ECORRUPT;
    pthread_rwlock_unlock(&db->rw);
    return rc == IDB_ENOMEM ? rc : rc ? IDB_ECORRUPT : 0;
}

/* ---- the manifest ---- */

/* 1 when CURRENT is not the file this handle pinned (or nothing is pinned yet). */
static int current_moved(idb *db, int *rc)
{
    char path[1024];
    idb_io_stat_t st;
    int r;

    *rc = 0;
    if (db->cur_fd < 0)
        return 1;
    if (path_in(path, sizeof path, db->dir, "CURRENT") != 0) {
        *rc = IDB_EARG;
        return 0;
    }
    r = db->io->stat(db->io->ctx, path, &st);
    if (r) {
        *rc = r == -ENOENT ? IDB_ECORRUPT : idb_io_err(r);
        return 0;
    }
    return st.dev != db->cur_st.dev || st.ino != db->cur_st.ino || st.size != db->cur_st.size ||
           st.mtime_ns != db->cur_st.mtime_ns;
}

/* The first manifest a handle loads: its checkpoint becomes the store state. */
static int adopt_checkpoint(idb *db, const idb_manifest *m)
{
    idb_schema *s;
    int rc = idb_schema_decode(m->schema, m->nschema, &s);

    if (rc)
        return rc == IDB_ENOMEM ? rc : IDB_ECORRUPT;
    for (int i = 0; i < m->nids && rc == 0; i++) {
        const idb_stable *t = idb_schema_table_by_id(s, m->ids[i].table_id);

        rc = t && (t->flags & IDB_KEY_AUTO) ? idb_counter_set(&db->counters, m->ids[i].table_id,
                                                              m->ids[i].last)
                                            : IDB_ECORRUPT;
    }
    if (rc) {
        idb_schema_free(s);
        return rc;
    }
    idb_schema_free(db->schema);
    db->schema = s;
    db->last_seq = m->next_seq - 1;
    return 0;
}

/* Fit the logs of a newer manifest m to the slots read so far: every slot keeps its log (logs
 * are only dropped once sealing exists), an active log may become frozen, new logs follow. */
static int merge_logs(idb *db, const idb_manifest *m)
{
    idb_log_slot *slots;

    if (m->nlogs < db->nlogs)
        return IDB_ECORRUPT;
    for (int i = 0; i < db->nlogs; i++) {
        const idb_man_log *l = &m->logs[i];

        if (l->number != db->logs[i].number || l->first_seq != db->logs[i].first_seq ||
            (db->logs[i].frozen && l->state != IDB_LOG_FROZEN))
            return IDB_ECORRUPT;
    }
    slots = realloc(db->logs, (size_t)m->nlogs * sizeof(*slots));
    if (!slots)
        return IDB_ENOMEM;
    db->logs = slots;
    for (int i = 0; i < m->nlogs; i++) {
        if (i >= db->nlogs) {
            slots[i] = (idb_log_slot){.number = m->logs[i].number,
                                      .first_seq = m->logs[i].first_seq, .fd = -1};
        }
        slots[i].frozen = m->logs[i].state == IDB_LOG_FROZEN;
    }
    db->nlogs = m->nlogs;
    return 0;
}

static int reload_manifest(idb *db)
{
    idb_manifest m;
    idb_io_stat_t st;
    int fd, rc = idb_manifest_load(db->io, db->dir, &m, &fd, &st);

    if (rc)
        return rc;
    if (m.nsegs || m.nblobs || m.ndicts)
        rc = IDB_ENOTIMPL; /* segments, blobs and dictionaries are read from Phase 4 on */
    else if (m.gen < db->man.gen)
        rc = IDB_ECORRUPT; /* CURRENT went backwards */
    else if (db->nlogs == 0)
        rc = adopt_checkpoint(db, &m);
    if (rc == 0)
        rc = merge_logs(db, &m);
    if (rc) {
        idb_manifest_clear(&m);
        db->io->close(db->io->ctx, fd);
        return rc;
    }
    idb_manifest_clear(&db->man);
    db->man = m;
    if (db->cur_fd >= 0)
        db->io->close(db->io->ctx, db->cur_fd);
    db->cur_fd = fd;
    db->cur_st = st;
    return 0;
}

/* ---- the logs ---- */

static int open_log(idb *db, idb_log_slot *s)
{
    const struct idb_io *io = db->io;
    uint8_t hdr[IDB_LOG_HDR_SIZE];
    idb_log_header h;
    char path[1024];
    int rc;

    if (idb_log_path(path, sizeof path, db->dir, s->number) != 0)
        return IDB_EARG;
    s->fd = io->open(io->ctx, path, (db->flags & IDB_OPEN_READONLY) ? IDB_IO_RDONLY : IDB_IO_RDWR,
                     0);
    if (s->fd < 0) {
        rc = s->fd == -ENOENT ? IDB_ECORRUPT : idb_io_err(s->fd);
        s->fd = -1;
        return rc;
    }
    rc = idb_io_pread_all(io, s->fd, hdr, sizeof hdr, 0);
    if (rc)
        rc = rc == -EIO ? IDB_ECORRUPT : idb_io_err(rc);
    else if (idb_log_header_decode(hdr, sizeof hdr, &h) != 0 || h.first_seq != s->first_seq ||
             memcmp(h.store_id, db->store_id, IDB_STORE_ID_LEN) != 0)
        rc = IDB_ECORRUPT;
    if (rc) { /* never keep a log open whose header did not check (end would be 0) */
        io->close(io->ctx, s->fd);
        s->fd = -1;
        return rc;
    }
    s->end = IDB_LOG_HDR_SIZE;
    return 0;
}

/* Read what slot s gained since s->end. *torn = bytes after the last whole transaction. */
static int read_tail(idb *db, idb_log_slot *s, int *torn)
{
    const struct idb_io *io = db->io;
    idb_io_stat_t st;
    idb_log_scan_result res;
    uint8_t *buf;
    size_t n;
    int rc = io->fstat(io->ctx, s->fd, &st);

    *torn = 0;
    if (rc)
        return idb_io_err(rc);
    if (st.size <= s->end)
        return st.size == s->end ? 0 : IDB_ECORRUPT; /* a log never shrinks below a commit */
    if (st.size - s->end > (uint64_t)SIZE_MAX / 2)
        return IDB_ENOMEM;
    n = (size_t)(st.size - s->end);
    buf = malloc(n);
    if (!buf)
        return IDB_ENOMEM;
    rc = idb_io_pread_all(io, s->fd, buf, n, s->end);
    if (rc == -EIO && io->fstat(io->ctx, s->fd, &st) == 0 && st.size < s->end + n)
        rc = 0, n = 0; /* shrank under us (a writer cutting a torn tail): read it next time */
    if (rc) {
        free(buf);
        return idb_io_err(rc);
    }
    rc = idb_log_scan_tail(buf, n, db->last_seq + 1, apply_cb, db, &res);
    free(buf);
    s->end += res.valid_end; /* the transactions applied, even if a later one failed */
    *torn = res.torn || n == 0;
    return rc;
}

static int read_logs(idb *db, int writer)
{
    for (int i = 0; i < db->nlogs; i++) {
        idb_log_slot *s = &db->logs[i];
        int torn = 0, rc = 0;

        if (s->done)
            continue;
        if (s->fd < 0) {
            if (s->first_seq != db->last_seq + 1)
                return IDB_ECORRUPT; /* a log must start right after the one before it */
            rc = open_log(db, s);
        }
        if (rc == 0)
            rc = read_tail(db, s, &torn);
        if (rc)
            return rc;
        if (s->frozen) {
            if (torn)
                return IDB_ECORRUPT; /* frozen logs are whole: the freeze synced them */
            db->io->close(db->io->ctx, s->fd);
            s->fd = -1;
            s->done = 1;
            continue;
        }
        if (torn && writer) { /* only the LOCK holder cuts a crashed writer's tail */
            rc = db->io->ftruncate(db->io->ctx, s->fd, s->end);
            if (rc == 0)
                rc = db->io->fsync(db->io->ctx, s->fd);
            if (rc)
                return idb_io_err(rc);
        }
        db->log_fd = s->fd;
        db->log_end = s->end;
    }
    return 0;
}

static int refresh_locked(idb *db, int writer)
{
    int rc = 0;

    if (current_moved(db, &rc))
        rc = reload_manifest(db);
    if (rc == 0)
        rc = read_logs(db, writer);
    return rc;
}

int idb_refresh(idb *db, int writer)
{
    int rc;

    pthread_mutex_lock(&db->rmu);
    rc = refresh_locked(db, writer);
    pthread_mutex_unlock(&db->rmu);
    return rc;
}

/* ---- freezing the active log (spec §9.3 step 1; the seal itself is Phase 4) ---- */

static int sync_file(idb *db, int fd)
{
    return db->sync == IDB_SYNC_FULL ? db->io->full_fsync(db->io->ctx, fd)
                                     : db->io->fsync(db->io->ctx, fd);
}

/* New log file (header only), synced, its directory synced. */
static int create_log(idb *db, uint64_t number, uint64_t first_seq)
{
    const struct idb_io *io = db->io;
    uint8_t hdr[IDB_LOG_HDR_SIZE];
    idb_log_header h = {.first_seq = first_seq};
    char path[1024];
    int fd, rc;

    memcpy(h.store_id, db->store_id, IDB_STORE_ID_LEN);
    idb_log_header_encode(hdr, &h);
    if (idb_log_path(path, sizeof path, db->dir, number) != 0)
        return IDB_EARG;
    io->unlink(io->ctx, path); /* a leftover of a crashed freeze is not in any manifest */
    fd = io->open(io->ctx, path, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600);
    if (fd < 0)
        return idb_io_err(fd);
    rc = idb_io_pwrite_all(io, fd, hdr, sizeof hdr, 0);
    if (rc == 0)
        rc = sync_file(db, fd);
    io->close(io->ctx, fd);
    if (rc == 0 && path_in(path, sizeof path, db->dir, "log") == 0)
        rc = io->sync_dir(io->ctx, path);
    return rc ? idb_io_err(rc) : 0;
}

/* Freeze the active log and start the next one. Caller holds LOCK and rmu. */
static int freeze_log(idb *db)
{
    idb_manifest m;
    uint64_t number = db->logs[db->nlogs - 1].number + 1;
    int rc = create_log(db, number, db->last_seq + 1);

    if (rc == 0) {
        rc = sync_file(db, db->log_fd); /* whole before any manifest calls it frozen */
        rc = rc ? idb_io_err(rc) : 0;
    }
    if (rc == 0)
        rc = idb_manifest_copy(&m, &db->man);
    if (rc)
        return rc;
    m.logs[m.nlogs - 1].state = IDB_LOG_FROZEN;
    m.gen++;
    rc = idb_manifest_add_log(&m, number, db->last_seq + 1, IDB_LOG_ACTIVE);
    if (rc == 0)
        rc = idb_manifest_install(db->io, db->dir, &m, db->sync == IDB_SYNC_FULL);
    idb_manifest_clear(&m);
    return rc ? rc : refresh_locked(db, 1);
}

int idb_refresh_committed(idb *db, const idb_log_txn *txn, uint64_t off, uint64_t len)
{
    int rc = 0;

    pthread_mutex_lock(&db->rmu);
    if (db->last_seq < txn->seq) {
        pthread_rwlock_wrlock(&db->rw);
        rc = idb_apply_txn(db, txn); /* installs its own decode of a schema change */
        pthread_rwlock_unlock(&db->rw);
        if (rc == 0) {
            db->log_end = off + len;
            db->logs[db->nlogs - 1].end = db->log_end;
        }
    }
    if (rc)
        db->failed = rc; /* durable but not applied here: reopen to see it */
    else if (db->log_end >= db->log_limit) {
        int frc = freeze_log(db);

        if (frc)
            db->failed = frc; /* the commit stands; this handle writes no more */
    }
    pthread_mutex_unlock(&db->rmu);
    return rc;
}

void idb_refresh_close(idb *db)
{
    for (int i = 0; i < db->nlogs; i++) {
        if (db->logs[i].fd >= 0)
            db->io->close(db->io->ctx, db->logs[i].fd);
    }
    free(db->logs);
    db->logs = NULL;
    db->nlogs = 0;
    db->log_fd = -1;
    if (db->cur_fd >= 0)
        db->io->close(db->io->ctx, db->cur_fd);
    db->cur_fd = -1;
    idb_manifest_clear(&db->man);
}
