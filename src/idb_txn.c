/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_txn.c
 * @brief Implementation of transactions and the row calls on the memtable: begin, commit,
 *        rollback, get, put, put_new, update, append, delete, next_id, and the schema calls
 *        (idb_table_create, idb_column_add) as one-change write transactions.
 *
 * @status Complete over the memtable (no segments yet).
 * @issues None
 * @todo None
 *
 * A write transaction keeps its changes in a private overlay (a memtable whose versions all
 * carry seq snap + 1), so its own reads see its writes. Commit turns the overlay into frames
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

/* Release LOCK, then the writer slot. */
static void end_write(idb *db)
{
    if (db->have_lock) {
        db->have_lock = 0;
        idb_lock_release(db->io, db->lock_fd[IDB_LOCK_WRITE]);
    }
    idb_writer_release(db);
}

static void txn_free(idb_txn *t)
{
    idb_arena_free(&t->scratch);
    idb_arena_free(&t->work);
    idb_mem_free(t->overlay);
    free(t->counters.v);
    idb_schema_free(t->new_schema);
    idb_buf_free(&t->kbuf);
    idb_buf_free(&t->vbuf);
    free(t->apps);
    free(t);
}

/* Writer slot, then LOCK, then catch-up (spec §8.1 steps 1-2), all within lock_timeout_ms. */
static int begin_write(idb *db)
{
    int64_t deadline = idb_lock_deadline(db->lock_timeout_ms);
    int rc = idb_writer_acquire(db);

    if (rc)
        return rc;
    if (db->failed) /* set only by a commit, which holds the writer slot */
        rc = IDB_EFAILED;
    if (rc == 0)
        rc = idb_lock_take(db->io, db->lock_fd[IDB_LOCK_WRITE], deadline);
    if (rc == 0) {
        db->have_lock = 1;
        rc = idb_refresh(db, 1);
        if (rc)
            end_write(db);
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
        rc = t->overlay ? begin_write(db) : IDB_ENOMEM;
    } else {
        rc = idb_refresh(db, 0);
    }
    if (rc) {
        txn_free(t);
        return rc;
    }
    pthread_rwlock_rdlock(&db->rw);
    t->snap = db->last_seq;
    t->schema = db->schema;
    pthread_rwlock_unlock(&db->rw);
    *out = t;
    return 0;
}

void idb_rollback(idb_txn *t)
{
    if (!t)
        return;
    if (t->mode == IDB_WRITE)
        end_write(t->db);
    txn_free(t);
}

/* ---- lookups ---- */

static int push_app(idb_txn *t, const idb_mem_rec *r)
{
    if (t->napps == t->capapps) {
        int cap = t->capapps ? t->capapps * 2 : 16;
        const idb_mem_rec **a = realloc((void *)t->apps, (size_t)cap * sizeof(*a));

        if (!a)
            return IDB_ENOMEM;
        t->apps = a;
        t->capapps = cap;
    }
    t->apps[t->napps++] = r;
    return 0;
}

/*
 * From it (at the first record >= (key, snap)), gather key's versions visible at snap: *base =
 * the PUT under them (NULL if deleted or absent), t->apps = APPEND versions above it, newest
 * first. With to_next_key, leaves it at the next key's first record. Caller holds db->rw.
 * @return 1 found, 0 not, IDB_ECORRUPT (appends with no row below) or IDB_ENOMEM
 */
static int gather(idb_txn *t, idb_mem_it *it, const uint8_t *key, size_t klen, uint64_t snap,
                  const idb_mem_rec **base, int to_next_key)
{
    const idb_mem_rec *r;
    int done = 0;

    *base = NULL;
    t->napps = 0;
    for (; (r = idb_mem_rec_at(it)) && idb_key_cmp(r->key, r->klen, key, klen) == 0;
         idb_mem_next(it)) {
        if (r->seq > snap || done)
            continue;
        if (r->kind == IDB_VK_APPEND) {
            if (push_app(t, r) != 0)
                return IDB_ENOMEM;
            continue;
        }
        *base = r->kind == IDB_VK_PUT ? r : NULL;
        done = 1;
        if (!to_next_key)
            break;
    }
    if (!*base && t->napps)
        return IDB_ECORRUPT;
    return *base != NULL;
}

/* The overlay's version of key (write transactions), or NULL. */
static const idb_mem_rec *overlay_rec(const idb_txn *t, const uint8_t *key, size_t klen)
{
    idb_mem_it it;
    const idb_mem_rec *r;

    if (!t->overlay)
        return NULL;
    idb_mem_seek(t->overlay, &it, key, klen, UINT64_MAX);
    r = idb_mem_rec_at(&it);
    return r && idb_key_cmp(r->key, r->klen, key, klen) == 0 ? r : NULL;
}

/* Decode key + base + appends (oldest first) into row[0..tab->ncols), in arena a. */
static int materialize(idb_txn *t, const idb_stable *tab, const uint8_t *key, size_t klen,
                       const idb_mem_rec *base, const idb_mem_rec *top_app, idb_val *row,
                       idb_arena *a)
{
    int types[IDB_KEY_MAXCOLS], napps = t->napps + (top_app != NULL);
    const uint8_t **recs = NULL;
    size_t *lens = NULL;
    uint64_t id;
    int rc;

    for (int c = 0; c < tab->nkey; c++)
        types[c] = tab->cols[c].type;
    rc = idb_key_decode(key, klen, &id, types, row, tab->nkey, a);
    if (rc == 0)
        rc = idb_row_decode(tab, base->val, base->vlen, row);
    if (rc || napps == 0)
        return rc ? IDB_ECORRUPT : 0;
    recs = idb_arena_alloc(a, (size_t)napps * sizeof(*recs));
    lens = idb_arena_alloc(a, (size_t)napps * sizeof(*lens));
    if (!recs || !lens)
        return IDB_ENOMEM;
    for (int i = 0; i < t->napps; i++) {
        recs[i] = t->apps[t->napps - 1 - i]->val;
        lens[i] = t->apps[t->napps - 1 - i]->vlen;
    }
    if (top_app) {
        recs[napps - 1] = top_app->val;
        lens[napps - 1] = top_app->vlen;
    }
    return idb_row_apply_appends(tab, row, recs, lens, napps, a);
}

/*
 * Look up the encoded key in the overlay, then the memtable at the snapshot. With row != NULL
 * the full row (tab->ncols values) is built there, its bytes in arena a. @return 1 found, 0
 * not, or < 0
 */
static int lookup(idb_txn *t, const idb_stable *tab, const uint8_t *key, size_t klen,
                  idb_val *row, idb_arena *a)
{
    const idb_mem_rec *ov = overlay_rec(t, key, klen), *base = NULL, *top = NULL;
    idb_mem_it it;
    int rc;

    if (ov && ov->kind == IDB_VK_TOMB)
        return 0;
    if (ov && ov->kind == IDB_VK_PUT) {
        t->napps = 0;
        base = ov;
        rc = 1;
    } else {
        top = ov; /* an APPEND overlay version sits on the committed row */
        pthread_rwlock_rdlock(&t->db->rw);
        idb_mem_seek(t->db->mem, &it, key, klen, t->snap);
        rc = gather(t, &it, key, klen, t->snap, &base, 0);
        pthread_rwlock_unlock(&t->db->rw);
        if (rc == 0 && top)
            rc = IDB_ECORRUPT;
    }
    if (rc <= 0 || !row)
        return rc;
    rc = materialize(t, tab, key, klen, base, top, row, a);
    return rc ? rc : 1;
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
    int rc;

    if (t->kbuf.failed || (val && val->failed))
        return IDB_ENOMEM;
    rc = idb_mem_add(t->overlay, t->kbuf.p, t->kbuf.len, t->snap + 1, kind,
                     val ? val->p : NULL, val ? val->len : 0);
    if (rc == 0)
        t->nwrites++;
    return rc;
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
    if (ncols)
        memcpy(row, full, (size_t)ncols * sizeof(*row));
    return 0;
}

/* Bump an IDB_KEY_AUTO table's counter to an explicit key above it, so next_id never hands
 * out a key already used (SQLite's AUTOINCREMENT keeps the same rule). */
static int bump_counter(idb_txn *t, const idb_stable *tab, const idb_val *key)
{
    if (!(tab->flags & IDB_KEY_AUTO) || key->type != IDB_INT || key->i <= counter_now(t, tab))
        return 0;
    return idb_counter_set(&t->counters, tab->id, key->i);
}

static int put_row(idb_txn *t, const char *table, const idb_val *row, int ncols, int must_new)
{
    const idb_stable *tab;
    idb_val *full;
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
    if (must_new) {
        rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, NULL, NULL);
        if (rc)
            return rc > 0 ? IDB_EEXIST : rc;
    }
    t->vbuf.len = 0;
    idb_row_encode(&t->vbuf, tab, full);
    rc = bump_counter(t, tab, &full[0]);
    return rc ? rc : overlay_put(t, IDB_VK_PUT, &t->vbuf);
}

int idb_put(idb_txn *t, const char *table, const idb_val *row, int ncols)
{
    return put_row(t, table, row, ncols, 0);
}

int idb_put_new(idb_txn *t, const char *table, const idb_val *row, int ncols)
{
    return put_row(t, table, row, ncols, 1);
}

int idb_update(idb_txn *t, const char *table, const idb_val *key, const int *cols,
               const idb_val *vals, int n)
{
    const idb_stable *tab;
    idb_val *full;
    int rc = want_table(t, table, 1, &tab);

    if (rc)
        return rc;
    if (n < 0 || (n > 0 && (!cols || !vals)))
        return IDB_EARG;
    for (int i = 0; i < n; i++) {
        if (cols[i] < tab->nkey || cols[i] >= tab->ncols)
            return IDB_EARG; /* key columns are not updated in place */
        if (vals[i].type == IDB_NULL ? (tab->cols[cols[i]].flags & IDB_COL_NOT_NULL) != 0
                                     : vals[i].type != tab->cols[cols[i]].type)
            return IDB_ETYPE;
        if ((vals[i].type == IDB_TEXT || vals[i].type == IDB_BLOB) && vals[i].len && !vals[i].p)
            return IDB_EARG;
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
    for (int i = 0; i < n; i++)
        full[cols[i]] = vals[i];
    t->vbuf.len = 0;
    idb_row_encode(&t->vbuf, tab, full);
    return overlay_put(t, IDB_VK_PUT, &t->vbuf);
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

int idb_append(idb_txn *t, const char *table, const idb_val *key, int col, const void *p,
               size_t len)
{
    const idb_stable *tab;
    const idb_mem_rec *ov;
    idb_val *full;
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
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, NULL, NULL);
    if (rc <= 0)
        return rc ? rc : IDB_ENOTFOUND;
    if (len == 0)
        return 0;
    ov = overlay_rec(t, t->kbuf.p, t->kbuf.len);
    if (!ov || ov->kind == IDB_VK_APPEND)
        return extend_append(t, ov, col, p, len);
    /* the row was put in this transaction: rewrite it with the column extended */
    idb_arena_reset(&t->work);
    full = idb_arena_alloc(&t->work, (size_t)tab->ncols * sizeof(*full));
    if (!full)
        return IDB_ENOMEM;
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, full, &t->work);
    if (rc <= 0)
        return rc ? rc : IDB_ECORRUPT;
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
    t->vbuf.len = 0;
    idb_row_encode(&t->vbuf, tab, full);
    return overlay_put(t, IDB_VK_PUT, &t->vbuf);
}

int idb_delete(idb_txn *t, const char *table, const idb_val *key)
{
    const idb_stable *tab;
    int rc = want_table(t, table, 1, &tab);

    if (rc)
        return rc;
    rc = encode_key(t, tab, key);
    if (rc)
        return rc;
    rc = lookup(t, tab, t->kbuf.p, t->kbuf.len, NULL, NULL);
    if (rc <= 0)
        return rc;
    rc = overlay_put(t, IDB_VK_TOMB, NULL);
    return rc ? rc : 1;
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
    rc = idb_counter_set(&t->counters, tab->id, now + 1);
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

        marks[*n] = (frame_mark){idb_log_frame_begin(b, type, seq), type};
        idb_buf_put_str(b, r->key, r->klen);
        idb_buf_put(b, r->val, r->vlen);
        idb_log_frame_end(b, marks[(*n)++].off);
    }
    for (int i = 0; i < t->counters.n; i++) {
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
    uint64_t seq = t->snap + 1, off;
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
    if (rc == 0) {
        idb_log_commit(&b, seq, idb_wall_us(), db->store_id, (uint32_t)n);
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
    if (t->mode == IDB_WRITE && (t->nwrites || t->counters.n || t->new_schema))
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
    rc = idb_begin(db, IDB_WRITE, &t);
    if (rc)
        return rc;
    t->new_schema = idb_schema_clone(t->schema);
    if (!t->new_schema) {
        idb_rollback(t);
        return IDB_ENOMEM;
    }
    rc = def ? idb_schema_add_table(t->new_schema, def)
             : idb_schema_add_column(t->new_schema, table, col);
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

/* ---- visible rows of a table (read transactions) ---- */

int idb_txn_rows(idb_txn *t, const char *table, idb_row_cb cb, void *arg)
{
    const idb_stable *tab;
    idb_val *row;
    idb_mem_it it;
    const idb_mem_rec *r, *base;
    uint8_t prefix[9];
    size_t plen;
    int rc = want_table(t, table, 0, &tab);

    if (rc)
        return rc;
    if (t->mode != IDB_READ || !cb)
        return IDB_EARG;
    t->kbuf.len = 0;
    idb_key_put_id(&t->kbuf, tab->id);
    if (t->kbuf.failed)
        return IDB_ENOMEM;
    plen = t->kbuf.len;
    memcpy(prefix, t->kbuf.p, plen);
    pthread_rwlock_rdlock(&t->db->rw);
    idb_mem_seek(t->db->mem, &it, prefix, plen, UINT64_MAX);
    while ((r = idb_mem_rec_at(&it)) && r->klen >= plen && memcmp(r->key, prefix, plen) == 0) {
        const uint8_t *key = r->key;
        size_t klen = r->klen;

        rc = gather(t, &it, key, klen, t->snap, &base, 1);
        if (rc <= 0) {
            if (rc < 0)
                break;
            continue;
        }
        idb_arena_reset(&t->scratch);
        row = idb_arena_alloc(&t->scratch, (size_t)tab->ncols * sizeof(*row));
        rc = row ? materialize(t, tab, key, klen, base, NULL, row, &t->scratch) : IDB_ENOMEM;
        if (rc == 0)
            rc = cb(arg, row, tab->ncols);
        if (rc)
            break;
    }
    pthread_rwlock_unlock(&t->db->rw);
    return rc < 0 ? rc : 0;
}
