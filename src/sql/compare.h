/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file compare.h
 * @brief Value ordering and the comparison operators (spec v2 §22.3): SQLite's sqlite3MemCompare
 *        (NULL < numbers < TEXT < BLOB, mixed INTEGER/REAL exact), collations, and OP_Eq..OP_Ge
 *        with the comparison affinity applied to copies of the operands.
 *
 * @status Complete for the BINARY collation; the collation is a pluggable callback so NOCASE,
 *         RTRIM (Phase 31) and user collations (Phase 38) add entries without changing callers.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_COMPARE_H
#define IDB_SQL_COMPARE_H

#include "sql/value.h"

/** A collating sequence over UTF-8 text (sqlite3_create_collation's xCompare shape). */
typedef struct {
    const char *name;
    int (*cmp)(void *user, int n1, const void *z1, int n2, const void *z2);
    void *user;
} idb_sql_collation;

/** BINARY: memcmp, then length. */
extern const idb_sql_collation idb_sql_coll_binary;

/** Find a built-in collation by name (case-insensitive); NULL when unknown. */
const idb_sql_collation *idb_sql_collation_find(const char *name);

/** Compare an integer with a double exactly (sqlite3IntFloatCompare; NaN sorts below). */
int idb_sql_int_float_compare(int64_t i, double r);

/**
 * Order a and b (negative, 0, positive): NULL < INTEGER/REAL < TEXT (by coll; NULL coll = bytes)
 * < BLOB (bytes). No conversions: '1' and 1 differ.
 */
int idb_sql_value_compare(const idb_sql_value *a, const idb_sql_value *b,
                          const idb_sql_collation *coll);

/* Comparison operators (the parser's IDB_SQL_OP_* order is not used here). */
enum { IDB_SQL_CMP_EQ = 0, IDB_SQL_CMP_NE, IDB_SQL_CMP_LT, IDB_SQL_CMP_LE, IDB_SQL_CMP_GT,
       IDB_SQL_CMP_GE };

/** Result of idb_sql_compare_op: 0 false, 1 true, 2 NULL. */
enum { IDB_SQL_FALSE = 0, IDB_SQL_TRUE = 1, IDB_SQL_UNKNOWN = 2 };

/**
 * left <op> right as SQLite's OP_Eq family: aff is the comparison affinity (binaryCompareP5's),
 * applied to temporary copies (numeric: a TEXT operand that looks numeric compares as a number;
 * TEXT: numbers compare as their text). nulleq = IS / IS NOT (NULL equals NULL, never UNKNOWN).
 * Returns IDB_SQL_FALSE / TRUE / UNKNOWN, or -1 (IDB_SQL_NOMEM in *rc) when a copy failed.
 */
int idb_sql_compare_op(int op, const idb_sql_value *left, const idb_sql_value *right, int aff,
                       const idb_sql_collation *coll, int nulleq, int *rc);

#endif /* IDB_SQL_COMPARE_H */
