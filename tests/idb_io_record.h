/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_io_record.h
 * @brief The power-loss model of spec §14.2 suite 3: an idb_io backend that records every
 *        file call a store makes (passing it on to POSIX), then builds what a power cut after
 *        any recorded call could leave on disk.
 *
 * @status Used by test_idb_powerloss.
 * @issues None
 * @todo None
 *
 * Recording: rec_start(dir) takes the store's files as they are as durable, then every create,
 * write, truncate, fsync, rename, unlink, dir fsync and mkdir under dir goes into a trace (the
 * data of every write copied). rec_mark(n, durable) puts "transaction n was acked" in the
 * trace (durable = it was committed with a sync, so it and every transaction before it must
 * survive a cut after the mark).
 *
 * A cut after trace op k keeps, as ALICE and LevelDB's fault env do:
 *   - names: a create, rename or unlink only if its directory was fsynced after it (the
 *     names as of each directory's last fsync);
 *   - bytes: per file, everything up to its last fsync, plus (by variant) none, all, or a
 *     random prefix of the writes since, the last of them torn at a random byte, with the
 *     rest of its 512-byte sector garbage;
 *   - REC_NAMES: all the bytes, and the durable names plus a random subset (in order) of the
 *     creates, renames, unlinks and mkdirs no dir fsync has covered yet: a file system may
 *     make a later rename durable before an earlier one.
 * A directory is a name like a file's: one made while recording (blob/, dict/ come on first
 * use) exists after a cut only if its parent was fsynced after the mkdir, and so do the files
 * in it. Reads, maps and locks are not recorded.
 */
#ifndef IDB_IO_RECORD_H
#define IDB_IO_RECORD_H

#include <stddef.h>
#include <stdint.h>

#include "idb_io.h"

enum { REC_DURABLE, REC_ALL, REC_RANDOM, REC_NAMES };

/** Start recording the store in dir (it must exist, closed). @return the backend, or NULL */
const struct idb_io *rec_start(const char *dir);
/** Mark "transaction n was acked" at this point of the trace (durable: with a sync). */
void rec_mark(uint64_t n, int durable);
/** Ops in the trace so far. */
size_t rec_len(void);
/** The highest transaction marked in the first k ops (0 = none); durable: only those marked
 *  durable. */
uint64_t rec_acked_at(size_t k, int durable);
/**
 * Write into out (a directory that must not exist) the store as a power cut after the first
 * k trace ops leaves it. variant: REC_DURABLE, REC_ALL, REC_RANDOM or REC_NAMES (with seed).
 * @return 0, or -1 (out exists, or a file could not be written)
 */
int rec_cut(size_t k, int variant, uint64_t seed, const char *out);
/** Stop and free the trace. */
void rec_stop(void);

#endif /* IDB_IO_RECORD_H */
