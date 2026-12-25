/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file arena.h
 * @brief Per-statement bump allocator: every AST node, list and name of one parsed statement lives
 *        in one arena and is freed with it in one call.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * Chunks come from malloc (64 KiB, or larger for one big request). Allocations are 8-byte
 * aligned and zero-filled. A failed malloc sets the arena's oom flag and returns NULL; the parser
 * checks the flag once per statement. idb_sql_arena_bytes reports what is held, for tests.
 */
#ifndef IDB_SQL_ARENA_H
#define IDB_SQL_ARENA_H

#include <stddef.h>

typedef struct idb_sql_arena_chunk idb_sql_arena_chunk;

typedef struct {
    idb_sql_arena_chunk *head;
    size_t used;        /* bytes used in head */
    size_t cap;         /* bytes available in head */
    size_t held;        /* total bytes malloc'ed */
    int oom;            /* 1 after any failed allocation */
} idb_sql_arena;

/** Start an empty arena (no allocation until the first request). */
void idb_sql_arena_init(idb_sql_arena *a);

/** Free every chunk; the arena is empty and reusable afterwards. NULL is a no-op. */
void idb_sql_arena_free(idb_sql_arena *a);

/** n zeroed bytes, 8-byte aligned; NULL (and a->oom = 1) on failure. n = 0 gives a valid pointer. */
void *idb_sql_arena_alloc(idb_sql_arena *a, size_t n);

/** A NUL-terminated copy of n bytes at s. */
char *idb_sql_arena_strndup(idb_sql_arena *a, const char *s, size_t n);

/** Bytes currently malloc'ed by the arena. */
size_t idb_sql_arena_bytes(const idb_sql_arena *a);

#endif /* IDB_SQL_ARENA_H */
