/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_hash.c
 * @brief Implementation of XXH64 from the published algorithm: four 64-bit lanes over 32-byte
 *        stripes, lane merge, 8/4/1-byte tail, avalanche.
 *
 * @status Complete (checked against the published test vectors and IngotTS's copy)
 * @issues None
 * @todo None
 */
#include "idb_hash.h"

#include "idb_buf.h"

#define P1 0x9E3779B185EBCA87ULL
#define P2 0xC2B2AE3D27D4EB4FULL
#define P3 0x165667B19E3779F9ULL
#define P4 0x85EBCA77C2B2AE63ULL
#define P5 0x27D4EB2F165667C5ULL

static inline uint64_t rotl64(uint64_t x, unsigned r)
{
    return (x << r) | (x >> (64 - r));
}

static inline uint64_t lane_round(uint64_t acc, uint64_t input)
{
    return rotl64(acc + input * P2, 31) * P1;
}

static inline uint64_t merge_lane(uint64_t acc, uint64_t lane)
{
    return (acc ^ lane_round(0, lane)) * P1 + P4;
}

static uint64_t stripes(const uint8_t **pp, const uint8_t *end, uint64_t seed)
{
    const uint8_t *p = *pp;
    uint64_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
    uint64_t acc;

    for (; end - p >= 32; p += 32) {
        v1 = lane_round(v1, idb_load_u64le(p));
        v2 = lane_round(v2, idb_load_u64le(p + 8));
        v3 = lane_round(v3, idb_load_u64le(p + 16));
        v4 = lane_round(v4, idb_load_u64le(p + 24));
    }
    acc = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
    acc = merge_lane(acc, v1);
    acc = merge_lane(acc, v2);
    acc = merge_lane(acc, v3);
    acc = merge_lane(acc, v4);
    *pp = p;
    return acc;
}

uint64_t idb_xxh64(const void *buf, size_t len, uint64_t seed)
{
    const uint8_t *p = buf, *end = p + len;
    uint64_t acc = len >= 32 ? stripes(&p, end, seed) : seed + P5;

    acc += (uint64_t)len;
    for (; end - p >= 8; p += 8)
        acc = rotl64(acc ^ lane_round(0, idb_load_u64le(p)), 27) * P1 + P4;
    if (end - p >= 4) {
        acc = rotl64(acc ^ (uint64_t)idb_load_u32le(p) * P1, 23) * P2 + P3;
        p += 4;
    }
    for (; p < end; p++)
        acc = rotl64(acc ^ *p * P5, 11) * P1;
    acc ^= acc >> 33;
    acc *= P2;
    acc ^= acc >> 29;
    acc *= P3;
    acc ^= acc >> 32;
    return acc;
}
