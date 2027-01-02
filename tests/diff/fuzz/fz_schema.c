/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_schema.c
 * @brief The fuzzer's schema: loaded from a .sql file or rebuilt from a store's corpora on
 *        SQLite, then read back from SQLite (tables, views, fts5 tables, columns, affinities,
 *        unique keys) so the generator knows what it may name.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * A store's schema comes from its corpora (the private tests/sqlcorpus/<store>/ of its repo):
 * every CREATE, ALTER and DROP the recorded program ran, replayed on an empty SQLite database in
 * recorded order (errors ignored: a test re-creates what exists). Only the schema leaves the
 * corpora; none of their rows.
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "diff_corpus.h"
#include "fz.h"
#include "sqlite3.h"

/* Case-insensitive substring (strcasestr is not C11 or POSIX). */
static const char *fz_icontains(const char *z, const char *w)
{
    size_t n = strlen(w);
    for (; z && *z; z++) {
        if (strncasecmp(z, w, n) == 0)
            return z;
    }
    return NULL;
}

static char *xdup(const char *z, size_t n)
{
    char *p = malloc(n + 1);
    if (!p)
        exit(2);
    memcpy(p, z, n);
    p[n] = 0;
    return p;
}

/* SQLite's affinity rules (sqlite3AffinityType). */
static int affinity(const char *t)
{
    char u[256];
    size_t n = 0;

    for (; t && *t && n + 1 < sizeof u; t++)
        u[n++] = (char)toupper((unsigned char)*t);
    u[n] = 0;
    if (strstr(u, "INT"))
        return FZ_AFF_INTEGER;
    if (strstr(u, "CHAR") || strstr(u, "CLOB") || strstr(u, "TEXT"))
        return FZ_AFF_TEXT;
    if (!n || strstr(u, "BLOB"))
        return FZ_AFF_BLOB;
    if (strstr(u, "REAL") || strstr(u, "FLOA") || strstr(u, "DOUB"))
        return FZ_AFF_REAL;
    return FZ_AFF_NUMERIC;
}

/* The first keyword of a statement, past spaces and comments. */
static const char *first_word(const char *z)
{
    for (;;) {
        while (*z && isspace((unsigned char)*z))
            z++;
        if (z[0] == '-' && z[1] == '-') {
            while (*z && *z != '\n')
                z++;
        } else if (z[0] == '/' && z[1] == '*') {
            const char *e = strstr(z + 2, "*/");
            z = e ? e + 2 : z + strlen(z);
        } else {
            return z;
        }
    }
}

static int is_ddl(const char *z)
{
    z = first_word(z);
    if (strncasecmp(z, "CREATE", 6) == 0) {
        const char *w = first_word(z + 6);
        return strncasecmp(w, "TEMP", 4) != 0; /* TEMP objects are per connection: not the store's */
    }
    return strncasecmp(z, "ALTER", 5) == 0 || strncasecmp(z, "DROP", 4) == 0;
}

/* Run every statement of sql on db; only DDL when ddl_only. Errors stop (strict) or are skipped. */
static int run_all(sqlite3 *db, const char *sql, int ddl_only, int strict, const char *what)
{
    const char *p = sql;

    while (p && *p) {
        sqlite3_stmt *st = NULL;
        const char *tail = NULL;
        int rc = sqlite3_prepare_v2(db, p, -1, &st, &tail);
        if (rc != SQLITE_OK) {
            if (strict) {
                fprintf(stderr, "%s: %s\n", what, sqlite3_errmsg(db));
                return -1;
            }
            return 0; /* the rest of this text is not parseable on its own */
        }
        if (st && (!ddl_only || is_ddl(sqlite3_sql(st)))) {
            while ((rc = sqlite3_step(st)) == SQLITE_ROW)
                ;
            if (rc != SQLITE_DONE && strict) {
                fprintf(stderr, "%s: %s\n", what, sqlite3_errmsg(db));
                sqlite3_finalize(st);
                return -1;
            }
        }
        sqlite3_finalize(st);
        p = tail;
    }
    return 0;
}

static int is_fts_shadow(sqlite3 *db, const char *name)
{
    static const char *const suf[] = {"_data", "_idx", "_content", "_docsize", "_config"};
    size_t n = strlen(name);

    for (size_t i = 0; i < sizeof suf / sizeof suf[0]; i++) {
        size_t k = strlen(suf[i]);
        if (n > k && strcmp(name + n - k, suf[i]) == 0) {
            char base[512];
            sqlite3_stmt *st = NULL;
            int hit = 0;
            snprintf(base, sizeof base, "%.*s", (int)(n - k), name);
            if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_schema WHERE type = 'table' AND name = ?1 AND "
                                       "sql LIKE 'CREATE VIRTUAL TABLE%'", -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, base, -1, SQLITE_TRANSIENT);
                hit = sqlite3_step(st) == SQLITE_ROW;
            }
            sqlite3_finalize(st);
            if (hit)
                return 1;
        }
    }
    return 0;
}

static void add_key(fz_tab *t, const int *cols, int n)
{
    if (n <= 0 || n > 8)
        return;
    for (int k = 0; k < t->nkey; k++) {
        if (t->keys[k].n == n && memcmp(t->keys[k].col, cols, (size_t)n * sizeof *cols) == 0)
            return;
    }
    fz_key *v = realloc(t->keys, (size_t)(t->nkey + 1) * sizeof *v);
    if (!v)
        exit(2);
    t->keys = v;
    t->keys[t->nkey].n = n;
    memcpy(t->keys[t->nkey].col, cols, (size_t)n * sizeof *cols);
    t->nkey++;
}

static void read_table(sqlite3 *db, fz_tab *t, const char *sql)
{
    sqlite3_stmt *st = NULL;
    int pk[8], npk = 0;

    if (sqlite3_prepare_v2(db, "SELECT name, type, \"notnull\", pk FROM pragma_table_info(?1)", -1, &st, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(st, 1, t->name, -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) {
            fz_col *v = realloc(t->cols, (size_t)(t->ncol + 1) * sizeof *v);
            if (!v)
                exit(2);
            t->cols = v;
            fz_col *c = &t->cols[t->ncol];
            const char *nm = (const char *)sqlite3_column_text(st, 0);
            c->name = xdup(nm ? nm : "", nm ? strlen(nm) : 0);
            c->aff = t->kind == FZ_FTS ? FZ_AFF_TEXT : affinity((const char *)sqlite3_column_text(st, 1));
            c->notnull = sqlite3_column_int(st, 2);
            c->pk = sqlite3_column_int(st, 3);
            if (c->pk > 0 && c->pk <= 8) {
                pk[c->pk - 1] = t->ncol;
                npk = c->pk > npk ? c->pk : npk;
            }
            t->ncol++;
        }
    }
    sqlite3_finalize(st);
    t->rowid = t->kind != FZ_VIEW && !(sql && fz_icontains(sql, "WITHOUT ROWID"));
    if (t->kind != FZ_TABLE)
        return;
    add_key(t, pk, npk);
    if (sqlite3_prepare_v2(db, "SELECT l.name, (SELECT group_concat(cid) FROM pragma_index_info(l.name)) FROM "
                               "pragma_index_list(?1) l WHERE l.\"unique\" AND NOT l.partial",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, t->name, -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *cids = (const char *)sqlite3_column_text(st, 1);
            int cols[8], n = 0, ok = 1;
            for (const char *p = cids; p && *p && n < 8;) {
                long v = strtol(p, (char **)&p, 10);
                if (v < 0)
                    ok = 0; /* rowid or an expression */
                cols[n++] = (int)v;
                if (*p == ',')
                    p++;
            }
            if (ok)
                add_key(t, cols, n);
        }
    }
    sqlite3_finalize(st);
}

/* Fill s->t (and s->ddl when take_ddl) from what db holds. */
static int read_back(fz_schema *s, sqlite3 *db, int take_ddl)
{
    sqlite3_stmt *st = NULL;

    if (sqlite3_prepare_v2(db, "SELECT type, name, sql FROM sqlite_schema WHERE sql IS NOT NULL AND name NOT LIKE "
                               "'sqlite_%' ORDER BY rowid", -1, &st, NULL) != SQLITE_OK)
        return -1;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *type = (const char *)sqlite3_column_text(st, 0);
        const char *name = (const char *)sqlite3_column_text(st, 1);
        const char *sql = (const char *)sqlite3_column_text(st, 2);
        int kind = 0;
        if (!type || !name || !sql || is_fts_shadow(db, name))
            continue;
        if (strcmp(type, "view") == 0)
            kind = FZ_VIEW;
        else if (strcmp(type, "table") == 0)
            kind = strncasecmp(sql, "CREATE VIRTUAL TABLE", 20) ? FZ_TABLE : fz_icontains(sql, "fts5") ? FZ_FTS : 0;
        if (take_ddl) {
            char **v = realloc(s->ddl, (size_t)(s->nddl + 1) * sizeof *v);
            if (!v)
                exit(2);
            s->ddl = v;
            s->ddl[s->nddl++] = xdup(sql, strlen(sql));
        }
        if (!kind)
            continue;
        fz_tab *v = realloc(s->t, (size_t)(s->nt + 1) * sizeof *v);
        if (!v)
            exit(2);
        s->t = v;
        fz_tab *t = &s->t[s->nt++];
        memset(t, 0, sizeof *t);
        t->name = xdup(name, strlen(name));
        t->kind = kind;
        read_table(db, t, sql);
        if (fz_icontains(sql, "REFERENCES"))
            s->fk = 1;
    }
    sqlite3_finalize(st);
    return 0;
}

int fz_schema_load_sql(fz_schema *s, const char *path)
{
    FILE *f = fopen(path, "r");
    dbuf text = {0};
    char buf[8192];
    size_t n;
    sqlite3 *db = NULL;
    const char *p;
    int rc = -1;

    memset(s, 0, sizeof *s);
    if (!f) {
        perror(path);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        dbuf_put(&text, buf, n);
    fclose(f);
    if (!text.p || sqlite3_open(":memory:", &db) != SQLITE_OK)
        goto out;
    const char *base = strrchr(path, '/');
    s->name = xdup(base ? base + 1 : path, strlen(base ? base + 1 : path));
    /* keep the file's statements as written (the file is the public schema) */
    for (p = text.p; p && *p;) {
        sqlite3_stmt *st = NULL;
        const char *tail = NULL;
        if (sqlite3_prepare_v2(db, p, -1, &st, &tail) != SQLITE_OK) {
            fprintf(stderr, "%s: %s\n", path, sqlite3_errmsg(db));
            goto out;
        }
        if (st) {
            int r;
            while ((r = sqlite3_step(st)) == SQLITE_ROW)
                ;
            if (r != SQLITE_DONE) {
                fprintf(stderr, "%s: %s\n", path, sqlite3_errmsg(db));
                sqlite3_finalize(st);
                goto out;
            }
            char **v = realloc(s->ddl, (size_t)(s->nddl + 1) * sizeof *v);
            if (!v)
                exit(2);
            s->ddl = v;
            const char *z = sqlite3_sql(st);
            s->ddl[s->nddl++] = xdup(first_word(z), strlen(first_word(z)));
            sqlite3_finalize(st);
        }
        p = tail;
    }
    rc = read_back(s, db, 0);
out:
    sqlite3_close(db);
    dbuf_free(&text);
    return rc;
}

int fz_schema_load_corpora(fz_schema *s, const char *name, char **paths, int n)
{
    sqlite3 *db = NULL;
    int rc = -1;

    memset(s, 0, sizeof *s);
    s->name = xdup(name, strlen(name));
    if (sqlite3_open(":memory:", &db) != SQLITE_OK)
        return -1;
    for (int i = 0; i < n; i++) {
        diff_corpus cp;
        if (diff_corpus_open(&cp, paths[i]) != 0) {
            fprintf(stderr, "%s: cannot read\n", paths[i]);
            goto out;
        }
        while (diff_corpus_next(&cp)) {
            size_t len;
            const char *k = cp.f[0];
            int field = strcmp(k, "exec") == 0 ? 4 : strcmp(k, "prep") == 0 ? 5 : -1;
            if (field < 0 || cp.nf <= field)
                continue;
            char *sql = diff_corpus_field(&cp, field, &len);
            if (sql && (fz_icontains(sql, "CREATE") || fz_icontains(sql, "ALTER") || fz_icontains(sql, "DROP")))
                run_all(db, sql, 1, 0, paths[i]); /* the DDL of it (an exec batch: BEGIN; CREATE ...; COMMIT) */
        }
        diff_corpus_close(&cp);
    }
    rc = read_back(s, db, 1);
out:
    sqlite3_close(db);
    return rc;
}

int fz_schema_write(const fz_schema *s, const char *path)
{
    fz_case c = {0};

    for (int i = 0; i < s->nddl; i++)
        fz_case_add(&c, s->ddl[i]);
    char head[600];
    snprintf(head, sizeof head, "-- idb_sqlfuzz schema %s (from its corpora)\n", s->name);
    int rc = fz_case_write(&c, path, head);
    fz_case_free(&c);
    return rc;
}

void fz_schema_free(fz_schema *s)
{
    for (int i = 0; i < s->nddl; i++)
        free(s->ddl[i]);
    free(s->ddl);
    for (int i = 0; i < s->nt; i++) {
        for (int j = 0; j < s->t[i].ncol; j++)
            free(s->t[i].cols[j].name);
        free(s->t[i].cols);
        free(s->t[i].keys);
        free(s->t[i].name);
    }
    free(s->t);
    free(s->name);
    memset(s, 0, sizeof *s);
}

int fz_schema_from_ddl(fz_schema *s, const char *name, char *const *ddl, int n)
{
    sqlite3 *db = NULL;
    int rc = -1;

    memset(s, 0, sizeof *s);
    s->name = xdup(name, strlen(name));
    if (sqlite3_open(":memory:", &db) != SQLITE_OK)
        return -1;
    for (int i = 0; i < n; i++) {
        char **v = realloc(s->ddl, (size_t)(s->nddl + 1) * sizeof *v);
        if (!v)
            exit(2);
        s->ddl = v;
        s->ddl[s->nddl++] = xdup(ddl[i], strlen(ddl[i]));
        if (run_all(db, ddl[i], 0, 1, name) != 0)
            goto out;
    }
    rc = read_back(s, db, 0);
out:
    sqlite3_close(db);
    return rc;
}
