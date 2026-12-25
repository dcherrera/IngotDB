/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_mem.h
 * @brief The memtable: an arena-allocated skiplist of version records ordered by key (memcmp)
 *        then seq (newest first). Also used as a write transaction's pending-write overlay.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * A version record is (key, seq, kind, value): kind PUT (value = row value), TOMB (no value) or
 * APPEND (value = append record, idb_row.h; resolved on read over the PUT below it). One record
 * per (key, seq): adding the same (key, seq) again replaces it, so replaying a frame twice is
 * harmless. Only a write transaction's overlay ever takes a change back (idb_mem_undo, for
 * savepoints); the memory goes when the memtable is freed, so a cursor on a record taken back
 * stays valid and moves on to the records after it.
 *
 * Thread safety: none inside. The store guards each memtable with a read-write lock (readers
 * share, the committing writer excludes).
 */
#ifndef IDB_MEM_H
#define IDB_MEM_H

#include <stddef.h>
#include <stdint.h>

enum { IDB_VK_PUT = 1, IDB_VK_TOMB = 2, IDB_VK_APPEND = 3 };

typedef struct {
    const uint8_t *key;
    size_t klen;
    uint64_t seq;
    int kind;
    const uint8_t *val;
    size_t vlen;
} idb_mem_rec;

typedef struct idb_mem idb_mem;

/** A cursor over records. Valid while the memtable lives; sees records added later. */
typedef struct {
    const void *node;
} idb_mem_it;

idb_mem *idb_mem_new(void);
void idb_mem_free(idb_mem *m);

/** Add (or replace) the record (key, seq). Key and value are copied. @return 0 or IDB_ENOMEM */
int idb_mem_add(idb_mem *m, const void *key, size_t klen, uint64_t seq, int kind,
                const void *val, size_t vlen);

/** What one idb_mem_add_undo changed, for idb_mem_undo. */
typedef struct {
    void *node;          /* the record's node */
    int existed;         /* the (key, seq) was there: kind, val, vlen are its old fields */
    int kind;
    const uint8_t *val;
    size_t vlen;
} idb_mem_undo_rec;

/** idb_mem_add that also says what it changed in *u. @return 0 or IDB_ENOMEM (nothing changed) */
int idb_mem_add_undo(idb_mem *m, const void *key, size_t klen, uint64_t seq, int kind,
                     const void *val, size_t vlen, idb_mem_undo_rec *u);
/** Take back one idb_mem_add_undo: the old fields go back, or a new record is unlinked. Changes
 *  are taken back newest first. */
void idb_mem_undo(idb_mem *m, const idb_mem_undo_rec *u);

/** Position at the first record >= (key, seq) in (key asc, seq desc) order: for a key, the
 *  newest version with seq <= the given seq. key NULL = the very first record. */
void idb_mem_seek(const idb_mem *m, idb_mem_it *it, const void *key, size_t klen, uint64_t seq);
/** Position at the newest record of the greatest key below key (key NULL = the greatest key
 *  of all); the end when there is none. Records of that key follow with idb_mem_next. */
void idb_mem_seek_before(const idb_mem *m, idb_mem_it *it, const void *key, size_t klen);
/** The record under the cursor, or NULL at the end. */
const idb_mem_rec *idb_mem_rec_at(const idb_mem_it *it);
void idb_mem_next(idb_mem_it *it);

uint64_t idb_mem_count(const idb_mem *m);
/** Bytes of memory held (arena chunks). */
size_t idb_mem_bytes(const idb_mem *m);

#endif /* IDB_MEM_H */
