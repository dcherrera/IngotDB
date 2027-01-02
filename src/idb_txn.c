/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_txn.c
 * @brief Implementation of transactions and the row calls: begin, commit, rollback, get, put,
 *        put_new, update, append, delete, next_id, and the schema calls (idb_table_create,
 *        idb_column_add) as one-change write transactions. Reads go through idb_read.c (overlay,
 *        memtable, segments); row writes keep the table's indexes in step (idb_index.c).
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * A write transaction keeps its changes in a private overlay (a memtable whose versions all
 * carry seq snap + 1), so its own reads see its writes. Every overlay, id and schema change goes
 * through idb_undo.c, and each row call runs inside an implicit savepoint: a call that fails
 * takes its own changes back (spec v2 §23.6). Commit turns the overlay into frames
 * (one per changed key, then next_id frames, then the commit frame), writes them with one
 * write call, syncs by the handle's level, then applies the very same frames through
 * idb_apply_txn, the code recovery uses.
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "idb_row.h"

/* ---- transaction objects ---- */

void idb_write_end(idb *db)
{
    if (db->have_lock) {
        db->have_lock = 0;
        if (db->have_maint)
            idb_lock_release_maint(db->io, db->lock_fd[IDB_LOCK_WRITE],
                                   db->lock_fd[IDB_LOCK_MAINT]);
        else
            idb_lock_release(db->io, db->lock_fd[IDB_LOCK_WRITE]);
        db->have_maint = 0;
    }
    idb_writer_release(db);
}

static void txn_free(idb_txn *t)
{
    idb_arena_free(&t->scratch);
    idb_arena_free(&t->work);
    idb_mem_free(t->overlay);
    idb_view_unref(t->view);
    free(t->counters.v);
    idb_undo_free(t); /* and new_schema with it */
    idb_buf_free(&t->kbuf);
    idb_buf_free(&t->vbuf);
    idb_blob_writer_abort(t->blobw); /* an uncommitted shard: nothing names it */
    free(t);
}

/* Writer slot, then LOCK, then catch-up (spec §8.1 steps 1-2), all within lock_timeout_ms.
 * prio = a seal or compaction install: first in line for the slot, and LOCK as a maintenance
 * hold (with MAINT), which writers wait for instead of failing; it waits IDB_MAINT_GRACE_MS
 * itself, whatever lock_timeout_ms is (spec §12). */
int idb_write_begin(idb *db, int prio)
{
    int64_t deadline = idb_lock_deadline(prio ? IDB_MAINT_GRACE_MS : db->lock_timeout_ms);
    int rc = idb_writer_acquire(db, prio);

    if (rc)
        return rc;
    if (db->failed) /* set only by a commit, which holds the writer slot */
        rc = IDB_EFAILED;
    if (rc == 0)
        rc = prio ? idb_lock_take_maint(db->io, db->lock_fd[IDB_LOCK_WRITE],
                                        db->lock_fd[IDB_LOCK_MAINT], deadline)
                  : idb_lock_take_writer(db->io, db->lock_fd[IDB_LOCK_WRITE],
                                         db->lock_fd[IDB_LOCK_MAINT], deadline);
    if (rc == 0) {
        db->have_lock = 1;
        db->have_maint = prio;
        rc = idb_refresh(db, 1);
        if (rc)
            idb_write_end(db);
    } else {
        idb_writer_release(db);
    }
    return rc;
}

int idb_begin(idb *db, int mode, idb_txn **out)
{
    idb_txn *t;
    int rc;

    if (out)
        *out = NULL;
    if (!db || !out || (mode != IDB_READ && mode != IDB_WRITE))
        return IDB_EARG;
    if (mode == IDB_WRITE && (db->flags & IDB_OPEN_READONLY))
        return IDB_EREADONLY;
    t = calloc(1, sizeof(*t));
    if (!t)
        return IDB_ENOMEM;
    t->db = db;
    t->mode = mode;
    t->scratch.chunk_size = 16384;
    t->work.chunk_size = 16384;
    if (mode == IDB_WRITE) {
        t->overlay = idb_mem_new();
        rc = t->overlay ? idb_write_begin(db, 0) : IDB_ENOMEM;
    } else {
        rc = idb_refresh(db, 0);
    }
    if (rc) {
        txn_free(t);
        return rc;
    }
    pthread_rwlock_rdlock(&db->rw);
    t->snap = db->last_seq;
    t->schema = t->snap_schema = db->schema;
    t->view = db->view;
    idb_view_ref(t->view);
    pthread_rwlock_unlock(&db->rw);
    *out = t;
    return 0;
}

void idb_rollback(idb_txn *t)
{
    if (!t)
        return;
    if (t->mode == IDB_WRITE)
        idb_write_end(t->db);
    txn_free(t);
}

/* ---- lookups ---- */

/*
 * Look up the encoded key as t sees it. With row != NULL the full row (tab->ncols values) is
 * built there, its bytes in arena a; *res (may be NULL) gets the versions found. @return 1
 * found, 0 not, or < 0
 */
static int lookup_res(idb_txn *t, const idb_stable *tab, const uint8_t *key, size_t klen,
                      idb_val *row, idb_arena *a, idb_resolved *res)
{
    idb_resolved local;
    idb_resolved *r = res ? res : &local;
    int rc = idb_read_point(t, key, klen, r, a);

    if (rc <= 0 || !row)
        return rc;
    {
        idb_blob_src bs = idb_txn_blob_src(t);

        rc = idb_read_row(tab, key, klen, r, row, a, &bs);
    }
    return rc ? rc : 1;
}

static int lookup(idb_txn *t, const idb_stable *tab, const uint8_t *key, size_t klen,
                  idb_val *row, idb_arena *a)
{
    return lookup_res(t, tab, key, klen, row, a, NULL);
}

/* The overlay's version of key (write transactions), or NULL. */
static const idb_mem_rec *overlay_rec(const idb_txn *t, const uint8_t *key, size_t klen)
{
    idb_mem_it it;
    const idb_mem_rec *r;

    idb_mem_seek(t->overlay, &it, key, klen, UINT64_MAX);
    r = idb_mem_rec_at(&it);
    return r && idb_key_cmp(r->key, r->klen, key, klen) == 0 ? r : NULL;
}

/* ---- argument checks shared by the row calls ---- */

static int want_table(idb_txn *t, const char *table, int write, const idb_stable **tab)
{
    if (!t || !table)
        return IDB_EARG;
    if (write && t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    *tab = idb_schema_table(t->schema, table);
    return *tab ? 0 : IDB_ENOTFOUND;
}

/* Encode the key values key[0..nkey) of tab into t->kbuf. */
static int encode_key(idb_txn *t, const idb_stable *tab, const idb_val *key)
{
    int rc;

    if (!key)
        return IDB_EARG;
    rc = idb_row_check(tab, key, tab->nkey);
    if (rc)
        return rc;
    t->kbuf.len = 0;
    return idb_key_encode(&t->kbuf, tab->id, key, tab->nkey);
}

static int overlay_put(idb_txn *t, int kind, const idb_buf *val)
{
    if (t->kbuf.failed || (val && val->failed))
        return IDB_ENOMEM;
    if (t->kbuf.len + (val ? val->len : 0) + 32 > IDB_SEG_REC_MAX)
        return IDB_EARG; /* a version must fit one segment block (big values went to extents) */
    return idb_overlay_add(t, t->kbuf.p, t->kbuf.len, kind, val ? val->p : NULL,
                           val ? val->len : 0);
}

/* Put full (tab->ncols values) as the key's new row: big values into this transaction's blob
 * shard first (spec §7.6), then the row value into the overlay. */
static int encode_put(idb_txn *t, const idb_stable *tab, idb_val *full)
{
    int rc = idb_blob_externalize(t->db, &t->blobw, t->snap + 1, tab, full, &t->work);

    if (rc)
        return rc;
    t->vbuf.len = 0;
    idb_row_encode(&t->vbuf, tab, full);
    return overlay_put(t, IDB_VK_PUT, &t->vbuf);
}

/* The id counter of an IDB_KEY_AUTO table as this transaction sees it. */
static int64_t counter_now(idb_txn *t, const idb_stable *tab)
{
    int64_t *p = idb_counter_find(&t->counters, tab->id), v = 0;

    if (p)
        return *p;
    pthread_rwlock_rdlock(&t->db->rw);
    p = idb_counter_find(&t->db->counters, tab->id);
    if (p)
        v = *p;
    pthread_rwlock_unlock(&t->db->rw);
    return v;
}

/* ---- row calls ---- */

int idb_get(idb_txn *t, const char *table, const idb_val *key, idb_val *row, int ncols)
{
    const idb_stable *tab;
    idb_val *full;
    int rc = want_table(t, table, 0, &tab);

    if (rc)
        return rc;
    if (ncols < 0 || (ncols > 0 && !row) || ncols > tab->ncols)
        return IDB_EARG;
    idb_arena_reset(&t->scratch);
    rc = encode_key(t, tab, key);
    if (rc)
        return rc;
    full = idb_arena_alloc(&t->scratch, (size_t)tab->ncols * sizeof(*full));
    if (!full)
        return IDB_ENOMEM;
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, full, &t->scratch);
    if (rc < 0)
        return rc;
    if (rc == 0)
        return IDB_ENOTFOUND;
    {
        idb_blob_src bs = idb_txn_blob_src(t);

        rc = idb_blob_load_row(&bs, full, ncols, &t->scratch); /* the columns asked for */
    }
    if (rc == 0 && ncols)
        memcpy(row, full, (size_t)ncols * sizeof(*row));
    return rc;
}

/* Bump an IDB_KEY_AUTO table's counter to an explicit key above it, so next_id never hands
 * out a key already used (SQLite's AUTOINCREMENT keeps the same rule). */
static int bump_counter(idb_txn *t, const idb_stable *tab, const idb_val *key)
{
    if (!(tab->flags & IDB_KEY_AUTO) || key->type != IDB_INT || key->i <= counter_now(t, tab))
        return 0;
    return idb_txn_counter_set(t, tab->id, key->i);
}

static int put_row(idb_txn *t, const char *table, const idb_val *row, int ncols, int must_new)
{
    const idb_stable *tab;
    idb_val *full, *old = NULL;
    int rc = want_table(t, table, 1, &tab);

    if (rc)
        return rc;
    rc = idb_row_check(tab, row, ncols);
    if (rc)
        return rc;
    if (ncols < tab->nkey)
        return IDB_EARG;
    idb_arena_reset(&t->work);
    full = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*full));
    if (!full)
        return IDB_ENOMEM;
    memcpy(full, row, (size_t)ncols * sizeof(*full));
    for (int c = ncols; c < tab->ncols; c++) {
        full[c] = tab->cols[c].dflt;
        if (full[c].type == IDB_NULL && (tab->cols[c].flags & IDB_COL_NOT_NULL))
            return IDB_ETYPE;
    }
    rc = encode_key(t, tab, full);
    if (rc)
        return rc;
    if (must_new || tab->nidx) {
        old = tab->nidx ? idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*old)) : NULL;
        if (tab->nidx && !old)
            return IDB_ENOMEM;
        rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, old, &t->work);
        if (rc < 0 || (rc > 0 && must_new))
            return rc > 0 ? IDB_EEXIST : rc;
        if (rc == 0)
            old = NULL;
    }
    rc = bump_counter(t, tab, &full[0]);
    if (rc == 0)
        rc = idb_index_update(t, tab, old, full);
    return rc ? rc : encode_put(t, tab, full);
}

/* A row call runs inside its implicit savepoint: on = call_begin(t, &mark), then the call,
 * then call_end(t, on, mark, rc), which takes the call's changes back when it failed. */
static int call_begin(idb_txn *t, size_t *mark)
{
    if (!t || t->mode != IDB_WRITE)
        return 0;
    *mark = idb_undo_call_begin(t);
    return 1;
}

static int call_end(idb_txn *t, int on, size_t mark, int rc)
{
    return on ? idb_undo_call_end(t, mark, rc) : rc;
}

int idb_put(idb_txn *t, const char *table, const idb_val *row, int ncols)
{
    size_t m = 0;
    int on = call_begin(t, &m), rc = put_row(t, table, row, ncols, 0);

    return call_end(t, on, m, rc);
}

int idb_put_new(idb_txn *t, const char *table, const idb_val *row, int ncols)
{
    size_t m = 0;
    int on = call_begin(t, &m), rc = put_row(t, table, row, ncols, 1);

    return call_end(t, on, m, rc);
}

static int update_row(idb_txn *t, const char *table, const idb_val *key, const int *cols,
                      const idb_val *vals, int n)
{
    const idb_stable *tab;
    idb_val *full, *old = NULL;
    int rc = want_table(t, table, 1, &tab);

    if (rc)
        return rc;
    if (n < 0 || (n > 0 && (!cols || !vals)))
        return IDB_EARG;
    for (int i = 0; i < n; i++) {
        if (cols[i] < tab->nkey || cols[i] >= tab->ncols)
            return IDB_EARG; /* key columns are not updated in place */
        rc = idb_row_check_col(tab, cols[i], &vals[i]);
        if (rc)
            return rc;
    }
    rc = encode_key(t, tab, key);
    if (rc)
        return rc;
    idb_arena_reset(&t->work);
    full = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*full));
    if (!full)
        return IDB_ENOMEM;
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, full, &t->work);
    if (rc <= 0)
        return rc ? rc : IDB_ENOTFOUND;
    if (tab->nidx) {
        old = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*old));
        if (!old)
            return IDB_ENOMEM;
        memcpy(old, full, (size_t)tab->ncols * sizeof(*old));
    }
    for (int i = 0; i < n; i++)
        full[cols[i]] = vals[i];
    rc = old ? idb_index_update(t, tab, old, full) : 0;
    return rc ? rc : encode_put(t, tab, full);
}

/* Add one piece to the overlay's APPEND record for the key in t->kbuf (ov may be NULL). */
static int extend_append(idb_txn *t, const idb_mem_rec *ov, int col, const void *p, size_t len)
{
    idb_append_piece *pieces = NULL;
    uint64_t n = 0;
    idb_rd r = idb_rd_init(ov ? ov->val : NULL, ov ? ov->vlen : 0);
    int rc;

    if (ov) {
        n = idb_rd_uvarint(&r);
        if (r.bad || n == 0 || n > idb_rd_left(&r))
            return IDB_ECORRUPT;
    }
    pieces = malloc((size_t)(n + 1) * sizeof(*pieces));
    if (!pieces)
        return IDB_ENOMEM;
    for (uint64_t i = 0; i < n; i++) {
        pieces[i].col = (int)idb_rd_uvarint(&r);
        pieces[i].p = idb_rd_str(&r, &pieces[i].len);
    }
    pieces[n].col = col;
    pieces[n].p = p;
    pieces[n].len = len;
    t->vbuf.len = 0;
    if (r.bad)
        rc = IDB_ECORRUPT;
    else {
        idb_append_encode(&t->vbuf, pieces, (int)(n + 1));
        rc = overlay_put(t, IDB_VK_APPEND, &t->vbuf);
    }
    free(pieces);
    return rc;
}

/* 1 when column col of tab is in one of its indexes. */
static int col_indexed(const idb_stable *tab, int col)
{
    for (int x = 0; x < tab->nidx; x++) {
        for (int c = 0; c < tab->idx[x].ncols; c++) {
            if (tab->idx[x].cols[c] == col)
                return 1;
        }
    }
    return 0;
}

int idb_update(idb_txn *t, const char *table, const idb_val *key, const int *cols,
               const idb_val *vals, int n)
{
    size_t m = 0;
    int on = call_begin(t, &m), rc = update_row(t, table, key, cols, vals, n);

    return call_end(t, on, m, rc);
}

static int append_row(idb_txn *t, const char *table, const idb_val *key, int col, const void *p,
                      size_t len)
{
    const idb_stable *tab;
    const idb_mem_rec *ov;
    idb_resolved res;
    idb_val *full, *old = NULL;
    int rc = want_table(t, table, 1, &tab);

    if (rc)
        return rc;
    if (col < tab->nkey || col >= tab->ncols || (len && !p))
        return IDB_EARG;
    if (tab->cols[col].type != IDB_TEXT && tab->cols[col].type != IDB_BLOB)
        return IDB_ETYPE;
    rc = encode_key(t, tab, key);
    if (rc)
        return rc;
    idb_arena_reset(&t->work);
    rc = lookup_res(t, tab, t->kbuf.p, t->kbuf.len, NULL, &t->work, &res);
    if (rc <= 0)
        return rc ? rc : IDB_ENOTFOUND;
    if (len == 0)
        return 0;
    ov = overlay_rec(t, t->kbuf.p, t->kbuf.len);
    if ((!ov || ov->kind == IDB_VK_APPEND) && !col_indexed(tab, col))
        return extend_append(t, ov, col, p, len);
    /* the row was put in this transaction, or the column is indexed: rewrite the row */
    idb_arena_reset(&t->work);
    full = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*full));
    if (!full)
        return IDB_ENOMEM;
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, full, &t->work);
    if (rc <= 0)
        return rc ? rc : IDB_ECORRUPT;
    {
        idb_blob_src bs = idb_txn_blob_src(t);

        rc = idb_blob_load(&bs, &full[col], &t->work); /* the bytes the append extends */
        if (rc)
            return rc;
    }
    if (tab->nidx) {
        old = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*old));
        if (!old)
            return IDB_ENOMEM;
        memcpy(old, full, (size_t)tab->ncols * sizeof(*old));
    }
    {
        idb_append_piece piece = {col, p, len};
        const uint8_t *rec;
        size_t rlen;

        t->vbuf.len = 0;
        idb_append_encode(&t->vbuf, &piece, 1);
        if (t->vbuf.failed)
            return IDB_ENOMEM;
        rec = idb_arena_dup(&t->work, t->vbuf.p, t->vbuf.len);
        rlen = t->vbuf.len;
        if (!rec)
            return IDB_ENOMEM;
        rc = idb_row_apply_appends(tab, full, &rec, &rlen, 1, &t->work);
        if (rc)
            return rc;
    }
    rc = old ? idb_index_update(t, tab, old, full) : 0;
    return rc ? rc : encode_put(t, tab, full);
}

int idb_append(idb_txn *t, const char *table, const idb_val *key, int col, const void *p,
               size_t len)
{
    size_t m = 0;
    int on = call_begin(t, &m), rc = append_row(t, table, key, col, p, len);

    return call_end(t, on, m, rc);
}

static int delete_row(idb_txn *t, const char *table, const idb_val *key)
{
    const idb_stable *tab;
    idb_val *old = NULL;
    int rc = want_table(t, table, 1, &tab);

    if (rc)
        return rc;
    rc = encode_key(t, tab, key);
    if (rc)
        return rc;
    idb_arena_reset(&t->work);
    if (tab->nidx) {
        old = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*old));
        if (!old)
            return IDB_ENOMEM;
    }
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, old, &t->work);
    if (rc <= 0)
        return rc;
    rc = old ? idb_index_update(t, tab, old, NULL) : 0;
    if (rc == 0)
        rc = overlay_put(t, IDB_VK_TOMB, NULL);
    return rc ? rc : 1;
}

int idb_delete(idb_txn *t, const char *table, const idb_val *key)
{
    size_t m = 0;
    int on = call_begin(t, &m), rc = delete_row(t, table, key);

    return call_end(t, on, m, rc);
}

int idb_next_id(idb_txn *t, const char *table, int64_t *id)
{
    const idb_stable *tab;
    int64_t now;
    int rc;

    if (id)
        *id = 0;
    rc = want_table(t, table, 1, &tab);
    if (rc)
        return rc;
    if (!id || !(tab->flags & IDB_KEY_AUTO))
        return IDB_EARG;
    now = counter_now(t, tab);
    if (now == INT64_MAX)
        return IDB_EARG; /* every id is used */
    rc = idb_txn_counter_set(t, tab->id, now + 1);
    if (rc == 0)
        *id = now + 1;
    return rc;
}

/* ---- commit ---- */

typedef struct {
    size_t off; /* frame start in the buffer */
    uint16_t type;
} frame_mark;

/* Build every frame of t (not the commit) into b; marks[] gets each frame's offset. */
static int build_frames(idb_txn *t, idb_buf *b, uint64_t seq, frame_mark *marks, int *n)
{
    idb_mem_it it;
    const idb_mem_rec *r;

    *n = 0;
    if (t->new_schema) {
        marks[*n] = (frame_mark){idb_log_frame_begin(b, IDB_FR_SCHEMA, seq), IDB_FR_SCHEMA};
        idb_schema_encode(t->new_schema, b);
        idb_log_frame_end(b, marks[(*n)++].off);
    }
    idb_mem_seek(t->overlay, &it, NULL, 0, 0);
    for (; (r = idb_mem_rec_at(&it)); idb_mem_next(&it)) {
        uint16_t type = r->kind == IDB_VK_PUT ? IDB_FR_PUT
                        : r->kind == IDB_VK_TOMB ? IDB_FR_DELETE : IDB_FR_APPEND;
        uint64_t id = 0;

        /* a table or index this transaction dropped: its keys would name no owner at replay */
        if (t->new_schema && idb_key_get_id(r->key, r->klen, &id) && idb_schema_dropped(t->new_schema, id))
            continue;
        marks[*n] = (frame_mark){idb_log_frame_begin(b, type, seq), type};
        idb_buf_put_str(b, r->key, r->klen);
        idb_buf_put(b, r->val, r->vlen);
        idb_log_frame_end(b, marks[(*n)++].off);
    }
    for (int i = 0; i < t->counters.n; i++) {
        if (t->new_schema && !idb_schema_table_by_id(t->new_schema, t->counters.v[i].table_id))
            continue; /* its table was dropped */
        marks[*n] = (frame_mark){idb_log_frame_begin(b, IDB_FR_NEXT_ID, seq), IDB_FR_NEXT_ID};
        idb_buf_put_uvarint(b, t->counters.v[i].table_id);
        idb_buf_put_u64le(b, (uint64_t)t->counters.v[i].last);
        idb_log_frame_end(b, marks[(*n)++].off);
    }
    return b->failed ? IDB_ENOMEM : 0;
}

static int sync_log(idb *db, int log_fd)
{
    const struct idb_io *io = db->io;

    switch (db->sync) {
    case IDB_SYNC_NONE:
        return 0;
    case IDB_SYNC_FULL:
        return io->full_fsync(io->ctx, log_fd);
    default:
        return io->fdatasync(io->ctx, log_fd);
    }
}

/* Write the transaction's frames with one write at the log's end, sync, then apply them. The
 * caller holds LOCK and caught up at begin, so nothing else writes the log meanwhile. */
static int commit_write(idb_txn *t, uint64_t *seq_out)
{
    idb *db = t->db;
    uint64_t seq = t->snap + 1, off, now = idb_wall_us();
    int nmarks = (int)idb_mem_count(t->overlay) + t->counters.n + 1, n = 0, log_fd, rc;
    frame_mark *marks = malloc((size_t)nmarks * sizeof(*marks));
    idb_frame *frames = malloc((size_t)nmarks * sizeof(*frames));
    idb_buf b = {0};
    idb_log_txn txn = {0};

    pthread_mutex_lock(&db->rmu);
    log_fd = db->log_fd;
    off = db->log_end;
    pthread_mutex_unlock(&db->rmu);
    rc = marks && frames ? build_frames(t, &b, seq, marks, &n) : IDB_ENOMEM;
    if (rc == 0 && t->blobw) { /* blob frames durable before the commit frame names them */
        rc = idb_blob_writer_finish(t->blobw);
        t->blobw = NULL;
    }
    if (rc == 0) {
        idb_log_commit(&b, seq, now, db->store_id, (uint32_t)n);
        rc = b.failed ? IDB_ENOMEM : 0;
    }
    if (rc == 0) {
        rc = idb_io_pwrite_all(db->io, log_fd, b.p, b.len, off);
        if (rc == 0)
            rc = sync_log(db, log_fd);
        if (rc) {
            rc = idb_io_err(rc);
            db->failed = rc; /* the tail is torn; the next writer's catch-up cuts it */
        }
    }
    if (rc == 0) {
        for (int i = 0; i < n; i++) {
            frames[i].type = marks[i].type;
            frames[i].seq = seq;
            frames[i].payload = b.p + marks[i].off + IDB_FRAME_HDR_SIZE;
            frames[i].len = idb_load_u32le(b.p + marks[i].off);
        }
        txn.seq = seq;
        txn.wall_us = now;
        txn.frames = frames;
        txn.nframes = n;
        rc = idb_refresh_committed(db, &txn, off, b.len);
    }
    if (rc == 0 && seq_out)
        *seq_out = seq;
    idb_buf_free(&b);
    free(marks);
    free(frames);
    return rc;
}

int idb_commit(idb_txn *t, uint64_t *seq)
{
    int rc = 0;

    if (seq)
        *seq = 0;
    if (!t)
        return IDB_EARG;
    if (t->mode == IDB_WRITE && (idb_mem_count(t->overlay) || t->counters.n || t->new_schema))
        rc = commit_write(t, seq);
    else if (seq)
        *seq = t->snap; /* nothing written: the snapshot stays the newest commit */
    idb_rollback(t);  /* releases the writer slot and frees */
    return rc;
}

/* ---- schema changes: each is one write transaction with one schema frame ---- */

static int schema_change(idb *db, const idb_table_def *def, const char *table,
                         const idb_col_def *col)
{
    idb_txn *t;
    int rc;

    if (!db)
        return IDB_EARG;
    idb_schema *s;

    rc = idb_begin(db, IDB_WRITE, &t);
    if (rc)
        return rc;
    rc = idb_txn_schema_edit(t, &s);
    if (rc == 0) {
        rc = def ? idb_schema_add_table(s, def) : idb_schema_add_column(s, table, col);
        rc = rc ? (idb_schema_free(s), rc) : idb_txn_schema_set(t, s);
    }
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

int idb_table_create(idb *db, const idb_table_def *def)
{
    return def ? schema_change(db, def, NULL, NULL) : IDB_EARG;
}

int idb_column_add(idb *db, const char *table, const idb_col_def *col)
{
    return table && col ? schema_change(db, NULL, table, col) : IDB_EARG;
}
