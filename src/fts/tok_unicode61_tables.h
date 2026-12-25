/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file tok_unicode61_tables.h
 * @brief The generated unicode61 tables (tok_unicode61_tables.c, made by tools/gen_unicode61.c).
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Layouts are SQLite's (fts5_unicode2.c) so the lookups in tok_unicode61.c can follow SQLite's
 * code step for step; the comments in the generated file say how each table is read.
 */
#ifndef IDB_TOK_UNICODE61_TABLES_H
#define IDB_TOK_UNICODE61_TABLES_H

#include <stdint.h>

struct idb_u61_fold_entry {
    uint16_t code;
    uint8_t flags;
    uint8_t count;
};

struct idb_u61_fold_high {
    uint32_t first;
    uint32_t count;
    int32_t off;
};

extern const uint16_t idb_u61_dia_key[];
extern const unsigned char idb_u61_dia_char[];
extern const int idb_u61_dia_n;

extern const int idb_u61_mark_lo, idb_u61_mark_hi;
extern const uint32_t idb_u61_mark_mask0, idb_u61_mark_mask1;

extern const struct idb_u61_fold_entry idb_u61_fold_tab[];
extern const int idb_u61_fold_tab_n;
extern const uint16_t idb_u61_fold_off[];
extern const struct idb_u61_fold_high idb_u61_fold_high[];
extern const int idb_u61_fold_high_n;

extern const uint16_t idb_u61_cat_block[17];
extern const uint16_t idb_u61_cat_map[];
extern const uint16_t idb_u61_cat_data[];

#endif /* IDB_TOK_UNICODE61_TABLES_H */
