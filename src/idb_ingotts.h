/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_ingotts.h
 * @brief The one seam between IngotDB and IngotTS v2: write a shard block by block (segments,
 *        blob shards), copy raw frames between shards, open a sealed shard and decode its
 *        blocks, and raw-content dictionaries. No other IngotDB file includes ingotts.h, so
 *        moving IngotTS to its own repository changes this file's include and the Makefile
 *        only.
 *
 * @status Complete for segments (spec §7.5: no separator, an optional raw dictionary, level 1
 *         or 2) and blob shards (§7.6: 1 MiB frames, level 1, no dictionary).
 * @issues None
 * @todo None
 *
 * Shard file I/O: IngotTS makes its own file calls inside the shard calls below (each one marked
 * "its_io"). They go through IngotTS's its_io hook, which this file maps onto the caller's
 * idb_io (NULL = POSIX), so recording and fault backends see every shard open, write, sync, map
 * and unlink, including the directory sync after a create. A new shard is created 0600 like the
 * store's other files; with full_sync its fsyncs are idb_io full_fsync (IDB_SYNC_FULL).
 *
 * Errors: IngotTS codes are mapped here. Reading: ITS_EIO -> IDB_EIO, ITS_ENOMEM -> IDB_ENOMEM,
 * everything else (a header, index, footer, frame or checksum failure) -> IDB_ECORRUPT. A shard
 * that is not there when opened is IDB_ECORRUPT too, like a named file that is missing elsewhere:
 * a refresh reads that as "CURRENT may have moved" and retries.
 * Writing: ITS_EIO -> IDB_EIO, ITS_ENOMEM -> IDB_ENOMEM, ITS_EARG / ITS_ETOOBIG -> IDB_EARG.
 */
#ifndef IDB_INGOTTS_H
#define IDB_INGOTTS_H

#include <stddef.h>
#include <stdint.h>

struct idb_io;

/** Largest block a segment may hold (decoded bytes; IngotTS's ITS_BLOCK_MAX). */
#define IDB_ITS_BLOCK_MAX (16u << 20)
/** Largest dictionary (IngotTS's ITS_DICT_MAX). */
#define IDB_ITS_DICT_MAX (8u << 20)

typedef struct idb_its_writer idb_its_writer;
typedef struct idb_its_reader idb_its_reader;
typedef struct idb_its_dctx idb_its_dctx;
typedef struct idb_its_dict idb_its_dict;

/** SHA-256 of buf (IngotTS's implementation). */
void idb_its_sha256(const void *buf, size_t len, uint8_t out[32]);

/**
 * Load a raw-content dictionary (the bytes are copied). max_level: -1 = decode only, 1 or 2 =
 * the highest level it encodes with (builds the match index: ~4 x len + 256 KiB).
 * @return 0, IDB_EARG (empty, over IDB_ITS_DICT_MAX or a formatted-magic prefix) or IDB_ENOMEM
 */
int idb_its_dict_new(const void *buf, size_t len, int max_level, idb_its_dict **out);
const uint8_t *idb_its_dict_sha256(const idb_its_dict *d);
void idb_its_dict_free(idb_its_dict *d);

/**
 * Create a new open shard at path (which must not exist): no separator; dict may be NULL (it
 * must outlive the writer and be prepared for level). level 1 (fast) or 2 (high). io (NULL =
 * POSIX) must outlive the writer; full_sync: fsyncs are full_fsync.
 * its_io: open(O_CREAT|O_EXCL, 0600), pwrite of the header, fsync; stat, open, fsync and close
 * of the directory.
 * @return 0, IDB_EIO, IDB_ENOMEM or IDB_EARG
 */
int idb_its_create(const char *path, uint32_t block_target, const idb_its_dict *dict, int level,
                   const struct idb_io *io, int full_sync, idb_its_writer **out);

/** Encode one block at the writer's level and append it (no sync). off / csize (may be NULL)
 *  get the frame's file offset and size. its_io: pwrite.
 *  @return 0, IDB_EIO, IDB_ENOMEM or IDB_EARG (empty or over IDB_ITS_BLOCK_MAX) */
int idb_its_add(idb_its_writer *w, const void *src, size_t len, uint64_t *off, uint32_t *csize);

/** Append one frame as it is (copied from another shard with no dictionary). its_io: pwrite.
 *  @return 0, IDB_EIO, IDB_ENOMEM, IDB_EARG or IDB_ECORRUPT (not a valid frame) */
int idb_its_append_frame(idb_its_writer *w, const void *frame, size_t csize, uint32_t usize,
                         uint64_t *off);

/** Append the index and footer, fsync, close and free w (also on failure).
 *  its_io: pwrite, fsync, close (ftruncate on a failed seal). @return 0, IDB_EIO or IDB_ENOMEM */
int idb_its_seal(idb_its_writer *w);

/** Close and free an unsealed writer (the file stays; the caller unlinks it). NULL is a no-op.
 *  its_io: close. */
void idb_its_abandon(idb_its_writer *w);

/** Open a sealed shard (mmap; header, footer, index and frame headers checked). dicts: the
 *  dictionaries the shard may name (n may be 0); the one it names must outlive the reader. io
 *  (NULL = POSIX) must outlive the reader.
 *  its_io: stat, open, fstat, mmap, close. @return 0, IDB_ECORRUPT (malformed, or no file),
 *  IDB_EIO or IDB_ENOMEM */
int idb_its_open(const char *path, const idb_its_dict *const *dicts, int n,
                 const struct idb_io *io, idb_its_reader **out);

/** Blocks in the shard. */
uint32_t idb_its_nblocks(const idb_its_reader *r);

/** 1 and *sha = the dictionary the shard was written with, or 0 (none). */
int idb_its_dict_of(const idb_its_reader *r, uint8_t sha[32]);

/** Decoded size of block i (0 if i is out of range). */
size_t idb_its_block_size(const idb_its_reader *r, uint32_t i);

/** Block i's frame as it is in the mapping. @return 0 or IDB_EARG (out of range) */
int idb_its_frame(const idb_its_reader *r, uint32_t i, const void **frame, size_t *csize,
                  size_t *usize);

/** Decode block i into dst (cap >= its size), checking the frame and its content checksum.
 *  @return 0, IDB_ECORRUPT, IDB_EARG or IDB_ENOMEM */
int idb_its_decode(const idb_its_reader *r, idb_its_dctx *d, uint32_t i, void *dst, size_t cap);

/** Decode one frame held in memory (a block read back from an unsealed shard; no dictionary).
 *  @return 0, IDB_ECORRUPT or IDB_EARG */
int idb_its_decode_frame(idb_its_dctx *d, const void *src, size_t csize, void *dst, size_t usize);

/** Bytes src[0..len) encodes to in one frame at level with dict (NULL = none): the dictionary
 *  trial. @return the frame size, or a negative IDB_E* */
int64_t idb_its_trial(const void *src, size_t len, const idb_its_dict *dict, int level);

/** Unmap and free. NULL is a no-op. its_io: munmap. */
void idb_its_close(idb_its_reader *r);

/** A decoder context (one thread at a time). NULL when out of memory. */
idb_its_dctx *idb_its_dctx_new(void);
void idb_its_dctx_free(idb_its_dctx *d);

#endif /* IDB_INGOTTS_H */
