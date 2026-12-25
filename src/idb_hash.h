/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_hash.h
 * @brief XXH64, the checksum on every IngotDB record (log frames, log header, and later the
 *        manifest and segment directory). Same function and seed as IngotTS's checksums.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#ifndef IDB_HASH_H
#define IDB_HASH_H

#include <stddef.h>
#include <stdint.h>

/** XXH64 of buf[0..len) with seed (IngotDB always uses seed 0). */
uint64_t idb_xxh64(const void *buf, size_t len, uint64_t seed);

#endif /* IDB_HASH_H */
