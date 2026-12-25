/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_ingotts.h
 * @brief The one seam between IngotDB and IngotTS v2: write a segment shard block by block,
 *        open a sealed shard and decode its blocks. No other IngotDB file includes ingotts.h,
 *        so moving IngotTS to its own repository changes this file's include and the
 *        Makefile only.
 *
 * @status Complete for segments (spec §7.5): no separator, no dictionary, level 1 (fast).
 * @issues IngotTS does its own file I/O (open, pwrite, fsync, mmap) inside the calls below, so
 *         segment files bypass the idb_io vtable. The IngotTS I/O hook lands with the Ingot
 *         repository split (each call that needs it is marked "its_io" below).
 * @todo None
 *
 * Errors: IngotTS codes are mapped here. Reading: ITS_EIO -> IDB_EIO, ITS_ENOMEM -> IDB_ENOMEM,
 * everything else (a header, index, footer, frame or checksum failure) -> IDB_ECORRUPT.
 * Writing: ITS_EIO -> IDB_EIO, ITS_ENOMEM -> IDB_ENOMEM, ITS_EARG / ITS_ETOOBIG -> IDB_EARG.
 */
#ifndef IDB_INGOTTS_H
#define IDB_INGOTTS_H

#include <stddef.h>
#include <stdint.h>

/** Largest block a segment may hold (decoded bytes; IngotTS's ITS_BLOCK_MAX). */
#define IDB_ITS_BLOCK_MAX (16u << 20)

typedef struct idb_its_writer idb_its_writer;
typedef struct idb_its_reader idb_its_reader;
typedef struct idb_its_dctx idb_its_dctx;

/**
 * Create a new open shard at path (which must not exist): no separator, no dictionary.
 * its_io: open(O_CREAT|O_EXCL, 0644), pwrite of the header, fsync, fsync of the directory.
 * @return 0, IDB_EIO, IDB_ENOMEM or IDB_EARG
 */
int idb_its_create(const char *path, uint32_t block_target, idb_its_writer **out);

/** Encode one block at level 1 and append it (no sync). its_io: pwrite.
 *  @return 0, IDB_EIO, IDB_ENOMEM or IDB_EARG (empty or over IDB_ITS_BLOCK_MAX) */
int idb_its_add(idb_its_writer *w, const void *src, size_t len);

/** Append the index and footer, fsync, close and free w (also on failure).
 *  its_io: pwrite, fsync, close (ftruncate on a failed seal). @return 0, IDB_EIO or IDB_ENOMEM */
int idb_its_seal(idb_its_writer *w);

/** Close and free an unsealed writer (the file stays; the caller unlinks it). NULL is a no-op.
 *  its_io: close. */
void idb_its_abandon(idb_its_writer *w);

/** Open a sealed shard (mmap; header, footer, index and frame headers checked).
 *  its_io: open, fstat, mmap, close. @return 0, IDB_ECORRUPT, IDB_EIO or IDB_ENOMEM */
int idb_its_open(const char *path, idb_its_reader **out);

/** Blocks in the shard. */
uint32_t idb_its_nblocks(const idb_its_reader *r);

/** Decoded size of block i (0 if i is out of range). */
size_t idb_its_block_size(const idb_its_reader *r, uint32_t i);

/** Decode block i into dst (cap >= its size), checking the frame and its content checksum.
 *  @return 0, IDB_ECORRUPT, IDB_EARG or IDB_ENOMEM */
int idb_its_decode(const idb_its_reader *r, idb_its_dctx *d, uint32_t i, void *dst, size_t cap);

/** Unmap and free. NULL is a no-op. its_io: munmap. */
void idb_its_close(idb_its_reader *r);

/** A decoder context (one thread at a time). NULL when out of memory. */
idb_its_dctx *idb_its_dctx_new(void);
void idb_its_dctx_free(idb_its_dctx *d);

#endif /* IDB_INGOTTS_H */
