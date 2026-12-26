/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_blob.h
 * @brief Blob extents (spec §7.6, D-M4): a text or blob value over the table's inline limit is
 *        kept in a blob shard (a sealed IngotTS v2 shard of 1 MiB level-1 frames) and the row
 *        holds an extent ref. Writers, readers, the shuffle transform, and the row-value walks
 *        that find and remap refs without the schema.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Extent ref (the payload of row tag 5, docs/format.md "Blob extents"):
 *   uvarint shard ‖ uvarint first block ‖ uvarint nblocks ‖ uvarint len ‖ uvarint stored ‖
 *   u8 transform (bits 0-6: 0 none, 2 / 4 byte shuffle; bit 7: the value is text) ‖
 *   u64 xxh64 of the value (before the transform)
 * Frames hold the transformed value in 1 MiB pieces; a shuffle works inside each frame (the
 * whole k-byte elements, then the remaining bytes as they are), so every frame decodes alone.
 *
 * Shards: one per committing write transaction that stores a big value (blob/b-<seq>.its,
 * written while the transaction holds LOCK and sealed before its commit frame), one per seal
 * that resolves appends into a big value, and compaction's rewrites (idb_file.h). A shard is
 * never appended to once sealed, so no process ever needs another's writer state.
 */
#ifndef IDB_BLOB_H
#define IDB_BLOB_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "idb_ingotts.h"
#include "idb_io.h"

#define IDB_BLOB_FRAME (1u << 20)          /* frame size (D-M4) */
#define IDB_BLOB_INLINE_DEFAULT (64u << 10) /* idb_table_def.blob_inline_max 0 */
#define IDB_BLOB_THREADS 4                 /* decoder threads for one big extent, at most */

enum { IDB_XF_NONE = 0, IDB_XF_SHUF2 = 2, IDB_XF_SHUF4 = 4 };

typedef struct {
    uint64_t shard;
    uint32_t first, nblocks;
    uint64_t len;      /* the value's bytes */
    uint64_t stored;   /* its frames' bytes in the shard (dead-byte accounting) */
    uint8_t xf;        /* the transform */
    uint8_t text;      /* 1 = the value is text (the type a dynamic SQL column hands back) */
    uint64_t xxh64;
} idb_extent;

void idb_extent_encode(idb_buf *b, const idb_extent *e);
/** @return 0 or IDB_ECORRUPT (bad bytes, transform, sizes or block range) */
int idb_extent_decode(const uint8_t *p, size_t n, idb_extent *e);

/** "<dir>/blob/<b|s|c>-....its" (idb_file.h). @return 0 or IDB_EARG */
int idb_blob_path(char *out, size_t cap, const char *dir, uint64_t number);

/** Byte shuffle of k-byte elements (k 2 or 4) of src[0..n) into dst, and its inverse. */
void idb_shuffle(uint8_t *dst, const uint8_t *src, size_t n, int k);
void idb_unshuffle(uint8_t *dst, const uint8_t *src, size_t n, int k);

/* ---- writing a shard ---- */

typedef struct idb_blob_writer idb_blob_writer;

/** Start blob shard number in dir (a leftover file of that name, which no manifest or commit
 *  names, is replaced; blob/ is created and synced if missing). The shard's own file I/O goes
 *  through io; full_sync: its fsyncs are full_fsync (IDB_SYNC_FULL). @return 0 or IDB_E* */
int idb_blob_writer_new(const struct idb_io *io, const char *dir, uint64_t number, int full_sync,
                        idb_blob_writer **out);
uint64_t idb_blob_writer_number(const idb_blob_writer *w);
/** Bytes of frames written so far. */
uint64_t idb_blob_writer_stored(const idb_blob_writer *w);
/** Write value p[0..len) (len > 0) with transform xf as new frames; *e = its ref. */
int idb_blob_writer_put(idb_blob_writer *w, const void *p, size_t len, int xf, idb_extent *e);
/** Read an extent of this (unsealed) writer back into dst (e->len bytes), checked. */
int idb_blob_writer_read(idb_blob_writer *w, const idb_extent *e, void *dst);
/** Seal the shard (IngotTS fsyncs it), then fsync blob/. Frees w (also on failure; the file is
 *  then unlinked). @return 0 or IDB_E* */
int idb_blob_writer_finish(idb_blob_writer *w);
/** Abandon and unlink. NULL is a no-op. */
void idb_blob_writer_abort(idb_blob_writer *w);

/* ---- reading a sealed shard ---- */

typedef struct idb_blobshard {
    uint64_t number;
    idb_its_reader *its;
    atomic_int refs;
} idb_blobshard;

/** Open sealed shard number (refs = 1). @return 0, IDB_ECORRUPT (missing or malformed), IDB_EIO
 *  or IDB_ENOMEM */
int idb_blobshard_open(const struct idb_io *io, const char *dir, uint64_t number,
                       idb_blobshard **out);
void idb_blobshard_ref(idb_blobshard *s);
void idb_blobshard_unref(idb_blobshard *s);

/** Decode extent e of shard s into dst (e->len bytes): every frame's checksum, the sizes, the
 *  transform undone, then the value's xxh64. An extent of 16+ frames decodes on up to
 *  IDB_BLOB_THREADS threads (one per 8 frames, no more than the CPUs). @return 0,
 *  IDB_ECORRUPT or IDB_ENOMEM */
int idb_blobshard_read(const idb_blobshard *s, const idb_extent *e, void *dst);

/** Copy extent e of s into w frame by frame (no re-encode); *out = the new ref. */
int idb_blob_writer_copy(idb_blob_writer *w, const idb_blobshard *s, const idb_extent *e,
                         idb_extent *out);

/* ---- extent refs inside row values (no schema needed: every tag says its own size) ---- */

/** Call cb for every extent ref in row value v (an index entry's one-byte value has none).
 *  cb returns 0 to go on, else that is returned. @return 0, IDB_ECORRUPT or cb's code */
typedef int (*idb_extent_cb)(void *arg, const idb_extent *e);
int idb_row_extents(const uint8_t *v, size_t n, idb_extent_cb cb, void *arg);

/** Rewrite row value v into out with every extent ref passed through map (which may change
 *  it in place). @return 0, IDB_ECORRUPT, IDB_ENOMEM or map's code */
typedef int (*idb_extent_map)(void *arg, idb_extent *e);
int idb_row_remap(const uint8_t *v, size_t n, idb_extent_map map, void *arg, idb_buf *out);

/** Bytes of every frame in s (what the manifest's `bytes` counts for a commit shard). */
uint64_t idb_blobshard_stored(const idb_blobshard *s);

/* ---- distinct extents and live-byte changes (dead-byte accounting, spec §7.6) ---- */

/** A set of distinct extents, by (shard, first block). */
typedef struct {
    idb_extent *v;
    int n, cap;
} idb_xset;

int idb_xset_add(idb_xset *s, const idb_extent *e);
int idb_xset_has(const idb_xset *s, const idb_extent *e);
/** Add every extent of row value v. */
int idb_xset_add_row(idb_xset *s, const uint8_t *v, size_t n);
void idb_xset_free(idb_xset *s);

/** Live-byte changes per shard. */
typedef struct {
    uint64_t shard;
    int64_t delta;
} idb_bdelta;

typedef struct {
    idb_bdelta *v;
    int n, cap;
} idb_bdeltas;

int idb_bdeltas_add(idb_bdeltas *d, uint64_t shard, int64_t delta);
/** The change recorded for shard (0 if none). */
int64_t idb_bdeltas_get(const idb_bdeltas *d, uint64_t shard);
void idb_bdeltas_free(idb_bdeltas *d);

#endif /* IDB_BLOB_H */
