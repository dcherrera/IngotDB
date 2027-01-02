/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file view.c
 * @brief Implementation of view.h: CREATE VIEW and DROP VIEW on the schema's objects.
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo None
 *
 * The checks, in sqlite3CreateView's order: parameters ("parameters are not allowed in views",
 * before any name check), then sqlite3StartTable's: the schema (TEMP refused, "unknown database
 * x"), a reserved name, a table or view of that name (IF NOT EXISTS: nothing happens), an index
 * of that name (IF NOT EXISTS or not). Names compare ASCII case-insensitively; messages name
 * them as written.
 */
#include "sql/view.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/parse.h"
#include "sql/tabinfo.h"
#include "sql/table.h"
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

static const idb_sobj *find_view(const idb_txn *t, const char *name)
{
    const idb_schema *s = t->schema;

    for (int i = 0; name && i < s->nobjs; i++) {
        if (s->objs[i].type == IDB_SOBJ_VIEW && idb_sql_ieq(s->objs[i].name, name))
            return &s->objs[i];
    }
    return NULL;
}

const char *idb_sql_view_name(const idb_txn *t, const char *name)
{
    const idb_sobj *o = t ? find_view(t, name) : NULL;

    return o ? o->name : NULL;
}

const char *idb_sql_view_text(const idb_txn *t, const char *name)
{
    const idb_sobj *o = t ? find_view(t, name) : NULL;

    return o ? o->sql : NULL;
}

static int index_named(const idb_txn *t, const char *name)
{
    const idb_schema *s = t->schema;

    for (int i = 0; i < s->ntables; i++) {
        const idb_stable *tab = &s->tables[i];

        for (int x = 0; (tab->flags & IDB_TABLE_SQL) && x < tab->nidx; x++) {
            if (idb_sql_ieq(tab->idx[x].name, name))
                return 1;
        }
    }
    return 0;
}

static int prefixed(const char *name)
{
    static const char p[] = "sqlite_";

    for (size_t i = 0; i < sizeof p - 1; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 32);
        if (c != p[i])
            return 0;
    }
    return 1;
}

int idb_sql_view_check(const idb_txn *t, const idb_sql_create_view *cv, int nvar, char *msg, size_t cap,
                       int *exists)
{
    const char *name = cv->name.z;

    *exists = 0;
    if (nvar > 0)
        return fail(msg, cap, IDB_ESCHEMA, "parameters are not allowed in views");
    if (cv->temp || (cv->schema.z && idb_sql_ieq(cv->schema.z, "temp")))
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: TEMP objects");
    if (cv->schema.z && !idb_sql_ieq(cv->schema.z, "main"))
        return fail(msg, cap, IDB_ESCHEMA, "unknown database %s", cv->schema.z);
    if (prefixed(name))
        return fail(msg, cap, IDB_ESCHEMA, "object name reserved for internal use: %s", name);
    if (idb_sql_table_name(t, name) || find_view(t, name)) {
        if (cv->if_not_exists) {
            *exists = 1;
            return 0;
        }
        return fail(msg, cap, IDB_EEXIST, "%s %s already exists", find_view(t, name) ? "view" : "table", name);
    }
    if (index_named(t, name))
        return fail(msg, cap, IDB_EEXIST, "there is already an index named %s", name);
    return 0;
}

/* The text SQLite stores (sqlite3CreateView): "CREATE VIEW " + the statement from the name to its
 * end, comments after the last token kept, up to the ";" or the end of the input, trailing space
 * dropped. malloc'ed; NULL = out of memory. */
static char *view_text(const idb_sql_parsed *p)
{
    char *head = idb_sql_stored_text(p->sql, p->stmt->text, TK_VIEW, "CREATE VIEW "), *out;
    size_t from = p->stmt->text.off + p->stmt->text.len, to = p->tail, hn;

    if (!head)
        return NULL;
    if (to > from && p->sql[to - 1] == ';')
        to--;
    while (to > from && (p->sql[to - 1] == ' ' || (p->sql[to - 1] >= '\t' && p->sql[to - 1] <= '\r')))
        to--;
    hn = strlen(head);
    out = realloc(head, hn + (to - from) + 1);
    if (!out) {
        free(head);
        return NULL;
    }
    memcpy(out + hn, p->sql + from, to - from);
    out[hn + (to - from)] = '\0';
    return out;
}

static int install(idb_txn *t, const char *name, const char *text)
{
    idb_schema *s = NULL;
    int rc = idb_txn_schema_edit(t, &s);

    if (rc)
        return rc;
    rc = idb_schema_add_obj(s, IDB_SOBJ_VIEW, name, name, text);
    if (rc) {
        idb_schema_free(s);
        return rc;
    }
    return idb_txn_schema_set(t, s);
}

int idb_sql_view_create(idb_txn *t, const char *sql, char *msg, size_t cap)
{
    idb_sql_parsed p = {0};
    idb_sql_error e = {0};
    const idb_sql_create_view *cv;
    char *text = NULL;
    int rc, exists = 0;

    if (msg && cap)
        msg[0] = '\0';
    if (!t || !sql)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    rc = idb_sql_parse(sql, -1, NULL, &p, &e);
    if (rc != IDB_SQL_OK) {
        rc = fail(msg, cap, rc == IDB_SQL_NOMEM ? IDB_ENOMEM : IDB_EARG, "%s", e.msg ? e.msg : "");
        goto out;
    }
    if (!p.stmt || p.stmt->kind != IDB_SQL_STMT_CREATE_VIEW) {
        rc = fail(msg, cap, IDB_EARG, "not a CREATE VIEW statement");
        goto out;
    }
    cv = &p.stmt->u.create_view;
    rc = idb_sql_view_check(t, cv, p.nvar, msg, cap, &exists);
    if (rc || exists)
        goto out;
    text = view_text(&p);
    if (!text) {
        rc = IDB_ENOMEM;
        goto out;
    }
    size_t mark = idb_undo_call_begin(t);
    rc = idb_undo_call_end(t, mark, install(t, cv->name.z, text));
out:
    free(text);
    idb_sql_parsed_free(&p);
    return rc;
}

int idb_sql_view_drop(idb_txn *t, const char *name, char *msg, size_t cap)
{
    const idb_sobj *o;
    idb_schema *s = NULL;
    char stored[IDB_MAX_NAME + 1];
    size_t mark;
    int rc;

    if (msg && cap)
        msg[0] = '\0';
    if (!t || !name)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    o = find_view(t, name);
    if (!o)
        return fail(msg, cap, IDB_ENOTFOUND, "no such view: %s", name);
    snprintf(stored, sizeof stored, "%s", o->name);
    mark = idb_undo_call_begin(t);
    rc = idb_txn_schema_edit(t, &s);
    if (rc == 0) {
        rc = idb_schema_drop_obj(s, IDB_SOBJ_VIEW, stored);
        if (rc == 0)
            rc = idb_txn_schema_set(t, s);
        else
            idb_schema_free(s);
    }
    return idb_undo_call_end(t, mark, rc);
}
