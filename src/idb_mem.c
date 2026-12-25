/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_mem.c
 * @brief Implementation of the memtable skiplist (arena nodes, height p = 1/4, at most 16).
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_mem.h"

#include <stdlib.h>
#include <string.h>

#include "idb_arena.h"
#include "idb_key.h"
#include "ingotdb.h"

#define MAX_HEIGHT 16

typedef struct mem_node {
    idb_mem_rec rec;
    int height;
    struct mem_node *next[]; /* height entries */
} mem_node;

struct idb_mem {
    idb_arena arena;
    mem_node *head; /* sentinel with MAX_HEIGHT links */
    int height;     /* tallest node in use */
    uint64_t count;
    uint64_t rng;
};

idb_mem *idb_mem_new(void)
{
    idb_mem *m = calloc(1, sizeof(*m));

    if (!m)
        return NULL;
    m->arena.chunk_size = 256 * 1024;
    m->head = idb_arena_alloc(&m->arena, sizeof(mem_node) + MAX_HEIGHT * sizeof(mem_node *));
    if (!m->head) {
        free(m);
        return NULL;
    }
    memset(m->head, 0, sizeof(mem_node) + MAX_HEIGHT * sizeof(mem_node *));
    m->head->height = MAX_HEIGHT;
    m->height = 1;
    m->rng = 0x9E3779B97F4A7C15ULL;
    return m;
}

void idb_mem_free(idb_mem *m)
{
    if (!m)
        return;
    idb_arena_free(&m->arena);
    free(m);
}

static int random_height(idb_mem *m)
{
    int h = 1;

    m->rng ^= m->rng << 13;
    m->rng ^= m->rng >> 7;
    m->rng ^= m->rng << 17;
    for (uint64_t r = m->rng; h < MAX_HEIGHT && (r & 3) == 0; r >>= 2)
        h++;
    return h;
}

/* Record order: key ascending, then seq descending. */
static int rec_cmp(const idb_mem_rec *r, const void *key, size_t klen, uint64_t seq)
{
    int c = idb_key_cmp(r->key, r->klen, key, klen);

    if (c)
        return c;
    return r->seq > seq ? -1 : r->seq < seq;
}

/* The last node before (key, seq) at each level, into prev[] (may be NULL). */
static mem_node *find_ge(const idb_mem *m, const void *key, size_t klen, uint64_t seq,
                         mem_node **prev)
{
    mem_node *x = m->head;

    for (int lvl = m->height - 1; lvl >= 0; lvl--) {
        while (x->next[lvl] && rec_cmp(&x->next[lvl]->rec, key, klen, seq) < 0)
            x = x->next[lvl];
        if (prev)
            prev[lvl] = x;
    }
    return x->next[0];
}

int idb_mem_add_undo(idb_mem *m, const void *key, size_t klen, uint64_t seq, int kind,
                     const void *val, size_t vlen, idb_mem_undo_rec *u)
{
    mem_node *prev[MAX_HEIGHT], *x;
    const uint8_t *v = NULL;
    int h;

    x = find_ge(m, key, klen, seq, prev);
    if (vlen) {
        v = idb_arena_dup(&m->arena, val, vlen);
        if (!v)
            return IDB_ENOMEM;
    }
    if (x && rec_cmp(&x->rec, key, klen, seq) == 0) {
        if (u)
            *u = (idb_mem_undo_rec){x, 1, x->rec.kind, x->rec.val, x->rec.vlen};
        x->rec.kind = kind; /* same version again: replace */
        x->rec.val = v;
        x->rec.vlen = vlen;
        return 0;
    }
    h = random_height(m);
    x = idb_arena_alloc(&m->arena, sizeof(mem_node) + (size_t)h * sizeof(mem_node *));
    if (!x)
        return IDB_ENOMEM;
    x->rec.key = idb_arena_dup(&m->arena, key, klen);
    if (!x->rec.key)
        return IDB_ENOMEM;
    x->rec.klen = klen;
    x->rec.seq = seq;
    x->rec.kind = kind;
    x->rec.val = v;
    x->rec.vlen = vlen;
    x->height = h;
    for (int lvl = m->height; lvl < h; lvl++)
        prev[lvl] = m->head;
    if (h > m->height)
        m->height = h;
    for (int lvl = 0; lvl < h; lvl++) {
        x->next[lvl] = prev[lvl]->next[lvl];
        prev[lvl]->next[lvl] = x;
    }
    m->count++;
    if (u)
        *u = (idb_mem_undo_rec){x, 0, 0, NULL, 0};
    return 0;
}

int idb_mem_add(idb_mem *m, const void *key, size_t klen, uint64_t seq, int kind,
                const void *val, size_t vlen)
{
    return idb_mem_add_undo(m, key, klen, seq, kind, val, vlen, NULL);
}

void idb_mem_undo(idb_mem *m, const idb_mem_undo_rec *u)
{
    mem_node *prev[MAX_HEIGHT], *x = u->node;

    if (u->existed) {
        x->rec.kind = u->kind;
        x->rec.val = u->val;
        x->rec.vlen = u->vlen;
        return;
    }
    find_ge(m, x->rec.key, x->rec.klen, x->rec.seq, prev);
    for (int lvl = 0; lvl < x->height; lvl++) {
        if (prev[lvl]->next[lvl] == x)
            prev[lvl]->next[lvl] = x->next[lvl]; /* x keeps its links: cursors on it move on */
    }
    m->count--;
}

void idb_mem_seek(const idb_mem *m, idb_mem_it *it, const void *key, size_t klen, uint64_t seq)
{
    it->node = key ? find_ge(m, key, klen, seq, NULL) : m->head->next[0];
}

const idb_mem_rec *idb_mem_rec_at(const idb_mem_it *it)
{
    return it->node ? &((const mem_node *)it->node)->rec : NULL;
}

void idb_mem_next(idb_mem_it *it)
{
    if (it->node)
        it->node = ((const mem_node *)it->node)->next[0];
}

uint64_t idb_mem_count(const idb_mem *m)
{
    return m->count;
}

size_t idb_mem_bytes(const idb_mem *m)
{
    return m->arena.bytes;
}

void idb_mem_seek_before(const idb_mem *m, idb_mem_it *it, const void *key, size_t klen)
{
    mem_node *x = m->head;

    for (int lvl = m->height - 1; lvl >= 0; lvl--) {
        while (x->next[lvl] && (!key || idb_key_cmp(x->next[lvl]->rec.key,
                                                    x->next[lvl]->rec.klen, key, klen) < 0))
            x = x->next[lvl];
    }
    /* x = the oldest record of that key: its newest comes first in record order */
    it->node = x == m->head ? NULL : find_ge(m, x->rec.key, x->rec.klen, UINT64_MAX, NULL);
}
