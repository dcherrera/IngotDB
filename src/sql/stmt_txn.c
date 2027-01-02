/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file stmt_txn.c
 * @brief Explicit transactions on a connection (stmt_int.h): BEGIN DEFERRED / IMMEDIATE /
 *        EXCLUSIVE, COMMIT / END, ROLLBACK, the deferred read-to-write upgrade, and the
 *        connection's pragmas (synchronous, busy_timeout).
 *
 * @status Complete for Phase 17 (spec v2 §24.7).
 * @issues None
 * @todo None
 *
 * SQLite WAL's rules (3.54.0 btree.c sqlite3BtreeBeginTrans, vdbe.c OP_AutoCommit): BEGIN
 * [DEFERRED] starts nothing; the first statement takes a read snapshot or, if it writes, LOCK
 * (waiting up to the busy timeout). A write after reads takes LOCK without waiting (the busy
 * handler is not called while a read transaction is open): held by another writer = BUSY; taken
 * but a commit landed after the snapshot = BUSY_SNAPSHOT (517), and the read transaction stays.
 * IMMEDIATE and EXCLUSIVE (the same in WAL) take LOCK at BEGIN. COMMIT while a write statement
 * of the connection runs is BUSY "cannot commit transaction - SQL statements in progress" (and,
 * in IngotDB, while a read statement runs: its iterators read the transaction). ROLLBACK ends
 * every other running statement (SQLITE_ABORT_ROLLBACK at its next step).
 */
#include <stdio.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/stmt_int.h"

/* A statement of c other than s still running in the transaction (writes only: writers). */
static int others_running(const idb_sql_conn *c, const idb_sql_prep *s, int writers)
{
    for (const idb_sql_prep *o = c->stmts; o; o = o->next) {
        if (o != s && o->running && o->txn && (!writers || !o->prog.readonly))
            return 1;
    }
    return 0;
}

int idb_sql_make_savepoints(idb_sql_conn *c)
{
    for (int i = 0; i < c->nsps; i++) {
        if (c->sps[i].depth == 0) {
            int rc = idb_savepoint(c->txn, &c->sps[i].depth);
            if (rc)
                return idb_sql_storage_rc(c, rc);
        }
    }
    return IDB_VM_OK;
}

/* LOCK for a transaction that has read: at once, and only if nothing committed since. */
static int upgrade(idb_sql_conn *c)
{
    idb_txn *w = NULL;
    int wait = c->db->lock_timeout_ms, rc, busy_readers = 0;

    c->db->lock_timeout_ms = -1; /* no busy wait (the connection owns its handle) */
    rc = idb_begin(c->db, IDB_WRITE, &w);
    c->db->lock_timeout_ms = wait;
    if (rc)
        return idb_sql_storage_rc(c, rc);
    if (w->snap != c->txn->snap) {
        idb_rollback(w);
        return idb_sql_set_error(c, IDB_VM_BUSY, 517, -1, "database is locked");
    }
    for (const idb_sql_prep *o = c->stmts; o; o = o->next)
        busy_readers |= o->running && o->txn == c->txn;
    if (busy_readers && !c->rtxn)
        c->rtxn = c->txn; /* its readers go on; it ends with the transaction */
    else
        idb_rollback(c->txn);
    c->txn = w;
    return idb_sql_make_savepoints(c);
}

int idb_sql_txn_for(idb_sql_prep *s, int writes)
{
    idb_sql_conn *c = s->conn;
    int rc;

    if (!c->txn) {
        rc = idb_begin(c->db, writes ? IDB_WRITE : IDB_READ, &c->txn);
        if (rc) {
            c->txn = NULL;
            return idb_sql_storage_rc(c, rc);
        }
        if (writes && (rc = idb_sql_make_savepoints(c)) != IDB_VM_OK)
            return rc;
        return IDB_VM_OK;
    }
    if (!writes || c->txn->mode == IDB_WRITE)
        return IDB_VM_OK;
    if (!c->deferred)
        return idb_sql_set_error(c, IDB_VM_READONLY, 0, -1, "attempt to write a readonly database");
    return upgrade(c);
}

void idb_sql_txn_end(idb_sql_conn *c)
{
    if (c->rtxn)
        idb_rollback(c->rtxn);
    c->rtxn = NULL;
    c->txn = NULL;
    c->explicit_txn = 0;
    c->deferred = 0;
    c->txn_by_sp = 0;
    idb_sql_drop_savepoints(c, 0);
}

/* ---- BEGIN / COMMIT / ROLLBACK (the Txn op) ---- */

static int begin(idb_vm *vm, idb_sql_conn *c, int mode)
{
    int rc;

    if (c->explicit_txn) { /* IMMEDIATE / EXCLUSIVE: SQLite's OP_Transaction runs before OP_AutoCommit */
        if ((mode == IDB_SQL_TXN_IMMEDIATE || mode == IDB_SQL_TXN_EXCLUSIVE) &&
            (rc = idb_sql_txn_for(vm->owner, 1)) != IDB_VM_OK)
            return idb_vm_error(vm, rc, c->errcode != rc ? c->errcode : 0, "%s", c->errmsg);
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "cannot start a transaction within a transaction");
    }
    if (mode == IDB_SQL_TXN_IMMEDIATE || mode == IDB_SQL_TXN_EXCLUSIVE) { /* EXCLUSIVE = IMMEDIATE in WAL */
        rc = idb_begin(c->db, IDB_WRITE, &c->txn);
        if (rc) {
            c->txn = NULL;
            return idb_vm_storage_error(vm, rc);
        }
    }
    c->explicit_txn = 1;
    c->deferred = c->txn == NULL;
    c->txn_by_sp = 0;
    return 0;
}

int idb_sql_txn_commit(idb_sql_conn *c, idb_sql_prep *s, idb_vm *vm, const char *busy_msg)
{
    int rc = 0;

    if (others_running(c, s, 0))
        return idb_vm_error(vm, IDB_VM_BUSY, 0, "%s", busy_msg);
    if (c->txn && c->txn->mode == IDB_WRITE)
        rc = idb_commit(c->txn, NULL);
    else if (c->txn)
        idb_rollback(c->txn);
    idb_sql_txn_end(c);
    return rc ? idb_vm_storage_error(vm, rc) : 0;
}

static int rollback(idb_sql_conn *c, idb_sql_prep *s)
{
    for (idb_sql_prep *o = c->stmts; o; o = o->next) {
        if (o != s && o->running && o->txn && (o->txn == c->txn || o->txn == c->rtxn)) {
            idb_sql_finish_run(o, 0);
            o->aborted = 1;
        }
    }
    if (c->txn)
        idb_rollback(c->txn);
    idb_sql_txn_end(c);
    return 0;
}

int idb_sql_txn_op(idb_vm *vm, int what, int mode)
{
    idb_sql_prep *s = vm->owner;
    idb_sql_conn *c = s->conn;

    switch (what) {
    case IDB_TXN_BEGIN:
        return begin(vm, c, mode);
    case IDB_TXN_COMMIT:
        if (!c->explicit_txn)
            return idb_vm_error(vm, IDB_VM_ERROR, 0, "cannot commit - no transaction is active");
        return idb_sql_txn_commit(c, s, vm, "cannot commit transaction - SQL statements in progress");
    default:
        if (!c->explicit_txn)
            return idb_vm_error(vm, IDB_VM_ERROR, 0, "cannot rollback - no transaction is active");
        return rollback(c, s);
    }
}

/* ---- PRAGMA synchronous / busy_timeout (the Pragma op) ---- */

/* SQLite's safety level as a v1 sync level: OFF and NORMAL fsync nothing per commit (WAL NORMAL
 * syncs at checkpoints), FULL fdatasync, EXTRA full fsync (spec v2 §24.8). */
static int sync_of(int level)
{
    return level <= 2 ? IDB_SYNC_NONE : level == 4 ? IDB_SYNC_FULL : IDB_SYNC_DATA;
}

int idb_sql_pragma_op(idb_vm *vm, int id, const idb_sql_value *set, idb_sql_value *out)
{
    idb_sql_conn *c = ((idb_sql_prep *)vm->owner)->conn;

    switch (id) {
    case IDB_PRAGMA_SYNCHRONOUS:
        if (set) {
            c->sync_level = (int)set->i;
            c->db->sync = sync_of(c->sync_level);
        }
        if (out)
            idb_sql_value_set_int(out, c->sync_level - 1);
        return 0;
    case IDB_PRAGMA_BUSY_TIMEOUT:
        if (set) /* sqlite3_busy_timeout: 0 or less turns it off */
            c->db->lock_timeout_ms = set->i > 0 ? (int)set->i : -1;
        if (out)
            idb_sql_value_set_int(out, c->db->lock_timeout_ms < 0 ? 0
                                       : c->db->lock_timeout_ms == 0 ? IDB_DEFAULT_LOCK_MS : c->db->lock_timeout_ms);
        return 0;
    default:
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "bad pragma %d", id);
    }
}
