/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_refresh.c
 * @brief Implementation of refresh (spec §9.2) and write catch-up (§8.1 step 2): stat stamps,
 *        manifest reload, log-tail reads; and the log freeze a commit triggers (new log +
 *        manifest install, §9.3 step 1).
 *
 * @status Complete. A manifest that drops sealed logs moves the checkpoint forward and swaps
 *         in a view with the new segments (spec §9.2 "CURRENT changed").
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

typedef struct {
    idb *db;
    idb_log_slot *slot;
} apply_arg;

static int apply_cb(void *arg, const idb_log_txn *txn)
{
    apply_arg *a = arg;
    idb *db = a->db;
    int rc;

    pthread_rwlock_wrlock(&db->rw);
    rc = txn->seq == db->last_seq + 1 ? idb_apply_txn(db, txn) : IDB_ECORRUPT;
    pthread_rwlock_unlock(&db->rw);
    if (rc == 0 && a->slot->first_us == 0)
        a->slot->first_us = txn->wall_us ? txn->wall_us : 1;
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

/* The checkpoint of manifest m (decoded): its schema and id counters. */
static int decode_checkpoint(const idb_manifest *m, idb_schema **schema, idb_counters *ids)
{
    idb_schema *s;
    int rc = idb_schema_decode(m->schema, m->nschema, &s);

    memset(ids, 0, sizeof(*ids));
    if (rc)
        return rc == IDB_ENOMEM ? rc : IDB_ECORRUPT;
    for (int i = 0; i < m->nids && rc == 0; i++) {
        const idb_stable *t = idb_schema_table_by_id(s, m->ids[i].table_id);

        rc = t && (t->flags & IDB_KEY_AUTO) ? idb_counter_set(ids, m->ids[i].table_id,
                                                              m->ids[i].last)
                                            : IDB_ECORRUPT;
    }
    if (rc) {
        idb_schema_free(s);
        free(ids->v);
        return rc;
    }
    *schema = s;
    return 0;
}

/* Take checkpoint (schema, ids) when it is ahead of what this handle has read: a handle that
 * had not read to the end of a log that was sealed since. Caller holds rw exclusively. */
static void adopt_checkpoint(idb *db, const idb_manifest *m, idb_schema *s, idb_counters *ids)
{
    if (db->last_seq + 1 >= m->next_seq) { /* already read past it */
        idb_schema_free(s);
        free(ids->v);
        return;
    }
    if (s->gen > db->schema->gen) {
        s->older = db->schema; /* older schemas stay for transactions still using them */
        db->schema = s;
    } else {
        idb_schema_free(s);
    }
    for (int i = 0; i < ids->n; i++) {
        int64_t *cur = idb_counter_find(&db->counters, ids->v[i].table_id);

        if (!cur || *cur < ids->v[i].last)
            (void)idb_counter_set(&db->counters, ids->v[i].table_id, ids->v[i].last);
    }
    free(ids->v);
    db->last_seq = m->next_seq - 1;
}

/*
 * Fit the logs of a newer manifest m to the slots read so far. Sealed logs leave from the front
 * (only when the checkpoint moved past them: a segment holds them now), kept logs match their
 * slots (an active log may become frozen), new logs follow. The new slot array goes to *out
 * (nothing changes here). @return 0, IDB_ECORRUPT or IDB_ENOMEM
 */
static int merge_logs(const idb *db, const idb_manifest *m, idb_log_slot **out, int *ndrop)
{
    idb_log_slot *slots;
    int d = 0;

    *out = NULL;
    while (d < db->nlogs && db->logs[d].number < m->logs[0].number)
        d++;
    *ndrop = d;
    if (d > 0 && (m->next_seq <= db->man.next_seq || db->logs[d - 1].first_seq >= m->next_seq))
        return IDB_ECORRUPT; /* a log dropped that no segment holds */
    if (m->nlogs < db->nlogs - d)
        return IDB_ECORRUPT;
    for (int i = d; i < db->nlogs; i++) {
        const idb_man_log *l = &m->logs[i - d];

        if (l->number != db->logs[i].number || l->first_seq != db->logs[i].first_seq ||
            (db->logs[i].frozen && l->state != IDB_LOG_FROZEN))
            return IDB_ECORRUPT;
    }
    if (d == db->nlogs && db->nlogs && m->logs[0].number <= db->logs[db->nlogs - 1].number)
        return IDB_ECORRUPT;
    slots = malloc((size_t)m->nlogs * sizeof(*slots));
    if (!slots)
        return IDB_ENOMEM;
    for (int i = 0; i < m->nlogs; i++) {
        if (d + i < db->nlogs)
            slots[i] = db->logs[d + i];
        else
            slots[i] = (idb_log_slot){.number = m->logs[i].number,
                                      .first_seq = m->logs[i].first_seq, .fd = -1};
        slots[i].frozen = m->logs[i].state == IDB_LOG_FROZEN;
    }
    *out = slots;
    return 0;
}

/* A checkpoint that moved past row versions this handle read must come with a new segment
 * holding them (a seal); a log dropped with nothing to show for it is ECORRUPT. Caller holds
 * rmu (the memtable changes only under it). */
static int covered(idb *db, const idb_manifest *m)
{
    idb_mem_it it;
    const idb_mem_rec *r;
    int rows = 0;

    for (int i = 0; i < m->nsegs; i++) {
        int known = 0;

        for (int j = 0; j < db->man.nsegs && !known; j++)
            known = db->man.segs[j].number == m->segs[i].number;
        if (!known && m->segs[i].seq_hi >= db->man.next_seq && m->segs[i].seq_hi < m->next_seq)
            return 0;
    }
    pthread_rwlock_rdlock(&db->rw);
    idb_mem_seek(db->view->mem, &it, NULL, 0, 0);
    for (; !rows && (r = idb_mem_rec_at(&it)); idb_mem_next(&it))
        rows = r->seq < m->next_seq;
    pthread_rwlock_unlock(&db->rw);
    return rows ? IDB_ECORRUPT : 0;
}

/* 1 when m names other segments than the handle's manifest (or moved the checkpoint). */
static int segs_changed(const idb_manifest *old, const idb_manifest *m)
{
    if (old->nsegs != m->nsegs || old->next_seq != m->next_seq)
        return 1;
    for (int i = 0; i < m->nsegs; i++) {
        if (old->segs[i].number != m->segs[i].number)
            return 1;
    }
    return 0;
}

static int reload_manifest(idb *db, idb_io_stat_t *tried, int *have)
{
    idb_manifest m;
    idb_io_stat_t st;
    idb_log_slot *slots = NULL;
    idb_view *view = NULL;
    idb_schema *schema = NULL;
    idb_counters ids = {0};
    int fd, ndrop = 0, first = db->nlogs == 0;
    int rc = idb_manifest_load(db->io, db->dir, &m, &fd, &st);

    if (rc)
        return rc;
    *tried = st;
    *have = 1;
    if (m.gen < db->man.gen || (!first && m.next_seq < db->man.next_seq))
        rc = IDB_ECORRUPT; /* CURRENT or the checkpoint went backwards */
    if (rc == 0 && !first && m.next_seq > db->man.next_seq)
        rc = covered(db, &m);
    if (rc == 0)
        rc = merge_logs(db, &m, &slots, &ndrop);
    if (rc == 0 && (first || segs_changed(&db->man, &m)))
        rc = idb_view_build(db, &m, first ? NULL : db->view, &view);
    if (rc == 0 && (first || m.next_seq > db->man.next_seq))
        rc = decode_checkpoint(&m, &schema, &ids);
    if (rc) {
        free(slots);
        idb_view_unref(view);
        idb_manifest_clear(&m);
        db->io->close(db->io->ctx, fd);
        return rc;
    }
    /* nothing below fails: the new manifest, slots, checkpoint and view go in together */
    for (int i = 0; i < ndrop; i++) {
        if (db->logs[i].fd >= 0)
            db->io->close(db->io->ctx, db->logs[i].fd);
    }
    free(db->logs);
    db->logs = slots;
    db->nlogs = m.nlogs;
    pthread_rwlock_wrlock(&db->rw);
    if (schema)
        adopt_checkpoint(db, &m, schema, &ids);
    if (view) {
        idb_view_unref(db->view);
        db->view = view;
    }
    pthread_rwlock_unlock(&db->rw);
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
    apply_arg arg = {db, s};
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
    rc = idb_log_scan_tail(buf, n, db->last_seq + 1, apply_cb, &arg, &res);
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

/* 1 when CURRENT is no longer the file st describes. */
static int changed_since(idb *db, const idb_io_stat_t *st)
{
    char path[1024];
    idb_io_stat_t now;

    if (path_in(path, sizeof path, db->dir, "CURRENT") != 0 ||
        db->io->stat(db->io->ctx, path, &now) != 0)
        return 0;
    return now.dev != st->dev || now.ino != st->ino || now.size != st->size ||
           now.mtime_ns != st->mtime_ns;
}

/*
 * A manifest names files a seal or a compaction may unlink as soon as the next manifest is in:
 * a handle that read CURRENT just before such an install can find a log, segment, blob shard
 * or dictionary gone. That reads as IDB_ECORRUPT; when CURRENT has moved since, the newer
 * manifest is loaded and the refresh runs again (a few times at most). A store that is really
 * broken keeps its CURRENT, so the error stands.
 */
#define IDB_REFRESH_RETRIES 8

static int refresh_locked(idb *db, int writer)
{
    for (int tries = 0;; tries++) {
        idb_io_stat_t tried = {0};
        int have = 0, rc = 0;

        if (current_moved(db, &rc))
            rc = reload_manifest(db, &tried, &have);
        if (rc == 0)
            rc = read_logs(db, writer);
        if (rc != IDB_ECORRUPT || tries == IDB_REFRESH_RETRIES ||
            !changed_since(db, have ? &tried : &db->cur_st))
            return rc;
    }
}

int idb_refresh(idb *db, int writer)
{
    int rc;

    pthread_mutex_lock(&db->rmu);
    rc = refresh_locked(db, writer);
    pthread_mutex_unlock(&db->rmu);
    return rc;
}

/* ---- freezing the active log (spec §9.3 step 1; the seal is idb_seal.c) ---- */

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

/* The active log is due for a freeze: past log_limit bytes, or its first commit is older
 * than log_age_us. */
static int freeze_due(const idb *db, uint64_t now_us)
{
    const idb_log_slot *s = &db->logs[db->nlogs - 1];

    if (db->log_end >= db->log_limit)
        return 1;
    return db->log_age_us && s->first_us && now_us >= s->first_us &&
           now_us - s->first_us >= db->log_age_us;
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
    if (rc == 0 && db->logs[db->nlogs - 1].first_us == 0)
        db->logs[db->nlogs - 1].first_us = txn->wall_us ? txn->wall_us : 1;
    if (rc)
        db->failed = rc; /* durable but not applied here: reopen to see it */
    else if (freeze_due(db, idb_wall_us())) {
        int frc = freeze_log(db);

        if (frc)
            db->failed = frc; /* the commit stands; this handle writes no more */
    }
    if (rc == 0 && db->nlogs > 1)
        idb_seal_kick(db); /* a frozen log waits for its segment */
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
