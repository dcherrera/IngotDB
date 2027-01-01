/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file trigger.h
 * @brief Triggers as schema objects (spec v2 §24.5): CREATE TRIGGER / DROP TRIGGER inside a
 *        write transaction, with SQLite 3.54.0's checks and messages (trigger.c
 *        sqlite3BeginTrigger, sqlite3DropTrigger) and its stored text.
 *
 * @status Complete for Phase 16 (BEFORE / AFTER triggers on tables; INSTEAD OF and TEMP are
 *         refused at prepare, features.def).
 * @issues None
 * @todo None
 *
 * A trigger is an idb_sobj of its schema (docs/format.md "Schema record", format 2): its name,
 * the table as the CREATE text names it, and the text SQLite stores ("CREATE TRIGGER " + the
 * statement from the trigger's name to END). Its body is not checked until it fires, as SQLite.
 */
#ifndef IDB_SQL_TRIGGER_H
#define IDB_SQL_TRIGGER_H

#include <stddef.h>

#include "ingotdb.h"
#include "sql/ast.h"

/** SQLite's checks of a CREATE TRIGGER against what t sees, in its order: 0 (*exists = 1 when
 *  a trigger has the name and IF NOT EXISTS was written: nothing to do), or IDB_ENOTFOUND /
 *  IDB_EEXIST / IDB_ESCHEMA with SQLite's message in msg. */
int idb_sql_trigger_check(const idb_txn *t, const idb_sql_create_trigger *ct, char *msg, size_t cap,
                          int *exists);

/** Run one CREATE TRIGGER statement in write transaction t. @return 0, the check's errors,
 *  IDB_EARG (not a CREATE TRIGGER), IDB_EREADONLY or IDB_ENOMEM */
int idb_sql_trigger_create(idb_txn *t, const char *sql, char *msg, size_t cap);

/** DROP TRIGGER name in t ("no such trigger: x" unless if_exists). @return 0, IDB_ENOTFOUND,
 *  IDB_EREADONLY or IDB_ENOMEM */
int idb_sql_trigger_drop(idb_txn *t, const char *name, int if_exists, char *msg, size_t cap);

/** The stored name of the trigger called name (ASCII case-insensitive), NULL = none. */
const char *idb_sql_trigger_name(const idb_txn *t, const char *name);

#endif /* IDB_SQL_TRIGGER_H */
