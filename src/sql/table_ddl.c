/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file table_ddl.c
 * @brief The schema changes after CREATE (table.h): DROP TABLE, DROP INDEX, ALTER TABLE ADD
 *        COLUMN (SQLite's stored-text rewrite, the storage default old rows read) and
 *        PRAGMA user_version.
 *
 * @status Complete for Phase 17 (spec v2 §24.7-§24.8).
 * @issues None
 * @todo None
 *
 * A dropped table's rows stay under an id no table owns (ids are never reused); commits skip
 * them in the dropping transaction, seals write them as tombstones and compaction drops them
 * (idb_schema_dropped). SQLite's checks and messages are the code generator's (codegen_alter.c);
 * these calls change storage only.
 */
#include "sql/table.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fts/fts.h"
#include "idb_internal.h"
#include "sql/tok.h"

__attribute__((format(printf, 4, 5))) static int fail(char *msg, size_t cap, int rc, const char *fmt, ...)
{
    va_list ap;

    if (msg && cap) {
        va_start(ap, fmt);
        vsnprintf(msg, cap, fmt, ap);
        va_end(ap);
    }
    return rc;
}

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int ieq(const char *a, const char *b)
{
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b))
        a++, b++;
    return *a == *b;
}

/* The table of s named name (ASCII case-insensitive), or NULL. */
static const idb_stable *find_table(const idb_schema *s, const char *name)
{
    for (int i = 0; i < s->ntables; i++) {
        if (ieq(s->tables[i].name, name))
            return &s->tables[i];
    }
    return NULL;
}

/* Run change(edit, arg) on a clone of t's schema inside an implicit savepoint. */
static int edit_schema(idb_txn *t, int (*change)(idb_schema *, void *), void *arg)
{
    idb_schema *s = NULL;
    size_t mark;
    int rc;

    if (!t)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    mark = idb_undo_call_begin(t);
    rc = idb_txn_schema_edit(t, &s);
    if (rc == 0) {
        rc = change(s, arg);
        rc = rc ? (idb_schema_free(s), rc) : idb_txn_schema_set(t, s);
    }
    return idb_undo_call_end(t, mark, rc);
}

/* ---- DROP TABLE / DROP INDEX ---- */

typedef struct {
    const char *name;
    char *msg;
    size_t cap;
} drop_arg;

static int drop_table(idb_schema *s, void *arg)
{
    drop_arg *d = arg;
    const idb_stable *tab = find_table(s, d->name);
    char name[IDB_MAX_NAME + 1], shadow[IDB_MAX_NAME + 32];
    static const char *const suffix[] = {"%post", "%doc", "%stat", "%content"};
    int rc;

    if (!tab || !(tab->flags & IDB_TABLE_SQL))
        return fail(d->msg, d->cap, IDB_ENOTFOUND, "no such table: %s", d->name);
    snprintf(name, sizeof name, "%s", tab->name);
    for (int i = s->nobjs - 1; i >= 0; i--) { /* its triggers */
        if (s->objs[i].type == IDB_SOBJ_TRIGGER && ieq(s->objs[i].tbl, name) &&
            (rc = idb_schema_drop_obj(s, s->objs[i].type, s->objs[i].name)) != 0)
            return rc;
    }
    if (tab->sql && strncmp(tab->sql, "CREATE VIRTUAL TABLE ", 21) == 0) { /* fts5: its shadow tables */
        for (size_t k = 0; k < sizeof suffix / sizeof *suffix; k++) {
            idb_fts_table_name(name, suffix[k], shadow, sizeof shadow);
            if (idb_schema_table(s, shadow) && (rc = idb_schema_drop_table(s, shadow)) != 0)
                return rc;
        }
    }
    return idb_schema_drop_table(s, name);
}

int idb_sql_table_drop(idb_txn *t, const char *name, char *msg, size_t cap)
{
    drop_arg d = {name, msg, cap};

    if (msg && cap)
        msg[0] = '\0';
    return name ? edit_schema(t, drop_table, &d) : IDB_EARG;
}

static int drop_index(idb_schema *s, void *arg)
{
    drop_arg *d = arg;

    for (int i = 0; i < s->ntables; i++) {
        const idb_stable *tab = &s->tables[i];

        for (int x = 0; x < tab->nidx; x++) {
            if ((tab->flags & IDB_TABLE_SQL) && ieq(tab->idx[x].name, d->name))
                return idb_schema_drop_index(s, tab->name, tab->idx[x].name);
        }
    }
    return fail(d->msg, d->cap, IDB_ENOTFOUND, "no such index: %s", d->name);
}

int idb_sql_index_drop(idb_txn *t, const char *name, char *msg, size_t cap)
{
    drop_arg d = {name, msg, cap};

    if (msg && cap)
        msg[0] = '\0';
    return name ? edit_schema(t, drop_index, &d) : IDB_EARG;
}

/* ---- ALTER TABLE ADD COLUMN ---- */

/*
 * SQLite's addColOffset (sqlite3EndTable): in the stored "CREATE TABLE name(...)" text, where the
 * column definitions end: the comma before the first table constraint, else the closing
 * parenthesis. 0 = not found.
 */
static size_t add_col_offset(const char *sql)
{
    const unsigned char *z = (const unsigned char *)sql;
    size_t at = 0, comma = 0;
    int depth = 0, t, started = 0;

    while (z[at]) {
        size_t n = idb_sql_get_token(z + at, &t);

        if (n == 0)
            return 0;
        if (t == TK_SPACE || t == TK_COMMENT) {
            at += n;
            continue;
        }
        if (comma) { /* the token after a comma at depth 1 */
            if (t == TK_CONSTRAINT || t == TK_PRIMARY || t == TK_UNIQUE || t == TK_CHECK || t == TK_FOREIGN)
                return comma;
            comma = 0;
        }
        if (t == TK_LP) {
            depth++;
            started = 1;
        } else if (t == TK_RP) {
            if (--depth == 0 && started)
                return at;
        } else if (t == TK_COMMA && depth == 1) {
            comma = at;
        }
        at += n;
    }
    return 0;
}

typedef struct {
    const char *table, *coldef, *colname;
    const idb_val *dflt;
} addcol_arg;

static int add_column(idb_schema *s, void *arg)
{
    addcol_arg *a = arg;
    const idb_stable *tab = find_table(s, a->table);
    idb_col_def col = {.name = a->colname, .type = 0};
    size_t off, ndef = strlen(a->coldef), nold;
    char name[IDB_MAX_NAME + 1], *text;
    int rc;

    if (!tab || !(tab->flags & IDB_TABLE_SQL) || !tab->sql)
        return IDB_ENOTFOUND;
    off = add_col_offset(tab->sql);
    if (off == 0)
        return IDB_ECORRUPT;
    nold = strlen(tab->sql);
    text = malloc(nold + ndef + 3);
    if (!text)
        return IDB_ENOMEM;
    memcpy(text, tab->sql, off); /* printf('%.Ns, ', sql) || coldef || substr(sql, N + 1) */
    memcpy(text + off, ", ", 2);
    memcpy(text + off + 2, a->coldef, ndef);
    memcpy(text + off + 2 + ndef, tab->sql + off, nold - off + 1);
    snprintf(name, sizeof name, "%s", tab->name);
    if (a->dflt)
        col.dflt = *a->dflt;
    rc = idb_schema_add_column(s, name, &col);
    if (rc == 0)
        rc = idb_schema_set_sql(s, name, NULL, text, strlen(text));
    free(text);
    return rc;
}

int idb_sql_column_add(idb_txn *t, const char *table, const char *coldef, const char *colname,
                       const idb_val *dflt, char *msg, size_t cap)
{
    addcol_arg a = {table, coldef, colname, dflt};
    int rc;

    if (msg && cap)
        msg[0] = '\0';
    if (!table || !coldef || !colname)
        return IDB_EARG;
    rc = edit_schema(t, add_column, &a);
    if (rc == IDB_ESCHEMA)
        return fail(msg, cap, rc, "too many columns on %s", table);
    return rc;
}

/* ---- PRAGMA user_version ---- */

int32_t idb_sql_user_version(const idb_txn *t)
{
    return t ? t->schema->user_version : 0;
}

static int set_uver(idb_schema *s, void *arg)
{
    s->user_version = *(const int32_t *)arg;
    s->gen++;
    return 0;
}

int idb_sql_set_user_version(idb_txn *t, int32_t v)
{
    return edit_schema(t, set_uver, &v);
}
