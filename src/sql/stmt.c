/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file stmt.c
 * @brief Implementation of stmt.h: connections, prepared statements, transactions around each
 *        run, statement savepoints, SAVEPOINT / RELEASE / ROLLBACK TO, re-prepare. BEGIN /
 *        COMMIT / ROLLBACK and the connection's pragmas are stmt_txn.c's.
 *
 * @status Complete for Phase 17.
 * @issues None
 * @todo None
 */
#include "sql/stmt.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "idb_internal.h"
#include "sql/codegen.h"
#include "sql/parse.h"
#include "sql/tabinfo.h"
#include "sql/table.h"
#include "sql/stmt_int.h"
#include "sql/vdbe.h"

/* ---- errors ---- */

static int set_error(idb_sql_conn *c, int rc, int ext, int off, const char *msg)
{
    c->errcode = ext ? ext : rc;
    c->erroff = off;
    snprintf(c->errmsg, sizeof c->errmsg, "%s", msg ? msg : "");
    return rc;
}

static void clear_error(idb_sql_conn *c)
{
    c->errcode = 0;
    c->erroff = -1;
    snprintf(c->errmsg, sizeof c->errmsg, "not an error");
}

static int storage_rc(idb_sql_conn *c, int code)
{
    idb_vm vm;

    memset(&vm, 0, sizeof vm);
    idb_vm_storage_error(&vm, code);
    return set_error(c, vm.rc, vm.ext, -1, vm.errmsg);
}

int idb_sql_set_error(idb_sql_conn *c, int rc, int ext, int off, const char *msg)
{
    return set_error(c, rc, ext, off, msg);
}

int idb_sql_storage_rc(idb_sql_conn *c, int code)
{
    return storage_rc(c, code);
}

/* ---- connections ---- */

/* Remove this process's leftover spill stores (a crashed run of the same pid). */
static void clean_tmp(idb_sql_conn *c)
{
    char prefix[32], sub[1200];
    DIR *d = opendir(c->tmpdir);
    struct dirent *e;
    int np = snprintf(prefix, sizeof prefix, "%d-", (int)getpid());

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, (size_t)np) == 0 &&
            (size_t)snprintf(sub, sizeof sub, "%s/%s", c->tmpdir, e->d_name) < sizeof sub)
            idb_vt_rmtree(sub);
    }
    closedir(d);
}

int idb_sql_conn_open(idb *db, idb_sql_conn **out)
{
    idb_sql_conn *c = calloc(1, sizeof *c);

    *out = NULL;
    if (!c)
        return IDB_VM_NOMEM;
    c->db = db;
    c->sync_level = db->sync == IDB_SYNC_NONE ? 2 : db->sync == IDB_SYNC_FULL ? 4 : 3;
    if ((size_t)snprintf(c->tmpdir, sizeof c->tmpdir, "%s/tmp", db->dir) >= sizeof c->tmpdir)
        c->tmpdir[0] = 0;
    clean_tmp(c);
    clear_error(c);
    *out = c;
    return IDB_VM_OK;
}

void idb_sql_conn_close(idb_sql_conn *c)
{
    if (!c)
        return;
    while (c->stmts)
        idb_sql_prep_finalize(c->stmts);
    if (c->txn)
        idb_rollback(c->txn);
    idb_sql_txn_end(c);
    free(c->sps);
    clean_tmp(c);
    free(c);
}

int idb_sql_conn_begin(idb_sql_conn *c, int mode)
{
    int rc;

    if (c->explicit_txn)
        return set_error(c, IDB_VM_ERROR, 0, -1, "cannot start a transaction within a transaction");
    rc = idb_begin(c->db, mode == IDB_READ ? IDB_READ : IDB_WRITE, &c->txn);
    if (rc) {
        c->txn = NULL;
        return storage_rc(c, rc);
    }
    c->explicit_txn = 1;
    c->deferred = 0;
    c->txn_by_sp = 0;
    clear_error(c);
    return IDB_VM_OK;
}

static void drop_savepoints(idb_sql_conn *c, int from)
{
    while (c->nsps > from)
        free(c->sps[--c->nsps].name);
}

void idb_sql_drop_savepoints(idb_sql_conn *c, int from)
{
    drop_savepoints(c, from);
}

int idb_sql_conn_commit(idb_sql_conn *c)
{
    int rc;

    if (!c->explicit_txn)
        return set_error(c, IDB_VM_ERROR, 0, -1, "cannot commit - no transaction is active");
    rc = 0;
    if (c->txn && c->txn->mode == IDB_WRITE)
        rc = idb_commit(c->txn, NULL);
    else if (c->txn)
        idb_rollback(c->txn);
    idb_sql_txn_end(c);
    if (rc)
        return storage_rc(c, rc);
    clear_error(c);
    return IDB_VM_OK;
}

void idb_sql_conn_rollback(idb_sql_conn *c)
{
    if (c->txn)
        idb_rollback(c->txn);
    idb_sql_txn_end(c);
}

idb_txn *idb_sql_conn_txn(idb_sql_conn *c)
{
    return c->txn;
}

int idb_sql_conn_autocommit(const idb_sql_conn *c)
{
    return !c->explicit_txn;
}

void idb_sql_conn_set_plan(idb_sql_conn *c, unsigned flags)
{
    c->plan = flags;
}

void idb_sql_conn_set_fk(idb_sql_conn *c, int on)
{
    c->fk = on != 0;
}

int idb_sql_conn_fk(const idb_sql_conn *c)
{
    return c->fk;
}

void idb_sql_conn_set_triggers(idb_sql_conn *c, int on)
{
    c->notrig = !on;
}

void idb_sql_conn_set_spill(idb_sql_conn *c, size_t bytes)
{
    c->spill = bytes;
}

uint64_t idb_sql_conn_spills(const idb_sql_conn *c)
{
    return c->spills;
}

void idb_sql_conn_set_random(idb_sql_conn *c, uint64_t (*fn)(void *), void *user)
{
    c->env.random64 = fn;
    c->env.random_user = user;
}

idb_sql_env *idb_sql_conn_env(idb_sql_conn *c) { return &c->env; }
int64_t idb_sql_conn_changes(const idb_sql_conn *c) { return c->env.changes; }
int64_t idb_sql_conn_total_changes(const idb_sql_conn *c) { return c->env.total_changes; }
int64_t idb_sql_conn_last_insert_rowid(const idb_sql_conn *c) { return c->env.last_insert_rowid; }
const char *idb_sql_conn_errmsg(const idb_sql_conn *c) { return c->errmsg; }
int idb_sql_conn_errcode(const idb_sql_conn *c) { return c->errcode; }
int idb_sql_error_offset(const idb_sql_conn *c) { return c->erroff; }

/* ---- SAVEPOINT / RELEASE / ROLLBACK TO ---- */

static int savepoint_op(idb_vm *vm, int what, const char *name)
{
    idb_sql_prep *s = vm->owner;
    idb_sql_conn *c = s->conn;
    int i, rc;

    if (what == 0) {
        int depth = 0;
        if (!c->explicit_txn) { /* SAVEPOINT outside a transaction begins a deferred one */
            c->explicit_txn = 1;
            c->deferred = 1;
            c->txn_by_sp = 1;
        }
        rc = c->txn && c->txn->mode == IDB_WRITE ? idb_savepoint(c->txn, &depth) : 0;
        if (rc == 0 && c->nsps == c->capsps) {
            int cap = c->capsps ? c->capsps * 2 : 8;
            named_sp *n = realloc(c->sps, sizeof *n * (size_t)cap);
            rc = n ? 0 : IDB_ENOMEM;
            if (n) {
                c->sps = n;
                c->capsps = cap;
            }
        }
        if (rc == 0 && !(c->sps[c->nsps].name = strdup(name)))
            rc = IDB_ENOMEM;
        if (rc)
            return idb_vm_storage_error(vm, rc);
        c->sps[c->nsps++].depth = depth;
        return 0;
    }
    for (i = c->nsps - 1; i >= 0 && !idb_sql_ieq(c->sps[i].name, name); i--)
        ;
    if (i < 0)
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "no such savepoint: %s", name);
    if (what == 2) { /* ROLLBACK TO: a savepoint made before any write has nothing to undo */
        rc = c->sps[i].depth ? idb_savepoint_rollback(c->txn, c->sps[i].depth) : 0;
        drop_savepoints(c, i + 1);
        return rc ? idb_vm_storage_error(vm, rc) : 0;
    }
    if (i == 0 && c->txn_by_sp) /* the RELEASE of the savepoint that began it commits */
        return idb_sql_txn_commit(c, s, vm, "cannot release savepoint - SQL statements in progress");
    rc = c->sps[i].depth ? idb_savepoint_release(c->txn, c->sps[i].depth) : 0;
    drop_savepoints(c, i);
    return rc ? idb_vm_storage_error(vm, rc) : 0;
}

/* ---- statements ---- */

static int compile(idb_sql_prep *s, idb_txn *t)
{
    idb_sql_conn *c = s->conn;
    char msg[512];
    int off = -1, rc;

    if (s->compiled)
        idb_vprog_free(&s->prog);
    idb_vprog_init(&s->prog);
    s->compiled = 0;
    rc = idb_sql_compile(t, &s->parsed,
                         c->plan | (c->fk ? IDB_SQL_FK_ON : 0u) | (c->notrig ? IDB_SQL_NO_TRIGGERS : 0u) |
                             (c->explicit_txn ? IDB_SQL_IN_TXN : 0u),
                         &s->prog, msg, sizeof msg, &off);
    if (rc) {
        idb_vprog_free(&s->prog);
        return set_error(c, rc == IDB_SQL_NOMEM ? IDB_VM_NOMEM : rc, 0, off, msg);
    }
    s->compiled = 1;
    s->cookie = idb_sql_schema_cookie(t);
    return IDB_VM_OK;
}

int idb_sql_prepare(idb_sql_conn *c, const char *sql, long long nbytes, idb_sql_prep **out, size_t *used)
{
    idb_sql_prep *s;
    idb_sql_error e = {0};
    idb_txn *t = c->txn;
    int rc;

    *out = NULL;
    if (used)
        *used = 0;
    s = calloc(1, sizeof *s);
    if (!s)
        return set_error(c, IDB_VM_NOMEM, 0, -1, "out of memory");
    s->conn = c;
    rc = idb_sql_parse(sql, nbytes, NULL, &s->parsed, &e);
    if (rc != IDB_SQL_OK) {
        set_error(c, rc == IDB_SQL_NOMEM ? IDB_VM_NOMEM : IDB_VM_ERROR, 0, e.offset, e.msg);
        idb_sql_parsed_free(&s->parsed);
        free(s);
        return c->errcode;
    }
    if (used)
        *used = s->parsed.tail;
    if (!s->parsed.stmt) { /* only spaces / comments / ';' */
        idb_sql_parsed_free(&s->parsed);
        free(s);
        clear_error(c);
        return IDB_VM_OK;
    }
    if (!t && (rc = idb_begin(c->db, IDB_READ, &t)) != 0) {
        idb_sql_parsed_free(&s->parsed);
        free(s);
        return storage_rc(c, rc);
    }
    rc = compile(s, t);
    if (t != c->txn)
        idb_rollback(t);
    if (rc) {
        idb_sql_parsed_free(&s->parsed);
        free(s);
        return rc;
    }
    s->nparams = s->parsed.nvar;
    s->params = calloc((size_t)s->nparams + 1, sizeof *s->params);
    if (!s->params) {
        idb_vprog_free(&s->prog);
        idb_sql_parsed_free(&s->parsed);
        free(s);
        return set_error(c, IDB_VM_NOMEM, 0, -1, "out of memory");
    }
    for (int i = 0; i < s->nparams; i++) /* an unbound parameter is NULL */
        idb_sql_value_init(&s->params[i]);
    s->next = c->stmts;
    if (c->stmts)
        c->stmts->prev = s;
    c->stmts = s;
    clear_error(c);
    *out = s;
    return IDB_VM_OK;
}

int idb_sql_bind(idb_sql_prep *s, int i, const idb_sql_value *v)
{
    idb_sql_value t;

    if (s->running)
        return set_error(s->conn, IDB_VM_MISUSE, 0, -1, "bad parameter or other API misuse");
    if (i < 1 || i > s->nparams)
        return set_error(s->conn, IDB_VM_RANGE, 0, -1, "column index out of range");
    idb_sql_value_init(&t);
    if (idb_sql_value_copy(&t, v) || idb_sql_value_expand(&t)) {
        idb_sql_value_clear(&t);
        return set_error(s->conn, IDB_VM_NOMEM, 0, -1, "out of memory");
    }
    if (!t.own && (t.type == IDB_SQL_TEXT || t.type == IDB_SQL_BLOB)) { /* own the bytes */
        idb_sql_value o;
        idb_sql_value_init(&o);
        if ((t.type == IDB_SQL_TEXT ? idb_sql_value_set_text(&o, t.z, t.n) : idb_sql_value_set_blob(&o, t.z, t.n))) {
            idb_sql_value_clear(&t);
            return set_error(s->conn, IDB_VM_NOMEM, 0, -1, "out of memory");
        }
        idb_sql_value_clear(&t);
        idb_sql_value_move(&t, &o);
    }
    idb_sql_value_clear(&s->params[i - 1]);
    idb_sql_value_move(&s->params[i - 1], &t);
    return IDB_VM_OK;
}

int idb_sql_bind_count(const idb_sql_prep *s)
{
    return s->nparams;
}

int idb_sql_bind_index(const idb_sql_prep *s, const char *name)
{
    for (int i = 0; i < s->parsed.nparams; i++) {
        if (strcmp(s->parsed.params[i].name, name) == 0)
            return s->parsed.params[i].index;
    }
    return 0;
}

int idb_sql_prep_clear_bindings(idb_sql_prep *s)
{
    for (int i = 0; i < s->nparams; i++)
        idb_sql_value_clear(&s->params[i]);
    return IDB_VM_OK;
}

/* End the run: free the VM, close or keep the transaction. ok = it reached DONE. */
static int finish(idb_sql_prep *s, int ok)
{
    idb_sql_conn *c = s->conn;
    int rc = 0;

    if (!s->running)
        return 0;
    if (s->vm.spill_store || s->vm.spill_seq)
        c->spills++;
    idb_vm_free(&s->vm);
    s->running = 0;
    if (s->sp) {
        if (!ok)
            idb_savepoint_rollback(s->txn, s->sp);
        idb_savepoint_release(s->txn, s->sp);
        s->sp = 0;
    }
    if (s->own_txn) {
        if (ok && s->txn->mode == IDB_WRITE)
            rc = idb_commit(s->txn, NULL);
        else
            idb_rollback(s->txn);
        s->own_txn = 0;
    }
    s->txn = NULL;
    return rc;
}

void idb_sql_finish_run(idb_sql_prep *s, int ok)
{
    finish(s, ok);
}

static int fk_pragma(idb_vm *vm, int set);

static int start(idb_sql_prep *s)
{
    idb_sql_conn *c = s->conn;
    idb_vspill sp = {0};
    int rc;

    s->txn = NULL;
    s->own_txn = 0;
    c->env.now_jdms = 0; /* 'now' is read once per execution (spec v2 §22.7) */
    if (!s->compiled) { /* its last re-prepare failed: compile first, it says which transaction it needs */
        idb_txn *t = c->txn;
        if (!t && (rc = idb_begin(c->db, IDB_READ, &t)) != 0)
            return storage_rc(c, rc);
        rc = compile(s, t);
        if (t != c->txn)
            idb_rollback(t);
        if (rc)
            return rc;
    }
    if (s->prog.destroys) { /* OP_Destroy: "database table is locked" while another statement runs */
        for (idb_sql_prep *o = c->stmts; o; o = o->next) {
            if (o != s && o->running)
                return set_error(c, IDB_VM_LOCKED, 0, -1, "database table is locked");
        }
    }
    if (!s->prog.notxn) {
        if (c->explicit_txn) {
            if ((rc = idb_sql_txn_for(s, !s->prog.readonly)) != IDB_VM_OK) {
                if (s->prog.counts_changes) /* OP_Transaction failed: the statement changed 0 rows */
                    c->env.changes = 0;
                return rc;
            }
            s->txn = c->txn;
        } else {
            rc = idb_begin(c->db, s->prog.readonly ? IDB_READ : IDB_WRITE, &s->txn);
            if (rc) {
                s->txn = NULL;
                if (s->prog.counts_changes)
                    c->env.changes = 0;
                return storage_rc(c, rc);
            }
            s->own_txn = 1;
        }
        if ((idb_sql_schema_cookie(s->txn) != s->cookie || s->prog.fk_on != c->fk || s->prog.trig_off != c->notrig) && (rc = compile(s, s->txn)) != 0) {
            if (s->own_txn)
                idb_rollback(s->txn);
            s->txn = NULL;
            s->own_txn = 0;
            return rc;
        }
        if (!s->prog.readonly && (rc = idb_savepoint(s->txn, &s->sp)) != 0) {
            s->sp = 0;
            if (s->own_txn)
                idb_rollback(s->txn);
            s->txn = NULL;
            s->own_txn = 0;
            return storage_rc(c, rc);
        }
    }
    sp.dir = c->tmpdir;
    sp.budget = c->spill;
    sp.tag = ((uint64_t)(unsigned)getpid() << 32) | (c->runs++ & 0xffffffffu);
    if (idb_vm_init(&s->vm, &s->prog, s->txn, s->params, s->nparams, &c->env, &sp) != IDB_VM_OK) {
        s->running = 1;
        finish(s, 0);
        return set_error(c, IDB_VM_NOMEM, 0, -1, "out of memory");
    }
    s->vm.savepoint_fn = savepoint_op;
    s->vm.fk_fn = fk_pragma;
    s->vm.txn_fn = idb_sql_txn_op;
    s->vm.pragma_fn = idb_sql_pragma_op;
    s->vm.owner = s;
    s->running = 1;
    return IDB_VM_OK;
}

/* PRAGMA foreign_keys (the FkPragma op): -1 reads; setting it inside a transaction does nothing. */
static int fk_pragma(idb_vm *vm, int set)
{
    idb_sql_conn *c = ((idb_sql_prep *)vm->owner)->conn;

    if (set >= 0 && !c->explicit_txn)
        c->fk = set != 0;
    return c->fk;
}

/* A failed OR ROLLBACK / RAISE(ROLLBACK): the whole transaction goes, and every other statement
 * running in it ends (its next step: SQLITE_ABORT_ROLLBACK). */
static void rollback_all(idb_sql_prep *s)
{
    idb_sql_conn *c = s->conn;

    if (!c->explicit_txn)
        return;
    for (idb_sql_prep *o = c->stmts; o; o = o->next) {
        if (o != s && o->running && o->txn && (o->txn == c->txn || o->txn == c->rtxn)) {
            finish(o, 0);
            o->aborted = 1;
        }
    }
    idb_sql_conn_rollback(c);
}

int idb_sql_prep_step(idb_sql_prep *s)
{
    idb_sql_conn *c = s->conn;
    int rc, action;

    if (s->aborted) {
        s->aborted = 0;
        s->last_rc = set_error(c, IDB_VM_ABORT, 516, -1, "abort due to ROLLBACK");
        return s->last_rc;
    }
    if (!s->running) { /* a new run (after DONE or an error the statement starts over) */
        rc = start(s);
        if (rc) {
            s->last_rc = rc;
            return rc;
        }
    }
    rc = idb_vm_step(&s->vm);
    if (rc == IDB_VM_ROW) {
        clear_error(c);
        return rc;
    }
    if (rc == IDB_VM_DONE && s->vm.fk != 0) /* an immediate foreign key violation is left */
        rc = idb_vm_error(&s->vm, IDB_VM_CONSTRAINT, 787, "FOREIGN KEY constraint failed");
    if (rc == IDB_VM_DONE && idb_vm_autoinc_end(&s->vm, 1)) /* sqlite_sequence at the end */
        rc = s->vm.rc;
    if (rc == IDB_VM_DONE) {
        int64_t n = s->vm.nchange;
        int crc = finish(s, 1);
        if (crc) {
            if (s->prog.counts_changes)
                c->env.changes = 0;
            s->last_rc = storage_rc(c, crc);
            return s->last_rc;
        }
        if (s->prog.counts_changes) {
            c->env.changes = n;
            c->env.total_changes += n;
        }
        clear_error(c);
        s->last_rc = IDB_VM_DONE;
        s->vm.halted = 1;
        return rc;
    }
    idb_vframe_free_all(&s->vm); /* failed inside a trigger program: back to the statement */
    action = s->vm.action;
    if (action == IDB_SQL_CONFLICT_FAIL && s->vm.fk != 0) { /* sqlite3VdbeCheckFkImmediate */
        s->vm.rc = rc = IDB_VM_CONSTRAINT;
        s->vm.ext = 787;
        snprintf(s->vm.errmsg, sizeof s->vm.errmsg, "FOREIGN KEY constraint failed");
        action = IDB_SQL_CONFLICT_ABORT;
    }
    set_error(c, s->vm.rc, s->vm.ext, -1, s->vm.errmsg);
    /* sqlite3VdbeHalt: SQLITE_FULL / NOMEM roll back the statement when it has a statement journal,
     * else the whole transaction (db->autoCommit = 1) */
    if (rc == IDB_VM_FULL || rc == IDB_VM_NOMEM)
        action = s->prog.stmt_journal ? IDB_SQL_CONFLICT_ABORT : IDB_SQL_CONFLICT_ROLLBACK;
    if (action == IDB_SQL_CONFLICT_FAIL) { /* FAIL keeps the rows changed before the failure */
        int64_t n = s->vm.nchange;
        idb_vm_autoinc_end(&s->vm, 0);
        char msg[600];
        int code = c->errcode;
        snprintf(msg, sizeof msg, "%s", c->errmsg);
        if (finish(s, 1) == 0 && s->prog.counts_changes) {
            c->env.changes = n;
            c->env.total_changes += n;
        }
        set_error(c, rc, code, -1, msg);
    } else {
        finish(s, 0);
        if (action == IDB_SQL_CONFLICT_ROLLBACK)
            rollback_all(s);
        if (s->prog.counts_changes)
            c->env.changes = 0;
    }
    s->last_rc = rc;
    s->vm.halted = 1;
    return rc;
}

int idb_sql_prep_column_count(const idb_sql_prep *s)
{
    return s->prog.ncolumns;
}

idb_sql_value *idb_sql_column_value(idb_sql_prep *s, int i)
{
    if (!s->running || !s->vm.row || i < 0 || i >= s->vm.nrow)
        return NULL;
    return (idb_sql_value *)&s->vm.row[i];
}

const char *idb_sql_prep_column_name(const idb_sql_prep *s, int i)
{
    if (i < 0 || i >= s->prog.ncolumns || !s->prog.colnames)
        return NULL;
    return s->prog.colnames[i];
}

int idb_sql_readonly(const idb_sql_prep *s)
{
    return s->prog.readonly && !s->prog.notxn;
}

int idb_sql_prep_reset(idb_sql_prep *s)
{
    int rc = s->last_rc == IDB_VM_DONE || s->last_rc == IDB_VM_ROW ? IDB_VM_OK : s->last_rc;

    finish(s, 1); /* a read-only run cut short; writes always run to their end */
    s->last_rc = 0;
    memset(&s->vm, 0, sizeof s->vm);
    return rc;
}

void idb_sql_prep_finalize(idb_sql_prep *s)
{
    idb_sql_conn *c;

    if (!s)
        return;
    c = s->conn;
    finish(s, 1);
    if (s->prev)
        s->prev->next = s->next;
    else
        c->stmts = s->next;
    if (s->next)
        s->next->prev = s->prev;
    idb_sql_prep_clear_bindings(s);
    free(s->params);
    if (s->compiled)
        idb_vprog_free(&s->prog);
    idb_sql_parsed_free(&s->parsed);
    free(s);
}

int idb_sql_conn_exec(idb_sql_conn *c, const char *sql)
{
    size_t off = 0, len = strlen(sql);

    while (off < len) {
        idb_sql_prep *s;
        size_t used = 0;
        int rc = idb_sql_prepare(c, sql + off, (long long)(len - off), &s, &used);
        if (rc)
            return rc;
        off += used ? used : len - off;
        if (!s)
            continue;
        while ((rc = idb_sql_prep_step(s)) == IDB_VM_ROW)
            ;
        if (rc != IDB_VM_DONE) {
            char msg[600];
            int code = c->errcode, eoff = c->erroff;
            snprintf(msg, sizeof msg, "%s", c->errmsg);
            idb_sql_prep_finalize(s);
            set_error(c, rc, code, eoff, msg);
            return rc;
        }
        idb_sql_prep_finalize(s);
    }
    clear_error(c);
    return IDB_VM_OK;
}

const char *idb_sql_plan(idb_sql_prep *s)
{
    return s->prog.plan ? s->prog.plan : "";
}

size_t idb_sql_prep_explain(idb_sql_prep *s, char *buf, size_t cap)
{
    const char *plan = idb_sql_plan(s);
    size_t n = (size_t)snprintf(buf, cap, "%s", plan);

    return n + idb_vprog_listing(&s->prog, n < cap ? buf + n : NULL, n < cap ? cap - n : 0);
}
