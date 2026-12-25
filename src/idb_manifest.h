/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_manifest.h
 * @brief The binary manifest (spec §7.3): encode, decode, install (temp + fsync + rename +
 *        CURRENT + dir fsync, spec §11) and load through CURRENT.
 *
 * @status Complete. Segments, blob shards and dictionaries are carried in the format; a store
 *         naming any of them does not open until Phases 4-5 read them (IDB_ENOTIMPL).
 * @issues None
 * @todo None
 *
 * Format (docs/format.md, "Manifest"), all little-endian:
 *   "IDBMAN01" | u32 version (1) | u32 flags (0) | u64 gen | u64 next_seq |
 *   replica = origin store_id[16] | u64 epoch |
 *   u32 nids | (u64 table_id, u64 last id)* |
 *   u32 schema_len | schema record |
 *   u32 nlogs | (u64 number, u64 first_seq, u8 state 1 active / 2 frozen)* |
 *   u32 nsegs | (u64 number, u32 level, u64 seq_lo, u64 seq_hi, u32 n, key_lo, u32 n, key_hi,
 *                u64 bytes, u64 xxh64)* |
 *   u32 nblobs | (u64 number, u64 bytes, u64 live_bytes)* |
 *   u32 ndicts | (sha256[32], u64 bytes)* |
 *   u64 xxh64 of everything before it
 *
 * Meaning: the schema, ids and next_seq are the store's *checkpoint*, the state after commit
 * next_seq - 1 as held by segments. The logs carry every commit from next_seq on, replayed over
 * the checkpoint. Until sealing exists (Phase 4) the checkpoint is the empty store (next_seq 1)
 * and every log is kept, so a manifest changes only when a log is frozen and a new one starts.
 */
#ifndef IDB_MANIFEST_H
#define IDB_MANIFEST_H

#include <stddef.h>
#include <stdint.h>

#include "idb_buf.h"
#include "idb_io.h"

#define IDB_MANIFEST_KEEP 4 /* manifests kept on disk; an install deletes the one falling out */

enum { IDB_LOG_ACTIVE = 1, IDB_LOG_FROZEN = 2 };

typedef struct {
    uint64_t number;    /* log/<number, 6+ digits>.log */
    uint64_t first_seq; /* seq of its first transaction (its header says the same) */
    int state;          /* IDB_LOG_ACTIVE (only the last) or IDB_LOG_FROZEN */
} idb_man_log;

typedef struct {
    uint64_t number;    /* seg/s-<number>.its */
    uint32_t level;
    uint64_t seq_lo, seq_hi;
    uint8_t *key_lo, *key_hi;
    size_t nkey_lo, nkey_hi;
    uint64_t bytes, xxh64;
} idb_man_seg;

typedef struct {
    uint64_t number;    /* blob/b-<number>.its */
    uint64_t bytes, live;
} idb_man_blob;

typedef struct {
    uint8_t sha256[32];
    uint64_t bytes;
} idb_man_dict;

typedef struct {
    uint64_t table_id;
    int64_t last;
} idb_man_id;

typedef struct {
    uint64_t gen;
    uint64_t next_seq;
    uint8_t origin[16]; /* replica: all zero until replication (spec v3 §35.1 C2) */
    uint64_t epoch;
    idb_man_id *ids;
    int nids;
    uint8_t *schema;    /* the checkpoint's schema record (idb_schema_encode) */
    size_t nschema;
    idb_man_log *logs;
    int nlogs;
    idb_man_seg *segs;
    int nsegs;
    idb_man_blob *blobs;
    int nblobs;
    idb_man_dict *dicts;
    int ndicts;
} idb_manifest;

/** Free everything m owns and zero it. */
void idb_manifest_clear(idb_manifest *m);
/** Deep copy (dst is overwritten, not freed). @return 0 or IDB_ENOMEM */
int idb_manifest_copy(idb_manifest *dst, const idb_manifest *src);
/** Append a log entry. @return 0 or IDB_ENOMEM */
int idb_manifest_add_log(idb_manifest *m, uint64_t number, uint64_t first_seq, int state);

/** Encode m into b (b->failed on ENOMEM). */
void idb_manifest_encode(const idb_manifest *m, idb_buf *b);
/**
 * Decode and check a manifest: magic, version, flags, hash, exact length, gen >= 1, logs in
 * increasing number and first_seq order, exactly one active log and it is the last, the first
 * log starting at next_seq, ids strictly increasing. @return 0, IDB_ECORRUPT or IDB_ENOMEM
 */
int idb_manifest_decode(const uint8_t *p, size_t n, idb_manifest *m);

/** "MANIFEST-000042" (at least 6 digits) into out. */
void idb_manifest_name(char *out, size_t cap, uint64_t gen);

/**
 * Install m as the live manifest of the store in dir (spec §11): write MANIFEST-<gen>.tmp, sync,
 * rename to MANIFEST-<gen>, sync the directory; write CURRENT.tmp, sync, rename to CURRENT, sync
 * the directory; then delete MANIFEST-<gen - IDB_MANIFEST_KEEP>. full = F_FULLFSYNC for the file
 * syncs (IDB_SYNC_FULL stores). The caller holds LOCK. @return 0 or IDB_E*
 */
int idb_manifest_install(const struct idb_io *io, const char *dir, const idb_manifest *m, int full);

/**
 * Load the live manifest: open CURRENT, parse it ("MANIFEST-<gen>\n", nothing looser), read and
 * decode the manifest it names. CURRENT's fd is returned in *cur_fd, kept open by the caller:
 * holding it pins CURRENT's inode, so a later CURRENT can never reuse its inode number and a
 * stat comparing (dev, ino) always sees a change (spec §9.2). *cur_st = fstat of that fd.
 * A missing CURRENT or manifest, or a bad one, is IDB_ECORRUPT (never a silent fallback); a
 * manifest deleted under a racing install is retried a few times first.
 */
int idb_manifest_load(const struct idb_io *io, const char *dir, idb_manifest *m, int *cur_fd,
                      idb_io_stat_t *cur_st);

#endif /* IDB_MANIFEST_H */
