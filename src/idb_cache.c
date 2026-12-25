/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_cache.c
 * @brief Implementation of the decoded-block LRU: a chained hash table plus a doubly linked
 *        recency list (most recent at the head), and a free list of decoder contexts.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_cache.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "ingotdb.h"

#define DCTX_KEEP 8

struct idb_cache {
    pthread_mutex_t mu;
    size_t cap;
    idb_cblock **tab;
    size_t nbuckets;   /* power of two */
    idb_cblock *head, *tail;
    idb_cache_stats st;
    idb_its_dctx *dctx[DCTX_KEEP];
    int ndctx;
};

static atomic_uint_fast64_t next_uid = 1;

uint64_t idb_cache_new_uid(void)
{
    return (uint64_t)atomic_fetch_add(&next_uid, 1);
}

static size_t entry_bytes(const idb_cblock *b)
{
    return b->len + sizeof(*b);
}

static size_t bucket_of(const idb_cache *c, uint64_t uid, uint32_t blk)
{
    uint64_t h = (uid * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)blk * 0xC2B2AE3D27D4EB4FULL);

    return (size_t)(h ^ (h >> 29)) & (c->nbuckets - 1);
}

idb_cache *idb_cache_new(size_t cap)
{
    idb_cache *c = calloc(1, sizeof(*c));

    if (!c)
        return NULL;
    c->cap = cap ? cap : IDB_CACHE_DEFAULT;
    c->nbuckets = 256;
    c->tab = calloc(c->nbuckets, sizeof(*c->tab));
    if (!c->tab) {
        free(c);
        return NULL;
    }
    pthread_mutex_init(&c->mu, NULL);
    return c;
}

static void entry_free(idb_cblock *b)
{
    free(b->data);
    free(b);
}

void idb_cache_free(idb_cache *c)
{
    if (!c)
        return;
    for (idb_cblock *b = c->head, *n; b; b = n) {
        n = b->next;
        entry_free(b);
    }
    for (int i = 0; i < c->ndctx; i++)
        idb_its_dctx_free(c->dctx[i]);
    pthread_mutex_destroy(&c->mu);
    free(c->tab);
    free(c);
}

/* ---- list and table (caller holds mu) ---- */

static void lru_unlink(idb_cache *c, idb_cblock *b)
{
    if (b->prev)
        b->prev->next = b->next;
    else
        c->head = b->next;
    if (b->next)
        b->next->prev = b->prev;
    else
        c->tail = b->prev;
    b->prev = b->next = NULL;
}

static void lru_push_front(idb_cache *c, idb_cblock *b)
{
    b->prev = NULL;
    b->next = c->head;
    if (c->head)
        c->head->prev = b;
    c->head = b;
    if (!c->tail)
        c->tail = b;
}

static idb_cblock *find(const idb_cache *c, uint64_t uid, uint32_t blk)
{
    idb_cblock *b = c->tab[bucket_of(c, uid, blk)];

    while (b && (b->uid != uid || b->blk != blk))
        b = b->hnext;
    return b;
}

static void tab_remove(idb_cache *c, idb_cblock *b)
{
    idb_cblock **p = &c->tab[bucket_of(c, b->uid, b->blk)];

    while (*p && *p != b)
        p = &(*p)->hnext;
    if (*p)
        *p = b->hnext;
    b->hnext = NULL;
}

/* Take b out of the cache: freed now if unpinned, else at its last release. */
static void evict(idb_cache *c, idb_cblock *b)
{
    tab_remove(c, b);
    lru_unlink(c, b);
    b->in_map = 0;
    c->st.bytes -= entry_bytes(b);
    c->st.entries--;
    if (b->refs == 0)
        entry_free(b);
}

static void grow(idb_cache *c)
{
    size_t n = c->nbuckets * 2;
    idb_cblock **tab = calloc(n, sizeof(*tab));

    if (!tab)
        return; /* longer chains, still correct */
    free(c->tab);
    c->tab = tab;
    c->nbuckets = n;
    for (idb_cblock *b = c->head; b; b = b->next) {
        size_t i = bucket_of(c, b->uid, b->blk);

        b->hnext = tab[i];
        tab[i] = b;
    }
}

static void trim(idb_cache *c)
{
    idb_cblock *b = c->tail;

    while (b && c->st.bytes > c->cap) {
        idb_cblock *prev = b->prev;

        if (b->refs == 0) {
            evict(c, b);
            c->st.evictions++;
        }
        b = prev;
    }
}

/* ---- decoder contexts ---- */

static idb_its_dctx *dctx_take(idb_cache *c)
{
    idb_its_dctx *d = NULL;

    pthread_mutex_lock(&c->mu);
    if (c->ndctx)
        d = c->dctx[--c->ndctx];
    pthread_mutex_unlock(&c->mu);
    return d ? d : idb_its_dctx_new();
}

static void dctx_give(idb_cache *c, idb_its_dctx *d)
{
    pthread_mutex_lock(&c->mu);
    if (c->ndctx < DCTX_KEEP) {
        c->dctx[c->ndctx++] = d;
        d = NULL;
    }
    pthread_mutex_unlock(&c->mu);
    idb_its_dctx_free(d);
}

/* ---- the calls ---- */

int idb_cache_get(idb_cache *c, uint64_t uid, uint32_t blk, idb_cache_load_fn load, void *arg,
                  idb_cblock **out)
{
    idb_cblock *b, *nb;
    idb_its_dctx *d;
    uint8_t *data = NULL;
    size_t len = 0;
    int rc;

    *out = NULL;
    pthread_mutex_lock(&c->mu);
    b = find(c, uid, blk);
    if (b) {
        b->refs++;
        lru_unlink(c, b);
        lru_push_front(c, b);
        c->st.hits++;
        pthread_mutex_unlock(&c->mu);
        *out = b;
        return 0;
    }
    c->st.misses++;
    pthread_mutex_unlock(&c->mu);

    d = dctx_take(c);
    rc = d ? load(arg, d, &data, &len) : IDB_ENOMEM;
    if (d)
        dctx_give(c, d);
    if (rc)
        return rc;
    nb = calloc(1, sizeof(*nb));
    if (!nb) {
        free(data);
        return IDB_ENOMEM;
    }
    nb->uid = uid;
    nb->blk = blk;
    nb->data = data;
    nb->len = len;

    pthread_mutex_lock(&c->mu);
    b = find(c, uid, blk);
    if (b) { /* another thread loaded it first */
        entry_free(nb);
    } else {
        b = nb;
        if (c->st.entries >= c->nbuckets)
            grow(c);
        b->in_map = 1;
        b->hnext = c->tab[bucket_of(c, uid, blk)];
        c->tab[bucket_of(c, uid, blk)] = b;
        c->st.bytes += entry_bytes(b);
        c->st.entries++;
    }
    b->refs++;
    if (b == nb)
        lru_push_front(c, b);
    else {
        lru_unlink(c, b);
        lru_push_front(c, b);
    }
    trim(c);
    pthread_mutex_unlock(&c->mu);
    *out = b;
    return 0;
}

void idb_cache_release(idb_cache *c, idb_cblock *b)
{
    if (!b)
        return;
    pthread_mutex_lock(&c->mu);
    if (--b->refs == 0) {
        if (!b->in_map)
            entry_free(b);
        else
            trim(c);
    }
    pthread_mutex_unlock(&c->mu);
}

void idb_cache_drop(idb_cache *c, uint64_t uid)
{
    pthread_mutex_lock(&c->mu);
    for (idb_cblock *b = c->head, *n; b; b = n) {
        n = b->next;
        if (b->uid == uid)
            evict(c, b);
    }
    pthread_mutex_unlock(&c->mu);
}

void idb_cache_get_stats(idb_cache *c, idb_cache_stats *st)
{
    pthread_mutex_lock(&c->mu);
    *st = c->st;
    pthread_mutex_unlock(&c->mu);
}
