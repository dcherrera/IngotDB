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

/* Newest first; seq ranges must not overlap and must lie below the checkpoint. */
static int order_segs(idb_seg **s, int n, uint64_t next_seq)
{
    for (int i = 1; i < n; i++) { /* insertion sort: a store has few segments */
        idb_seg *x = s[i];
        int j = i;

        while (j > 0 && s[j - 1]->seq_hi < x->seq_hi) {
            s[j] = s[j - 1];
            j--;
        }
        s[j] = x;
    }
    for (int i = 0; i < n; i++) {
        if (s[i]->seq_hi >= next_seq || (i + 1 < n && s[i + 1]->seq_hi >= s[i]->seq_lo))
            return IDB_ECORRUPT;
    }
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
    if (m->nsegs) {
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
                                .bytes = ms->bytes, .xxh64 = ms->xxh64};

            rc = idb_seg_open(db->io, db->dir, &e, db->cache, &s);
        } else if (s->seq_lo != ms->seq_lo || s->seq_hi != ms->seq_hi || s->level != ms->level) {
            rc = IDB_ECORRUPT; /* the same number naming another segment */
        }
        if (s)
            v->segs[v->nsegs++] = s;
    }
    if (rc == 0)
        rc = order_segs(v->segs, v->nsegs, m->next_seq);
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
