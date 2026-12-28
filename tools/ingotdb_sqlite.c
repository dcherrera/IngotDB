/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb_sqlite.c
 * @brief Implementation of import-sqlite and verify-against-sqlite (spec §15.1 steps 2-3):
 *        copy a SQLite database's tables into a store, then compare them row for row.
 *
 * @status Complete for typed tables: declared types map to IDB_INT / REAL / TEXT / BLOB by
 *         SQLite's affinity rules (NUMERIC to INT); a value of another storage class is refused
 *         with its table, row and column. Plain indexes (PRAGMA index_list origin "c" or "u")
 *         are created; partial and expression indexes are skipped with a note.
 * @issues None
 * @todo None
 *
 * Mapping: the primary key columns come first, in key order; a table with no declared key, or
 * an INTEGER PRIMARY KEY, is keyed by the rowid (an IDB_KEY_AUTO int column named after the
 * rowid alias, or "rowid"). NOT NULL carries over; a default that is a plain literal carries
 * over. Rows are copied in key order, 1,000 per write transaction.
 */
#include "ingotdb_cli.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ingotdb.h"
#include "sqlite3.h"

#define MAXC 256
#define BATCH 1000

typedef struct {
    char *name[MAXC];
    int type[MAXC];
    int notnull[MAXC];
    char *dflt[MAXC];
    int pk[MAXC];        /* 1-based key position, 0 = not in the key */
    int n;
    int order[MAXC];     /* store column i = SQLite column order[i] */
    int nkey;
    int rowid;           /* keyed by the rowid (order[0] = -1 when it is not a column) */
} tinfo;

static void tinfo_free(tinfo *t)
{
    for (int i = 0; i < t->n; i++) {
        free(t->name[i]);
        free(t->dflt[i]);
    }
    memset(t, 0, sizeof(*t));
}

/* SQLite's affinity rules (datatype3 §3.1), NUMERIC kept as INT. */
static int affinity(const char *decl)
{
    char up[128];
    size_t n = 0;

    for (; decl && decl[n] && n + 1 < sizeof up; n++)
        up[n] = (char)(decl[n] >= 'a' && decl[n] <= 'z' ? decl[n] - 32 : decl[n]);
    up[n] = 0;
    if (strstr(up, "INT"))
        return IDB_INT;
    if (strstr(up, "CHAR") || strstr(up, "CLOB") || strstr(up, "TEXT"))
        return IDB_TEXT;
    if (n == 0 || strstr(up, "BLOB"))
        return IDB_BLOB;
    if (strstr(up, "REAL") || strstr(up, "FLOA") || strstr(up, "DOUB"))
        return IDB_REAL;
    return IDB_INT;
}

static char *dup_s(const unsigned char *s)
{
    size_t n = s ? strlen((const char *)s) : 0;
    char *d = s ? malloc(n + 1) : NULL;

    if (d)
        memcpy(d, s, n + 1);
    return d;
}

static int read_info(sqlite3 *s, const char *table, tinfo *t, FILE *err)
{
    char sql[512];
    sqlite3_stmt *st = NULL;
    int npk = 0, k = 0;

    memset(t, 0, sizeof(*t));
    snprintf(sql, sizeof sql, "SELECT name, type, \"notnull\", dflt_value, pk FROM "
                              "pragma_table_info(?1)");
    if (sqlite3_prepare_v2(s, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
    while (sqlite3_step(st) == SQLITE_ROW && t->n < MAXC) {
        int i = t->n++;

        t->name[i] = dup_s(sqlite3_column_text(st, 0));
        t->type[i] = affinity((const char *)sqlite3_column_text(st, 1));
        t->notnull[i] = sqlite3_column_int(st, 2);
        t->dflt[i] = dup_s(sqlite3_column_text(st, 3));
        t->pk[i] = sqlite3_column_int(st, 4);
        npk += t->pk[i] > 0;
    }
    sqlite3_finalize(st);
    if (t->n == 0) {
        fprintf(err, "ingotdb: %s: no such table\n", table);
        return -1;
    }
    if (npk == 1) { /* an INTEGER PRIMARY KEY is the rowid */
        for (int i = 0; i < t->n; i++) {
            if (t->pk[i] == 1 && t->type[i] == IDB_INT)
                t->rowid = 1;
        }
    }
    if (npk == 0) {
        t->rowid = 1;
        t->order[k++] = -1;
    }
    for (int p = 1; p <= npk; p++) {
        for (int i = 0; i < t->n; i++) {
            if (t->pk[i] == p)
                t->order[k++] = i;
        }
    }
    t->nkey = npk ? npk : 1;
    for (int i = 0; i < t->n; i++) {
        if (t->pk[i] == 0)
            t->order[k++] = i;
    }
    return 0;
}

static int ncols(const tinfo *t)
{
    return t->n + (t->order[0] == -1);
}

/* A plain literal default: a number, 'text' or NULL. */
static int literal(const char *d, int type, idb_val *v, char *buf, size_t cap)
{
    size_t n = d ? strlen(d) : 0;
    char *end;

    memset(v, 0, sizeof(*v));
    if (!d || strcasecmp(d, "NULL") == 0)
        return 0;
    if (type == IDB_TEXT && n >= 2 && d[0] == '\'' && d[n - 1] == '\'' && n - 2 < cap &&
        !memchr(d + 1, '\'', n - 2)) {
        memcpy(buf, d + 1, n - 2);
        *v = (idb_val){.type = IDB_TEXT, .p = buf, .len = n - 2};
        return 0;
    }
    if (type == IDB_INT) {
        long long x = strtoll(d, &end, 10);

        if (*end == 0) {
            *v = (idb_val){.type = IDB_INT, .i = x};
            return 0;
        }
    }
    if (type == IDB_REAL) {
        double x = strtod(d, &end);

        if (*end == 0) {
            *v = (idb_val){.type = IDB_REAL, .r = x};
            return 0;
        }
    }
    return -1;
}

static int create_table(idb *db, const char *table, tinfo *t, FILE *err)
{
    idb_col_def cols[MAXC + 1];
    char dbuf[MAXC][128];
    idb_table_def def = {.name = table, .cols = cols, .ncols = ncols(t), .nkey = t->nkey,
                         .flags = t->rowid ? IDB_KEY_AUTO : 0};
    int rc;

    memset(cols, 0, sizeof cols);
    for (int i = 0; i < def.ncols; i++) {
        int c = t->order[i];

        if (c < 0) {
            cols[i] = (idb_col_def){.name = "rowid", .type = IDB_INT};
            continue;
        }
        cols[i].name = t->name[c];
        cols[i].type = t->type[c];
        cols[i].flags = t->notnull[c] && i >= t->nkey ? IDB_COL_NOT_NULL : 0;
        if (literal(t->dflt[c], t->type[c], &cols[i].dflt, dbuf[c], sizeof dbuf[c]) != 0)
            fprintf(err, "ingotdb: %s.%s: default %s is not a literal: none kept\n", table,
                    t->name[c], t->dflt[c]);
    }
    rc = idb_table_create(db, &def);
    if (rc)
        fprintf(err, "ingotdb: create %s: %s\n", table, idb_error_name(rc));
    return rc;
}

/* Append to sql[0..cap) at *n (stops, still NUL-terminated, when full). */
static void app(char *sql, size_t cap, size_t *n, const char *a, const char *b, const char *c)
{
    int k = *n < cap ? snprintf(sql + *n, cap - *n, "%s%s%s", a, b, c) : 0;

    if (k > 0)
        *n = *n + (size_t)k < cap ? *n + (size_t)k : cap;
}

/* "SELECT <rowid,> c1, c2 ... FROM t ORDER BY <key>" in store column order. */
static void select_sql(const char *table, const tinfo *t, char *sql, size_t cap)
{
    size_t n = 0;

    sql[0] = 0;
    app(sql, cap, &n, "SELECT ", "", "");
    for (int i = 0; i < ncols(t); i++) {
        int c = t->order[i];

        app(sql, cap, &n, i ? ", \"" : "\"", c < 0 ? "rowid" : t->name[c], "\"");
    }
    app(sql, cap, &n, " FROM \"", table, "\" ORDER BY ");
    for (int i = 0; i < t->nkey; i++) {
        int c = t->order[i];

        app(sql, cap, &n, i ? ", \"" : "\"", c < 0 ? "rowid" : t->name[c], "\"");
    }
}

/* Column i of a SQLite row as an idb_val of store type `want`. @return 0 or -1 (wrong class) */
static int to_val(sqlite3_stmt *st, int i, int want, idb_val *v)
{
    int cls = sqlite3_column_type(st, i);

    memset(v, 0, sizeof(*v));
    switch (cls) {
    case SQLITE_NULL:
        return 0;
    case SQLITE_INTEGER:
        *v = (idb_val){.type = IDB_INT, .i = sqlite3_column_int64(st, i)};
        break;
    case SQLITE_FLOAT:
        *v = (idb_val){.type = IDB_REAL, .r = sqlite3_column_double(st, i)};
        break;
    case SQLITE_TEXT:
        v->type = IDB_TEXT;
        v->p = sqlite3_column_text(st, i);
        v->len = (size_t)sqlite3_column_bytes(st, i);
        break;
    default:
        v->type = IDB_BLOB;
        v->p = sqlite3_column_blob(st, i);
        v->len = (size_t)sqlite3_column_bytes(st, i);
        break;
    }
    return v->type == want ? 0 : -1;
}

static const char *type_name(int t)
{
    static const char *const n[] = {"NULL", "int", "real", "text", "blob"};

    return t >= 0 && t <= 4 ? n[t] : "?";
}

static int copy_rows(sqlite3 *s, idb *db, const char *table, const tinfo *t, FILE *out,
                     FILE *err)
{
    char sql[8192];
    sqlite3_stmt *st = NULL;
    idb_val row[MAXC + 1];
    idb_txn *tx = NULL;
    long long n = 0;
    int rc = 0, nc = ncols(t);

    select_sql(table, t, sql, sizeof sql);
    if (sqlite3_prepare_v2(s, sql, -1, &st, NULL) != SQLITE_OK) {
        fprintf(err, "ingotdb: %s: %s\n", table, sqlite3_errmsg(s));
        return -1;
    }
    while (rc == 0 && sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < nc && rc == 0; i++) {
            int want = t->order[i] < 0 ? IDB_INT : t->type[t->order[i]];

            if (to_val(st, i, want, &row[i]) != 0) {
                fprintf(err, "ingotdb: %s row %lld column %s: a %s value in a %s column\n",
                        table, n + 1, t->order[i] < 0 ? "rowid" : t->name[t->order[i]],
                        type_name(row[i].type), type_name(want));
                rc = IDB_ETYPE;
            }
        }
        if (rc == 0 && !tx)
            rc = idb_begin(db, IDB_WRITE, &tx);
        if (rc == 0)
            rc = idb_put(tx, table, row, nc);
        if (rc == 0 && ++n % BATCH == 0) {
            rc = idb_commit(tx, NULL);
            tx = NULL;
        }
    }
    sqlite3_finalize(st);
    if (tx)
        rc = rc ? (idb_rollback(tx), rc) : idb_commit(tx, NULL);
    if (rc)
        fprintf(err, "ingotdb: import %s: %s\n", table, idb_error_name(rc));
    else
        fprintf(out, "imported %s: %lld rows\n", table, n);
    return rc;
}

static int copy_indexes(sqlite3 *s, idb *db, const char *table, FILE *out, FILE *err)
{
    sqlite3_stmt *il = NULL, *ii = NULL;
    int rc = 0;

    if (sqlite3_prepare_v2(s, "SELECT name, \"unique\", origin, partial FROM pragma_index_list(?1)",
                           -1, &il, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(s, "SELECT name FROM pragma_index_info(?1) ORDER BY seqno", -1, &ii,
                           NULL) != SQLITE_OK) {
        sqlite3_finalize(il);
        return -1;
    }
    sqlite3_bind_text(il, 1, table, -1, SQLITE_STATIC);
    while (rc == 0 && sqlite3_step(il) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(il, 0);
        const char *origin = (const char *)sqlite3_column_text(il, 2);
        char *cols[MAXC];
        int n = 0, expr = 0;

        if (strcmp(origin, "pk") == 0)
            continue; /* the primary key itself */
        if (sqlite3_column_int(il, 3)) {
            fprintf(err, "ingotdb: %s: partial index %s skipped\n", table, name);
            continue;
        }
        sqlite3_reset(ii);
        sqlite3_bind_text(ii, 1, name, -1, SQLITE_TRANSIENT);
        while (sqlite3_step(ii) == SQLITE_ROW && n < MAXC) {
            const unsigned char *c = sqlite3_column_text(ii, 0);

            expr |= c == NULL;
            cols[n++] = dup_s(c ? c : (const unsigned char *)"");
        }
        if (expr) {
            fprintf(err, "ingotdb: %s: expression index %s skipped\n", table, name);
        } else {
            rc = idb_index_create(db, table, name, (const char *const *)cols, n,
                                  sqlite3_column_int(il, 1));
            if (rc)
                fprintf(err, "ingotdb: index %s: %s\n", name, idb_error_name(rc));
            else
                fprintf(out, "imported index %s\n", name);
        }
        for (int i = 0; i < n; i++)
            free(cols[i]);
    }
    sqlite3_finalize(il);
    sqlite3_finalize(ii);
    return rc;
}

/* The tables to work on: argv[4..] or every table of the database. */
static int table_list(sqlite3 *s, int argc, char **argv, char ***out, int *n)
{
    sqlite3_stmt *st = NULL;
    char **v = calloc((size_t)(argc > 4 ? argc : 1) + 256, sizeof(*v));
    int k = 0;

    if (!v)
        return -1;
    for (int i = 4; i < argc; i++)
        v[k++] = dup_s((const unsigned char *)argv[i]);
    if (argc <= 4 &&
        sqlite3_prepare_v2(s, "SELECT name FROM sqlite_schema WHERE type = 'table' AND name NOT "
                              "LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY name",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW && k < 256)
            v[k++] = dup_s(sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    *out = v;
    *n = k;
    return 0;
}

static void free_list(char **v, int n)
{
    for (int i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

static int open_both(char **argv, uint32_t flags, sqlite3 **s, idb **db, FILE *err)
{
    idb_opts o = {.flags = flags};
    char msg[256] = "";
    int rc;

    if (sqlite3_open_v2(argv[2], s, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        fprintf(err, "ingotdb: %s: %s\n", argv[2], sqlite3_errmsg(*s));
        sqlite3_close(*s);
        return -1;
    }
    rc = idb_open(argv[3], &o, db, msg, sizeof msg);
    if (rc) {
        fprintf(err, "ingotdb: %s: %s\n", argv[3], msg[0] ? msg : idb_error_name(rc));
        sqlite3_close(*s);
        return -1;
    }
    return 0;
}

int idb_cli_import_sqlite(int argc, char **argv, FILE *out, FILE *err)
{
    sqlite3 *s = NULL;
    idb *db = NULL;
    char **tables = NULL;
    int n = 0, rc = 0;

    if (argc >= 3 && strcmp(argv[2], "--schema") == 0)
        return idb_cli_import_schema(argc, argv, out, err);
    if (argc < 4) {
        fprintf(err, "usage: ingotdb import-sqlite <sqlite db> <store> [table...]\n");
        return 2;
    }
    if (open_both(argv, IDB_OPEN_CREATE, &s, &db, err))
        return 1;
    rc = table_list(s, argc, argv, &tables, &n);
    for (int i = 0; rc == 0 && i < n; i++) {
        tinfo t;

        rc = read_info(s, tables[i], &t, err);
        if (rc == 0)
            rc = create_table(db, tables[i], &t, err);
        if (rc == 0)
            rc = copy_rows(s, db, tables[i], &t, out, err);
        if (rc == 0)
            rc = copy_indexes(s, db, tables[i], out, err);
        tinfo_free(&t);
    }
    free_list(tables, n);
    idb_close(db);
    sqlite3_close(s);
    return rc ? 1 : 0;
}

/* ---- verify ---- */

static int same(const idb_val *a, const idb_val *b)
{
    if (a->type != b->type)
        return 0;
    switch (a->type) {
    case IDB_NULL:
        return 1;
    case IDB_INT:
        return a->i == b->i;
    case IDB_REAL:
        return memcmp(&a->r, &b->r, sizeof a->r) == 0;
    default:
        return a->len == b->len && (a->len == 0 || memcmp(a->p, b->p, a->len) == 0);
    }
}

static int verify_table(sqlite3 *s, idb *db, const char *table, FILE *out, FILE *err)
{
    char sql[8192];
    sqlite3_stmt *st = NULL;
    idb_range r = {.table = table};
    idb_iter *it = NULL;
    idb_txn *tx = NULL;
    idb_val got[MAXC + 1], want[MAXC + 1];
    long long n = 0;
    tinfo t;
    int rc = read_info(s, table, &t, err), nc, bad = 0;

    if (rc)
        return 1;
    nc = ncols(&t);
    select_sql(table, &t, sql, sizeof sql);
    rc = sqlite3_prepare_v2(s, sql, -1, &st, NULL) == SQLITE_OK ? 0 : -1;
    if (rc == 0)
        rc = idb_begin(db, IDB_READ, &tx);
    if (rc == 0)
        rc = idb_scan(tx, &r, &it);
    while (rc == 0 && !bad) {
        int a = sqlite3_step(st) == SQLITE_ROW, b = idb_iter_next(it, got, nc);

        if (b < 0) {
            rc = b;
            break;
        }
        if (!a || !b) {
            bad = a != b;
            if (bad)
                fprintf(err, "ingotdb: %s: %s has more rows (after %lld)\n", table,
                        a ? "SQLite" : "the store", n);
            break;
        }
        n++;
        for (int i = 0; i < nc && !bad; i++) {
            int wtype = t.order[i] < 0 ? IDB_INT : t.type[t.order[i]];

            if (to_val(st, i, wtype, &want[i]) != 0 && want[i].type != IDB_NULL)
                want[i].type = -1; /* a class the store could not hold */
            if (!same(&got[i], &want[i])) {
                bad = 1;
                fprintf(err, "ingotdb: %s row %lld column %s differs\n", table, n,
                        t.order[i] < 0 ? "rowid" : t.name[t.order[i]]);
            }
        }
    }
    idb_iter_free(it);
    idb_rollback(tx);
    sqlite3_finalize(st);
    tinfo_free(&t);
    if (rc) {
        fprintf(err, "ingotdb: verify %s: %s\n", table, rc < -1 ? idb_error_name(rc) : "SQL");
        return 1;
    }
    if (!bad)
        fprintf(out, "verified %s: %lld rows match\n", table, n);
    return bad;
}

int idb_cli_verify_sqlite(int argc, char **argv, FILE *out, FILE *err)
{
    sqlite3 *s = NULL;
    idb *db = NULL;
    char **tables = NULL;
    int n = 0, bad = 0;

    if (argc >= 3 && strcmp(argv[2], "--schema") == 0)
        return idb_cli_verify_schema(argc, argv, out, err);
    if (argc < 4) {
        fprintf(err, "usage: ingotdb verify-against-sqlite <sqlite db> <store> [table...]\n");
        return 2;
    }
    if (open_both(argv, IDB_OPEN_READONLY, &s, &db, err))
        return 1;
    if (table_list(s, argc, argv, &tables, &n) != 0)
        bad = 1;
    for (int i = 0; i < n; i++)
        bad |= verify_table(s, db, tables[i], out, err);
    free_list(tables, n);
    idb_close(db);
    sqlite3_close(s);
    return bad ? 1 : 0;
}
