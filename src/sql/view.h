/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file view.h
 * @brief Views as schema objects (spec v2 §24.6): CREATE VIEW / DROP VIEW inside a write
 *        transaction, with SQLite 3.54.0's checks and messages (build.c sqlite3StartTable,
 *        sqlite3CreateView, sqlite3DropTable) and its stored text.
 *
 * @status Complete for Phase 15 (TEMP views and other schemas are refused).
 * @issues None
 * @todo None
 *
 * A view is an idb_sobj of its schema (docs/format.md "Schema record", format 2, type 2): its
 * name, tbl = its name (sqlite_schema's tbl_name), and the text SQLite stores ("CREATE VIEW " +
 * the statement from the view's name on). Its SELECT is not checked until it is read, as
 * SQLite: a view over a missing table or column is created and fails where it is used.
 */
#ifndef IDB_SQL_VIEW_H
#define IDB_SQL_VIEW_H

#include <stddef.h>

#include "ingotdb.h"
#include "sql/ast.h"

/** The stored name of the view called name (ASCII case-insensitive), NULL = none. */
const char *idb_sql_view_name(const idb_txn *t, const char *name);

/** The stored CREATE VIEW text of the view called name, NULL = none. */
const char *idb_sql_view_text(const idb_txn *t, const char *name);

/** SQLite's checks of a CREATE VIEW against what t sees, in its order: 0 (*exists = 1 when IF
 *  NOT EXISTS found the name taken by a table or view: nothing to do), IDB_ESCHEMA ("unsupported:
 *  TEMP objects", "object name reserved for internal use: x", "parameters are not allowed in
 *  views"), IDB_EEXIST ("table x already exists", "view x already exists", "there is already an
 *  index named x"). nvar is the statement's parameter count. */
int idb_sql_view_check(const idb_txn *t, const idb_sql_create_view *cv, int nvar, char *msg, size_t cap,
                       int *exists);

/** Run one CREATE VIEW statement in write transaction t. @return 0, the check's errors,
 *  IDB_EARG (not a CREATE VIEW), IDB_EREADONLY or IDB_ENOMEM */
int idb_sql_view_create(idb_txn *t, const char *sql, char *msg, size_t cap);

/** DROP VIEW of the view called name in t. @return 0, IDB_ENOTFOUND ("no such view: x"),
 *  IDB_EREADONLY, IDB_EARG or IDB_ENOMEM */
int idb_sql_view_drop(idb_txn *t, const char *name, char *msg, size_t cap);

#endif /* IDB_SQL_VIEW_H */
