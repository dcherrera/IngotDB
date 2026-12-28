/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts.h
 * @brief The text index (spec v2 §25), FTS5's replacement: table options, the index tables and
 *        their writes, the MATCH query language and its evaluation, bm25.
 *
 * @status The core of Phase 19b: fts5(...) options, the index tables, row writes and 'delete' /
 *         'delete-all', internal content records, the whole FTS5 query syntax, matching, bm25
 *         with weights (all equal to SQLite 3.54.0's FTS5: make fts-query-oracle).
 * @issues None
 * @todo Phase 19b SQL side: CREATE VIRTUAL TABLE, INSERT / commands ('rebuild' reads the
 *       content table), MATCH as an access path, bm25() and the rank column in the VM, the
 *       FTS fuzz target. Phase 40: prefix=, detail=, columnsize=0, contentless tables,
 *       UNINDEXED, locale, tokendata, the other tokenizers, highlight / snippet, rank config.
 *
 * Layout of an fts table f (docs/fts.md): the SQL layer keeps f's CREATE VIRTUAL TABLE text as
 * its definition; "f%post" (term BLOB, rowid INT, pos BLOB) holds one
 * posting per (term, row); "f%doc" (rowid INT, n0..n(c-1) INT) the token count per column of each
 * row (FTS5's docsize); "f%stat" (id INT = 0, rows INT, t0..t(c-1) INT) the row count and the
 * token total per column (FTS5's averages record); "f%content" (rowid INT, rec BLOB) the column
 * values of a table without content= (internal content). Every change happens in the caller's
 * write transaction.
 *
 * Semantics follow SQLite 3.54.0's FTS5 (fts5_expr.c, fts5_storage.c, fts5_aux.c) step for step,
 * so that results, row order and bm25 bits match: see fts_expr.c for the parts that matter.
 */
#ifndef IDB_FTS_H
#define IDB_FTS_H

#include <stddef.h>
#include <stdint.h>

#include "fts/fts_tok.h"
#include "ingotdb.h"

#define IDB_FTS_MAX_TOKEN 32768 /* FTS5_MAX_TOKEN_SIZE: longer tokens are cut to this */
#define IDB_FTS_NEAR_DEFAULT 10 /* FTS5_DEFAULT_NEARDIST */
#define IDB_FTS_MAX_DEPTH 256   /* SQLITE_FTS5_MAX_EXPR_DEPTH */

/* ---- table options (fts_config.c) ---- */

typedef struct {
    char *name;               /* the fts table, as created */
    int ncol;
    char **cols;              /* declared column names (dequoted) */
    int external;             /* content=<table> */
    char *content;            /* external: the content table's name */
    char *content_rowid;      /* content_rowid= (default "rowid") */
    int ntok;
    char **tok;               /* tokenize= words: [0] the tokenizer, then its options */
} idb_fts_config;

/**
 * Parse the arguments of CREATE VIRTUAL TABLE name USING fts5(args...) as FTS5's
 * sqlite3Fts5ConfigParse does, and create the tokenizer once to check its options.
 * @return 0, IDB_EARG with SQLite's message in msg ("unrecognized option: ...", "no such
 *         tokenizer: ...") or "unsupported: ..." for an option Phase 40 builds, or IDB_ENOMEM
 */
int idb_fts_config_parse(const char *name, int nargs, const char *const *args, idb_fts_config *out,
                         char *msg, size_t cap);
void idb_fts_config_free(idb_fts_config *c);
/** The declared column with this name (ASCII case-insensitive), -1 = none. */
int idb_fts_config_column(const idb_fts_config *c, const char *name);

/* ---- an fts table in a transaction (fts_index.c) ---- */

typedef struct idb_fts idb_fts;

/** One column's text as the tokenizer gets it (NULL p with n 0 = empty / NULL). */
typedef struct {
    const char *p;
    int n;
} idb_fts_text;

/** Open table cfg (its definition must outlive the handle) in transaction t. */
int idb_fts_open(idb_txn *t, const idb_fts_config *cfg, idb_fts **out);
void idb_fts_close(idb_fts *f);
const idb_fts_config *idb_fts_cfg(const idb_fts *f);
idb_txn *idb_fts_txn(const idb_fts *f);
/** The tokenizer of the table (queries tokenize with it). */
int idb_fts_tokenize(idb_fts *f, int flags, const char *text, int n, void *ctx, idb_tok_cb cb);

/** Create f's index tables in write transaction t (CREATE VIRTUAL TABLE). The SQL table f
 *  itself is the caller's. Names over the storage limit are IDB_ESCHEMA. */
int idb_fts_create_tables(idb_txn *t, const idb_fts_config *cfg);
/** The index table names of fts table name ("%post", "%doc", "%stat", "%content"). */
void idb_fts_table_name(const char *name, const char *suffix, char *out, size_t cap);

/** Index row rowid with texts[0..ncol) (FTS5's sqlite3Fts5StorageIndexInsert): postings are
 *  replaced term by term, the row's sizes are written, the totals grow. */
int idb_fts_insert(idb_fts *f, int64_t rowid, const idb_fts_text *texts);
/** Remove row rowid as texts[0..ncol) index it (sqlite3Fts5StorageDelete): the postings of
 *  those terms for rowid go, the sizes row goes, the totals shrink. Totals below zero or a row
 *  count below one are IDB_ECORRUPT (SQLITE_CORRUPT_VTAB), as in FTS5. texts NULL: only the
 *  sizes row goes (a row the content table does not hold). */
int idb_fts_delete(idb_fts *f, int64_t rowid, const idb_fts_text *texts);
/** 'delete-all': empty the postings, sizes and totals (and internal content). */
int idb_fts_delete_all(idb_fts *f);
/** The totals: *nrow and tot[0..ncol) (zero for a new table). */
int idb_fts_totals(idb_fts *f, int64_t *nrow, int64_t *tot);
/** Row rowid's sizes into sz[0..ncol). @return 0, IDB_ECORRUPT when the row has none (FTS5) */
int idb_fts_docsize(idb_fts *f, int64_t rowid, int *sz);
/** Visit every posting (term, rowid, positions) in key order (integrity-check, tests). */
typedef int (*idb_fts_post_cb)(void *ctx, const char *term, int nterm, int64_t rowid,
                               const int64_t *pos, int npos);
int idb_fts_postings(idb_fts *f, idb_fts_post_cb cb, void *ctx);

/* Internal content: one record per row of the ncol values (a typed encoding). */
int idb_fts_content_put(idb_fts *f, int64_t rowid, const idb_val *vals);
/** @return 0 (vals filled; text/blob point into buf, which the caller frees), IDB_ENOTFOUND */
int idb_fts_content_get(idb_fts *f, int64_t rowid, idb_val *vals, void **buf);
int idb_fts_content_delete(idb_fts *f, int64_t rowid);
/** The largest content rowid (internal content), 0 when empty. */
int idb_fts_content_max(idb_fts *f, int64_t *rowid);

/* Positions are FTS5's: (column << 32) | token offset. */
#define IDB_FTS_POS(col, off) (((int64_t)(col) << 32) | (int64_t)(off))
#define IDB_FTS_POS_COL(p) ((int)((p) >> 32))
#define IDB_FTS_POS_OFF(p) ((int)((p) & 0x7fffffff))

/* ---- queries (fts_parse.c, fts_expr.c) ---- */

typedef struct idb_fts_expr idb_fts_expr;

/**
 * Parse MATCH text q (NUL-terminated: FTS5 stops at a NUL) for f. icol < ncol: the MATCH's
 * left side was that column (an implicit column filter). @return 0, or IDB_EARG with FTS5's
 * message ("fts5: syntax error near ...", "no such column: x", ...), IDB_ENOMEM
 */
int idb_fts_expr_parse(idb_fts *f, const char *q, int icol, idb_fts_expr **out, char *msg,
                       size_t cap);
/** *a = *a AND b (two MATCH constraints, sqlite3Fts5ExprAnd: b's phrases come first). */
int idb_fts_expr_and(idb_fts_expr **a, idb_fts_expr *b);
void idb_fts_expr_free(idb_fts_expr *e);
/** Phrases in the query (bm25's terms). */
int idb_fts_expr_nphrase(const idb_fts_expr *e);

/** Start: the first match in [first, last] (desc: from last down). */
int idb_fts_expr_first(idb_fts_expr *e, idb_fts *f, int desc, int64_t first, int64_t last);
int idb_fts_expr_next(idb_fts_expr *e);
int idb_fts_expr_eof(const idb_fts_expr *e);
int64_t idb_fts_expr_rowid(const idb_fts_expr *e);
/** Phrase i's positions in the current row (FTS5's xPhrasePoslist view). */
int idb_fts_expr_poslist(const idb_fts_expr *e, int i, const int64_t **pos);

/**
 * bm25 of the current row of e (or, with e NULL, of a row a scan stands on: no phrases)
 * exactly as fts5_aux.c computes it. w[0..nw) are the column weights (missing ones 1.0).
 * cache holds the per-query IDF values between rows (zero it before the first call, free with
 * idb_fts_bm25_cache_free). @return 0, IDB_ECORRUPT (no rows, a row without sizes), IDB_ENOMEM
 */
typedef struct {
    int ready;
    int nphrase;
    double avgdl;
    double *idf;
    double *freq;
} idb_fts_bm25_cache;
int idb_fts_bm25(idb_fts *f, idb_fts_expr *e, int64_t rowid, const double *w, int nw,
                 idb_fts_bm25_cache *cache, double *out);
void idb_fts_bm25_cache_free(idb_fts_bm25_cache *c);

#endif /* IDB_FTS_H */
