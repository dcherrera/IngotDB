/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_be_ingotdb.c
 * @brief The ingotdb and ingotdb-planoff backends (spec v2 §26.2): connections and statements,
 *        each statement answered by the SQL engine when it runs it, else by the shadow
 *        (diff_be_ingotdb.h explains the split; diff_be_ingotdb_sync.c keeps the two in step).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * A statement's side is chosen at prepare: the engine when idb_sql_prepare accepts it; the
 * shadow when the engine says "unsupported: ..." or names a table only the shadow holds (a
 * view, a virtual table, a TEMP table); BEGIN / COMMIT / ROLLBACK run on the shadow and are
 * mirrored on the engine connection (idb_sql_conn_begin / _commit / _rollback), which keeps the
 * shadow's writes inside the same transaction (the engine runs them itself since Phase 17: its
 * own rules are test_sql_ddl_oracle's). Counts go to stderr when the backend is destroyed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "diff_be_ingotdb.h"
#include "diff_util.h"
#include "sql/parse.h"
#include "sql/vdbe.h"

int diff_be_sqlite_dump_db(sqlite3 *db, const char *path, char **out, size_t *len);

static ib_ctx *ctx_of(diff_conn *c)
{
    return c->be->ctx;
}

/* ---- errors ---- */

static void engine_error(ib_conn *c, int rc)
{
    c->side = 0;
    c->errcode = idb_sql_conn_errcode(c->c) ? idb_sql_conn_errcode(c->c) : rc;
    snprintf(c->errmsg, sizeof c->errmsg, "%s", idb_sql_conn_errmsg(c->c));
}

static void shadow_error(ib_conn *c)
{
    c->side = 1;
    c->errcode = sqlite3_extended_errcode(c->sq);
    snprintf(c->errmsg, sizeof c->errmsg, "%s", sqlite3_errmsg(c->sq));
}

/* ---- files and connections ---- */

static ib_file *file_get(ib_ctx *x, const char *path)
{
    int mem = !path[0] || strcmp(path, ":memory:") == 0;

    for (ib_file *f = x->files; f && !mem; f = f->next) {
        if (strcmp(f->path, path) == 0)
            return f;
    }
    ib_file *f = calloc(1, sizeof *f);
    if (!f)
        return NULL;
    f->path = strdup(path);
    if (mem)
        snprintf(f->store, sizeof f->store, "%s/mem-%d-%d.idb", x->workdir, (int)getpid(), x->memseq++);
    else
        snprintf(f->store, sizeof f->store, "%s.idb", path);
    f->next = x->files;
    x->files = f;
    return f;
}

static int ib_open(diff_backend *be, const char *path, int flags, diff_conn **out)
{
    ib_ctx *x = be->ctx;
    ib_conn *c = calloc(1, sizeof *c);
    int rc;

    *out = NULL;
    if (!c)
        return DRC_ERROR;
    c->base.be = be;
    rc = sqlite3_open_v2(path, &c->sq, flags ? flags : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    *out = &c->base;
    if (rc != SQLITE_OK) {
        shadow_error(c);
        return rc;
    }
    c->f = file_get(x, path);
    if (!c->f)
        return DRC_ERROR;
    c->next = c->f->conns;
    c->f->conns = c;
    if (c->f->refs++ == 0) { /* the first connection: the store starts as the shadow's content */
        if ((rc = ib_rebuild(x, c->f, c)) != 0)
            return rc;
    } else if ((rc = ib_open_engine(x, c)) != 0) {
        return rc;
    }
    return DRC_OK;
}

/* Close the engine side and leave the file (close, or the last finalize after close_v2). */
static void conn_free(ib_conn *c)
{
    if (c->f) {
        for (ib_conn **p = &c->f->conns; *p; p = &(*p)->next) {
            if (*p == c) {
                *p = c->next;
                break;
            }
        }
        c->f->refs--;
    }
    if (c->c)
        ctx_of(&c->base)->spills += idb_sql_conn_spills(c->c);
    idb_sql_conn_close(c->c);
    idb_close(c->db);
    if (c->f && c->f->refs == 0 && (!c->f->path[0] || strcmp(c->f->path, ":memory:") == 0))
        idb_vt_rmtree(c->f->store); /* an in-memory database's store goes with it */
    free(c);
}

static int ib_close(diff_conn *dc, int v2)
{
    ib_conn *c = (ib_conn *)dc;
    int rc = v2 ? sqlite3_close_v2(c->sq) : sqlite3_close(c->sq);

    if (rc != SQLITE_OK) {
        shadow_error(c);
        return rc;
    }
    c->closed = 1; /* close_v2 with live statements: they still run until finalized */
    if (c->nstmt == 0)
        conn_free(c);
    return DRC_OK;
}

/* ---- statements ---- */

static int txn_kind(const char *sql, size_t n)
{
    idb_sql_parsed p;
    idb_sql_error e;
    int k = 0;

    if (idb_sql_parse(sql, (long long)n, NULL, &p, &e) == IDB_SQL_OK && p.stmt) {
        int kind = p.stmt->kind;
        if (kind == IDB_SQL_STMT_BEGIN)
            k = IB_BEGIN;
        else if (kind == IDB_SQL_STMT_COMMIT)
            k = IB_COMMIT;
        else if (kind == IDB_SQL_STMT_ROLLBACK && !p.stmt->u.txn.savepoint.z)
            k = IB_ROLLBACK;
    }
    idb_sql_parsed_free(&p);
    return k;
}

/* Prepare the engine side; choose the statement's mode. */
/* IDB_DIFF_SHADOW_LOG=path: append each statement the shadow answers ("message<TAB>SQL"), to list
 * the templates the engine does not run yet. */
static void log_shadow(const char *why, const char *sql, size_t n)
{
    const char *path = getenv("IDB_DIFF_SHADOW_LOG");
    FILE *f = path && *path ? fopen(path, "a") : NULL;

    if (!f)
        return;
    fprintf(f, "%s\t", why);
    for (size_t i = 0; i < n && i < 400; i++)
        fputc(sql[i] == '\n' || sql[i] == '\t' ? ' ' : sql[i], f);
    fputc('\n', f);
    fclose(f);
}

static int engine_prepare(ib_conn *c, ib_stmt *s, int shadow_ok)
{
    ib_ctx *x = ctx_of(&c->base);
    int rc, txn = txn_kind(s->sql, s->nsql);
    const char *m;

    s->gen = c->f->gen;
    if (txn) { /* the shadow's transaction, mirrored on the engine connection */
        s->txn = txn;
        s->mode = IB_TXN;
        return 0;
    }
    rc = idb_sql_prepare(c->c, s->sql, (long long)s->nsql, &s->en, NULL);
    m = idb_sql_conn_errmsg(c->c);
    if (rc == IDB_VM_OK && s->en) {
        s->mode = IB_ENGINE;
        return 0;
    }
    s->en = NULL;
    if (shadow_ok && strncmp(m, "unsupported:", 12) == 0) {
        s->mode = IB_SHADOW;
        x->shadow_unsupported++;
        log_shadow(m, s->sql, s->nsql);
        return 0;
    }
    if (shadow_ok && strncmp(m, "no such table: ", 15) == 0) {
        s->mode = IB_SHADOW; /* a view, virtual or TEMP table: only the shadow holds it */
        x->shadow_object++;
        log_shadow(m, s->sql, s->nsql);
        return 0;
    }
    engine_error(c, rc);
    return rc ? rc : DRC_ERROR;
}

static int ib_prepare(diff_conn *dc, const char *sql, size_t n, diff_stmt **out, size_t *used)
{
    ib_conn *c = (ib_conn *)dc;
    sqlite3_stmt *sh = NULL;
    const char *tail = NULL;
    int rs = sqlite3_prepare_v2(c->sq, sql, (int)n, &sh, &tail), rc;

    *out = NULL;
    *used = tail ? (size_t)(tail - sql) : n;
    if (rs == SQLITE_OK && !sh)
        return DRC_OK; /* nothing but spaces and comments */
    if (!c->c) {
        sqlite3_finalize(sh);
        if (rs != SQLITE_OK) { /* an open that failed: SQLite's own answer (SQLITE_MISUSE) */
            shadow_error(c);
            return rs;
        }
        snprintf(c->errmsg, sizeof c->errmsg, "ingotdb: the store is not open");
        c->errcode = DRC_ERROR;
        return DRC_ERROR;
    }
    ib_stmt *s = calloc(1, sizeof *s);
    if (!s) {
        sqlite3_finalize(sh);
        return SQLITE_NOMEM;
    }
    s->base.conn = dc;
    s->sh = sh;
    s->nsql = *used;
    s->sql = malloc(s->nsql + 1);
    memcpy(s->sql, sql, s->nsql);
    s->sql[s->nsql] = 0;
    idb_sql_value_init(&s->tmp);
    rc = engine_prepare(c, s, rs == SQLITE_OK);
    if (rc || rs != SQLITE_OK) { /* the engine's own verdict when either side refuses */
        if (rc == 0 && rs != SQLITE_OK && s->en) {
            /* SQLite refused, the engine did not: return the engine's statement */
        } else {
            if (rc == 0) /* the engine accepted nothing to compare with: SQLite's error */
                shadow_error(c);
            idb_sql_prep_finalize(s->en);
            sqlite3_finalize(sh);
            free(s->sql);
            free(s);
            return rc ? rc : rs;
        }
    }
    s->next = c->stmts;
    if (c->stmts)
        c->stmts->prev = s;
    c->stmts = s;
    c->nstmt++;
    *out = &s->base;
    return DRC_OK;
}

static int ib_bind(diff_stmt *ds, int idx, const diff_value *v)
{
    ib_stmt *s = (ib_stmt *)ds;
    ib_conn *c = (ib_conn *)ds->conn;
    idb_sql_value iv;
    int rc = SQLITE_OK;

    if (idx >= 1 && idx <= 32766) { /* kept for a re-prepare */
        if (idx > s->nbinds) {
            s->binds = realloc(s->binds, sizeof *s->binds * (size_t)idx);
            s->owned = realloc(s->owned, sizeof *s->owned * (size_t)idx);
            for (int i = s->nbinds; i < idx; i++) {
                s->binds[i] = (diff_value){.cls = DV_NULL};
                s->owned[i] = NULL;
            }
            s->nbinds = idx;
        }
        free(s->owned[idx - 1]);
        s->owned[idx - 1] = NULL;
        s->binds[idx - 1] = *v;
        if ((v->cls == DV_TEXT || v->cls == DV_BLOB) && v->p) {
            s->owned[idx - 1] = malloc(v->n + 1);
            memcpy(s->owned[idx - 1], v->p, v->n);
            s->owned[idx - 1][v->n] = 0;
            s->binds[idx - 1].p = s->owned[idx - 1];
        }
    }
    if (s->sh) {
        switch (v->cls) {
        case DV_NULL: rc = sqlite3_bind_null(s->sh, idx); break;
        case DV_INT: rc = sqlite3_bind_int64(s->sh, idx, v->i); break;
        case DV_REAL: rc = sqlite3_bind_double(s->sh, idx, v->r); break;
        case DV_TEXT: rc = sqlite3_bind_text64(s->sh, idx, v->p, v->n, SQLITE_TRANSIENT, SQLITE_UTF8); break;
        default: rc = sqlite3_bind_blob64(s->sh, idx, v->p ? v->p : "", v->n, SQLITE_TRANSIENT); break;
        }
    }
    if (rc != SQLITE_OK)
        shadow_error(c);
    if (!s->en)
        return rc;
    idb_sql_value_init(&iv);
    switch (v->cls) {
    case DV_INT: idb_sql_value_set_int(&iv, v->i); break;
    case DV_REAL: idb_sql_value_set_real(&iv, v->r); break;
    case DV_TEXT: idb_sql_value_set_static(&iv, IDB_SQL_TEXT, v->p ? v->p : "", (int)v->n); break;
    case DV_BLOB: idb_sql_value_set_static(&iv, IDB_SQL_BLOB, v->p ? v->p : "", (int)v->n); break;
    default: break;
    }
    if (v->cls == DV_TEXT || v->cls == DV_BLOB) { /* set_static wants a NUL after the bytes */
        idb_sql_value t;
        idb_sql_value_init(&t);
        if (v->cls == DV_TEXT)
            idb_sql_value_set_text(&t, v->p ? v->p : "", (int64_t)v->n);
        else
            idb_sql_value_set_blob(&t, v->p ? v->p : "", (int64_t)v->n);
        idb_sql_value_move(&iv, &t);
    }
    int er = idb_sql_bind(s->en, idx, &iv);
    idb_sql_value_clear(&iv);
    if (er != IDB_VM_OK)
        engine_error(c, er);
    return er;
}

static int ib_bind_index(diff_stmt *ds, const char *name)
{
    ib_stmt *s = (ib_stmt *)ds;

    return s->en ? idb_sql_bind_index(s->en, name) : sqlite3_bind_parameter_index(s->sh, name);
}

/* The engine side again after a rebuild (the old one went with the store). */
static void reprepare(ib_conn *c, ib_stmt *s)
{
    if (s->mode != IB_ENGINE || (s->en && s->gen == c->f->gen))
        return;
    idb_sql_prep_finalize(s->en);
    s->en = NULL;
    if (engine_prepare(c, s, 1) != 0) {
        s->mode = IB_SHADOW;
        return;
    }
    for (int i = 0; i < s->nbinds && s->en; i++) {
        if (s->binds[i].cls != DV_NULL)
            ib_bind(&s->base, i + 1, &s->binds[i]);
    }
}

static void copy_env(ib_conn *c)
{
    idb_sql_env *e = idb_sql_conn_env(c->c);

    e->changes = sqlite3_changes64(c->sq);
    e->total_changes = sqlite3_total_changes64(c->sq);
    e->last_insert_rowid = sqlite3_last_insert_rowid(c->sq);
}

/* After an execution: bring the store back to the shadow where they may have parted. */
static void after(ib_conn *c, ib_stmt *s, int shadow_rc, int engine_rc)
{
    ib_ctx *x = ctx_of(&c->base);
    int write = !sqlite3_stmt_readonly(s->sh);

    if (s->run_shadow || s->mode == IB_TXN)
        copy_env(c);
    if (sqlite3_get_autocommit(c->sq) && !idb_sql_conn_autocommit(c->c)) {
        idb_sql_conn_rollback(c->c); /* SQLite ended its transaction (an error rolled it back) */
        ib_resync(x, c);
    } else if (write && (s->run_shadow || (s->mode == IB_TXN && s->txn == IB_ROLLBACK))) {
        ib_resync(x, c);
    } else if (write && s->mode == IB_ENGINE && !s->run_shadow && shadow_rc != engine_rc) {
        x->diverged++;
        ib_resync(x, c);
    }
    ib_seal_sync(x, c);
    if (c->f->stale) {
        int open = 0;
        for (ib_conn *k = c->f->conns; k; k = k->next)
            open |= k->c && !idb_sql_conn_autocommit(k->c);
        if (!open)
            ib_rebuild(x, c->f, c);
    }
}

static int shadow_finish(ib_stmt *s)
{
    int rc;

    while ((rc = sqlite3_step(s->sh)) == SQLITE_ROW)
        ;
    return rc;
}

static int ib_step(diff_stmt *ds)
{
    ib_stmt *s = (ib_stmt *)ds;
    ib_conn *c = (ib_conn *)ds->conn;
    ib_ctx *x = ctx_of(ds->conn);
    int rc, rs = 0;

    if (!s->active) {
        s->active = 1;
        reprepare(c, s);
        s->run_shadow = s->mode == IB_SHADOW || (s->mode == IB_ENGINE && c->f->stale) || !s->en;
        if (s->mode == IB_ENGINE && c->f->stale)
            x->shadow_stale++;
        if (s->mode == IB_TXN) {
            x->shadow_txn++;
            rs = shadow_finish(s);
            if (rs == SQLITE_DONE) {
                rc = s->txn == IB_BEGIN ? idb_sql_conn_begin(c->c, IDB_WRITE)
                     : s->txn == IB_COMMIT ? idb_sql_conn_commit(c->c)
                                           : (idb_sql_conn_rollback(c->c), IDB_VM_OK);
                if (rc != IDB_VM_OK) {
                    engine_error(c, rc);
                    after(c, s, rs, rc);
                    return rc;
                }
            } else {
                shadow_error(c);
            }
            after(c, s, rs, rs);
            return rs;
        }
        if (!s->run_shadow && !sqlite3_stmt_readonly(s->sh)) {
            /* an engine write: the shadow writes first (SQLite's outcome, and its locks) */
            rs = shadow_finish(s);
            if ((rs & 0xff) == SQLITE_BUSY || (rs & 0xff) == SQLITE_LOCKED) {
                shadow_error(c);
                s->run_shadow = 1;
                after(c, s, rs, rs);
                return rs;
            }
        }
        if (!s->run_shadow)
            x->engine++;
    }
    if (s->run_shadow) {
        rc = sqlite3_step(s->sh);
        if (rc != SQLITE_ROW) {
            if (rc != SQLITE_DONE)
                shadow_error(c);
            after(c, s, rc, rc);
        }
        return rc;
    }
    rc = idb_sql_prep_step(s->en);
    if (rc != IDB_VM_ROW) {
        if (rc != IDB_VM_DONE)
            engine_error(c, rc);
        if (!sqlite3_stmt_readonly(s->sh))
            after(c, s, rs, rc);
    }
    return rc;
}

static int ib_reset(diff_stmt *ds)
{
    ib_stmt *s = (ib_stmt *)ds;
    int rc = sqlite3_reset(s->sh);

    if (s->en && !s->run_shadow && s->mode == IB_ENGINE)
        rc = idb_sql_prep_reset(s->en);
    s->active = 0;
    s->run_shadow = 0;
    return rc;
}

static int ib_clear(diff_stmt *ds)
{
    ib_stmt *s = (ib_stmt *)ds;

    for (int i = 0; i < s->nbinds; i++) {
        free(s->owned[i]);
        s->owned[i] = NULL;
        s->binds[i] = (diff_value){.cls = DV_NULL};
    }
    if (s->en)
        idb_sql_prep_clear_bindings(s->en);
    return sqlite3_clear_bindings(s->sh);
}

static int ib_finalize(diff_stmt *ds)
{
    ib_stmt *s = (ib_stmt *)ds;
    ib_conn *c = (ib_conn *)ds->conn;
    int rc;

    ib_clear(ds);
    rc = sqlite3_finalize(s->sh);
    idb_sql_prep_finalize(s->en);
    s->en = NULL;
    idb_sql_value_clear(&s->tmp);
    free(s->binds);
    free(s->owned);
    free(s->sql);
    if (s->prev)
        s->prev->next = s->next;
    else
        c->stmts = s->next;
    if (s->next)
        s->next->prev = s->prev;
    free(s);
    if (--c->nstmt == 0 && c->closed)
        conn_free(c);
    return rc;
}

static int ib_col_count(diff_stmt *ds)
{
    ib_stmt *s = (ib_stmt *)ds;

    return s->en && !s->run_shadow ? idb_sql_prep_column_count(s->en) : sqlite3_column_count(s->sh);
}

static int ib_col(diff_stmt *ds, int i, diff_value *v)
{
    ib_stmt *s = (ib_stmt *)ds;

    memset(v, 0, sizeof *v);
    if (s->en && !s->run_shadow) {
        idb_sql_value *x = idb_sql_column_value(s->en, i);
        v->cls = x ? x->type : DV_NULL;
        if (x && x->type == IDB_SQL_INTEGER)
            v->i = x->i;
        else if (x && x->type == IDB_SQL_FLOAT)
            v->r = x->r;
        else if (x && (x->type == IDB_SQL_TEXT || x->type == IDB_SQL_BLOB)) {
            v->p = x->n ? x->z : "";
            v->n = (size_t)x->n;
        }
        return 0;
    }
    v->cls = sqlite3_column_type(s->sh, i);
    switch (v->cls) {
    case DV_INT: v->i = sqlite3_column_int64(s->sh, i); break;
    case DV_REAL: v->r = sqlite3_column_double(s->sh, i); break;
    case DV_TEXT:
        v->p = (const char *)sqlite3_column_text(s->sh, i);
        v->n = (size_t)sqlite3_column_bytes(s->sh, i);
        break;
    case DV_BLOB:
        v->p = sqlite3_column_blob(s->sh, i);
        v->n = (size_t)sqlite3_column_bytes(s->sh, i);
        break;
    default: break;
    }
    return 0;
}

static const char *ib_col_name(diff_stmt *ds, int i)
{
    ib_stmt *s = (ib_stmt *)ds;

    return s->en && !s->run_shadow ? idb_sql_prep_column_name(s->en, i) : sqlite3_column_name(s->sh, i);
}

static int ib_readonly(diff_stmt *ds)
{
    return sqlite3_stmt_readonly(((ib_stmt *)ds)->sh);
}

static int ib_exec(diff_conn *dc, const char *sql)
{
    size_t off = 0, len = strlen(sql);

    while (off < len) {
        diff_stmt *s = NULL;
        size_t used = 0;
        int rc = ib_prepare(dc, sql + off, len - off, &s, &used);
        if (rc != DRC_OK)
            return rc;
        off += used ? used : len - off;
        if (!s)
            continue;
        while ((rc = ib_step(s)) == DRC_ROW)
            ;
        if (rc != DRC_DONE) {
            ib_finalize(s);
            return rc;
        }
        ib_finalize(s);
    }
    return DRC_OK;
}

/* A connection whose store never opened (a file only the shadow made) has no engine side. */
static int64_t ib_changes(diff_conn *dc)
{
    ib_conn *c = (ib_conn *)dc;
    return c->c ? idb_sql_conn_changes(c->c) : 0;
}

static int64_t ib_last_rowid(diff_conn *dc)
{
    ib_conn *c = (ib_conn *)dc;
    return c->c ? idb_sql_conn_last_insert_rowid(c->c) : 0;
}

static int ib_errcode(diff_conn *dc) { return ((ib_conn *)dc)->errcode; }
static const char *ib_errmsg(diff_conn *dc) { return ((ib_conn *)dc)->errmsg; }
static int ib_autocommit(diff_conn *dc)
{
    ib_conn *c = (ib_conn *)dc;
    return c->c ? idb_sql_conn_autocommit(c->c) : sqlite3_get_autocommit(c->sq); /* no store: the shadow's */
}

/* The shadow's canonical dump, and a line naming the first place IngotDB's committed state
 * differs from it (so the runner's dump comparison fails there). */
static int ib_dump(diff_conn *dc, char **out, size_t *len)
{
    ib_conn *c = (ib_conn *)dc;
    char *diff = ib_state_diff(ctx_of(dc), c);
    int rc = diff_be_sqlite_dump_db(c->sq, c->f ? c->f->path : "", out, len);

    if (rc == 0 && diff && diff[0]) {
        size_t n = strlen(diff);
        char *p = realloc(*out, *len + n + 32);
        if (p) {
            *len += (size_t)snprintf(p + *len, n + 32, "ingotdb-state\t%s\n", diff);
            *out = p;
        }
        ctx_of(dc)->state_diffs++;
    }
    free(diff);
    return rc;
}

static void ib_destroy(diff_backend *be)
{
    ib_ctx *x = be->ctx;

    fprintf(stderr, "%s: %ld engine executions; shadowed: %ld unsupported, %ld objects only SQLite holds, "
                    "%ld BEGIN/COMMIT/ROLLBACK, %ld while rebuilding; %ld resyncs, %ld rebuilds, %ld engine "
                    "writes whose outcome differed, %ld state differences\n",
            be->name, x->engine, x->shadow_unsupported, x->shadow_object, x->shadow_txn, x->shadow_stale, x->resyncs,
            x->rebuilds, x->diverged, x->state_diffs);
    if (x->spill)
        fprintf(stderr, "%s: spill budget %zu bytes, %llu statements spilled\n", be->name, x->spill,
                (unsigned long long)x->spills);
    while (x->files) {
        ib_file *f = x->files;
        x->files = f->next;
        free(f->path);
        free(f);
    }
    free(x);
    free(be);
}

diff_backend *diff_be_ingotdb_new(const char *name, const diff_env *env, unsigned plan);

diff_backend *diff_be_ingotdb_new(const char *name, const diff_env *env, unsigned plan)
{
    diff_backend *be = calloc(1, sizeof *be);
    ib_ctx *x = calloc(1, sizeof *x);

    if (!be || !x || diff_be_sqlite_pin_clock(env->now_ms) != 0) {
        free(be);
        free(x);
        return NULL;
    }
    x->plan = plan;
    x->now_ms = env->now_ms;
    const char *seal = getenv("IDB_DIFF_SEAL");
    x->seal = seal && strcmp(seal, "sync") == 0 ? IB_SEAL_SYNC : seal && strcmp(seal, "off") == 0 ? IB_SEAL_OFF : IB_SEAL_AUTO;
    const char *spill = getenv("IDB_DIFF_SPILL");
    x->spill = spill ? (size_t)strtoull(spill, NULL, 10) : 0;
    snprintf(x->workdir, sizeof x->workdir, "%s", env->work && env->work[0] ? env->work : "build/difftest");
    *be = (diff_backend){
        .name = name, .ctx = x, .open = ib_open, .close = ib_close, .prepare = ib_prepare,
        .bind = ib_bind, .bind_index = ib_bind_index, .step = ib_step, .reset = ib_reset,
        .clear = ib_clear, .finalize = ib_finalize, .col_count = ib_col_count, .col = ib_col,
        .col_name = ib_col_name, .readonly = ib_readonly, .exec = ib_exec, .changes = ib_changes,
        .last_rowid = ib_last_rowid, .errcode = ib_errcode, .errmsg = ib_errmsg,
        .autocommit = ib_autocommit, .dump = ib_dump, .destroy = ib_destroy,
    };
    return be;
}
