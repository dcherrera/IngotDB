/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_file.h
 * @brief File numbers of segments and blob shards: the top two bits say who made the file, so
 *        sealers, writers and the compactor never pick the same name (docs/format.md, "Files").
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 *   tag 0        segment of a seal: number = the sealed log's   seg/s-<n>.its
 *                blob shard of a commit: number = its seq        blob/b-<n>.its
 *   SEALBLOB     blob shard of a seal: low bits = the log number blob/s-<n>.its
 *   COMPACT      compaction output: (gen << 20) | i, gen = the   seg/c-<gen>-<i>.its
 *                manifest gen when it started + 1, i < 2^20      blob/c-<gen>-<i>.its
 * A compaction's names are unique: an installed compaction leaves the gen above every name it
 * used, and one that never installed leaves only files no manifest names (unlinked first).
 */
#ifndef IDB_FILE_H
#define IDB_FILE_H

#include <stdint.h>
#include <stdio.h>

#define IDB_FILE_TAG(n) ((n) >> 62)
#define IDB_FILE_LOW(n) ((n) & ((1ull << 62) - 1))
#define IDB_FILE_SEALBLOB (1ull << 62)
#define IDB_FILE_COMPACT (2ull << 62)
#define IDB_FILE_COMPACT_MAX (1u << 20) /* outputs of one compaction, per kind */

static inline uint64_t idb_file_compact(uint64_t gen, uint32_t i)
{
    return IDB_FILE_COMPACT | (gen << 20) | i;
}

/** "<dir>/<sub>/<prefix>-<n>.its" for file number n. @return 0 or -1 (too long, bad tag) */
static inline int idb_file_path(char *out, size_t cap, const char *dir, const char *sub,
                                char prefix0, uint64_t n)
{
    unsigned long long low = (unsigned long long)IDB_FILE_LOW(n);
    int k;

    if (IDB_FILE_TAG(n) == 2)
        k = snprintf(out, cap, "%s/%s/c-%06llu-%llu.its", dir, sub, low >> 20,
                     low & (IDB_FILE_COMPACT_MAX - 1));
    else if (IDB_FILE_TAG(n) == 1)
        k = snprintf(out, cap, "%s/%s/s-%06llu.its", dir, sub, low);
    else if (IDB_FILE_TAG(n) == 0)
        k = snprintf(out, cap, "%s/%s/%c-%06llu.its", dir, sub, prefix0, low);
    else
        return -1;
    return k > 0 && (size_t)k < cap ? 0 : -1;
}

#endif /* IDB_FILE_H */
