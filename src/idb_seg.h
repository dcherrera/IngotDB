/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_seg.h
 * @brief Segments (spec §7.5): sealed IngotTS v2 shards of row blocks plus a directory block.
 *        The writer takes version records in order and cuts 16 KiB blocks; the reader opens a
 *        segment, checks its directory, and finds records through the bloom filter, the
 *        directory's first keys and the row blocks' offsets.
 *
 * @status Complete: level 0 (seals: 16 KiB blocks, level 1) and level 1 (compaction: 64 KiB
 *         blocks, level 2, an optional table dictionary).
 * @issues None
 * @todo None
 *
 * Formats (docs/format.md, "Segments"), all integers little-endian unless marked:
 *   record    = uvarint klen ‖ key ‖ u64 BIG-endian ~seq ‖ u8 kind ‖ uvarint vlen ‖ value
 *               (kind 1 put, 2 tombstone; ~seq so newer versions of a key sort first)
 *   row block = "IDBRB1" ‖ u16 flags 0 ‖ u32 nrec ‖ u32 offsets[nrec] ‖ records
 *               (offsets from the block start; records in (key asc, seq desc) order)
 *   directory = "IDBSD1" ‖ u32 version 1 ‖ u64 seq_lo ‖ u64 seq_hi ‖ u64 nrec ‖
 *               uvarint len ‖ last key ‖ u32 nblocks ‖ (uvarint len ‖ first key ‖ u32 nrec)* ‖
 *               u32 bloom bits ‖ u8 k ‖ bloom bytes ‖ u32 nstats 0 ‖
 *               u8 dict (0 none, 1 the shard's) ‖ sha256[32] (zero without) ‖
 *               u64 xxh64 of everything before it
 * The directory is the shard's last block. A block holds at least one record; a record never
 * crosses a block.
 */
#ifndef IDB_SEG_H
#define IDB_SEG_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "idb_cache.h"
#include "idb_dict.h"
#include "idb_io.h"
#include "idb_mem.h"

#define IDB_SEG_BLOCK_TARGET (16u << 10) /* new segments: 16 KiB blocks (D-M2) */
#define IDB_SEG_RB_HDR 12                /* "IDBRB1" + flags + nrec */
#define IDB_BLOOM_BITS_PER_KEY 10
#define IDB_BLOOM_K 7
/** Largest version record (key + value): one record must fit a block. */
#define IDB_SEG_REC_MAX ((15u << 20) - 64u)

/* ---- writer ---- */

typedef struct {
    uint64_t seq_lo, seq_hi;
    uint8_t *key_lo, *key_hi; /* malloc'd (the caller frees) */
    size_t nkey_lo, nkey_hi;
    uint64_t nrec;
    uint32_t nblocks;         /* row blocks */
    uint64_t bytes, xxh64;    /* the sealed file */
} idb_seg_info;

typedef struct idb_seg_writer idb_seg_writer;

/** Start a segment file at path (which must not exist). @return 0 or IDB_E* */
int idb_seg_writer_new(const char *path, uint32_t block_target, idb_seg_writer **out);

/** Writer options: block_target 0 = 16 KiB; level 1 (seals) or 2 (compaction); dict NULL or a
 *  dictionary prepared for level, which must outlive the writer (named in the directory); io the
 *  shard file I/O (NULL = POSIX; it must outlive the writer); full_sync: its fsyncs are
 *  full_fsync (IDB_SYNC_FULL). */
typedef struct {
    uint32_t block_target;
    int level;
    idb_dict *dict;
    const struct idb_io *io;
    int full_sync;
} idb_seg_wopts;

/** As idb_seg_writer_new with options. */
int idb_seg_writer_open(const char *path, const idb_seg_wopts *o, idb_seg_writer **out);
/** Add one record; records come in (key asc, seq desc) order. kind IDB_VK_PUT or IDB_VK_TOMB.
 *  @return 0, IDB_EARG (out of order, bad kind, over IDB_SEG_REC_MAX) or IDB_E* */
int idb_seg_writer_add(idb_seg_writer *w, const uint8_t *key, size_t klen, uint64_t seq,
                       int kind, const uint8_t *val, size_t vlen);
/** Write the last block and the directory, seal (fsync), then hash the file through io.
 *  Frees w. info is filled on success. At least one record must have been added. */
int idb_seg_writer_finish(idb_seg_writer *w, const struct idb_io *io, idb_seg_info *info);
/** Abandon and unlink the file. NULL is a no-op. */
void idb_seg_writer_abort(idb_seg_writer *w, const struct idb_io *io);
void idb_seg_info_clear(idb_seg_info *info);

/* ---- reader ---- */

typedef struct {
    uint8_t *key;
    size_t klen;
    uint32_t nrec;
} idb_seg_blockdir;

typedef struct idb_seg {
    uint64_t number;          /* seg/s-<number>.its */
    uint64_t uid;             /* the cache's key for this open */
    uint32_t level;
    uint64_t seq_lo, seq_hi, nrec;
    uint8_t *key_lo, *key_hi;
    size_t nkey_lo, nkey_hi;
    uint32_t nblocks;         /* row blocks */
    idb_seg_blockdir *dir;
    uint8_t *bloom;
    uint32_t bloom_bits;
    int bloom_k;
    idb_its_reader *its;
    idb_dict *dict;           /* the shard's dictionary (a reference), or NULL */
    idb_cache *cache;
    atomic_int refs;
} idb_seg;

/** What the manifest says about a segment; open checks the file against it. */
typedef struct {
    uint64_t number;
    uint32_t level;
    uint64_t seq_lo, seq_hi;
    const uint8_t *key_lo, *key_hi;
    size_t nkey_lo, nkey_hi;
    uint64_t bytes, xxh64;
    idb_dict *const *dicts;   /* the manifest's dictionaries (the one the shard names is kept) */
    int ndicts;
} idb_seg_expect;

/** "<dir>/seg/s-<number, 6+ digits>.its". @return 0 or IDB_EARG */
int idb_seg_path(char *out, size_t cap, const char *dir, uint64_t number);

/** Open a segment: size and whole-file xxh64 (through io) as the manifest names them, then the
 *  shard, then the directory (every rule checked). refs = 1. @return 0, IDB_ECORRUPT (missing,
 *  changed or malformed), IDB_EIO or IDB_ENOMEM */
int idb_seg_open(const struct idb_io *io, const char *dir, const idb_seg_expect *e,
                 idb_cache *cache, idb_seg **out);
void idb_seg_ref(idb_seg *s);
/** Drop a reference; the last one closes the shard and forgets its cached blocks. */
void idb_seg_unref(idb_seg *s);

/** 0 when the bloom filter says key is certainly absent. */
int idb_seg_may_contain(const idb_seg *s, const uint8_t *key, size_t klen);

/** Row block i, decoded and checked (through the cache), pinned. Release with
 *  idb_cache_release(s->cache, b). @return 0, IDB_ECORRUPT, IDB_EIO or IDB_ENOMEM */
int idb_seg_block(idb_seg *s, uint32_t i, idb_cblock **out);

/** Decode a segment's directory block p[0..n) into s (seq range, nrec, last key, block
 *  directory, bloom), checking its hash and every rule of docs/format.md against the shard it
 *  came from: shard_blocks blocks, and its dictionary (shard_has_dict, shard_sha; zeros if none).
 *  On failure s may hold partly filled fields (the caller frees them). Also a fuzz target's entry
 *  (tests/fuzz/fuzz_idb_seg.c). @return 0, IDB_ECORRUPT or IDB_ENOMEM */
int idb_seg_parse_dir(idb_seg *s, const uint8_t *p, size_t n, uint32_t shard_blocks,
                      int shard_has_dict, const uint8_t shard_sha[32]);
/** Check decoded row block blk of s (p[0..n)): magic, nrec as the directory says, offsets, every
 *  record whole and in order, the first key as the directory says, seqs in the segment's range,
 *  the last key against the next block's first (or the segment's last). Also a fuzz target's
 *  entry. @return 0 or IDB_ECORRUPT */
int idb_seg_check_block(const idb_seg *s, uint32_t blk, const uint8_t *p, size_t n);

/** The block that would hold (key, any seq): the last whose first key <= key; -1 if key is
 *  below the first block. */
int idb_seg_find_block(const idb_seg *s, const uint8_t *key, size_t klen);

/** Records in a pinned block. */
uint32_t idb_seg_block_nrec(const idb_cblock *b);
/** Record i of a pinned block (pointers into the block). */
void idb_seg_block_rec(const idb_cblock *b, uint32_t i, idb_mem_rec *r);
/** First record index >= (key, seq) in (key asc, seq desc) order; nrec if none. */
uint32_t idb_seg_block_seek(const idb_cblock *b, const uint8_t *key, size_t klen, uint64_t seq);

/* ---- cursor: one position in a segment, its block pinned ---- */

typedef struct {
    idb_seg *s;
    idb_cblock *b;            /* the pinned block, NULL when off either end */
    uint32_t blk, i;          /* block and record */
} idb_seg_cur;

/** Position at the first record >= (key, seq) (key NULL = the first record). @return 0 or < 0 */
int idb_seg_cur_seek(idb_seg_cur *c, idb_seg *s, const uint8_t *key, size_t klen, uint64_t seq);
/** Position at the last record. @return 0 or < 0 */
int idb_seg_cur_last(idb_seg_cur *c, idb_seg *s);
/** One record forward / back (off the end: c->b == NULL). @return 0 or < 0 */
int idb_seg_cur_next(idb_seg_cur *c);
int idb_seg_cur_prev(idb_seg_cur *c);
/** The record under a valid cursor (pointers into the pinned block). */
void idb_seg_cur_rec(const idb_seg_cur *c, idb_mem_rec *r);
/** Unpin. The cursor may be positioned again. */
void idb_seg_cur_close(idb_seg_cur *c);

/** Bloom helpers, shared by the writer and the reader (and tests). */
uint64_t idb_bloom_hash(const uint8_t *key, size_t klen);
uint32_t idb_bloom_bit(uint64_t h, int i, uint32_t nbits);

#endif /* IDB_SEG_H */
