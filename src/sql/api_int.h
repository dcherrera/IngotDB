/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file api_int.h
 * @brief The structs behind include/idb_sql.h (api.c, api_util.c): a public connection owns a v1
 *        handle and an internal stmt.h connection; a public statement wraps an internal one with
 *        SQLite's run state, its SQL text and the error its last run ended with.
 *
 * @status Complete for Phase 18.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_API_INT_H
#define IDB_SQL_API_INT_H

#include <pthread.h>

#include "idb_sql.h"
#include "ingotdb.h"
#include "sql/stmt.h"

/* SQLite's VDBE states as the API sees them. */
enum { API_READY = 0, API_RUN = 1, API_HALT = 2 };

struct sqlite3 {
    idb *store;
    idb_sql_conn *c;
    pthread_mutex_t mu;
    int has_mutex;          /* not opened NOMUTEX */
    int flags;              /* IDB_SQL_OPEN_* as given */
    int extended;           /* extended_result_codes on */
    int ecode;              /* the last call's full (extended) code; SQLite's db->errCode */
    char emsg[600];         /* its message ("" = idb_sql_errstr(ecode)) */
    unsigned tmask;
    int (*tcb)(unsigned, void *, void *, void *);
    void *tctx;
    int nstmt;              /* statements not finalized */
    char *filename;         /* absolute name as given (db_filename) */
};

struct sqlite3_stmt {
    idb_sql *db;
    idb_sql_prep *p;
    char *sql;              /* the text prepare consumed (sqlite3_sql) */
    int state;              /* API_READY / _RUN / _HALT */
    int rc;                 /* the run's result: 0, or the full code of the step that failed */
    char *emsg;             /* ... and its message (malloc'ed), transferred at reset / finalize */
    long long t0;           /* run start (ns) while a PROFILE event is owed, else 0 */
    struct api_del {        /* a bound value's destructor, called when SQLite would release it */
        void (*del)(void *);
        void *p;
    } *dels;                /* per parameter (1-based index - 1), NULL until one is needed */
    unsigned char *as_text; /* per column: a BLOB read by column_text this row (type TEXT) */
    int nas_text;
};

void idb_sql_api_lock(idb_sql *db);
void idb_sql_api_unlock(idb_sql *db);
/** Set the connection's error state (msg NULL = the code's standard text). */
void idb_sql_api_error(idb_sql *db, int code, const char *msg);
/** code as the caller sees it: primary unless extended result codes are on. */
int idb_sql_api_mask(const idb_sql *db, int code);

#endif /* IDB_SQL_API_INT_H */
