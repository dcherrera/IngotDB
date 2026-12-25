/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_cache.h
 * @brief The decoded-block cache (spec D-M3): one LRU per open store, shared by its threads,
 *        bounded in bytes (default 8 MiB). Entries are keyed by (segment uid, block index) and
 *        pinned while a reader uses them; it also lends out IngotTS decoder contexts.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * A pinned entry is never freed or changed. Eviction takes the least recently used unpinned
 * entries until the bytes fit; pinned entries can push the total over the cap until they are
 * released. A miss runs the loader without the cache lock (decodes run in parallel); if two
 * threads load the same block, the first insert wins and the other's copy is freed.
 *
 * Thread safety: every call is thread-safe (one mutex).
 */
#ifndef IDB_CACHE_H
#define IDB_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "idb_ingotts.h"

#define IDB_CACHE_DEFAULT (8u << 20)

typedef struct idb_cblock {
    uint64_t uid;
    uint32_t blk;
    uint8_t *data;      /* the decoded block (owned) */
    size_t len;
    /* private to idb_cache.c */
    int refs;
    int in_map;
    struct idb_cblock *hnext, *prev, *next;
} idb_cblock;

typedef struct {
    uint64_t hits, misses, evictions;
    size_t bytes;       /* data + entry overhead of the entries held */
    size_t entries;
} idb_cache_stats;

typedef struct idb_cache idb_cache;

/** Load a block: set *data (malloc'd, the cache frees it) and *len. @return 0 or IDB_E* */
typedef int (*idb_cache_load_fn)(void *arg, idb_its_dctx *d, uint8_t **data, size_t *len);

/** cap = bytes held (0 = IDB_CACHE_DEFAULT). NULL when out of memory. */
idb_cache *idb_cache_new(size_t cap);
/** Free the cache. No entry may be pinned. NULL is a no-op. */
void idb_cache_free(idb_cache *c);

/** The pinned entry for (uid, blk), loading it on a miss. @return 0 or the loader's error */
int idb_cache_get(idb_cache *c, uint64_t uid, uint32_t blk, idb_cache_load_fn load, void *arg,
                  idb_cblock **out);
/** Unpin. NULL is a no-op. */
void idb_cache_release(idb_cache *c, idb_cblock *b);
/** Forget every entry of uid (a segment being closed); pinned ones go at their release. */
void idb_cache_drop(idb_cache *c, uint64_t uid);
void idb_cache_get_stats(idb_cache *c, idb_cache_stats *st);

/** A process-unique id for a newly opened segment (never reused). */
uint64_t idb_cache_new_uid(void);

#endif /* IDB_CACHE_H */
