/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_rng.h
 * @brief A seeded generator for randomized tests (splitmix64): the same seed gives the same run.
 *
 * @status Used by the property and differential tests.
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_RNG_H
#define IDB_TEST_RNG_H

#include <stdint.h>

typedef struct {
    uint64_t s;
} test_rng;

static inline uint64_t rng_next(test_rng *r)
{
    uint64_t z = (r->s += 0x9E3779B97F4A7C15ULL);

    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/* Uniform in [0, n) (n > 0; the tiny modulo bias does not matter here). */
static inline uint64_t rng_below(test_rng *r, uint64_t n)
{
    return rng_next(r) % n;
}

#endif /* IDB_TEST_RNG_H */
