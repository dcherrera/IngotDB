/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_view.c
 * @brief Implementation of views (idb_internal.h): a memtable plus the open segments, reference
 *        counted so a transaction keeps reading what it began with while a seal or a manifest
 *        reload installs the next view.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

#include "idb_key.h"

idb_view *idb_view_new(idb_mem *mem, uint64_t base_seq)
{
    idb_view *v = calloc(1, sizeof(*v));

    if (!v)
        return NULL;
    atomic_init(&v->refs, 1);
    v->mem = mem;
    v->base_seq = base_seq;
    return v;
}

void idb_view_ref(idb_view *v)
{
    atomic_fetch_add_explicit(&v->refs, 1, memory_order_relaxed);
}

void idb_view_unref(idb_view *v)
{
    if (!v || atomic_fetch_sub_explicit(&v->refs, 1, memory_order_acq_rel) != 1)
        return;
    for (int i = 0; i < v->nsegs; i++)
        idb_seg_unref(v->segs[i]);
    free(v->segs);
    for (int i = 0; i < v->nblobs; i++)
        idb_blobshard_unref(v->blobs[i]);
    free(v->blobs);
    for (int i = 0; i < v->ndicts; i++)
        idb_dict_unref(v->dicts[i]);
    free(v->dicts);
    idb_mem_free(v->mem);
    free(v);
}

idb_view *idb_view_pin(idb *db)
{
    idb_view *v;

    pthread_rwlock_rdlock(&db->rw);
    v = db->view;
    idb_view_ref(v);
    pthread_rwlock_unlock(&db->rw);
    return v;
}

/*
 * Level 0 newest first (seq ranges disjoint), then level 1 by key (key ranges disjoint), every
 * level-1 version older than every level-0 one, all below the checkpoint. Then the first
 * version of a key met in this order is its newest: at most one level-1 segment holds a key.
 */
static int order_segs(idb_seg **s, int n, uint64_t next_seq, int *nl0)
{
    int l0 = 0;

    for (int i = 1; i < n; i++) { /* insertion sort: a store has few segments */
        idb_seg *x = s[i];
        int j = i;

        while (j > 0 && (s[j - 1]->level > x->level ||
                         (s[j - 1]->level == x->level &&
                          (x->level == 0 ? s[j - 1]->seq_hi < x->seq_hi
                                         : idb_key_cmp(s[j - 1]->key_lo, s[j - 1]->nkey_lo,
                                                       x->key_lo, x->nkey_lo) > 0)))) {
            s[j] = s[j - 1];
            j--;
        }
        s[j] = x;
    }
    while (l0 < n && s[l0]->level == 0)
        l0++;
    for (int i = 0; i < n; i++) {
        if (s[i]->seq_hi >= next_seq || s[i]->level > 1)
            return IDB_ECORRUPT;
        if (i + 1 < l0 && s[i + 1]->seq_hi >= s[i]->seq_lo)
            return IDB_ECORRUPT;
        if (i >= l0 && i + 1 < n &&
            idb_key_cmp(s[i]->key_hi, s[i]->nkey_hi, s[i + 1]->key_lo, s[i + 1]->nkey_lo) >= 0)
            return IDB_ECORRUPT;
        if (i >= l0 && l0 > 0 && s[i]->seq_hi >= s[l0 - 1]->seq_lo)
            return IDB_ECORRUPT;
    }
    *nl0 = l0;
    return 0;
}

static int copy_mem(const idb_mem *from, uint64_t min_seq, idb_mem *to)
{
    idb_mem_it it;
    const idb_mem_rec *r;
    int rc = 0;

    idb_mem_seek(from, &it, NULL, 0, 0);
    for (; rc == 0 && (r = idb_mem_rec_at(&it)); idb_mem_next(&it)) {
        if (r->seq >= min_seq)
            rc = idb_mem_add(to, r->key, r->klen, r->seq, r->kind, r->val, r->vlen);
    }
    return rc;
}

int idb_view_build(idb *db, const idb_manifest *m, const idb_view *old, idb_view **out)
{
    idb_mem *mem = idb_mem_new();
    idb_view *v = mem ? idb_view_new(mem, m->next_seq) : NULL;
    int rc = 0;

    *out = NULL;
    if (!v) {
        idb_mem_free(mem);
        return IDB_ENOMEM;
    }
    rc = idb_view_build_blobs(db, m, old, v);
    if (rc == 0 && m->nsegs) {
        v->segs = calloc((size_t)m->nsegs, sizeof(*v->segs));
        if (!v->segs)
            rc = IDB_ENOMEM;
    }
    for (int i = 0; rc == 0 && i < m->nsegs; i++) {
        const idb_man_seg *ms = &m->segs[i];
        idb_seg *s = NULL;

        for (int j = 0; old && j < old->nsegs && !s; j++) {
            if (old->segs[j]->number == ms->number) {
                s = old->segs[j];
                idb_seg_ref(s);
            }
        }
        if (!s) {
            idb_seg_expect e = {.number = ms->number, .level = ms->level,
                                .seq_lo = ms->seq_lo, .seq_hi = ms->seq_hi,
                                .key_lo = ms->key_lo, .key_hi = ms->key_hi,
                                .nkey_lo = ms->nkey_lo, .nkey_hi = ms->nkey_hi,
                                .bytes = ms->bytes, .xxh64 = ms->xxh64,
                                .dicts = v->dicts, .ndicts = v->ndicts};

            rc = idb_seg_open(db->io, db->dir, &e, db->cache, &s);
        } else if (s->seq_lo != ms->seq_lo || s->seq_hi != ms->seq_hi || s->level != ms->level) {
            rc = IDB_ECORRUPT; /* the same number naming another segment */
        }
        if (s)
            v->segs[v->nsegs++] = s;
    }
    if (rc == 0)
        rc = order_segs(v->segs, v->nsegs, m->next_seq, &v->nl0);
    if (rc == 0 && old) {
        pthread_rwlock_rdlock(&db->rw);
        rc = copy_mem(old->mem, m->next_seq, mem);
        pthread_rwlock_unlock(&db->rw);
    }
    if (rc) {
        idb_view_unref(v);
        return rc;
    }
    *out = v;
    return 0;
}
