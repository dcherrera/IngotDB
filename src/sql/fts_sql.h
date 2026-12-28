/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_sql.h
 * @brief fts5 tables in SQL (spec v2 §25): CREATE VIRTUAL TABLE, their description for the code
 *        generator, the planner's MATCH access path, and the VM's fts cursor and write ops.
 *        Internal to src/sql (vtab_fts.c, codegen_fts.c, vdbe_fts.c).
 *
 * @status Complete for Phase 19b: what the stores use (external content, unicode61, MATCH and
 *         rowid constraints, bm25, rank, INSERT, 'delete', 'delete-all', 'rebuild',
 *         'integrity-check', DELETE) and internal content.
 * @issues None
 * @todo Phase 40: UPDATE of an fts5 table, MATCH inside OR (SQLite's multi-index OR), rank
 *       MATCH, ORDER BY rank inside FTS5, the special columns' cursor numbers, the shadow
 *       tables in sqlite_schema.
 *
 * An fts table f is a SQL table that holds no rows: its stored text is the CREATE VIRTUAL
 * TABLE statement (so sqlite_schema lists it as SQLite does), its index lives in the tables
 * fts.h names. idb_sql_tabinfo_load gives it ti->fts, its declared columns, then two hidden
 * ones: f itself (slot ncols) and rank (slot ncols + 1).
 */
#ifndef IDB_SQL_FTS_SQL_H
#define IDB_SQL_FTS_SQL_H

#include "fts/fts.h"
#include "sql/arena.h"
#include "sql/parse.h"
#include "sql/tabinfo.h"
#include "sql/value.h"

/** Run one CREATE VIRTUAL TABLE in write transaction t (module fts5; others are "no such
 *  module: x"). IF NOT EXISTS on a taken name is 0. @return 0, IDB_EEXIST, IDB_EARG / IDB_ESCHEMA
 *  (msg: FTS5's or SQLite's message), IDB_EREADONLY or IDB_ENOMEM */
int idb_sql_vtab_create(idb_txn *t, const char *sql, char *msg, size_t cap);

/** tabinfo.c: fill out (name, columns, fts) from a parsed CREATE VIRTUAL TABLE. */
int idb_sql_fts_tabinfo(idb_sql_arena *a, const idb_sql_parsed *p, const char *name, idb_sql_tabinfo *out);

/* ---- the content of an fts table (vtab_fts.c) ---- */

typedef struct idb_fts_src idb_fts_src;

/** Where an fts table's column values come from: its internal content, or the content= table
 *  by content_rowid. Opened lazily: a MATCH that reads no column never touches it. */
int idb_fts_src_open(idb_txn *t, idb_fts *f, idb_fts_src **out, char *msg, size_t cap);
void idb_fts_src_close(idb_fts_src *s);
/** The values of row rowid into vals[0..ncol) (copies). @return 0, IDB_ENOTFOUND (no such row) */
int idb_fts_src_row(idb_fts_src *s, int64_t rowid, idb_sql_value *vals);
/** Visit every content row in rowid order within [lo, hi] (desc: highest first). */
typedef int (*idb_fts_src_cb)(void *ctx, int64_t rowid, idb_sql_value *vals);
int idb_fts_src_scan(idb_fts_src *s, int64_t lo, int64_t hi, int desc, idb_fts_src_cb cb, void *ctx);

/** A value's text as FTS5 tokenizes it (sqlite3_value_text of a copy: NULL is empty). */
int idb_fts_value_text(const idb_sql_value *v, idb_sql_value *tmp, idb_fts_text *out);

/** 'rebuild': empty the index and index every content row again. */
int idb_fts_rebuild(idb_txn *t, idb_fts *f, char *msg, size_t cap);
/** 'integrity-check' with argument arg (FTS5: content compared when internal, or arg != 0).
 *  @return 0, IDB_ECORRUPT (the index does not match), or an error (msg) */
int idb_fts_integrity(idb_txn *t, idb_fts *f, int64_t arg, char *msg, size_t cap);

#endif /* IDB_SQL_FTS_SQL_H */
