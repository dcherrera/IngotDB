/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_sqlite_compat.h
 * @brief SQLite's names for idb_sql.h (spec v2 §23.8): the sqlite3_* calls, the sqlite3 and
 *        sqlite3_stmt types and the SQLITE_* constants, so a store file moves from SQLite to
 *        IngotDB by including this header instead of <sqlite3.h>. Never include both in one file.
 *
 * @status Complete for the calls idb_sql.h has (every call the stores make, spec v2 §21.5).
 * @issues None
 * @todo None
 *
 * idb_sql.h uses SQLite's struct tags, so a store header's own `typedef struct sqlite3 sqlite3;`
 * or `struct sqlite3 *` names the same type, whatever the include order. The backup API is not mapped:
 * idb_snapshot_copy (ingotdb.h) replaces it.
 */
#ifndef IDB_SQLITE_COMPAT_H
#define IDB_SQLITE_COMPAT_H

#ifdef SQLITE_VERSION
#error "idb_sqlite_compat.h and sqlite3.h in one file"
#endif

#include "idb_sql.h"

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef idb_sql_int64 sqlite3_int64;
typedef idb_sql_uint64 sqlite3_uint64;
typedef idb_sql_int64 sqlite_int64;
typedef idb_sql_uint64 sqlite_uint64;
typedef idb_sql_destructor_type sqlite3_destructor_type;

#define SQLITE_STATIC IDB_SQL_STATIC
#define SQLITE_TRANSIENT IDB_SQL_TRANSIENT

/* Result codes, storage classes, open flags, trace events. */
#define SQLITE_OK IDB_SQL_OK
#define SQLITE_ERROR IDB_SQL_ERROR
#define SQLITE_INTERNAL IDB_SQL_INTERNAL
#define SQLITE_PERM IDB_SQL_PERM
#define SQLITE_ABORT IDB_SQL_ABORT
#define SQLITE_BUSY IDB_SQL_BUSY
#define SQLITE_LOCKED IDB_SQL_LOCKED
#define SQLITE_NOMEM IDB_SQL_NOMEM
#define SQLITE_READONLY IDB_SQL_READONLY
#define SQLITE_INTERRUPT IDB_SQL_INTERRUPT
#define SQLITE_IOERR IDB_SQL_IOERR
#define SQLITE_CORRUPT IDB_SQL_CORRUPT
#define SQLITE_NOTFOUND IDB_SQL_NOTFOUND
#define SQLITE_FULL IDB_SQL_FULL
#define SQLITE_CANTOPEN IDB_SQL_CANTOPEN
#define SQLITE_PROTOCOL IDB_SQL_PROTOCOL
#define SQLITE_EMPTY IDB_SQL_EMPTY
#define SQLITE_SCHEMA IDB_SQL_SCHEMA
#define SQLITE_TOOBIG IDB_SQL_TOOBIG
#define SQLITE_CONSTRAINT IDB_SQL_CONSTRAINT
#define SQLITE_MISMATCH IDB_SQL_MISMATCH
#define SQLITE_MISUSE IDB_SQL_MISUSE
#define SQLITE_NOLFS IDB_SQL_NOLFS
#define SQLITE_AUTH IDB_SQL_AUTH
#define SQLITE_FORMAT IDB_SQL_FORMAT
#define SQLITE_RANGE IDB_SQL_RANGE
#define SQLITE_NOTADB IDB_SQL_NOTADB
#define SQLITE_NOTICE IDB_SQL_NOTICE
#define SQLITE_WARNING IDB_SQL_WARNING
#define SQLITE_ROW IDB_SQL_ROW
#define SQLITE_DONE IDB_SQL_DONE
#define SQLITE_BUSY_SNAPSHOT IDB_SQL_BUSY_SNAPSHOT
#define SQLITE_CONSTRAINT_CHECK IDB_SQL_CONSTRAINT_CHECK
#define SQLITE_CONSTRAINT_FOREIGNKEY IDB_SQL_CONSTRAINT_FOREIGNKEY
#define SQLITE_CONSTRAINT_NOTNULL IDB_SQL_CONSTRAINT_NOTNULL
#define SQLITE_CONSTRAINT_PRIMARYKEY IDB_SQL_CONSTRAINT_PRIMARYKEY
#define SQLITE_CONSTRAINT_TRIGGER IDB_SQL_CONSTRAINT_TRIGGER
#define SQLITE_CONSTRAINT_UNIQUE IDB_SQL_CONSTRAINT_UNIQUE
#define SQLITE_CONSTRAINT_ROWID IDB_SQL_CONSTRAINT_ROWID
#define SQLITE_INTEGER IDB_SQL_INTEGER
#define SQLITE_FLOAT IDB_SQL_FLOAT
#define SQLITE_TEXT IDB_SQL_TEXT
#define SQLITE_BLOB IDB_SQL_BLOB
#define SQLITE_NULL IDB_SQL_NULL
#define SQLITE3_TEXT IDB_SQL_TEXT
#define SQLITE_OPEN_READONLY IDB_SQL_OPEN_READONLY
#define SQLITE_OPEN_READWRITE IDB_SQL_OPEN_READWRITE
#define SQLITE_OPEN_CREATE IDB_SQL_OPEN_CREATE
#define SQLITE_OPEN_URI IDB_SQL_OPEN_URI
#define SQLITE_OPEN_MEMORY IDB_SQL_OPEN_MEMORY
#define SQLITE_OPEN_NOMUTEX IDB_SQL_OPEN_NOMUTEX
#define SQLITE_OPEN_FULLMUTEX IDB_SQL_OPEN_FULLMUTEX
#define SQLITE_OPEN_SHAREDCACHE IDB_SQL_OPEN_SHAREDCACHE
#define SQLITE_OPEN_PRIVATECACHE IDB_SQL_OPEN_PRIVATECACHE
#define SQLITE_OPEN_NOFOLLOW IDB_SQL_OPEN_NOFOLLOW
#define SQLITE_OPEN_EXRESCODE IDB_SQL_OPEN_EXRESCODE
#define SQLITE_TRACE_STMT IDB_SQL_TRACE_STMT
#define SQLITE_TRACE_PROFILE IDB_SQL_TRACE_PROFILE
#define SQLITE_TRACE_ROW IDB_SQL_TRACE_ROW
#define SQLITE_TRACE_CLOSE IDB_SQL_TRACE_CLOSE

/* Calls (idb_sql_explain has no SQLite name). */
#define sqlite3_open idb_sql_open
#define sqlite3_open_v2 idb_sql_open_v2
#define sqlite3_close idb_sql_close
#define sqlite3_busy_timeout idb_sql_busy_timeout
#define sqlite3_extended_result_codes idb_sql_extended_result_codes
#define sqlite3_db_filename idb_sql_db_filename
#define sqlite3_get_autocommit idb_sql_get_autocommit
#define sqlite3_trace_v2 idb_sql_trace_v2
#define sqlite3_errmsg idb_sql_errmsg
#define sqlite3_errcode idb_sql_errcode
#define sqlite3_extended_errcode idb_sql_extended_errcode
#define sqlite3_errstr idb_sql_errstr
#define sqlite3_prepare_v2 idb_sql_prepare_v2
#define sqlite3_step idb_sql_step
#define sqlite3_reset idb_sql_reset
#define sqlite3_clear_bindings idb_sql_clear_bindings
#define sqlite3_finalize idb_sql_finalize
#define sqlite3_sql idb_sql_sql
#define sqlite3_stmt_readonly idb_sql_stmt_readonly
#define sqlite3_db_handle idb_sql_db_handle
#define sqlite3_bind_text idb_sql_bind_text
#define sqlite3_bind_blob idb_sql_bind_blob
#define sqlite3_bind_int idb_sql_bind_int
#define sqlite3_bind_int64 idb_sql_bind_int64
#define sqlite3_bind_double idb_sql_bind_double
#define sqlite3_bind_null idb_sql_bind_null
#define sqlite3_bind_parameter_count idb_sql_bind_parameter_count
#define sqlite3_bind_parameter_index idb_sql_bind_parameter_index
#define sqlite3_column_count idb_sql_column_count
#define sqlite3_column_name idb_sql_column_name
#define sqlite3_column_type idb_sql_column_type
#define sqlite3_column_text idb_sql_column_text
#define sqlite3_column_blob idb_sql_column_blob
#define sqlite3_column_bytes idb_sql_column_bytes
#define sqlite3_column_int idb_sql_column_int
#define sqlite3_column_int64 idb_sql_column_int64
#define sqlite3_column_double idb_sql_column_double
#define sqlite3_changes idb_sql_changes
#define sqlite3_changes64 idb_sql_changes64
#define sqlite3_total_changes idb_sql_total_changes
#define sqlite3_total_changes64 idb_sql_total_changes64
#define sqlite3_last_insert_rowid idb_sql_last_insert_rowid
#define sqlite3_exec idb_sql_exec
#define sqlite3_complete idb_sql_complete
#define sqlite3_malloc idb_sql_malloc
#define sqlite3_malloc64 idb_sql_malloc64
#define sqlite3_realloc idb_sql_realloc
#define sqlite3_free idb_sql_free
#define sqlite3_mprintf idb_sql_mprintf
#define sqlite3_vmprintf idb_sql_vmprintf
#define sqlite3_libversion idb_sql_libversion
#define sqlite3_libversion_number idb_sql_libversion_number
#define sqlite3_compileoption_used idb_sql_compileoption_used
#define sqlite3_threadsafe idb_sql_threadsafe

#endif /* IDB_SQLITE_COMPAT_H */
