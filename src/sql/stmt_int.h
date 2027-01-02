/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file stmt_int.h
 * @brief The connection and statement structs stmt.c and stmt_txn.c share (private to them).
 *
 * @status Complete for Phase 17.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_STMT_INT_H
#define IDB_SQL_STMT_INT_H

#include "sql/stmt.h"
#include "sql/vdbe.h"

typedef struct {
    char *name;
    int depth;          /* idb_savepoint depth; 0 = not made yet (the transaction has not written) */
} named_sp;

struct idb_sql_conn {
    idb *db;
    idb_txn *txn;       /* the explicit transaction's storage transaction, or NULL (none yet) */
    int explicit_txn;   /* inside BEGIN ... COMMIT (or a SAVEPOINT that began one) */
    int deferred;       /* ... BEGIN [DEFERRED] / SAVEPOINT: txn starts at the first statement and
                           a READ one becomes WRITE at the first write (else a write is READONLY) */
    idb_txn *rtxn;      /* the read snapshot that upgrade replaced, while a statement still reads it */
    int txn_by_sp;      /* it was begun by the outermost SAVEPOINT (its RELEASE commits) */
    int sync_level;     /* PRAGMA synchronous as SQLite keeps it: 1 OFF, 2 NORMAL, 3 FULL, 4 EXTRA */
    named_sp *sps;
    int nsps, capsps;
    idb_sql_env env;
    unsigned plan;
    int fk;             /* PRAGMA foreign_keys */
    int notrig;         /* idb_sql_conn_set_triggers(c, 0) */
    size_t spill;
    uint64_t spills;
    uint64_t runs;
    char tmpdir[1100];
    idb_sql_prep *stmts; /* every live statement (closed with the connection) */
    int errcode;
    int erroff;
    char errmsg[600];
};

struct idb_sql_prep {
    idb_sql_conn *conn;
    idb_sql_prep *next, *prev;
    idb_sql_parsed parsed;
    idb_vprog prog;
    int compiled;
    uint64_t cookie;
    idb_sql_value *params;
    int nparams;
    idb_vm vm;
    int running;        /* vm is set up */
    int last_rc;
    idb_txn *txn;       /* the transaction this run uses */
    int own_txn;        /* ... opened for it (autocommit) */
    int sp;             /* its statement savepoint (0 = none) */
    int aborted;        /* a ROLLBACK of another statement ended its run: SQLITE_ABORT_ROLLBACK */
};

/* stmt.c, for stmt_txn.c */
int idb_sql_set_error(idb_sql_conn *c, int rc, int ext, int off, const char *msg);
int idb_sql_storage_rc(idb_sql_conn *c, int code);
void idb_sql_drop_savepoints(idb_sql_conn *c, int from);
void idb_sql_finish_run(idb_sql_prep *s, int ok);

/* stmt_txn.c */
/** The transaction statement s runs in (c->txn, begun or upgraded for it in BEGIN ...), or the
 *  error code (set). BEGIN DEFERRED's first read takes a snapshot; its first write takes LOCK,
 *  at once (BUSY), and fails with BUSY_SNAPSHOT (517) when a commit landed after the snapshot. */
int idb_sql_txn_for(idb_sql_prep *s, int writes);
/** Give every named savepoint not made yet its idb_savepoint (the transaction can now write). */
int idb_sql_make_savepoints(idb_sql_conn *c);
int idb_sql_txn_op(idb_vm *vm, int what, int mode);
int idb_sql_pragma_op(idb_vm *vm, int id, const idb_sql_value *set, idb_sql_value *out);
/** COMMIT (or the RELEASE that ends a SAVEPOINT's transaction): BUSY busy_msg while another
 *  statement runs. 0 or the VM error. */
int idb_sql_txn_commit(idb_sql_conn *c, idb_sql_prep *s, idb_vm *vm, const char *busy_msg);
/** End c's transaction (after COMMIT or ROLLBACK): the read snapshot an upgrade replaced too. */
void idb_sql_txn_end(idb_sql_conn *c);

#endif /* IDB_SQL_STMT_INT_H */
