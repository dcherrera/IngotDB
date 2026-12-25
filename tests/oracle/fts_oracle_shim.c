/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_oracle_shim.c
 * @brief The SQLite 3.54.0 oracle for the unicode61 tests: the whole amalgamation (FTS5 on) in one
 *        translation unit, plus exported wrappers of its static unicode61 table functions.
 *
 * @status Active (make fts-oracle)
 * @issues None
 * @todo None
 *
 * Compiled with warnings off: it is upstream code. Everything SQLite exports (sqlite3_*) is
 * available to the test as usual; the wrappers below reach functions FTS5 keeps static.
 */
#include "sqlite3.c"

#include "fts_oracle_shim.h"

int oracle_u61_category(unsigned int cp)
{
    return sqlite3Fts5UnicodeCategory((u32)cp);
}

int oracle_u61_fold(int c, int remove_diacritics)
{
    return sqlite3Fts5UnicodeFold(c, remove_diacritics);
}

int oracle_u61_isdiacritic(int c)
{
    return sqlite3Fts5UnicodeIsdiacritic(c);
}

int oracle_u61_cat_parse(const char *name, unsigned char flags[32])
{
    return sqlite3Fts5UnicodeCatParse(name, flags);
}
