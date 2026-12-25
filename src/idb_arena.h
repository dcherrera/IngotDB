/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_arena.h
 * @brief A chunked bump allocator: many allocations, freed together. Memory handed out never
 *        moves, so pointers into it stay valid until idb_arena_reset or idb_arena_free.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Used for the memtable (records live until the store closes) and for each transaction's
 * per-call scratch (values handed back to the caller).
 */
#ifndef IDB_ARENA_H
#define IDB_ARENA_H

#include <stddef.h>
#include <stdint.h>

typedef struct idb_arena_chunk idb_arena_chunk;

/** Zero-initialise ({0}); chunk_size 0 = 64 KiB. */
typedef struct {
    idb_arena_chunk *head; /* newest chunk first */
    size_t chunk_size;
    size_t bytes;          /* total bytes of all chunks (memory held) */
} idb_arena;

/** n bytes, 8-byte aligned (n = 0 gives a valid unique pointer). NULL when out of memory. */
void *idb_arena_alloc(idb_arena *a, size_t n);
/** A copy of p[0..n) in the arena. NULL when out of memory. */
void *idb_arena_dup(idb_arena *a, const void *p, size_t n);
/** Forget every allocation; keeps the newest chunk for reuse. */
void idb_arena_reset(idb_arena *a);
void idb_arena_free(idb_arena *a);

#endif /* IDB_ARENA_H */
