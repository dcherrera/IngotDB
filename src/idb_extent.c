/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_extent.c
 * @brief Implementation of blob extents in the store (spec §7.6): moving big values into a
 *        transaction's blob shard, loading refs back through a view (or the transaction's own
 *        unsealed shard), the blob shards and dictionaries every view holds open, and the
 *        shards a committed transaction names.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Why views hold blob shards open: a compaction may unlink a shard it rewrote while an older
 * transaction still reads rows naming it. Each view maps every shard its manifest names plus
 * every commit shard its memtable names (opened when the commit is applied), the way views
 * keep their segments, so an unlink never reaches a reader that could need the file.
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

#include "idb_file.h"
#include "idb_row.h"

/* ---- the view's shards ---- */

static int find_at(const idb_view *v, uint64_t n, int *at)
{
    int lo = 0, hi = v->nblobs;

    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;

        if (v->blobs[mid]->number < n)
            lo = mid + 1;
        else
            hi = mid;
    }
    *at = lo;
    return lo < v->nblobs && v->blobs[lo]->number == n;
}

idb_blobshard *idb_view_blob(const idb_view *v, uint64_t n)
{
    int at;

    return find_at(v, n, &at) ? v->blobs[at] : NULL;
}

int idb_view_add_blob(idb_view *v, idb_blobshard *s)
{
    int at;

    if (find_at(v, s->number, &at))
        return 0;
    if (v->nblobs == v->capblobs) {
        int cap = v->capblobs ? v->capblobs * 2 : 8;
        idb_blobshard **b = realloc(v->blobs, (size_t)cap * sizeof(*b));

        if (!b)
            return IDB_ENOMEM;
        v->blobs = b;
        v->capblobs = cap;
    }
    memmove(v->blobs + at + 1, v->blobs + at, (size_t)(v->nblobs - at) * sizeof(*v->blobs));
    v->blobs[at] = s;
    v->nblobs++;
    idb_blobshard_ref(s);
    return 0;
}

/* ---- loading ---- */

int idb_blob_load(const idb_blob_src *bs, idb_val *v, idb_arena *a)
{
    idb_extent e;
    idb_blobshard *s = NULL;
    void *dst;
    int rc;

    if (!(v->type & IDB_VAL_EXTENT))
        return 0;
    if (idb_extent_decode(v->p, v->len, &e) != 0)
        return IDB_ECORRUPT;
    dst = idb_arena_alloc(a, (size_t)e.len);
    if (!dst || e.len > SIZE_MAX / 2)
        return IDB_ENOMEM;
    if (bs->pending && e.shard == idb_blob_writer_number(bs->pending)) {
        rc = idb_blob_writer_read(bs->pending, &e, dst);
    } else {
        pthread_rwlock_rdlock(&bs->db->rw);
        s = idb_view_blob(bs->view, e.shard);
        if (s)
            idb_blobshard_ref(s);
        pthread_rwlock_unlock(&bs->db->rw);
        rc = s ? idb_blobshard_read(s, &e, dst) : IDB_ECORRUPT; /* a ref to no shard */
        idb_blobshard_unref(s);
    }
    if (rc)
        return rc;
    v->type &= ~IDB_VAL_EXTENT;
    v->p = dst;
    v->len = (size_t)e.len;
    return 0;
}

int idb_blob_load_row(const idb_blob_src *bs, idb_val *row, int n, idb_arena *a)
{
    for (int c = 0; c < n; c++) {
        int rc = idb_blob_load(bs, &row[c], a);

        if (rc)
            return rc;
    }
    return 0;
}

/* ---- writing ---- */

static int col_xf(uint32_t flags)
{
    return flags & IDB_COL_SHUFFLE2 ? IDB_XF_SHUF2 : flags & IDB_COL_SHUFFLE4 ? IDB_XF_SHUF4 : 0;
}

int idb_blob_externalize(idb *db, idb_blob_writer **w, uint64_t number, const idb_stable *tab,
                         idb_val *row, idb_arena *a)
{
    uint64_t limit = tab->blob_inline_max ? tab->blob_inline_max : IDB_BLOB_INLINE_DEFAULT;

    for (int c = tab->nkey; c < tab->ncols; c++) {
        idb_val *v = &row[c];
        idb_extent e;
        idb_buf ref = {0};
        uint8_t *p;
        int rc;

        if ((v->type != IDB_TEXT && v->type != IDB_BLOB) || v->len <= limit ||
            tab->cols[c].type != v->type)
            continue; /* a dynamic (SQL) column keeps its value inline: a ref has no type */
        if (!*w) {
            rc = idb_blob_writer_new(db->io, db->dir, number, w);
            if (rc)
                return rc;
        }
        rc = idb_blob_writer_put(*w, v->p, v->len, col_xf(tab->cols[c].flags), &e);
        if (rc)
            return rc;
        idb_extent_encode(&ref, &e);
        p = ref.failed ? NULL : idb_arena_dup(a, ref.p, ref.len);
        v->len = ref.len;
        idb_buf_free(&ref);
        if (!p)
            return IDB_ENOMEM;
        v->type |= IDB_VAL_EXTENT;
        v->p = p;
    }
    return 0;
}

/* ---- shards a commit names ---- */

typedef struct {
    idb *db;
    idb_view *v;
} open_arg;

static int open_cb(void *arg, const idb_extent *e)
{
    open_arg *o = arg;
    idb_blobshard *s;
    int rc;

    if (idb_view_blob(o->v, e->shard))
        return 0;
    rc = idb_blobshard_open(o->db->io, o->db->dir, e->shard, &s);
    if (rc)
        return rc == IDB_ENOMEM || rc == IDB_EIO ? rc : IDB_ECORRUPT;
    rc = idb_view_add_blob(o->v, s);
    idb_blobshard_unref(s);
    return rc;
}

int idb_apply_open_blobs(idb *db, const idb_log_txn *txn)
{
    open_arg o = {db, db->view};

    for (int i = 0; i < txn->nframes; i++) {
        const idb_frame *f = &txn->frames[i];
        idb_rd r = idb_rd_init(f->payload, f->len);
        size_t klen;
        int rc;

        if (f->type != IDB_FR_PUT)
            continue;
        idb_rd_str(&r, &klen);
        if (r.bad)
            return IDB_ECORRUPT;
        rc = idb_row_extents(r.p, idb_rd_left(&r), open_cb, &o);
        if (rc)
            return rc;
    }
    return 0;
}

/* ---- views ---- */

int idb_view_build_blobs(idb *db, const idb_manifest *m, const idb_view *old, idb_view *v)
{
    int rc = 0;

    if (m->ndicts) {
        v->dicts = calloc((size_t)m->ndicts, sizeof(*v->dicts));
        if (!v->dicts)
            return IDB_ENOMEM;
    }
    for (int i = 0; i < m->ndicts && rc == 0; i++) {
        idb_dict *d = NULL;

        for (int j = 0; old && j < old->ndicts && !d; j++) {
            if (memcmp(old->dicts[j]->sha, m->dicts[i].sha256, 32) == 0) {
                d = old->dicts[j];
                idb_dict_ref(d);
            }
        }
        if (!d)
            rc = idb_dict_load(db->io, db->dir, m->dicts[i].sha256, (size_t)m->dicts[i].bytes, -1,
                               &d);
        if (d)
            v->dicts[v->ndicts++] = d;
    }
    for (int i = 0; old && i < old->nblobs && rc == 0; i++) {
        uint64_t n = old->blobs[i]->number;

        if (IDB_FILE_TAG(n) == 0 && n >= m->next_seq) /* a commit shard of an unsealed log */
            rc = idb_view_add_blob(v, old->blobs[i]);
    }
    for (int i = 0; i < m->nblobs && rc == 0; i++) {
        idb_blobshard *s = old ? idb_view_blob(old, m->blobs[i].number) : NULL;

        if (s) {
            rc = idb_view_add_blob(v, s);
            continue;
        }
        rc = idb_blobshard_open(db->io, db->dir, m->blobs[i].number, &s);
        if (rc == 0) {
            rc = idb_view_add_blob(v, s);
            idb_blobshard_unref(s);
        }
    }
    return rc;
}

/* ---- the manifest's blob shards ---- */

int idb_manifest_blobs(idb_manifest *m, const idb_bdeltas *d, const idb_bnew *adds, int nadds,
                       uint64_t **drop, int *ndrop)
{
    idb_man_blob *v = malloc((size_t)(m->nblobs + nadds + 1) * sizeof(*v));
    uint64_t *dr = malloc((size_t)(m->nblobs + nadds + 1) * sizeof(*dr));
    int n = 0, nd = 0;

    *drop = NULL;
    *ndrop = 0;
    if (!v || !dr) {
        free(v);
        free(dr);
        return IDB_ENOMEM;
    }
    for (int i = 0; i < m->nblobs; i++) {
        int64_t live = (int64_t)m->blobs[i].live + idb_bdeltas_get(d, m->blobs[i].number);

        if (live < 0 || (uint64_t)live > m->blobs[i].bytes) {
            free(v);
            free(dr);
            return IDB_ECORRUPT; /* the accounting went wrong: fail closed */
        }
        if (live == 0)
            dr[nd++] = m->blobs[i].number;
        else
            v[n++] = (idb_man_blob){m->blobs[i].number, m->blobs[i].bytes, (uint64_t)live};
    }
    for (int i = 0; i < nadds; i++) {
        int64_t live = idb_bdeltas_get(d, adds[i].shard);

        if (live < 0 || (uint64_t)live > adds[i].bytes) {
            free(v);
            free(dr);
            return IDB_ECORRUPT;
        }
        if (live == 0) {
            dr[nd++] = adds[i].shard;
            continue;
        }
        v[n] = (idb_man_blob){adds[i].shard, adds[i].bytes, (uint64_t)live};
        for (int j = n++; j > 0 && v[j - 1].number > v[j].number; j--) { /* by number */
            idb_man_blob x = v[j];

            v[j] = v[j - 1];
            v[j - 1] = x;
        }
    }
    free(m->blobs);
    m->blobs = v;
    m->nblobs = n;
    *drop = dr;
    *ndrop = nd;
    return 0;
}

void idb_unlink_blobs(const idb *db, const uint64_t *numbers, int n)
{
    char path[1024];

    for (int i = 0; i < n; i++) {
        if (idb_blob_path(path, sizeof path, db->dir, numbers[i]) == 0)
            db->io->unlink(db->io->ctx, path); /* views reading it keep their mapping */
    }
}
