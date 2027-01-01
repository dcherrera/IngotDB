/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file table.h
 * @brief SQL tables on v1 storage (spec v2 §23.5, §22.6): CREATE TABLE and CREATE INDEX inside a
 *        write transaction (the implicit PRIMARY KEY / UNIQUE indexes with SQLite's names, the
 *        statement text kept verbatim), new rowids, the schema cookie and the sqlite_schema rows.
 *
 * @status Complete for rowid tables with plain-column indexes. Refused with "unsupported: ...":
 *         TEMP, attached schemas, WITHOUT ROWID, STRICT, CREATE TABLE ... AS SELECT, generated
 *         columns, non-BINARY collations, DESC, expression and partial indexes.
 * @issues None
 * @todo None
 *
 * Storage layout of a SQL table (docs/format.md, "SQL tables"): a v1 table with IDB_TABLE_SQL;
 * column 0 = the rowid (INT NOT NULL, the key, named "rowid"); declared column j = storage
 * column j + 1, type 0 (any storage class). An INTEGER PRIMARY KEY column aliases the rowid:
 * its storage column holds NULL, and indexes on it use column 0. AUTOINCREMENT = IDB_KEY_AUTO
 * (its counter is SQLite's sqlite_sequence, kept in the manifest, moved by every put above it).
 * NOT NULL, DEFAULT, CHECK, REFERENCES live in the CREATE text; generated code enforces them
 * (codegen_cons.c, codegen_fk.c). Triggers are schema objects (idb_schema.h), rows here too.
 *
 * Each call runs inside its own implicit savepoint: a failure changes nothing. Errors return an
 * IDB_E* code and SQLite's message in msg (snprintf rules; msg may be NULL).
 */
#ifndef IDB_SQL_TABLE_H
#define IDB_SQL_TABLE_H

#include <stddef.h>
#include <stdint.h>

#include "ingotdb.h"
#include "sql/ast.h"

/** Run one CREATE TABLE statement in write transaction t. IF NOT EXISTS on an existing table is
 *  0 and changes nothing. @return 0, IDB_EEXIST ("table x already exists"), IDB_ESCHEMA (a bad
 *  definition, "unsupported: ..."), IDB_EARG, IDB_EREADONLY or IDB_ENOMEM */
int idb_sql_table_create(idb_txn *t, const char *sql, char *msg, size_t cap);

/** Run one CREATE [UNIQUE] INDEX statement in t: the definition and an entry per row. A unique
 *  index over duplicate rows is IDB_EEXIST ("UNIQUE constraint failed: t.a"). @return as above,
 *  and IDB_ENOTFOUND ("no such table: main.x", "no such column: x") */
int idb_sql_index_create(idb_txn *t, const char *sql, char *msg, size_t cap);

/** DROP TABLE: the SQL or fts5 table name (ASCII case-insensitive) with its indexes, triggers
 *  and fts5 shadow tables (table_ddl.c). @return 0, IDB_ENOTFOUND ("no such table: x"),
 *  IDB_EREADONLY, IDB_EARG or IDB_ENOMEM */
int idb_sql_table_drop(idb_txn *t, const char *name, char *msg, size_t cap);
/** DROP INDEX name (any index of a SQL table; the caller refuses autoindexes). @return as
 *  above ("no such index: x") */
int idb_sql_index_drop(idb_txn *t, const char *name, char *msg, size_t cap);
/** ALTER TABLE table ADD COLUMN: coldef (the definition text, trimmed as SQLite trims it) goes
 *  into the stored CREATE text at SQLite's addColOffset; storage gains column colname, whose
 *  rows written before read dflt (NULL = NULL). @return 0, IDB_ENOTFOUND, IDB_ESCHEMA ("too many
 *  columns on x"), IDB_ECORRUPT (a stored text with no column list), IDB_EREADONLY, IDB_ENOMEM */
int idb_sql_column_add(idb_txn *t, const char *table, const char *coldef, const char *colname,
                       const idb_val *dflt, char *msg, size_t cap);
/** PRAGMA user_version as t sees it, and setting it (a schema change: it is in the schema
 *  record, so a rollback takes it back). @return 0, IDB_EREADONLY, IDB_EARG or IDB_ENOMEM */
int32_t idb_sql_user_version(const idb_txn *t);
int idb_sql_set_user_version(idb_txn *t, int32_t v);

/** The rowid an INSERT without one takes (spec §22.6): max(rowid) + 1 (1 on an empty table); an
 *  AUTOINCREMENT table: max(counter, max(rowid)) + 1. Nothing changes until the row is put.
 *  @return 0, IDB_EFULL (the largest is INT64_MAX), IDB_ENOTFOUND, IDB_EARG (not a SQL table) */
int idb_sql_rowid_new(idb_txn *t, const char *table, int64_t *rowid);

/** The keys of a SQL table, from its stored text: *ipk = the declared column aliasing the rowid
 *  (-1 none); pk[0..*npk) = the declared columns of a PRIMARY KEY that is not the rowid (its
 *  implicit index; *npk 0 = none). pk holds IDB_KEY_MAXCOLS. @return 0, IDB_ENOTFOUND,
 *  IDB_EARG (not a SQL table), IDB_ECORRUPT or IDB_ENOMEM */
int idb_sql_table_keys(const idb_txn *t, const char *table, int *ipk, int *pk, int *npk);

/** The text SQLite stores for a CREATE statement: prefix + the statement from its object name
 *  token to its last token (kind TK_TABLE or TK_INDEX; CREATE VIRTUAL TABLE uses TK_TABLE).
 *  malloc'ed, NULL = out of memory or no name. */
char *idb_sql_stored_text(const char *sql, idb_sql_span span, int kind, const char *prefix);

/** The schema cookie t sees: changes whenever the schema t sees changes (a commit by anyone, a
 *  DDL or a rollback in t), so a prepared statement re-prepares when it differs. */
uint64_t idb_sql_schema_cookie(const idb_txn *t);

/** The table with this name, compared as SQLite does (ASCII case-insensitive), or NULL. */
const char *idb_sql_table_name(const idb_txn *t, const char *name);

/** One sqlite_schema row: type "table" or "index", name, tbl_name, sql (NULL for an implicit
 *  index). Rows come in creation order (rootpage is always 0). A non-zero return stops. */
typedef int (*idb_sql_schema_cb)(void *arg, const char *type, const char *name,
                                 const char *tbl_name, const char *sql);
int idb_sql_schema_rows(const idb_txn *t, idb_sql_schema_cb cb, void *arg);

#endif /* IDB_SQL_TABLE_H */
