/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_sql.h
 * @brief IngotDB public SQL API (spec v2 §23.7-§23.8): SQLite's C calls with the same
 *        signatures, meanings and result-code numbers, prefixed idb_sql_. A store that used
 *        SQLite moves by including idb_sqlite_compat.h instead of sqlite3.h.
 *
 * @status Built: open / open_v2 (READONLY, READWRITE, CREATE, NOMUTEX / FULLMUTEX), close,
 *         prepare_v2, step, reset, clear_bindings, finalize, every bind_* and column_* call the
 *         stores make, changes / total_changes (+64), last_insert_rowid, exec (with a row
 *         callback), errmsg / errcode / extended_errcode / errstr, extended_result_codes,
 *         busy_timeout, db_filename, trace_v2, sql, stmt_readonly, db_handle, get_autocommit,
 *         complete, the memory calls, mprintf / vmprintf, libversion, compileoption_used,
 *         explain.
 * @issues None
 * @todo Part 3 §33.11: the rest of SQLite's C API (backup is idb_snapshot_copy in ingotdb.h).
 *
 * Semantics that differ from sqlite3.h, by design:
 * - Paths: open("x.db") uses the store directory "x.idb" beside it; a name ending ".idb" is used
 *   as is; any other name gets ".idb" appended. ":memory:", "" (temporary) and URI names are
 *   CANTOPEN ("unsupported: ..."). db_filename returns the absolute name the caller gave.
 * - The SQL the engine runs is what spec v2 §21 lists; anything else fails at prepare with
 *   IDB_SQL_ERROR "unsupported: <what>".
 * - libversion is IngotDB's version, not SQLite's.
 *
 * Threads: a connection opened without IDB_SQL_OPEN_NOMUTEX has a recursive mutex every call
 * takes (SQLite's serialized mode, FULLMUTEX), so threads may share it. Two connections, in one
 * process or two, each take the store's LOCK for a write transaction (spec v2 §23.7).
 */
#ifndef IDB_SQL_H
#define IDB_SQL_H

#include <stdarg.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The struct tags are SQLite's, so a store header that forward-declares `struct sqlite3` (before
 * or after including idb_sqlite_compat.h) names the same type. A file that also includes sqlite3.h
 * (the oracle tests) must not mix the two libraries' handles: the compiler cannot tell them apart. */
typedef struct sqlite3 idb_sql;
typedef struct sqlite3_stmt idb_sql_statement;
typedef long long idb_sql_int64;            /* sqlite3_int64 (long long on every platform) */
typedef unsigned long long idb_sql_uint64;
typedef void (*idb_sql_destructor_type)(void *);

/* Result codes: SQLite's numbers. */
enum {
    IDB_SQL_OK = 0, IDB_SQL_ERROR = 1, IDB_SQL_INTERNAL = 2, IDB_SQL_PERM = 3, IDB_SQL_ABORT = 4,
    IDB_SQL_BUSY = 5, IDB_SQL_LOCKED = 6, IDB_SQL_NOMEM = 7, IDB_SQL_READONLY = 8,
    IDB_SQL_INTERRUPT = 9, IDB_SQL_IOERR = 10, IDB_SQL_CORRUPT = 11, IDB_SQL_NOTFOUND = 12,
    IDB_SQL_FULL = 13, IDB_SQL_CANTOPEN = 14, IDB_SQL_PROTOCOL = 15, IDB_SQL_EMPTY = 16,
    IDB_SQL_SCHEMA = 17, IDB_SQL_TOOBIG = 18, IDB_SQL_CONSTRAINT = 19, IDB_SQL_MISMATCH = 20,
    IDB_SQL_MISUSE = 21, IDB_SQL_NOLFS = 22, IDB_SQL_AUTH = 23, IDB_SQL_FORMAT = 24,
    IDB_SQL_RANGE = 25, IDB_SQL_NOTADB = 26, IDB_SQL_NOTICE = 27, IDB_SQL_WARNING = 28,
    IDB_SQL_ROW = 100, IDB_SQL_DONE = 101
};
/* Extended codes the engine returns (primary | n << 8). */
enum {
    IDB_SQL_BUSY_SNAPSHOT = 517, IDB_SQL_CONSTRAINT_CHECK = 275,
    IDB_SQL_CONSTRAINT_FOREIGNKEY = 787, IDB_SQL_CONSTRAINT_NOTNULL = 1299,
    IDB_SQL_CONSTRAINT_PRIMARYKEY = 1555, IDB_SQL_CONSTRAINT_TRIGGER = 1811,
    IDB_SQL_CONSTRAINT_UNIQUE = 2067, IDB_SQL_CONSTRAINT_ROWID = 2579
};

/* Storage classes (column_type): SQLite's numbers. */
enum { IDB_SQL_INTEGER = 1, IDB_SQL_FLOAT = 2, IDB_SQL_TEXT = 3, IDB_SQL_BLOB = 4, IDB_SQL_NULL = 5 };

/* open_v2 flags: SQLite's bits. URI, MEMORY and SHAREDCACHE are refused. */
#define IDB_SQL_OPEN_READONLY 0x00000001
#define IDB_SQL_OPEN_READWRITE 0x00000002
#define IDB_SQL_OPEN_CREATE 0x00000004
#define IDB_SQL_OPEN_URI 0x00000040
#define IDB_SQL_OPEN_MEMORY 0x00000080
#define IDB_SQL_OPEN_NOMUTEX 0x00008000
#define IDB_SQL_OPEN_FULLMUTEX 0x00010000
#define IDB_SQL_OPEN_SHAREDCACHE 0x00020000
#define IDB_SQL_OPEN_PRIVATECACHE 0x00040000
#define IDB_SQL_OPEN_NOFOLLOW 0x01000000
#define IDB_SQL_OPEN_EXRESCODE 0x02000000

/* Binding destructors. */
#define IDB_SQL_STATIC ((idb_sql_destructor_type)0)
#define IDB_SQL_TRANSIENT ((idb_sql_destructor_type)-1)

/* trace_v2 events. */
#define IDB_SQL_TRACE_STMT 0x01    /* P = the statement, X = its SQL text; at a run's first step */
#define IDB_SQL_TRACE_PROFILE 0x02 /* P = the statement, X = idb_sql_int64 * nanoseconds; run end */
#define IDB_SQL_TRACE_ROW 0x04     /* P = the statement; each row */
#define IDB_SQL_TRACE_CLOSE 0x08   /* P = the connection; at close */

/* ---- connections ---- */
int idb_sql_open(const char *filename, idb_sql **db);
/** *db is set even on failure (except NOMEM) so errmsg works; close it either way. vfs must be
 *  NULL. */
int idb_sql_open_v2(const char *filename, idb_sql **db, int flags, const char *vfs);
/** IDB_SQL_BUSY (and the connection stays open) while statements are not finalized. NULL is OK. */
int idb_sql_close(idb_sql *db);
/** Wait up to ms for the store's LOCK (<= 0: fail at once with IDB_SQL_BUSY, the default). */
int idb_sql_busy_timeout(idb_sql *db, int ms);
int idb_sql_extended_result_codes(idb_sql *db, int onoff);
/** dbname "main" (or NULL): the absolute file name given to open; any other name: NULL. */
const char *idb_sql_db_filename(idb_sql *db, const char *dbname);
int idb_sql_get_autocommit(idb_sql *db);
int idb_sql_trace_v2(idb_sql *db, unsigned mask, int (*cb)(unsigned, void *, void *, void *),
                     void *ctx);

/* ---- errors ---- */
const char *idb_sql_errmsg(idb_sql *db);
int idb_sql_errcode(idb_sql *db);
int idb_sql_extended_errcode(idb_sql *db);
const char *idb_sql_errstr(int rc);

/* ---- statements ---- */
/** nbyte < 0: to the NUL; else at most nbyte bytes (or to a NUL). *stmt = NULL for text with no
 *  statement (spaces, comments). *tail = the first byte after the statement. */
int idb_sql_prepare_v2(idb_sql *db, const char *sql, int nbyte, idb_sql_statement **stmt,
                       const char **tail);
/** IDB_SQL_ROW, IDB_SQL_DONE or an error. After DONE or an error the next step starts over. */
int idb_sql_step(idb_sql_statement *stmt);
/** End the run (bindings stay); returns the error of the run's last step, else OK. */
int idb_sql_reset(idb_sql_statement *stmt);
int idb_sql_clear_bindings(idb_sql_statement *stmt);
/** Free the statement; returns what reset would. NULL is OK. */
int idb_sql_finalize(idb_sql_statement *stmt);
const char *idb_sql_sql(idb_sql_statement *stmt);
int idb_sql_stmt_readonly(idb_sql_statement *stmt);
idb_sql *idb_sql_db_handle(idb_sql_statement *stmt);
/** The plan lines then the program listing; snprintf rules (IngotDB's EXPLAIN). */
size_t idb_sql_explain(idb_sql_statement *stmt, char *buf, size_t cap);

/* ---- bindings (1-based; IDB_SQL_MISUSE once stepped until reset, IDB_SQL_RANGE) ---- */
/** n < 0: to the NUL. The bytes are copied; a destructor other than STATIC/TRANSIENT is called
 *  on z once copied (also when the bind fails). z NULL binds NULL. */
int idb_sql_bind_text(idb_sql_statement *stmt, int i, const char *z, int n, void (*del)(void *));
int idb_sql_bind_blob(idb_sql_statement *stmt, int i, const void *z, int n, void (*del)(void *));
int idb_sql_bind_int(idb_sql_statement *stmt, int i, int v);
int idb_sql_bind_int64(idb_sql_statement *stmt, int i, idb_sql_int64 v);
int idb_sql_bind_double(idb_sql_statement *stmt, int i, double v);
int idb_sql_bind_null(idb_sql_statement *stmt, int i);
int idb_sql_bind_parameter_count(idb_sql_statement *stmt);
/** The index of ":name" / "@name" / "$name" / "?NNN" (with its prefix), 0 if none. */
int idb_sql_bind_parameter_index(idb_sql_statement *stmt, const char *name);

/* ---- results (0-based; out of range or no row: NULL / 0 / IDB_SQL_NULL) ----
 * A text or blob pointer lives until the next step / reset / finalize, or until a column_*
 * call converts that value to another form (column_text after column_blob does not). */
int idb_sql_column_count(idb_sql_statement *stmt);
const char *idb_sql_column_name(idb_sql_statement *stmt, int i);
int idb_sql_column_type(idb_sql_statement *stmt, int i);
const unsigned char *idb_sql_column_text(idb_sql_statement *stmt, int i);
/** NULL for a zero-length BLOB, as SQLite. */
const void *idb_sql_column_blob(idb_sql_statement *stmt, int i);
int idb_sql_column_bytes(idb_sql_statement *stmt, int i);
int idb_sql_column_int(idb_sql_statement *stmt, int i);
idb_sql_int64 idb_sql_column_int64(idb_sql_statement *stmt, int i);
double idb_sql_column_double(idb_sql_statement *stmt, int i);

/* ---- connection results ---- */
int idb_sql_changes(idb_sql *db);
idb_sql_int64 idb_sql_changes64(idb_sql *db);
int idb_sql_total_changes(idb_sql *db);
idb_sql_int64 idb_sql_total_changes64(idb_sql *db);
idb_sql_int64 idb_sql_last_insert_rowid(idb_sql *db);

/** Run every statement of sql. cb (may be NULL) gets each row as text (NULL for a NULL) and the
 *  column names; a non-zero return stops with IDB_SQL_ABORT. *errmsg (may be NULL) is a
 *  malloc'ed message on failure (free with idb_sql_free), else NULL. */
int idb_sql_exec(idb_sql *db, const char *sql, int (*cb)(void *, int, char **, char **),
                 void *arg, char **errmsg);

/** 1 when sql ends in a complete statement (a ';' outside quotes and comments; a CREATE
 *  TRIGGER body needs its END;). */
int idb_sql_complete(const char *sql);

/* ---- memory and text ---- */
void *idb_sql_malloc(int n);
void *idb_sql_malloc64(idb_sql_uint64 n);
void *idb_sql_realloc(void *p, int n);
void idb_sql_free(void *p);
/** SQLite's printf: the C conversions plus %q (quote doubling), %Q ('quoted' or NULL), %w
 *  (identifier doubling) and %z (a %s that frees its argument). Free with idb_sql_free. */
char *idb_sql_mprintf(const char *fmt, ...);
char *idb_sql_vmprintf(const char *fmt, va_list ap);

/* ---- library ---- */
const char *idb_sql_libversion(void);
int idb_sql_libversion_number(void);
/** 1 for THREADSAFE=1 (and the options the engine builds in); "SQLITE_" may lead. */
int idb_sql_compileoption_used(const char *name);
int idb_sql_threadsafe(void);

#ifdef __cplusplus
}
#endif

#endif /* IDB_SQL_H */
