/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb_sqlite_sql.c
 * @brief import-sqlite --schema and verify-against-sqlite --schema (spec v2 §28.2, §29.2): copy a
 *        SQLite database into a store as SQL tables (its own CREATE text, rows with their rowids
 *        and storage classes, indexes, views, triggers, AUTOINCREMENT counters), then compare
 *        the two object by object and row by row.
 * @status Complete for what the engine runs. Virtual tables (fts5) are refused until the text
 *         index's SQL side lands; user_version is reported, not copied (PRAGMA is Phase 17).
 * @issues None
 * @todo fts5 tables: create them, then 'rebuild' (external content) or copy their rows.
 *
 * Import runs every CREATE once in a transaction it rolls back, so a schema the engine refuses
 * leaves the store untouched; then tables and their rows (1,000 per transaction), indexes, views
 * and triggers, and the counters. Uses the statement layer (src/sql/stmt.h), not idb_sql.h:
 * this file also links SQLite, and the import batches its own transactions.
 */
#include "ingotdb_cli.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "idb_internal.h"
#include "sql/stmt.h"
#include "sql/table.h"
#include "sql/tabinfo.h"
#include "sql/vdbe.h"
#include "sqlite3.h"

#define BATCH 1000

typedef struct {
    char **type, **name, **tbl, **sql;
    int n;
} objs;

static void objs_free(objs *o)
{
    for (int i = 0; i < o->n; i++) {
        free(o->type[i]);
        free(o->name[i]);
        free(o->tbl[i]);
        free(o->sql[i]);
    }
    free(o->type);
    free(o->name);
    free(o->tbl);
    free(o->sql);
    memset(o, 0, sizeof *o);
}

static char *dup_z(const char *z)
{
    size_t n = z ? strlen(z) : 0;
    char *d = malloc(n + 1);
    if (d) {
        if (z)
            memcpy(d, z, n);
        d[n] = 0;
    }
    return d;
}

static void objs_add(objs *o, const char *type, const char *name, const char *tbl, const char *sql)
{
    o->type = realloc(o->type, sizeof *o->type * (size_t)(o->n + 1));
    o->name = realloc(o->name, sizeof *o->name * (size_t)(o->n + 1));
    o->tbl = realloc(o->tbl, sizeof *o->tbl * (size_t)(o->n + 1));
    o->sql = realloc(o->sql, sizeof *o->sql * (size_t)(o->n + 1));
    o->type[o->n] = dup_z(type);
    o->name[o->n] = dup_z(name);
    o->tbl[o->n] = dup_z(tbl);
    o->sql[o->n++] = sql ? dup_z(sql) : NULL;
}

static int is_vtab(const char *sql)
{
    return sql && strncasecmp(sql, "CREATE VIRTUAL TABLE", 20) == 0;
}

/* SQLite's objects that carry their own SQL text, in creation order. The internal ones
 * (sqlite_*) are left out; *vtab names the first virtual table (its shadow tables are skipped). */
static void sqlite_objs(sqlite3 *s, objs *o, char *vtab, size_t cap)
{
    sqlite3_stmt *st = NULL;
    objs v = {0};

    vtab[0] = 0;
    if (sqlite3_prepare_v2(s, "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE sql IS NOT NULL "
                              "AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY rowid",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *sql = (const char *)sqlite3_column_text(st, 3);
        objs_add(is_vtab(sql) ? &v : o, (const char *)sqlite3_column_text(st, 0),
                 (const char *)sqlite3_column_text(st, 1), (const char *)sqlite3_column_text(st, 2), sql);
    }
    sqlite3_finalize(st);
    if (v.n)
        snprintf(vtab, cap, "%s", v.name[0]);
    for (int i = 0; i < o->n; i++) { /* drop the virtual tables' shadow tables and their indexes */
        for (int k = 0; k < v.n; k++) {
            size_t n = strlen(v.name[k]);
            if (strncasecmp(o->tbl[i], v.name[k], n) == 0 && o->tbl[i][n] == '_') {
                free(o->type[i]);
                o->type[i] = dup_z("shadow");
                break;
            }
        }
    }
    objs_free(&v);
}

static int engine_obj(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    if (sql)
        objs_add(arg, type, name, tbl, sql);
    return 0;
}

static int64_t sqlite_seq(sqlite3 *s, const char *t)
{
    sqlite3_stmt *st = NULL;
    int64_t v = 0;

    if (sqlite3_prepare_v2(s, "SELECT seq FROM sqlite_sequence WHERE name = ?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, t, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW)
            v = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return v;
}

/* The store's AUTOINCREMENT counter of t as tx sees it; *id = 0 when t has none. */
static int64_t engine_seq(idb_txn *tx, const char *t, uint64_t *id)
{
    const char *name = idb_sql_table_name(tx, t);
    const idb_stable *tab = name ? idb_schema_table(tx->schema, name) : NULL;
    int64_t *p, v;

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

/* Append z (with its NUL; *k does not count it). The callers size q for everything they put. */
static void put_str(char *q, size_t *k, const char *z)
{
    size_t n = strlen(z);

    memcpy(q + *k, z, n + 1);
    *k += n;
}

static void put_ident(char *q, size_t *k, const char *z)
{
    q[(*k)++] = '"';
    for (; *z; z++) {
        q[(*k)++] = *z;
        if (*z == '"')
            q[(*k)++] = '"';
    }
    q[(*k)++] = '"';
    q[*k] = 0;
}

/* "SELECT rowid, * FROM "t" ORDER BY rowid" with t quoted. */
static char *rows_sql(const char *t)
{
    char *q = malloc(2 * strlen(t) + 64);
    size_t k = 0;

    if (!q)
        return NULL;
    put_str(q, &k, "SELECT rowid, * FROM ");
    put_ident(q, &k, t);
    put_str(q, &k, " ORDER BY rowid");
    return q;
}

/* ---- import ---- */

static int bind_from(idb_sql_prep *p, int i, sqlite3_stmt *st, int col)
{
    idb_sql_value v;
    int ty = sqlite3_column_type(st, col), rc;

    idb_sql_value_init(&v);
    if (ty == SQLITE_INTEGER)
        idb_sql_value_set_int(&v, sqlite3_column_int64(st, col));
    else if (ty == SQLITE_FLOAT)
        idb_sql_value_set_real(&v, sqlite3_column_double(st, col));
    else if (ty == SQLITE_TEXT)
        idb_sql_value_set_text(&v, (const char *)sqlite3_column_text(st, col), sqlite3_column_bytes(st, col));
    else if (ty == SQLITE_BLOB)
        idb_sql_value_set_blob(&v, sqlite3_column_blob(st, col), sqlite3_column_bytes(st, col));
    rc = idb_sql_bind(p, i, &v);
    idb_sql_value_clear(&v);
    return rc;
}

/* Copy table t's rows (rowid first, every storage class as stored), BATCH per transaction. */
static int copy_table(sqlite3 *s, idb_sql_conn *c, const char *t, FILE *out, FILE *err)
{
    char *q = rows_sql(t), *ins = NULL;
    sqlite3_stmt *st = NULL;
    idb_sql_prep *p = NULL;
    long long nrows = 0;
    int n, rc = 0;
    size_t cap, k = 0;

    if (!q || sqlite3_prepare_v2(s, q, -1, &st, NULL) != SQLITE_OK) {
        fprintf(err, "ingotdb: import-sqlite: %s: %s\n", t, sqlite3_errmsg(s));
        free(q);
        return 1;
    }
    n = sqlite3_column_count(st);
    cap = 64 + 2 * strlen(t);
    for (int i = 1; i < n; i++)
        cap += 2 * strlen(sqlite3_column_name(st, i)) + 8;
    if (!(ins = malloc(cap))) {
        sqlite3_finalize(st);
        free(q);
        return 1;
    }
    put_str(ins, &k, "INSERT INTO ");
    put_ident(ins, &k, t);
    put_str(ins, &k, "(rowid");
    for (int i = 1; i < n; i++) {
        ins[k++] = ',';
        put_ident(ins, &k, sqlite3_column_name(st, i));
    }
    put_str(ins, &k, ") VALUES (?");
    for (int i = 1; i < n; i++)
        put_str(ins, &k, ",?");
    put_str(ins, &k, ")");
    if (idb_sql_conn_begin(c, IDB_WRITE) != IDB_VM_OK ||
        idb_sql_prepare(c, ins, -1, &p, NULL) != IDB_VM_OK || !p)
        rc = 1;
    while (!rc && sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < n && !rc; i++)
            rc = bind_from(p, i + 1, st, i) != IDB_VM_OK;
        if (!rc && idb_sql_prep_step(p) != IDB_VM_DONE)
            rc = 1;
        idb_sql_prep_reset(p);
        if (!rc && ++nrows % BATCH == 0)
            rc = idb_sql_conn_commit(c) != IDB_VM_OK || idb_sql_conn_begin(c, IDB_WRITE) != IDB_VM_OK;
    }
    if (rc)
        fprintf(err, "ingotdb: import-sqlite: %s row %lld: %s\n", t, nrows + 1, idb_sql_conn_errmsg(c));
    idb_sql_prep_finalize(p);
    if (!rc && idb_sql_conn_commit(c) != IDB_VM_OK) {
        fprintf(err, "ingotdb: import-sqlite: %s: %s\n", t, idb_sql_conn_errmsg(c));
        rc = 1;
    }
    if (rc)
        idb_sql_conn_rollback(c);
    else
        fprintf(out, "imported %s: %lld rows\n", t, nrows);
    sqlite3_finalize(st);
    free(q);
    free(ins);
    return rc;
}

/* Run the CREATE of every object of the kinds in `kinds` (a "table index view trigger" subset). */
static int run_creates(idb_sql_conn *c, const objs *o, const char *kind, FILE *err)
{
    for (int i = 0; i < o->n; i++) {
        if (strcmp(o->type[i], kind) == 0 && idb_sql_conn_exec(c, o->sql[i]) != IDB_VM_OK) {
            fprintf(err, "ingotdb: import-sqlite: %s %s: %s\n", kind, o->name[i], idb_sql_conn_errmsg(c));
            return 1;
        }
    }
    return 0;
}

static int open_pair(const char *dbpath, const char *store, int create, sqlite3 **s, idb **db,
                     idb_sql_conn **c, FILE *err)
{
    idb_opts o = {.flags = create ? IDB_OPEN_CREATE : IDB_OPEN_READONLY, .lock_timeout_ms = -1};
    char msg[256] = "";

    *s = NULL;
    *db = NULL;
    *c = NULL;
    if (sqlite3_open_v2(dbpath, s, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        fprintf(err, "ingotdb: %s: %s\n", dbpath, sqlite3_errmsg(*s));
        return 1;
    }
    if (idb_open(store, &o, db, msg, sizeof msg) != 0) {
        fprintf(err, "ingotdb: %s: %s\n", store, msg[0] ? msg : "cannot open");
        return 1;
    }
    if (idb_sql_conn_open(*db, c) != IDB_VM_OK)
        return 1;
    return 0;
}

static void close_pair(sqlite3 *s, idb *db, idb_sql_conn *c)
{
    idb_sql_conn_close(c);
    idb_close(db);
    sqlite3_close(s);
}

static int user_version(sqlite3 *s)
{
    sqlite3_stmt *st = NULL;
    int v = 0;

    if (sqlite3_prepare_v2(s, "PRAGMA user_version", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return v;
}

static int schema_usage(FILE *err, const char *cmd)
{
    fprintf(err, "usage: ingotdb %s --schema <sqlite db> <store>\n", cmd);
    return 2;
}

int idb_cli_import_schema(int argc, char **argv, FILE *out, FILE *err)
{
    static const char *const kinds[] = {"table", "index", "view", "trigger"};
    sqlite3 *s;
    idb *db;
    idb_sql_conn *c;
    objs o = {0};
    char vtab[256];
    int rc = 1, uv;

    if (argc != 5)
        return schema_usage(err, "import-sqlite");
    if (open_pair(argv[3], argv[4], 1, &s, &db, &c, err))
        goto done;
    sqlite_objs(s, &o, vtab, sizeof vtab);
    if (vtab[0]) {
        fprintf(err, "ingotdb: import-sqlite: %s: virtual tables are not imported yet (fts5 needs the "
                     "text index's SQL side)\n", vtab);
        goto done;
    }
    /* Every CREATE once, rolled back: a refused object leaves the store untouched. */
    if (idb_sql_conn_begin(c, IDB_WRITE) != IDB_VM_OK) {
        fprintf(err, "ingotdb: import-sqlite: %s\n", idb_sql_conn_errmsg(c));
        goto done;
    }
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        if (run_creates(c, &o, kinds[k], err)) {
            idb_sql_conn_rollback(c);
            goto done;
        }
    }
    idb_sql_conn_rollback(c);
    if (run_creates(c, &o, "table", err))
        goto done;
    for (int i = 0; i < o.n; i++)
        if (strcmp(o.type[i], "table") == 0 && copy_table(s, c, o.name[i], out, err))
            goto done;
    for (size_t k = 1; k < sizeof kinds / sizeof kinds[0]; k++)
        if (run_creates(c, &o, kinds[k], err))
            goto done;
    if (idb_sql_conn_begin(c, IDB_WRITE) != IDB_VM_OK)
        goto done;
    for (int i = 0; i < o.n; i++) { /* raise each counter to SQLite's; never set it to its own value:
                                     * a counter frame that does not move up reads as corrupt */
        uint64_t id = 0;
        int64_t seq = strcmp(o.type[i], "table") == 0 ? sqlite_seq(s, o.name[i]) : 0, have = 0;
        if (seq > 0)
            have = engine_seq(idb_sql_conn_txn(c), o.name[i], &id);
        if (id && seq > have)
            idb_txn_counter_set(idb_sql_conn_txn(c), id, seq);
    }
    if (idb_sql_conn_commit(c) != IDB_VM_OK) {
        fprintf(err, "ingotdb: import-sqlite: %s\n", idb_sql_conn_errmsg(c));
        goto done;
    }
    if ((uv = user_version(s)) != 0)
        fprintf(out, "note: user_version %d not copied (PRAGMA user_version is not built yet)\n", uv);
    fprintf(out, "import done: %d objects\n", o.n);
    rc = 0;
done:
    objs_free(&o);
    close_pair(s, db, c);
    return rc;
}

/* ---- verify ---- */

static int same_value(sqlite3_stmt *st, int i, idb_sql_value *v)
{
    int ty = sqlite3_column_type(st, i), rc = 0;

    if (!v || v->type != ty)
        return 0;
    switch (ty) {
    case SQLITE_INTEGER:
        return sqlite3_column_int64(st, i) == v->i;
    case SQLITE_FLOAT: {
        double a = sqlite3_column_double(st, i);
        return memcmp(&a, &v->r, sizeof a) == 0;
    }
    case SQLITE_TEXT: {
        const char *z = idb_sql_value_text(v, &rc);
        return z && sqlite3_column_bytes(st, i) == v->n && memcmp(sqlite3_column_text(st, i), z, (size_t)v->n) == 0;
    }
    case SQLITE_BLOB:
        if (idb_sql_value_expand(v))
            return 0;
        return sqlite3_column_bytes(st, i) == v->n &&
               (v->n == 0 || memcmp(sqlite3_column_blob(st, i), v->z, (size_t)v->n) == 0);
    default:
        return 1;
    }
}

static int verify_rows(sqlite3 *s, idb_sql_conn *c, const char *t, FILE *out, FILE *err)
{
    char *q = rows_sql(t);
    sqlite3_stmt *st = NULL;
    idb_sql_prep *p = NULL;
    long long row = 0;
    int rc = 0;

    if (!q || sqlite3_prepare_v2(s, q, -1, &st, NULL) != SQLITE_OK ||
        idb_sql_prepare(c, q, -1, &p, NULL) != IDB_VM_OK || !p) {
        fprintf(err, "ingotdb: verify: %s: %s\n", t, p ? sqlite3_errmsg(s) : idb_sql_conn_errmsg(c));
        rc = 1;
    }
    while (!rc) {
        int a = sqlite3_step(st), b = idb_sql_prep_step(p);
        if (a != SQLITE_ROW || b != IDB_VM_ROW) {
            if (a == SQLITE_ROW || b == IDB_VM_ROW) {
                fprintf(out, "%s: %s has more rows\n", t, a == SQLITE_ROW ? "SQLite" : "the store");
                rc = 1;
            } else if (b != IDB_VM_DONE) {
                fprintf(err, "ingotdb: verify: %s: %s\n", t, idb_sql_conn_errmsg(c));
                rc = 1;
            }
            break;
        }
        row++;
        for (int i = 0; i < sqlite3_column_count(st) && !rc; i++) {
            if (!same_value(st, i, idb_sql_column_value(p, i))) {
                fprintf(out, "%s row %lld column %s differs\n", t, row,
                        i ? sqlite3_column_name(st, i) : "rowid");
                rc = 1;
            }
        }
    }
    if (!rc)
        fprintf(out, "verified %s: %lld rows match\n", t, row);
    idb_sql_prep_finalize(p);
    sqlite3_finalize(st);
    free(q);
    return rc;
}

static int find(const objs *o, const char *name)
{
    for (int i = 0; i < o->n; i++)
        if (strcasecmp(o->name[i], name) == 0)
            return i;
    return -1;
}

int idb_cli_verify_schema(int argc, char **argv, FILE *out, FILE *err)
{
    sqlite3 *s;
    idb *db;
    idb_sql_conn *c;
    objs a = {0}, b = {0};
    char vtab[256], *report = NULL;
    idb_txn *t = NULL;
    int bad = 0, rc = 1;

    if (argc != 5)
        return schema_usage(err, "verify-against-sqlite");
    if (open_pair(argv[3], argv[4], 0, &s, &db, &c, err))
        goto done;
    sqlite_objs(s, &a, vtab, sizeof vtab);
    if (vtab[0]) {
        fprintf(out, "%s: virtual tables are not verified yet\n", vtab);
        bad = 1;
    }
    if (idb_begin(db, IDB_READ, &t) != 0)
        goto done;
    idb_sql_schema_rows(t, engine_obj, &b);
    for (int i = 0; i < a.n; i++) {
        int k = strcmp(a.type[i], "shadow") == 0 ? -2 : find(&b, a.name[i]);
        if (k == -1) {
            fprintf(out, "%s %s: missing in the store\n", a.type[i], a.name[i]);
            bad = 1;
        } else if (k >= 0 && strcmp(a.sql[i], b.sql[k]) != 0) {
            fprintf(out, "%s %s: CREATE text differs\n", a.type[i], a.name[i]);
            bad = 1;
        }
    }
    for (int k = 0; k < b.n; k++) {
        if (find(&a, b.name[k]) < 0) {
            fprintf(out, "%s %s: not in SQLite\n", b.type[k], b.name[k]);
            bad = 1;
        }
    }
    for (int i = 0; i < a.n; i++) {
        uint64_t id;
        int64_t want, have;
        if (strcmp(a.type[i], "table") != 0 || find(&b, a.name[i]) < 0)
            continue;
        want = sqlite_seq(s, a.name[i]);
        have = engine_seq(t, a.name[i], &id);
        if (want != have && (want || id)) {
            fprintf(out, "%s: AUTOINCREMENT counter %lld, the store has %lld\n", a.name[i],
                    (long long)want, (long long)have);
            bad = 1;
        }
    }
    idb_rollback(t);
    t = NULL;
    for (int i = 0; i < a.n; i++)
        if (strcmp(a.type[i], "table") == 0 && find(&b, a.name[i]) >= 0)
            bad |= verify_rows(s, c, a.name[i], out, err);
    if ((report = malloc(1u << 16)) != NULL && idb_check(argv[4], IDB_CHECK_DEEP, report, 1u << 16) != 0) {
        fprintf(out, "check --deep:\n%s", report);
        bad = 1;
    }
    fprintf(out, "%s\n", bad ? "verify: differences found" : "verify: ok");
    rc = bad;
done:
    if (t)
        idb_rollback(t);
    free(report);
    objs_free(&a);
    objs_free(&b);
    close_pair(s, db, c);
    return rc;
}
