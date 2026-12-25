/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_compare.h
 * @brief The comparison rules of spec §26.3: top-level ORDER BY / LIMIT detection on statement
 *        text, ORDER BY key resolution to result columns, and the row-set compare (ordered by
 *        keys with ties as a multiset; unordered as a multiset with order differences reported
 *        as order-dependent).
 *
 * @status Active
 * @issues ORDER BY terms that name no result column (a table column not selected, or an
 *         expression not in the select list) leave the keys unresolved; the result is then
 *         compared in strict order, which can only over-report. The SQL parser will replace the
 *         text scan.
 * @todo None
 */
#ifndef DIFF_COMPARE_H
#define DIFF_COMPARE_H

#include <stddef.h>

#include "diff_backend.h"
#include "diff_util.h"

/* Outside strings, comments and parentheses. */
int diff_sql_has_order_by(const char *sql);
int diff_sql_has_limit(const char *sql);
/* Case-insensitive substring (for "bm25(", "random(" ...). */
int diff_sql_mentions(const char *sql, const char *word);

/* Resolve the top-level ORDER BY terms to result columns (ordinal, alias or column name, or
 * the expression text the column is named after). Returns the number of keys written to keys[],
 * or -1 when there is no ORDER BY or a term does not resolve. */
int diff_sql_order_keys(const char *sql, const char *const *colnames, int ncol, int *keys,
                        int maxkeys);

/** One execution's rows: nrows * ncol owned values. */
typedef struct {
    int ncol;
    size_t nrows, cap;
    diff_value **v;
} diff_rows;

void diff_rows_add(diff_rows *r, diff_backend *be, diff_stmt *s);
void diff_rows_free(diff_rows *r);

enum { DIFF_SAME = 0, DIFF_ORDERDEP = 1, DIFF_MISMATCH = 2 };

typedef struct {
    const char *sql;
    const char *const *colnames; /* a's names (ncol of them), for ORDER BY key resolution */
    int complete;                /* the execution reached DONE (not cut short by a reset) */
    int max_ulps;                /* REAL tolerance (bm25: 4) */
    int types_only;              /* random(): compare storage classes only */
} diff_cmp_opts;

/* Compare a's rows with b's. On a mismatch or order difference `why` gets one line. */
int diff_rows_compare(const diff_rows *a, const diff_rows *b, const diff_cmp_opts *o, dbuf *why);

#endif /* DIFF_COMPARE_H */
