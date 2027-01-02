/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_be_ingotdb_sync.c
 * @brief Keeping the ingotdb backend's store in step with its shadow (diff_be_ingotdb.h):
 *        rebuild (a new store from the shadow's schema, rows and AUTOINCREMENT counters),
 *        resync (the rows of every table that differs, rewritten through the engine inside the
 *        connection's transaction), and the committed-state comparison the dump reports.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * Objects the engine cannot hold (views, the shadow tables of fts5 tables,
 * tables whose CREATE text the engine refuses) stay in the shadow only; statements on them are
 * answered by the shadow. Resync and rebuild write through the engine's own INSERT, so they
 * are covered by every comparison that follows.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diff_be_ingotdb.h"
#include "diff_util.h"
#include "idb_internal.h"
#include "sql/table.h"
#include "sql/tabinfo.h"
#include "sql/vdbe.h"

/* ---- small helpers ---- */

typedef struct {
    char *z;
    size_t n, cap;
} sb;

static void sb_add(sb *b, const char *z, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *p = realloc(b->z, cap);
        if (!p)
            exit(2);
        b->z = p;
        b->cap = cap;
    }
    memcpy(b->z + b->n, z, n);
    b->n += n;
    b->z[b->n] = 0;
}

static void sb_str(sb *b, const char *z)
{
    sb_add(b, z, strlen(z));
}

/* Bytes as hex: the digests compare as C strings, and a TEXT or BLOB may hold NULs. */
static void sb_hex(sb *b, const char *p, int n)
{
    static const char hx[] = "0123456789abcdef";
    char two[2];

    for (int k = 0; k < n; k++) {
        two[0] = hx[(unsigned char)p[k] >> 4];
        two[1] = hx[(unsigned char)p[k] & 15];
        sb_add(b, two, 2);
    }
}

static void sb_value_sq(sb *b, sqlite3_stmt *st, int i)
{
    char num[64];
    int t = sqlite3_column_type(st, i);

    if (t == SQLITE_INTEGER) {
        snprintf(num, sizeof num, "i%lld,", (long long)sqlite3_column_int64(st, i));
    } else if (t == SQLITE_FLOAT) {
        double r = sqlite3_column_double(st, i);
        uint64_t u;
        memcpy(&u, &r, 8);
        snprintf(num, sizeof num, "r%016llx,", (unsigned long long)u);
    } else if (t == SQLITE_NULL) {
        snprintf(num, sizeof num, "n,");
    } else {
        const char *p = t == SQLITE_TEXT ? (const char *)sqlite3_column_text(st, i) : sqlite3_column_blob(st, i);
        int n = sqlite3_column_bytes(st, i);
        snprintf(num, sizeof num, "%c%d:", t == SQLITE_TEXT ? 't' : 'b', n);
        sb_str(b, num);
        sb_hex(b, p, n);
        sb_str(b, ",");
        return;
    }
    sb_str(b, num);
}

static void sb_value_idb(sb *b, const idb_sql_value *v)
{
    char num[64];

    if (v->type == IDB_SQL_INTEGER) {
        snprintf(num, sizeof num, "i%lld,", (long long)v->i);
    } else if (v->type == IDB_SQL_FLOAT) {
        uint64_t u;
        memcpy(&u, &v->r, 8);
        snprintf(num, sizeof num, "r%016llx,", (unsigned long long)u);
    } else if (v->type == IDB_SQL_NULL) {
        snprintf(num, sizeof num, "n,");
    } else {
        snprintf(num, sizeof num, "%c%d:", v->type == IDB_SQL_TEXT ? 't' : 'b', v->n);
        sb_str(b, num);
        sb_hex(b, v->z, v->n);
        sb_str(b, ",");
        return;
    }
    sb_str(b, num);
}

/* "t" -> "\"t\"" with embedded quotes doubled. */
static void sb_ident(sb *b, const char *name)
{
    sb_str(b, "\"");
    for (const char *p = name; *p; p++) {
        if (*p == '"')
            sb_str(b, "\"");
        sb_add(b, p, 1);
    }
    sb_str(b, "\"");
}

/* The shadow's rows of table t in rowid order, one line each. */
static void rows_sq(sqlite3 *db, const char *t, sb *out)
{
    sb q = {0};
    sqlite3_stmt *st = NULL;

    sb_str(&q, "SELECT rowid, * FROM ");
    sb_ident(&q, t);
    sb_str(&q, " ORDER BY rowid");
    if (sqlite3_prepare_v2(db, q.z, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            for (int i = 0; i < sqlite3_column_count(st); i++)
                sb_value_sq(out, st, i);
            sb_str(out, "\n");
        }
    }
    sqlite3_finalize(st);
    free(q.z);
}

static void rows_idb(idb_sql_conn *c, const char *t, sb *out)
{
    sb q = {0};
    idb_sql_prep *st = NULL;

    sb_str(&q, "SELECT rowid, * FROM ");
    sb_ident(&q, t);
    sb_str(&q, " ORDER BY rowid");
    if (idb_sql_prepare(c, q.z, -1, &st, NULL) == IDB_VM_OK && st) {
        int rc;
        while ((rc = idb_sql_prep_step(st)) == IDB_VM_ROW) {
            for (int i = 0; i < idb_sql_prep_column_count(st); i++)
                sb_value_idb(out, idb_sql_column_value(st, i));
            sb_str(out, "\n");
        }
        if (rc != IDB_VM_DONE) {
            sb_str(out, "error: ");
            sb_str(out, idb_sql_conn_errmsg(c));
        }
    } else {
        sb_str(out, "error: ");
        sb_str(out, idb_sql_conn_errmsg(c));
    }
    idb_sql_prep_finalize(st);
    free(q.z);
}

/* ---- which objects the engine holds ---- */

typedef struct {
    char **name, **tbl, **sql;
    int *kind;          /* 0 a table, 1 an index, 2 a trigger */
    int n;
} objs;

static void objs_free(objs *o)
{
    for (int i = 0; i < o->n; i++) {
        free(o->name[i]);
        free(o->tbl[i]);
        free(o->sql[i]);
    }
    free(o->name);
    free(o->tbl);
    free(o->sql);
    free(o->kind);
    memset(o, 0, sizeof *o);
}

static void objs_add(objs *o, const char *name, const char *tbl, const char *sql, int kind)
{
    o->name = realloc(o->name, sizeof *o->name * (size_t)(o->n + 1));
    o->tbl = realloc(o->tbl, sizeof *o->tbl * (size_t)(o->n + 1));
    o->sql = realloc(o->sql, sizeof *o->sql * (size_t)(o->n + 1));
    o->kind = realloc(o->kind, sizeof *o->kind * (size_t)(o->n + 1));
    o->name[o->n] = strdup(name);
    o->tbl[o->n] = strdup(tbl);
    o->sql[o->n] = strdup(sql ? sql : "");
    o->kind[o->n++] = kind;
}

/* The shadow's tables, indexes (implicit ones too), triggers and views the engine may hold, in
 * creation order: no sqlite_sequence / sqlite_stat tables, no shadow tables of fts5 tables. */
static void shadow_objs(sqlite3 *db, objs *o)
{
    sqlite3_stmt *st = NULL;

    if (sqlite3_prepare_v2(db,
                           "SELECT type, name, tbl_name, sql FROM sqlite_schema s WHERE type IN ('table', 'index', 'trigger', 'view') "
                           "AND name <> 'sqlite_sequence' AND name NOT LIKE 'sqlite\\_stat%' ESCAPE '\\' "
                           "AND NOT EXISTS (SELECT 1 FROM sqlite_schema v WHERE v.type = 'table' AND v.sql LIKE "
                           "'CREATE VIRTUAL TABLE%' AND s.type NOT IN ('trigger', 'view') AND s.tbl_name LIKE v.name || '\\_%' "
                           "ESCAPE '\\') ORDER BY rowid",
                           -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *type = (const char *)sqlite3_column_text(st, 0);
        objs_add(o, (const char *)sqlite3_column_text(st, 1), (const char *)sqlite3_column_text(st, 2),
                 (const char *)sqlite3_column_text(st, 3),
                 strcmp(type, "index") == 0 ? 1 : strcmp(type, "trigger") == 0 ? 2 : strcmp(type, "view") == 0 ? 3 : 0);
    }
    sqlite3_finalize(st);
}

static int collect_idb(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    objs_add(arg, name, tbl, sql,
             strcmp(type, "index") == 0 ? 1 : strcmp(type, "trigger") == 0 ? 2 : strcmp(type, "view") == 0 ? 3 : 0);
    return 0;
}

/* The objects IngotDB holds, seen by t. */
static void idb_objs(idb_txn *t, objs *o)
{
    idb_sql_schema_rows(t, collect_idb, o);
}

static int find(const objs *o, const char *name)
{
    for (int i = 0; i < o->n; i++) {
        if (strcmp(o->name[i], name) == 0)
            return i;
    }
    return -1;
}

/* IngotDB holds what the shadow has that the engine accepts: every IngotDB object is in the
 * shadow with the same text, and no shadow table the engine accepted is missing. Tables the
 * engine refuses are recorded as such by the rebuild (refused list). */
static int same_schema(const objs *sh, const objs *en, char **refused, int nrefused)
{
    for (int i = 0; i < en->n; i++) {
        int k = find(sh, en->name[i]);
        if (k < 0 || strcmp(sh->sql[k], en->sql[i]) != 0)
            return 0;
    }
    for (int i = 0; i < sh->n; i++) {
        int skip = 0;
        for (int r = 0; r < nrefused && !skip; r++)
            skip = strcmp(refused[r], sh->name[i]) == 0 || strcmp(refused[r], sh->tbl[i]) == 0;
        if (!skip && find(en, sh->name[i]) < 0)
            return 0;
    }
    return 1;
}

/* Objects a rebuild could not create, per store (the engine refused their CREATE text). */
typedef struct refusal {
    char store[1200];
    char **names;
    int n;
    struct refusal *next;
} refusal;

static refusal *REFUSED;

static refusal *refused_of(const char *store, int reset)
{
    refusal *r;

    for (r = REFUSED; r && strcmp(r->store, store) != 0; r = r->next)
        ;
    if (!r) {
        r = calloc(1, sizeof *r);
        snprintf(r->store, sizeof r->store, "%s", store);
        r->next = REFUSED;
        REFUSED = r;
    }
    if (reset) {
        for (int i = 0; i < r->n; i++)
            free(r->names[i]);
        r->n = 0;
    }
    return r;
}

/* ---- engine side open / close ---- */

/* The engine's 'now', pinned to the corpus's time as the oracle's VFS is (spec v2 §26.2). */
static int64_t pinned_now(void *user)
{
    const ib_ctx *x = user;

    return x->now_ms + INT64_C(210866760000000); /* unix ms -> julian day ms */
}

int ib_open_engine(ib_ctx *x, ib_conn *c)
{
    idb_opts o = {0};
    char err[300];

    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    o.lock_timeout_ms = -1; /* SQLite's locking decides BUSY (the shadow runs first) */
    if (idb_open(c->f->store, &o, &c->db, err, sizeof err) != 0) {
        snprintf(c->errmsg, sizeof c->errmsg, "ingotdb open %.400s: %.200s", c->f->store, err);
        c->errcode = DRC_ERROR;
        return DRC_ERROR;
    }
    if (x->seal != IB_SEAL_AUTO)
        c->db->seal_auto = 0;
    if (x->seal == IB_SEAL_SYNC)
        c->db->log_limit = 64 << 10;
    if (idb_sql_conn_open(c->db, &c->c) != IDB_VM_OK)
        return DRC_ERROR;
    idb_sql_conn_set_plan(c->c, x->plan);
    if (x->spill)
        idb_sql_conn_set_spill(c->c, x->spill);
    if (x->now_ms) {
        idb_sql_conn_env(c->c)->now = pinned_now;
        idb_sql_conn_env(c->c)->now_user = x;
    }
    return DRC_OK;
}

void ib_close_engines(ib_file *f)
{
    for (ib_conn *k = f->conns; k; k = k->next) {
        for (ib_stmt *s = k->stmts; s; s = s->next) {
            idb_sql_prep_finalize(s->en);
            s->en = NULL;
            s->gen = -1;
        }
        if (k->c)
            ((ib_ctx *)k->base.be->ctx)->spills += idb_sql_conn_spills(k->c);
        idb_sql_conn_close(k->c);
        idb_close(k->db);
        k->c = NULL;
        k->db = NULL;
    }
}

/* ---- copying rows ---- */

/* Rewrite table t in IngotDB (through conn e, in its transaction) from the shadow's rows. The
 * copy fires no trigger and checks no foreign key (the shadow's rows are already what they made);
 * an fts5 table (vtab) is emptied with its 'delete-all' command and filled by INSERTs. */
static int copy_rows(sqlite3 *sq, idb_sql_conn *e, const char *t, int clear, int vtab)
{
    sb q = {0}, ins = {0};
    sqlite3_stmt *st = NULL;
    idb_sql_prep *p = NULL;
    int rc = 0, n, fk = idb_sql_conn_fk(e);

    idb_sql_conn_set_triggers(e, 0);
    idb_sql_conn_set_fk(e, 0);
    if (clear) {
        if (vtab) {
            sb_str(&q, "INSERT INTO ");
            sb_ident(&q, t);
            sb_str(&q, "(");
            sb_ident(&q, t);
            sb_str(&q, ") VALUES('delete-all')");
        } else {
            sb_str(&q, "DELETE FROM ");
            sb_ident(&q, t);
        }
        rc = idb_sql_conn_exec(e, q.z);
        q.n = 0;
    }
    sb_str(&q, "SELECT rowid, * FROM ");
    sb_ident(&q, t);
    if (rc || sqlite3_prepare_v2(sq, q.z, -1, &st, NULL) != SQLITE_OK) {
        free(q.z);
        sqlite3_finalize(st);
        idb_sql_conn_set_triggers(e, 1);
        idb_sql_conn_set_fk(e, fk);
        return rc ? rc : DRC_ERROR;
    }
    n = sqlite3_column_count(st);
    sb_str(&ins, "INSERT INTO ");
    sb_ident(&ins, t);
    sb_str(&ins, "(rowid");
    for (int i = 1; i < n; i++) {
        sb_str(&ins, ", ");
        sb_ident(&ins, sqlite3_column_name(st, i));
    }
    sb_str(&ins, ") VALUES (?");
    for (int i = 1; i < n; i++)
        sb_str(&ins, ", ?");
    sb_str(&ins, ")");
    if (idb_sql_prepare(e, ins.z, -1, &p, NULL) != IDB_VM_OK || !p) {
        rc = DRC_ERROR;
        fprintf(stderr, "ingotdb: copying %s: %s\n", t, idb_sql_conn_errmsg(e));
    }
    while (!rc && sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < n; i++) {
            idb_sql_value v;
            int ty = sqlite3_column_type(st, i);
            idb_sql_value_init(&v);
            if (ty == SQLITE_INTEGER)
                idb_sql_value_set_int(&v, sqlite3_column_int64(st, i));
            else if (ty == SQLITE_FLOAT)
                idb_sql_value_set_real(&v, sqlite3_column_double(st, i));
            else if (ty == SQLITE_TEXT)
                idb_sql_value_set_text(&v, (const char *)sqlite3_column_text(st, i), sqlite3_column_bytes(st, i));
            else if (ty == SQLITE_BLOB)
                idb_sql_value_set_blob(&v, sqlite3_column_blob(st, i), sqlite3_column_bytes(st, i));
            idb_sql_bind(p, i + 1, &v);
            idb_sql_value_clear(&v);
        }
        if (idb_sql_prep_step(p) != IDB_VM_DONE) {
            rc = DRC_ERROR;
            fprintf(stderr, "ingotdb: copying %s: %s\n", t, idb_sql_conn_errmsg(e));
        }
        idb_sql_prep_reset(p);
    }
    idb_sql_prep_finalize(p);
    sqlite3_finalize(st);
    free(q.z);
    free(ins.z);
    idb_sql_conn_set_triggers(e, 1);
    idb_sql_conn_set_fk(e, fk);
    return rc;
}

/* An fts5 table (its stored text is a CREATE VIRTUAL TABLE). */
static int is_vtab(const char *sql)
{
    return strncmp(sql, "CREATE VIRTUAL TABLE", 20) == 0;
}

/* The shadow's AUTOINCREMENT counter of t (sqlite_sequence), 0 if none. */
static int64_t shadow_seq(sqlite3 *sq, const char *t)
{
    sqlite3_stmt *st = NULL;
    int64_t v = 0;

    if (sqlite3_prepare_v2(sq, "SELECT seq FROM sqlite_sequence WHERE name = ?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, t, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW)
            v = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return v;
}

/* IngotDB's counter of t as tx sees it; *id = 0 when t is not AUTOINCREMENT. */
static int64_t idb_seq(idb_txn *tx, const char *t, uint64_t *id)
{
    const idb_stable *tab = idb_schema_table(tx->schema, t);
    int64_t *p, v = 0;

    *id = 0;
    if (!tab || !(tab->flags & IDB_KEY_AUTO))
        return 0;
    *id = tab->id;
    if ((p = idb_counter_find(&tx->counters, tab->id)) != NULL)
        return *p;
    pthread_rwlock_rdlock(&tx->db->rw);
    p = idb_counter_find(&tx->db->counters, tab->id);
    v = p ? *p : 0;
    pthread_rwlock_unlock(&tx->db->rw);
    return v;
}

void ib_seal_sync(ib_ctx *x, ib_conn *c)
{
    if (x->seal == IB_SEAL_SYNC && c->db && c->c && idb_sql_conn_autocommit(c->c)) {
        while (idb_seal_step(c->db) == 1)
            ;
    }
}

/* ---- rebuild ---- */

int ib_rebuild(ib_ctx *x, ib_file *f, ib_conn *c)
{
    idb_sql_env *envs = NULL;
    int n = 0, rc = 0, *fks;
    objs sh = {0};
    refusal *ref = refused_of(f->store, 1);

    for (ib_conn *k = f->conns; k; k = k->next)
        n++;
    envs = calloc((size_t)n + 1, sizeof *envs);
    fks = calloc((size_t)n + 1, sizeof *fks);
    n = 0;
    for (ib_conn *k = f->conns; k; k = k->next, n++) {
        if (k->c) {
            envs[n] = *idb_sql_conn_env(k->c);
            fks[n] = idb_sql_conn_fk(k->c); /* PRAGMA foreign_keys carries over too */
        }
    }
    ib_close_engines(f);
    idb_vt_rmtree(f->store);
    rc = ib_open_engine(x, c);
    if (rc) {
        free(envs);
        free(fks);
        return rc;
    }
    shadow_objs(c->sq, &sh);
    if (idb_sql_conn_begin(c->c, IDB_WRITE) == IDB_VM_OK) {
        for (int i = 0; i < sh.n; i++) { /* tables and their rows, then indexes */
            if (sh.kind[i])
                continue;
            if (idb_sql_conn_exec(c->c, sh.sql[i]) != IDB_VM_OK || copy_rows(c->sq, c->c, sh.name[i], 0, is_vtab(sh.sql[i])) != 0) {
                ref->names = realloc(ref->names, sizeof *ref->names * (size_t)(ref->n + 1));
                ref->names[ref->n++] = strdup(sh.name[i]);
            }
        }
        for (int i = 0; i < sh.n; i++) {
            if (sh.kind[i] == 1 && sh.sql[i][0] && find(&sh, sh.tbl[i]) >= 0 &&
                idb_sql_conn_exec(c->c, sh.sql[i]) != IDB_VM_OK) {
                ref->names = realloc(ref->names, sizeof *ref->names * (size_t)(ref->n + 1));
                ref->names[ref->n++] = strdup(sh.name[i]);
            }
        }
        for (int i = 0; i < sh.n; i++) { /* views: their text only */
            if (sh.kind[i] == 3 && idb_sql_conn_exec(c->c, sh.sql[i]) != IDB_VM_OK) {
                ref->names = realloc(ref->names, sizeof *ref->names * (size_t)(ref->n + 1));
                ref->names[ref->n++] = strdup(sh.name[i]);
            }
        }
        for (int i = 0; i < sh.n; i++) { /* triggers last: the rows above were copied without them */
            if (sh.kind[i] == 2 && idb_sql_conn_exec(c->c, sh.sql[i]) != IDB_VM_OK) {
                ref->names = realloc(ref->names, sizeof *ref->names * (size_t)(ref->n + 1));
                ref->names[ref->n++] = strdup(sh.name[i]);
            }
        }
        idb_txn *tx = idb_sql_conn_txn(c->c);
        for (int i = 0; tx && i < sh.n; i++) {
            uint64_t id;
            int64_t seq = shadow_seq(c->sq, sh.name[i]);
            idb_seq(tx, sh.name[i], &id);
            if (id && seq > 0)
                idb_txn_counter_set(tx, id, seq);
        }
        { /* PRAGMA user_version carries over (the mail and Superconnector migrations read it) */
            sqlite3_stmt *st = NULL;
            if (tx && sqlite3_prepare_v2(c->sq, "PRAGMA user_version", -1, &st, NULL) == SQLITE_OK &&
                sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) != 0)
                idb_sql_set_user_version(tx, sqlite3_column_int(st, 0));
            sqlite3_finalize(st);
        }
        idb_sql_conn_commit(c->c);
    }
    objs_free(&sh);
    n = 0;
    for (ib_conn *k = f->conns; k; k = k->next, n++) {
        if (!k->c && ib_open_engine(x, k) != 0)
            rc = DRC_ERROR;
        if (k->c) { /* the connection state carries over; the clock is the new handle's */
            idb_sql_env *e = idb_sql_conn_env(k->c);
            e->changes = envs[n].changes;
            e->total_changes = envs[n].total_changes;
            e->last_insert_rowid = envs[n].last_insert_rowid;
            idb_sql_conn_set_fk(k->c, fks[n]);
        }
    }
    free(envs);
    free(fks);
    f->gen++;
    f->stale = 0;
    x->rebuilds++;
    return rc;
}

/* ---- resync ---- */

static int resync_rows(ib_ctx *x, ib_conn *c, int own, int *lowerp);

int ib_resync(ib_ctx *x, ib_conn *c)
{
    ib_file *f = c->f;
    int own = idb_sql_conn_autocommit(c->c), rc, lower = 0;

    if (f->stale)
        return 0;
    x->resyncs++;
    idb_sql_env env = *idb_sql_conn_env(c->c); /* the rewrite's own statements leave no trace */
    rc = resync_rows(x, c, own, &lower);
    if (c->c)
        *idb_sql_conn_env(c->c) = env;
    return rc;
}

static int resync_rows(ib_ctx *x, ib_conn *c, int own, int *lowerp)
{
    ib_file *f = c->f;
    objs sh = {0}, en = {0};
    refusal *ref = refused_of(f->store, 0);
    int rc = 0, lower = 0;
    idb_txn *tx;

    if (own && idb_sql_conn_begin(c->c, IDB_WRITE) != IDB_VM_OK) {
        return 5; /* SQLITE_BUSY */
    }
    tx = idb_sql_conn_txn(c->c);
    shadow_objs(c->sq, &sh);
    idb_objs(tx, &en);
    if (!same_schema(&sh, &en, ref->names, ref->n)) {
        objs_free(&sh);
        objs_free(&en);
        if (own) {
            idb_sql_conn_rollback(c->c);
            int open = 0;
            for (ib_conn *k = f->conns; k; k = k->next)
                open |= k->c && !idb_sql_conn_autocommit(k->c);
            if (!open)
                return ib_rebuild(x, f, c);
        }
        f->stale = 1; /* inside a transaction: rebuild when none is open */
        return 0;
    }
    for (int i = 0; i < en.n && !rc; i++) {
        if (en.kind[i])
            continue;
        sb a = {0}, b = {0};
        rows_sq(c->sq, en.name[i], &a);
        rows_idb(c->c, en.name[i], &b);
        if (strcmp(a.z ? a.z : "", b.z ? b.z : "") != 0) {
            rc = copy_rows(c->sq, c->c, en.name[i], 1, is_vtab(en.sql[i]));
        }
        free(a.z);
        free(b.z);
        uint64_t id;
        int64_t want = shadow_seq(c->sq, en.name[i]), have = idb_seq(tx, en.name[i], &id);
        if (id && want > have)
            idb_txn_counter_set(tx, id, want);
        else if (id && want < have)
            lower = 1; /* a counter only moves up: a rebuild puts it back */
    }
    objs_free(&sh);
    objs_free(&en);
    if (own) {
        if (rc)
            idb_sql_conn_rollback(c->c);
        else
            idb_sql_conn_commit(c->c);
        if (lower) {
            int open = 0;
            for (ib_conn *k = f->conns; k; k = k->next)
                open |= k->c && !idb_sql_conn_autocommit(k->c);
            if (!open)
                return ib_rebuild(x, f, c);
        }
    }
    if (lower)
        f->stale = 1;
    *lowerp = lower;
    return rc;
}

/* ---- the committed-state comparison ---- */

char *ib_state_diff(ib_ctx *x, ib_conn *c)
{
    sqlite3 *ro = NULL, *sq = c->sq;
    idb_sql_conn *e = NULL;
    objs sh = {0}, en = {0};
    sb out = {0};
    idb_txn *tx = NULL;
    refusal *ref;

    (void)x;
    if (!c->f || c->f->stale || !c->db) /* no store (its open failed), or one being rebuilt */
        return strdup("");
    ref = refused_of(c->f->store, 0);
    if (c->f->path[0] && strcmp(c->f->path, ":memory:") != 0 &&
        sqlite3_open_v2(c->f->path, &ro, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK)
        sq = ro;
    if (idb_sql_conn_open(c->db, &e) != IDB_VM_OK || idb_begin(c->db, IDB_READ, &tx) != 0) {
        idb_sql_conn_close(e);
        if (ro)
            sqlite3_close(ro);
        return strdup("cannot read the store");
    }
    shadow_objs(sq, &sh);
    idb_objs(tx, &en);
    if (!same_schema(&sh, &en, ref->names, ref->n))
        sb_str(&out, "schema differs");
    for (int i = 0; i < en.n && !out.n; i++) {
        sb a = {0}, b = {0};
        if (en.kind[i] == 2) { /* a trigger: its text is compared with the schema */
            continue;
        } else if (en.kind[i] == 0) {
            rows_sq(sq, en.name[i], &a);
            rows_idb(e, en.name[i], &b);
        } else { /* the index's order: rowids as the index yields them */
            sb q = {0};
            sqlite3_stmt *st = NULL;
            idb_range r = {.table = en.tbl[i], .index = en.name[i]};
            idb_iter *it = NULL;
            idb_val v;
            char num[32];
            sb_str(&q, "SELECT rowid FROM ");
            sb_ident(&q, en.tbl[i]);
            sb_str(&q, " INDEXED BY ");
            sb_ident(&q, en.name[i]);
            if (sqlite3_prepare_v2(sq, q.z, -1, &st, NULL) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    snprintf(num, sizeof num, "%lld\n", (long long)sqlite3_column_int64(st, 0));
                    sb_str(&a, num);
                }
            }
            sqlite3_finalize(st);
            free(q.z);
            if (idb_scan(tx, &r, &it) == 0) {
                while (idb_iter_next(it, &v, 1) == 1) {
                    snprintf(num, sizeof num, "%lld\n", (long long)v.i);
                    sb_str(&b, num);
                }
            }
            idb_iter_free(it);
        }
        if (strcmp(a.z ? a.z : "", b.z ? b.z : "") != 0) {
            const char *pa = a.z ? a.z : "", *pb = b.z ? b.z : "";
            size_t k = 0, line = 0;
            while (pa[k] && pa[k] == pb[k]) /* the first line that differs, both ways */
                k++;
            while (k > 0 && pa[k - 1] != '\n')
                k--;
            char tail[400];
            const char *ea = strchr(pa + k, '\n'), *eb = strchr(pb + k, '\n');
            for (size_t j = 0; j < k; j++)
                line += pa[j] == '\n';
            snprintf(tail, sizeof tail, " differs at row %zu: sqlite \"%.*s\" ingotdb \"%.*s\"", line + 1,
                     (int)(ea ? ea - (pa + k) : (long)strlen(pa + k)) > 150 ? 150 : (int)(ea ? ea - (pa + k) : (long)strlen(pa + k)), pa + k,
                     (int)(eb ? eb - (pb + k) : (long)strlen(pb + k)) > 150 ? 150 : (int)(eb ? eb - (pb + k) : (long)strlen(pb + k)), pb + k);
            sb_str(&out, en.kind[i] == 1 ? "index " : "table ");
            sb_str(&out, en.name[i]);
            sb_str(&out, tail);
        }
        free(a.z);
        free(b.z);
    }
    idb_rollback(tx);
    idb_sql_conn_close(e);
    if (ro)
        sqlite3_close(ro);
    objs_free(&sh);
    objs_free(&en);
    if (!out.z)
        return strdup("");
    return out.z;
}
