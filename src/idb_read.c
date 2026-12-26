/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_read.c
 * @brief Implementation of the point read path (spec §9.1 "Get"): a write transaction's
 *        overlay, then the view's memtable at the snapshot, then each segment newest first
 *        (bloom filter, directory search, cached block, in-block search); and the resolution
 *        of a key's versions (a put or tombstone with appends above it) into a row.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "idb_row.h"

void idb_res_reset(idb_resolved *r)
{
    r->state = 0;
    r->base = NULL;
    r->nbase = 0;
    r->apps = NULL; /* the arrays live in the caller's arena, reset with it */
    r->alens = NULL;
    r->napps = r->capapps = 0;
    r->app_bytes = 0;
}

int idb_res_push(idb_resolved *r, int kind, const uint8_t *val, size_t vlen, idb_arena *a)
{
    if (r->state)
        return 1;
    if (kind == IDB_VK_PUT) {
        r->state = 1;
        r->base = val;
        r->nbase = vlen;
        return 1;
    }
    if (kind == IDB_VK_TOMB) {
        r->state = 2;
        return 1;
    }
    if (kind != IDB_VK_APPEND)
        return IDB_ECORRUPT;
    if (r->napps == r->capapps) { /* grown in the arena; the old arrays are left there */
        int cap = r->capapps ? r->capapps * 2 : 8;
        const uint8_t **apps = idb_arena_alloc(a, (size_t)cap * sizeof(*apps));
        size_t *lens = idb_arena_alloc(a, (size_t)cap * sizeof(*lens));

        if (!apps || !lens)
            return IDB_ENOMEM;
        if (r->napps) {
            memcpy(apps, r->apps, (size_t)r->napps * sizeof(*apps));
            memcpy(lens, r->alens, (size_t)r->napps * sizeof(*lens));
        }
        r->apps = apps;
        r->alens = lens;
        r->capapps = cap;
    }
    r->apps[r->napps] = val;
    r->alens[r->napps++] = vlen;
    r->app_bytes += vlen;
    return 0;
}

int idb_res_end(const idb_resolved *r)
{
    if (r->state == 1)
        return 1;
    return r->napps ? IDB_ECORRUPT : 0; /* appends over a tombstone or over nothing */
}

/* The memtable's versions of key at snap, newest first. Caller holds db->rw. */
static int push_mem(const idb_mem *m, const uint8_t *key, size_t klen, uint64_t snap,
                    idb_resolved *r, idb_arena *a)
{
    idb_mem_it it;
    const idb_mem_rec *rec;
    int rc = 0;

    idb_mem_seek(m, &it, key, klen, snap);
    for (; rc == 0 && (rec = idb_mem_rec_at(&it)) &&
           idb_key_cmp(rec->key, rec->klen, key, klen) == 0;
         idb_mem_next(&it))
        rc = idb_res_push(r, rec->kind, rec->val, rec->vlen, a);
    return rc;
}

/* Segment s's newest version of key at or below snap (copied into a). @return 1 resolved,
 * 0 not in s, < 0 */
static int push_seg(idb_seg *s, const uint8_t *key, size_t klen, uint64_t snap,
                    idb_resolved *r, idb_arena *a)
{
    idb_seg_cur c = {0};
    idb_mem_rec rec;
    int rc;

    if (s->seq_lo > snap || idb_key_cmp(key, klen, s->key_lo, s->nkey_lo) < 0 ||
        idb_key_cmp(key, klen, s->key_hi, s->nkey_hi) > 0 || !idb_seg_may_contain(s, key, klen))
        return 0;
    rc = idb_seg_cur_seek(&c, s, key, klen, snap);
    if (rc == 0 && c.b) {
        idb_seg_cur_rec(&c, &rec);
        if (idb_key_cmp(rec.key, rec.klen, key, klen) == 0) {
            const uint8_t *v = rec.vlen ? idb_arena_dup(a, rec.val, rec.vlen) : NULL;

            rc = rec.vlen && !v ? IDB_ENOMEM : idb_res_push(r, rec.kind, v, rec.vlen, a);
        }
    }
    idb_seg_cur_close(&c);
    return rc;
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

int idb_read_point(idb_txn *t, const uint8_t *key, size_t klen, idb_resolved *r, idb_arena *a)
{
    const idb_mem_rec *ov = overlay_rec(t, key, klen);
    const idb_view *v = t->view;
    int rc = 0;

    idb_res_reset(r);
    if (ov)
        rc = idb_res_push(r, ov->kind, ov->val, ov->vlen, a);
    if (rc == 0) {
        pthread_rwlock_rdlock(&t->db->rw);
        rc = push_mem(v->mem, key, klen, t->snap, r, a);
        pthread_rwlock_unlock(&t->db->rw);
    }
    for (int i = 0; rc == 0 && i < v->nsegs; i++)
        rc = push_seg(v->segs[i], key, klen, t->snap, r, a);
    return rc < 0 ? rc : idb_res_end(r);
}

int idb_read_row(const idb_stable *tab, const uint8_t *key, size_t klen, const idb_resolved *r,
                 idb_val *row, idb_arena *a, const idb_blob_src *bs)
{
    int types[IDB_KEY_MAXCOLS];
    const uint8_t **recs;
    size_t *lens;
    uint64_t id;
    int rc;

    for (int c = 0; c < tab->nkey; c++)
        types[c] = tab->cols[c].type;
    rc = idb_key_decode(key, klen, &id, types, row, tab->nkey, a);
    if (rc == 0)
        rc = id == tab->id ? idb_row_decode(tab, r->base, r->nbase, row) : IDB_ECORRUPT;
    if (rc || r->napps == 0)
        return rc == IDB_ENOMEM ? rc : rc ? IDB_ECORRUPT : 0;
    for (int c = tab->nkey; c < tab->ncols; c++) { /* appends go on the bytes, not the ref */
        if (row[c].type & IDB_VAL_EXTENT) {
            rc = bs ? idb_blob_load(bs, &row[c], a) : IDB_ECORRUPT;
            if (rc)
                return rc;
        }
    }
    recs = idb_arena_alloc(a, (size_t)r->napps * sizeof(*recs));
    lens = idb_arena_alloc(a, (size_t)r->napps * sizeof(*lens));
    if (!recs || !lens)
        return IDB_ENOMEM;
    for (int i = 0; i < r->napps; i++) { /* oldest first */
        recs[i] = r->apps[r->napps - 1 - i];
        lens[i] = r->alens[r->napps - 1 - i];
    }
    return idb_row_apply_appends(tab, row, recs, lens, r->napps, a);
}
