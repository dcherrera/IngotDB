/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_be_sqlite.c
 * @brief The oracle backend: the pinned SQLite 3.54.0 amalgamation behind the diff vtable, its
 *        pinned clock, the macOS WAL default, the SQL-function perturbations, and its dump.
 *
 * @status Active
 * @issues Expression columns of an index are not dumped (named key columns and rowid are).
 * @todo None
 *
 * Clock (spec §26.2): 'now' reaches SQLite only through the VFS's xCurrentTime(Int64), so a
 * wrapper VFS registered as the default returns the corpus's recorded time; no patch to the
 * amalgamation. The dump (spec §26.2, "after every transaction") reads through a second,
 * read-only connection on the same file, so it never changes the replayed connection's state;
 * in-memory and temp databases are dumped through the connection itself.
 */
#include "diff_backend.h"
#include "diff_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sqlite3.h"

typedef struct {
    diff_conn base;
    sqlite3 *db;
    char *path;
    int sync_explicit; /* the corpus set synchronous itself: the platform default is not applied */
    int nstmt, closed; /* live statements; closed: free when the last one is finalized */
} sq_conn;

typedef struct {
    diff_stmt base;
    sqlite3_stmt *st;
} sq_stmt;

typedef struct {
    unsigned perturb;
    int platform_darwin;
} sq_ctx;

/* Case-insensitive (ASCII) substring search; strcasestr is not in C11 or POSIX. */
static const char *ci_find(const char *hay, const char *needle)
{
    size_t n = strlen(needle);

    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0)
            return hay;
    return NULL;
}

/* ---- pinned clock ---------------------------------------------------------------------- */

static sqlite3_vfs *pin_orig;
static sqlite3_vfs pin_vfs;
static int64_t pin_now_ms;

static int pin_time64(sqlite3_vfs *vfs, sqlite3_int64 *out)
{
    (void)vfs;
    if (!pin_now_ms)
        return pin_orig->xCurrentTimeInt64(pin_orig, out);
    *out = (sqlite3_int64)(pin_now_ms + 210866760000000LL); /* unix ms -> julian-day ms */
    return SQLITE_OK;
}

static int pin_time(sqlite3_vfs *vfs, double *out)
{
    sqlite3_int64 t;
    int rc = pin_time64(vfs, &t);
    *out = (double)t / 86400000.0;
    return rc;
}

int diff_be_sqlite_pin_clock(int64_t now_ms)
{
    if (!pin_orig) {
        sqlite3_initialize();
        pin_orig = sqlite3_vfs_find(NULL);
        if (!pin_orig || pin_orig->iVersion < 2 || !pin_orig->xCurrentTimeInt64)
            return -1;
        pin_vfs = *pin_orig;
        pin_vfs.zName = "idb-difftest-pinned";
        pin_vfs.xCurrentTime = pin_time;
        pin_vfs.xCurrentTimeInt64 = pin_time64;
        if (sqlite3_vfs_register(&pin_vfs, 1) != SQLITE_OK)
            return -1;
    }
    pin_now_ms = now_ms;
    return 0;
}

/* ---- SQL-function perturbations (spec §26.5.1) ----------------------------------------- */

/* LIKE with % and _ and an optional escape, but byte-exact (case-sensitive). */
static int like_cs_match(const unsigned char *p, const unsigned char *s, int esc)
{
    while (*p) {
        if (*p == '%') {
            while (*p == '%')
                p++;
            if (!*p)
                return 1;
            for (; *s; s++)
                if (like_cs_match(p, s, esc))
                    return 1;
            return 0;
        }
        if (!*s)
            return 0;
        if (esc && *p == esc && p[1]) {
            p++;
            if (*p != *s)
                return 0;
        } else if (*p != '_' && *p != *s) {
            return 0;
        }
        p++;
        s++;
    }
    return *s == 0;
}

static void fn_like_cs(sqlite3_context *cx, int argc, sqlite3_value **argv)
{
    const unsigned char *pat = sqlite3_value_text(argv[0]);
    const unsigned char *str = sqlite3_value_text(argv[1]);
    int esc = 0;

    if (argc == 3) {
        const unsigned char *e = sqlite3_value_text(argv[2]);
        esc = e ? e[0] : 0;
    }
    if (!pat || !str) {
        sqlite3_result_null(cx);
        return;
    }
    sqlite3_result_int(cx, like_cs_match(pat, str, esc));
}

static void fn_lower_id(sqlite3_context *cx, int argc, sqlite3_value **argv)
{
    (void)argc;
    sqlite3_result_value(cx, argv[0]);
}

static void fn_coalesce_first(sqlite3_context *cx, int argc, sqlite3_value **argv)
{
    if (argc > 0)
        sqlite3_result_value(cx, argv[0]);
    else
        sqlite3_result_null(cx);
}

static void install_perturbations(sqlite3 *db, unsigned perturb)
{
    int f = SQLITE_UTF8 | SQLITE_DETERMINISTIC;

    if (perturb & DIFF_SQ_LIKE_CS) {
        sqlite3_create_function(db, "like", 2, f, NULL, fn_like_cs, NULL, NULL);
        sqlite3_create_function(db, "like", 3, f, NULL, fn_like_cs, NULL, NULL);
    }
    if (perturb & DIFF_SQ_LOWER_ID)
        sqlite3_create_function(db, "lower", 1, f, NULL, fn_lower_id, NULL, NULL);
    if (perturb & DIFF_SQ_COALESCE_FIRST)
        sqlite3_create_function(db, "coalesce", -1, f, NULL, fn_coalesce_first, NULL, NULL);
}

/* ---- connections and statements -------------------------------------------------------- */

static int sq_open(diff_backend *be, const char *path, int flags, diff_conn **out)
{
    sq_ctx *cx = be->ctx;
    sq_conn *c = calloc(1, sizeof *c);

    if (!c)
        return SQLITE_NOMEM;
    c->base.be = be;
    c->path = strdup(path);
    int rc = sqlite3_open_v2(path, &c->db, flags ? flags : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                             NULL);
    if (c->db)
        install_perturbations(c->db, cx->perturb);
    *out = &c->base;
    return rc;
}

static void sq_conn_free(sq_conn *c)
{
    free(c->path);
    free(c);
}

static int sq_close(diff_conn *dc, int v2)
{
    sq_conn *c = (sq_conn *)dc;
    int rc = v2 ? sqlite3_close_v2(c->db) : sqlite3_close(c->db);

    if (rc == SQLITE_OK) {
        c->closed = 1;
        if (c->nstmt == 0)
            sq_conn_free(c);
    }
    return rc;
}

/* macOS's system SQLite sets synchronous=NORMAL when a connection switches to WAL (spec §31.2):
 * applied after the corpus's own journal_mode change unless the corpus set synchronous itself. */
static void apply_platform(sq_conn *c, const char *sql)
{
    sq_ctx *cx = c->base.be->ctx;

    if (!cx->platform_darwin || c->sync_explicit || !sql)
        return;
    if (ci_find(sql, "synchronous")) {
        c->sync_explicit = 1;
        return;
    }
    if (ci_find(sql, "journal_mode") && ci_find(sql, "wal"))
        sqlite3_exec(c->db, "PRAGMA synchronous=1", NULL, NULL, NULL);
}

static int sq_prepare(diff_conn *dc, const char *sql, size_t n, diff_stmt **out, size_t *used)
{
    sq_conn *c = (sq_conn *)dc;
    sqlite3_stmt *st = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2(c->db, sql, (int)n, &st, &tail);

    *used = tail ? (size_t)(tail - sql) : n;
    *out = NULL;
    if (!st)
        return rc;
    sq_stmt *s = calloc(1, sizeof *s);
    if (!s) {
        sqlite3_finalize(st);
        return SQLITE_NOMEM;
    }
    s->base.conn = dc;
    s->st = st;
    c->nstmt++;
    *out = &s->base;
    return rc;
}

static int sq_bind(diff_stmt *ds, int idx, const diff_value *v)
{
    sqlite3_stmt *st = ((sq_stmt *)ds)->st;

    switch (v->cls) {
    case DV_NULL: return sqlite3_bind_null(st, idx);
    case DV_INT: return sqlite3_bind_int64(st, idx, v->i);
    case DV_REAL: return sqlite3_bind_double(st, idx, v->r);
    case DV_TEXT: return sqlite3_bind_text64(st, idx, v->p, v->n, SQLITE_TRANSIENT, SQLITE_UTF8);
    default: return sqlite3_bind_blob64(st, idx, v->p ? v->p : "", v->n, SQLITE_TRANSIENT);
    }
}

static int sq_bind_index(diff_stmt *ds, const char *name)
{
    return sqlite3_bind_parameter_index(((sq_stmt *)ds)->st, name);
}

static int sq_step(diff_stmt *ds)
{
    sq_stmt *s = (sq_stmt *)ds;
    int rc = sqlite3_step(s->st);

    apply_platform((sq_conn *)ds->conn, sqlite3_sql(s->st));
    return rc;
}

static int sq_reset(diff_stmt *ds) { return sqlite3_reset(((sq_stmt *)ds)->st); }
static int sq_clear(diff_stmt *ds) { return sqlite3_clear_bindings(((sq_stmt *)ds)->st); }

static int sq_finalize(diff_stmt *ds)
{
    sq_stmt *s = (sq_stmt *)ds;
    sq_conn *c = (sq_conn *)ds->conn;
    int rc = sqlite3_finalize(s->st);

    free(s);
    if (--c->nstmt == 0 && c->closed)
        sq_conn_free(c);
    return rc;
}

static int sq_col_count(diff_stmt *ds) { return sqlite3_column_count(((sq_stmt *)ds)->st); }

static int sq_col(diff_stmt *ds, int i, diff_value *v)
{
    sqlite3_stmt *st = ((sq_stmt *)ds)->st;

    memset(v, 0, sizeof *v);
    v->cls = sqlite3_column_type(st, i);
    switch (v->cls) {
    case DV_INT: v->i = sqlite3_column_int64(st, i); break;
    case DV_REAL: v->r = sqlite3_column_double(st, i); break;
    case DV_TEXT:
        v->p = (const char *)sqlite3_column_text(st, i);
        v->n = (size_t)sqlite3_column_bytes(st, i);
        break;
    case DV_BLOB:
        v->p = sqlite3_column_blob(st, i);
        v->n = (size_t)sqlite3_column_bytes(st, i);
        break;
    default: break;
    }
    return 0;
}

static const char *sq_col_name(diff_stmt *ds, int i)
{
    return sqlite3_column_name(((sq_stmt *)ds)->st, i);
}

static int sq_readonly(diff_stmt *ds) { return sqlite3_stmt_readonly(((sq_stmt *)ds)->st); }

static int sq_exec(diff_conn *dc, const char *sql)
{
    sq_conn *c = (sq_conn *)dc;
    int rc = sqlite3_exec(c->db, sql, NULL, NULL, NULL);

    apply_platform(c, sql);
    return rc;
}

static int64_t sq_changes(diff_conn *dc) { return sqlite3_changes64(((sq_conn *)dc)->db); }
static int64_t sq_last_rowid(diff_conn *dc) { return sqlite3_last_insert_rowid(((sq_conn *)dc)->db); }
static int sq_errcode(diff_conn *dc) { return sqlite3_extended_errcode(((sq_conn *)dc)->db); }
static const char *sq_errmsg(diff_conn *dc) { return sqlite3_errmsg(((sq_conn *)dc)->db); }
static int sq_autocommit(diff_conn *dc) { return sqlite3_get_autocommit(((sq_conn *)dc)->db); }

/* ---- dump ------------------------------------------------------------------------------ */

/* One "<tag>\t<name>\t<v>\t<v>..." line per result row of sql (errors become one line too). */
static void dump_query(sqlite3 *db, dbuf *b, const char *tag, const char *name, const char *sql)
{
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);

    while (rc == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW) {
        dbuf_printf(b, "%s\t", tag);
        diff_escape(b, name, strlen(name));
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            diff_value v;
            sq_stmt s = {{NULL}, st};
            sq_col(&s.base, i, &v);
            dbuf_puts(b, "\t");
            diff_value_put(b, &v);
        }
        dbuf_puts(b, "\n");
    }
    if (rc != SQLITE_DONE) {
        dbuf_printf(b, "%s\t", tag);
        diff_escape(b, name, strlen(name));
        dbuf_printf(b, "\terror\t%d\t", rc);
        const char *m = sqlite3_errmsg(db);
        diff_escape(b, m, strlen(m));
        dbuf_puts(b, "\n");
    }
    sqlite3_finalize(st);
}

/* The named key columns of index `idx` (and rowid), read through the index itself. */
static void dump_index(sqlite3 *db, dbuf *b, const char *idx, const char *tbl, const char *isql)
{
    char *q = sqlite3_mprintf("SELECT name FROM pragma_index_xinfo(%Q) WHERE key=1 AND cid>=0 "
                              "ORDER BY seqno", idx);
    sqlite3_stmt *st = NULL;
    dbuf cols = {0};

    if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            char *c = sqlite3_mprintf("%w", (const char *)sqlite3_column_text(st, 0));
            dbuf_printf(&cols, "\"%s\",", c);
            sqlite3_free(c);
        }
    }
    sqlite3_finalize(st);
    sqlite3_free(q);
    const char *where = NULL;
    for (const char *p = isql; p && (p = ci_find(p, " WHERE ")) != NULL; p++)
        where = p;
    char *sel = sqlite3_mprintf("SELECT %srowid FROM \"%w\" INDEXED BY \"%w\"%s", cols.p ? cols.p : "",
                                tbl, idx, where ? where : "");
    dump_query(db, b, "index", idx, sel);
    sqlite3_free(sel);
    dbuf_free(&cols);
}

/* An fts5 table's postings, through a temporary fts5vocab table (spec §26.2). */
static void dump_fts(sqlite3 *db, dbuf *b, const char *name)
{
    char *mk = sqlite3_mprintf("CREATE VIRTUAL TABLE temp.\"__idb_diff_vocab\" USING "
                               "fts5vocab(main, \"%w\", instance)", name);
    if (sqlite3_exec(db, mk, NULL, NULL, NULL) == SQLITE_OK) {
        dump_query(db, b, "fts", name, "SELECT term, doc, col, offset FROM temp.\"__idb_diff_vocab\" "
                                       "ORDER BY term, doc, col, offset");
        sqlite3_exec(db, "DROP TABLE temp.\"__idb_diff_vocab\"", NULL, NULL, NULL);
    } else {
        dbuf_puts(b, "fts\t");
        diff_escape(b, name, strlen(name));
        dbuf_puts(b, "\terror\tvocab\n");
    }
    sqlite3_free(mk);
}

static void dump_db(sqlite3 *db, dbuf *b)
{
    sqlite3_stmt *st = NULL;

    dump_query(db, b, "schema", "main", "SELECT type, name, tbl_name, sql FROM sqlite_schema "
                                        "ORDER BY type, name");
    dump_query(db, b, "pragma", "user_version", "PRAGMA user_version");
    if (sqlite3_prepare_v2(db, "SELECT l.name, l.type, ifnull(s.sql, '') FROM pragma_table_list l "
                               "LEFT JOIN sqlite_schema s ON s.name = l.name WHERE l.schema = 'main' "
                               "AND l.type IN ('table', 'virtual') AND l.name <> 'sqlite_schema' "
                               "ORDER BY l.name", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(st, 0);
            const char *type = (const char *)sqlite3_column_text(st, 1);
            const char *sql = (const char *)sqlite3_column_text(st, 2);
            char *q = sqlite3_mprintf("SELECT rowid, * FROM \"%w\" ORDER BY rowid", name);
            dump_query(db, b, "row", name, q);
            sqlite3_free(q);
            if (strcmp(type, "virtual") == 0 && ci_find(sql, "fts5"))
                dump_fts(db, b, name);
        }
    }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(db, "SELECT name, tbl_name, ifnull(sql, '') FROM sqlite_schema "
                               "WHERE type = 'index' ORDER BY name", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW)
            dump_index(db, b, (const char *)sqlite3_column_text(st, 0),
                       (const char *)sqlite3_column_text(st, 1), (const char *)sqlite3_column_text(st, 2));
    }
    sqlite3_finalize(st);
}

int diff_be_sqlite_dump_db(sqlite3 *conn, const char *path, char **out, size_t *len);

/* The dump of the database at path (committed state, through a read-only connection), or of
 * conn itself for in-memory and temporary databases. The ingotdb backends dump their shadow
 * with it. */
int diff_be_sqlite_dump_db(sqlite3 *conn, const char *path, char **out, size_t *len)
{
    sqlite3 *db = conn;
    sqlite3 *ro = NULL;
    dbuf b = {0};

    if (path && path[0] && strcmp(path, ":memory:") != 0 &&
        sqlite3_open_v2(path, &ro, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK)
        db = ro;
    dump_db(db, &b);
    if (ro)
        sqlite3_close_v2(ro);
    dbuf_put(&b, "", 0);
    *out = b.p;
    *len = b.n;
    return 0;
}

static int sq_dump(diff_conn *dc, char **out, size_t *len)
{
    sq_conn *c = (sq_conn *)dc;

    return diff_be_sqlite_dump_db(c->db, c->path, out, len);
}

static void sq_destroy(diff_backend *be)
{
    free(be->ctx);
    free(be);
}

diff_backend *diff_be_sqlite_new(const char *name, const diff_env *env, unsigned perturb)
{
    diff_backend *be = calloc(1, sizeof *be);
    sq_ctx *cx = calloc(1, sizeof *cx);

    if (!be || !cx || diff_be_sqlite_pin_clock(env->now_ms) != 0) {
        free(be);
        free(cx);
        return NULL;
    }
    cx->perturb = perturb;
    cx->platform_darwin = env->platform_darwin;
    *be = (diff_backend){
        .name = name, .ctx = cx, .open = sq_open, .close = sq_close, .prepare = sq_prepare,
        .bind = sq_bind, .bind_index = sq_bind_index, .step = sq_step, .reset = sq_reset,
        .clear = sq_clear, .finalize = sq_finalize, .col_count = sq_col_count, .col = sq_col,
        .col_name = sq_col_name, .readonly = sq_readonly, .exec = sq_exec, .changes = sq_changes,
        .last_rowid = sq_last_rowid, .errcode = sq_errcode, .errmsg = sq_errmsg,
        .autocommit = sq_autocommit, .dump = sq_dump, .destroy = sq_destroy,
    };
    return be;
}
