/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file stmt.h
 * @brief SQL connections and prepared statements on a v1 store (spec v2 §23.4, §23.6-§23.7):
 *        prepare (parse + compile), bind, step, column values, reset, finalize, exec,
 *        changes() / last_insert_rowid(), autocommit and statement savepoints, re-prepare on a
 *        schema change, and EXPLAIN. Internal: Phase 18's include/idb_sql.h wraps it with
 *        SQLite's exact call signatures.
 *
 * @status Complete for Phase 16: foreign keys per connection (PRAGMA foreign_keys), triggers
 *         on or off, FAIL / ROLLBACK endings, the statement-end foreign key check.
 * @issues None
 * @todo Phase 17: BEGIN / COMMIT / ROLLBACK as SQL (idb_sql_conn_begin is the C form), pragmas.
 *
 * Results use SQLite's numbers (vdbe.h IDB_VM_*: OK 0, ERROR 1, BUSY 5, ... ROW 100, DONE 101);
 * idb_sql_conn_errcode gives the extended code (CONSTRAINT_NOTNULL 1299, _PRIMARYKEY 1555, _UNIQUE
 * 2067, _ROWID 2579). A connection is not thread-safe (idb_sql.h's connections add the mutex).
 *
 * Transactions: with none open (autocommit) each statement runs in its own (a read
 * transaction for a read-only one, held until it ends or is reset; a write transaction
 * committed at its end). idb_sql_conn_begin, or a SAVEPOINT outside a transaction, opens one
 * that statements share until idb_sql_conn_commit / _rollback, or the RELEASE of the savepoint
 * that opened it. Every write statement runs inside a savepoint: a failure takes back that
 * statement only (SQLite's ABORT). A statement compiled against an older schema compiles again
 * at its next step (prepare_v2's SQLITE_SCHEMA retry).
 */
#ifndef IDB_SQL_STMT_H
#define IDB_SQL_STMT_H

#include <stddef.h>
#include <stdint.h>

#include "ingotdb.h"
#include "sql/func.h"
#include "sql/value.h"

typedef struct idb_sql_conn idb_sql_conn;
typedef struct idb_sql_prep idb_sql_prep;

/** A connection on db (borrowed; it must outlive the connection). Removes leftover spill
 *  stores of this process under <store>/tmp. @return IDB_VM_OK or IDB_VM_NOMEM */
int idb_sql_conn_open(idb *db, idb_sql_conn **out);
/** Finalize every statement still open, roll back an open transaction, close. NULL is a no-op. */
void idb_sql_conn_close(idb_sql_conn *c);

/** Open a transaction the next statements share (IDB_WRITE takes LOCK now, as BEGIN
 *  IMMEDIATE). @return IDB_VM_OK, IDB_VM_BUSY, IDB_VM_ERROR (one is open) */
int idb_sql_conn_begin(idb_sql_conn *c, int mode);
int idb_sql_conn_commit(idb_sql_conn *c);
void idb_sql_conn_rollback(idb_sql_conn *c);
/** The open shared transaction, or NULL (tests read storage through it). */
idb_txn *idb_sql_conn_txn(idb_sql_conn *c);
/** 1 when no transaction is open. */
int idb_sql_conn_autocommit(const idb_sql_conn *c);

/** Planner flags (IDB_SQL_PLAN_SCAN: every table a full scan) for statements prepared after. */
void idb_sql_conn_set_plan(idb_sql_conn *c, unsigned flags);
/** Foreign keys enforced for statements run from now on (PRAGMA foreign_keys sets it too, but not
 *  inside a transaction). Default off, as SQLite. */
void idb_sql_conn_set_fk(idb_sql_conn *c, int on);
int idb_sql_conn_fk(const idb_sql_conn *c);
/** Triggers fire (default 1; SQLite's SQLITE_DBCONFIG_ENABLE_TRIGGER). */
void idb_sql_conn_set_triggers(idb_sql_conn *c, int on);
/** Memory a statement's sorters and ephemeral tables may hold before they spill (0 = 64 MiB). */
void idb_sql_conn_set_spill(idb_sql_conn *c, size_t bytes);
/** Statements whose temporaries spilled since the connection opened (tests). */
uint64_t idb_sql_conn_spills(const idb_sql_conn *c);
/** The random() source (NULL = the built-in one). */
void idb_sql_conn_set_random(idb_sql_conn *c, uint64_t (*fn)(void *), void *user);

/** The connection state functions read (changes(), last_insert_rowid(); tests set it). */
idb_sql_env *idb_sql_conn_env(idb_sql_conn *c);
int64_t idb_sql_conn_changes(const idb_sql_conn *c);
int64_t idb_sql_conn_total_changes(const idb_sql_conn *c);
int64_t idb_sql_conn_last_insert_rowid(const idb_sql_conn *c);
/** The last error's message ("not an error" after success) and extended code. */
const char *idb_sql_conn_errmsg(const idb_sql_conn *c);
int idb_sql_conn_errcode(const idb_sql_conn *c);
/** Byte offset of the token the last prepare error names, -1 if none. */
int idb_sql_error_offset(const idb_sql_conn *c);

/**
 * Prepare the first statement of sql[0..nbytes) (nbytes < 0: to the NUL). *out = NULL when the
 * text holds no statement; *used = bytes consumed (the next statement starts there; may be NULL).
 */
int idb_sql_prepare(idb_sql_conn *c, const char *sql, long long nbytes, idb_sql_prep **out,
                    size_t *used);
/** Bind parameter i (1-based) to a copy of v. @return IDB_VM_OK, IDB_VM_RANGE, IDB_VM_MISUSE
 *  (the statement is running), IDB_VM_NOMEM */
int idb_sql_bind(idb_sql_prep *s, int i, const idb_sql_value *v);
int idb_sql_bind_count(const idb_sql_prep *s);
/** The number of a named parameter (":x", "?3"), 0 if none. */
int idb_sql_bind_index(const idb_sql_prep *s, const char *name);
int idb_sql_prep_clear_bindings(idb_sql_prep *s);

/** IDB_VM_ROW (a row: idb_sql_column_value), IDB_VM_DONE, or an error (idb_sql_conn_errmsg). */
int idb_sql_prep_step(idb_sql_prep *s);
int idb_sql_prep_column_count(const idb_sql_prep *s);
/** Value of column i of the current row (valid until the next step / reset / finalize), NULL
 *  out of range or without a row. */
idb_sql_value *idb_sql_column_value(idb_sql_prep *s, int i);
const char *idb_sql_prep_column_name(const idb_sql_prep *s, int i);
/** 1 if the statement never writes (sqlite3_stmt_readonly). */
int idb_sql_readonly(const idb_sql_prep *s);
/** End the current execution (bindings stay). Returns the error of the last step, else OK. */
int idb_sql_prep_reset(idb_sql_prep *s);
void idb_sql_prep_finalize(idb_sql_prep *s);

/** Run every statement of sql (rows are discarded). */
int idb_sql_conn_exec(idb_sql_conn *c, const char *sql);

/** The plan ("SCAN t", "SEARCH t USING INDEX i (a=?)", "USE TEMP B-TREE FOR ORDER BY") then
 *  the program listing; snprintf rules. */
size_t idb_sql_prep_explain(idb_sql_prep *s, char *buf, size_t cap);
/** Just the plan lines. */
const char *idb_sql_plan(idb_sql_prep *s);

#endif /* IDB_SQL_STMT_H */
