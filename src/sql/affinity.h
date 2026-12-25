/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file affinity.h
 * @brief Type affinity (spec v2 §22.2): from a declared type, applied when a value is stored, the
 *        affinity a comparison uses, and CAST.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * The constants are SQLite's SQLITE_AFF_* letters, in the same order, so "aff >= NUMERIC" means
 * numeric as it does there. 0 (no affinity, an expression that is not a column or CAST) sorts
 * below NONE.
 */
#ifndef IDB_SQL_AFFINITY_H
#define IDB_SQL_AFFINITY_H

#include "sql/value.h"

enum {
    IDB_SQL_AFF_NONE = 0x40,    /* '@' */
    IDB_SQL_AFF_BLOB = 0x41,    /* 'A' */
    IDB_SQL_AFF_TEXT = 0x42,    /* 'B' */
    IDB_SQL_AFF_NUMERIC = 0x43, /* 'C' */
    IDB_SQL_AFF_INTEGER = 0x44, /* 'D' */
    IDB_SQL_AFF_REAL = 0x45,    /* 'E' */
    IDB_SQL_AFF_FLEXNUM = 0x46  /* 'F' */
};

static inline int idb_sql_aff_is_numeric(int aff) { return aff >= IDB_SQL_AFF_NUMERIC; }

/** sqlite3AffinityType: INT -> INTEGER; CHAR/CLOB/TEXT -> TEXT; BLOB -> BLOB; REAL/FLOA/DOUB ->
 *  REAL; else NUMERIC (also for ""). */
int idb_sql_affinity_of_type(const char *decl);

/** A column's affinity: a column with no declared type ("" or NULL) has BLOB affinity. */
int idb_sql_column_affinity(const char *decl);

/** SQLite's applyAffinity (a value entering a column, or OP_Affinity). */
void idb_sql_apply_affinity(idb_sql_value *v, int aff);

/** A value stored in a column and read back: apply_affinity, then REAL columns read integers back
 *  as REAL (SQLite stores 5.0 as 5 and converts on read). */
void idb_sql_store_affinity(idb_sql_value *v, int aff);

/** CAST(v AS <type with affinity aff>) (sqlite3VdbeMemCast). Returns IDB_SQL_OK or NOMEM. */
int idb_sql_cast(idb_sql_value *v, int aff);

/** sqlite3CompareAffinity over two expression affinities (0 or NONE = no affinity). */
int idb_sql_compare_affinity(int aff1, int aff2);

#endif /* IDB_SQL_AFFINITY_H */
