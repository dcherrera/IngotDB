/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_oracle_shim.h
 * @brief SQLite's static unicode61 table functions, exported by fts_oracle_shim.c.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef IDB_FTS_ORACLE_SHIM_H
#define IDB_FTS_ORACLE_SHIM_H

int oracle_u61_category(unsigned int cp);
int oracle_u61_fold(int c, int remove_diacritics);
int oracle_u61_isdiacritic(int c);
int oracle_u61_cat_parse(const char *name, unsigned char flags[32]);

#endif /* IDB_FTS_ORACLE_SHIM_H */
