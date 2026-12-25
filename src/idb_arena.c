/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_arena.c
 * @brief Implementation of the chunked bump allocator.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_arena.h"

#include <stdlib.h>
#include <string.h>

struct idb_arena_chunk {
    idb_arena_chunk *next;
    size_t size; /* usable bytes in data[] */
    size_t used;
    _Alignas(8) uint8_t data[];
};

static size_t round8(size_t n)
{
    return (n + 7) & ~(size_t)7;
}

void *idb_arena_alloc(idb_arena *a, size_t n)
{
    idb_arena_chunk *c = a->head;
    size_t want = round8(n ? n : 1), size;

    if (want < n)
        return NULL;
    if (!c || c->size - c->used < want) {
        size = a->chunk_size ? a->chunk_size : 65536;
        if (want > size / 4)
            size = want; /* a big allocation gets a chunk of its own */
        if (size > SIZE_MAX - sizeof(*c))
            return NULL;
        c = malloc(sizeof(*c) + size);
        if (!c)
            return NULL;
        c->size = size;
        c->used = 0;
        if (a->head && size == want && a->head->size - a->head->used >= 64) {
            /* keep filling the current chunk: put the dedicated one behind it */
            c->next = a->head->next;
            a->head->next = c;
        } else {
            c->next = a->head;
            a->head = c;
        }
        a->bytes += size;
    }
    c->used += want;
    return c->data + c->used - want;
}

void *idb_arena_dup(idb_arena *a, const void *p, size_t n)
{
    void *d = idb_arena_alloc(a, n);

    if (d && n)
        memcpy(d, p, n);
    return d;
}

void idb_arena_reset(idb_arena *a)
{
    idb_arena_chunk *keep = a->head, *c;

    if (!keep)
        return;
    c = keep->next;
    while (c) {
        idb_arena_chunk *next = c->next;

        free(c);
        c = next;
    }
    keep->next = NULL;
    keep->used = 0;
    a->bytes = keep->size;
}

void idb_arena_free(idb_arena *a)
{
    idb_arena_chunk *c = a->head;

    while (c) {
        idb_arena_chunk *next = c->next;

        free(c);
        c = next;
    }
    a->head = NULL;
    a->bytes = 0;
}
