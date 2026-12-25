/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file arena.c
 * @brief Per-statement bump allocator (see arena.h).
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include "sql/arena.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ARENA_CHUNK_BYTES ((size_t)64 * 1024)

struct idb_sql_arena_chunk {
    idb_sql_arena_chunk *next;
    size_t size;
    /* data follows, 8-byte aligned (the header is two words) */
};

void idb_sql_arena_init(idb_sql_arena *a)
{
    memset(a, 0, sizeof *a);
}

void idb_sql_arena_free(idb_sql_arena *a)
{
    if (!a)
        return;
    for (idb_sql_arena_chunk *c = a->head; c;) {
        idb_sql_arena_chunk *next = c->next;
        free(c);
        c = next;
    }
    memset(a, 0, sizeof *a);
}

void *idb_sql_arena_alloc(idb_sql_arena *a, size_t n)
{
    size_t need = (n + 7) & ~(size_t)7;

    if (n > SIZE_MAX / 2) {
        a->oom = 1;
        return NULL;
    }
    if (!a->head || a->cap - a->used < need) {
        size_t data = need > ARENA_CHUNK_BYTES ? need : ARENA_CHUNK_BYTES;
        idb_sql_arena_chunk *c = malloc(sizeof *c + data);
        if (!c) {
            a->oom = 1;
            return NULL;
        }
        c->size = data;
        c->next = a->head;
        a->head = c;
        a->used = 0;
        a->cap = data;
        a->held += sizeof *c + data;
    }
    unsigned char *p = (unsigned char *)(a->head + 1) + a->used;
    a->used += need;
    memset(p, 0, need);
    return p;
}

char *idb_sql_arena_strndup(idb_sql_arena *a, const char *s, size_t n)
{
    char *p = idb_sql_arena_alloc(a, n + 1);
    if (p && n)
        memcpy(p, s, n);
    return p;
}

size_t idb_sql_arena_bytes(const idb_sql_arena *a)
{
    return a->held;
}
