/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file trigger.c
 * @brief Implementation of trigger.h: CREATE TRIGGER and DROP TRIGGER on the schema's objects.
 *
 * @status Complete for Phase 16.
 * @issues None
 * @todo None
 *
 * The checks, in sqlite3BeginTrigger's order: the table exists ("no such table: main.x"; the
 * system tables and views count as existing), is not virtual, the trigger's name is not reserved
 * and not taken (IF NOT EXISTS: nothing happens), the table is not a system table, a view takes
 * only INSTEAD OF, INSTEAD OF needs a view. Names compare ASCII case-insensitively; messages name
 * them as written.
 */
#include "sql/trigger.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/parse.h"
#include "sql/tabinfo.h"
#include "sql/table.h"
#include "sql/tok.h"
#include "sql/view.h"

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

static int system_table(const char *name)
{
    return idb_sql_ieq(name, "sqlite_schema") || idb_sql_ieq(name, "sqlite_master") ||
           idb_sql_ieq(name, "sqlite_sequence") || idb_sql_ieq(name, "sqlite_temp_schema") ||
           idb_sql_ieq(name, "sqlite_temp_master");
}

const char *idb_sql_trigger_name(const idb_txn *t, const char *name)
{
    const idb_schema *s = t->schema;

    for (int i = 0; name && i < s->nobjs; i++) {
        if (s->objs[i].type == IDB_SOBJ_TRIGGER && idb_sql_ieq(s->objs[i].name, name))
            return s->objs[i].name;
    }
    return NULL;
}

/* An fts5 table: a SQL table whose stored text is a CREATE VIRTUAL TABLE. */
static int virtual_table(const idb_txn *t, const char *name)
{
    const idb_stable *tab = idb_schema_table(t->schema, idb_sql_table_name(t, name));

    return tab && tab->sql && strncmp(tab->sql, "CREATE VIRTUAL TABLE", 20) == 0;
}

int idb_sql_trigger_check(const idb_txn *t, const idb_sql_create_trigger *ct, char *msg, size_t cap,
                          int *exists)
{
    const char *tbl = ct->table.z;
    int sys = system_table(tbl), view = idb_sql_view_name(t, tbl) != NULL;

    *exists = 0;
    if (ct->temp)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: TEMP objects");
    if (ct->schema.z && !idb_sql_ieq(ct->schema.z, "main"))
        return fail(msg, cap, IDB_ESCHEMA, "unknown database %s", ct->schema.z);
    if (ct->table_schema.z && !idb_sql_ieq(ct->table_schema.z, "main"))
        return fail(msg, cap, IDB_ESCHEMA, "trigger %s cannot reference objects in database %s", ct->name.z,
                    ct->table_schema.z);
    if (!sys && !view && !idb_sql_table_name(t, tbl))
        return fail(msg, cap, IDB_ENOTFOUND, "no such table: main.%s", tbl);
    if (!sys && virtual_table(t, tbl))
        return fail(msg, cap, IDB_ESCHEMA, "cannot create triggers on virtual tables");
    if (prefixed(ct->name.z))
        return fail(msg, cap, IDB_ESCHEMA, "object name reserved for internal use: %s", ct->name.z);
    if (idb_sql_trigger_name(t, ct->name.z)) {
        if (ct->if_not_exists) {
            *exists = 1;
            return 0;
        }
        return fail(msg, cap, IDB_EEXIST, "trigger %s already exists", ct->name.z);
    }
    if (prefixed(tbl))
        return fail(msg, cap, IDB_ESCHEMA, "cannot create trigger on system table");
    if (view && ct->time != IDB_SQL_TRIG_INSTEAD_OF)
        return fail(msg, cap, IDB_ESCHEMA, "cannot create %s trigger on view: %s",
                    ct->time == IDB_SQL_TRIG_AFTER ? "AFTER" : "BEFORE", tbl);
    if (!view && ct->time == IDB_SQL_TRIG_INSTEAD_OF)
        return fail(msg, cap, IDB_ESCHEMA, "cannot create INSTEAD OF trigger on table: %s", tbl);
    return 0;
}

static int install(idb_txn *t, const char *name, const char *tbl, const char *text)
{
    idb_schema *s = NULL;
    int rc = idb_txn_schema_edit(t, &s);

    if (rc)
        return rc;
    rc = idb_schema_add_obj(s, IDB_SOBJ_TRIGGER, name, tbl, text);
    if (rc) {
        idb_schema_free(s);
        return rc;
    }
    return idb_txn_schema_set(t, s);
}

int idb_sql_trigger_create(idb_txn *t, const char *sql, char *msg, size_t cap)
{
    idb_sql_parsed p = {0};
    idb_sql_error e = {0};
    const idb_sql_create_trigger *ct;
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
    if (!p.stmt || p.stmt->kind != IDB_SQL_STMT_CREATE_TRIGGER) {
        rc = fail(msg, cap, IDB_EARG, "not a CREATE TRIGGER statement");
        goto out;
    }
    ct = &p.stmt->u.create_trigger;
    rc = idb_sql_trigger_check(t, ct, msg, cap, &exists);
    if (rc || exists)
        goto out;
    text = idb_sql_stored_text(p.sql, p.stmt->text, TK_TRIGGER, "CREATE TRIGGER ");
    if (!text) {
        rc = IDB_ENOMEM;
        goto out;
    }
    size_t mark = idb_undo_call_begin(t);
    rc = idb_undo_call_end(t, mark, install(t, ct->name.z, ct->table.z, text));
out:
    free(text);
    idb_sql_parsed_free(&p);
    return rc;
}

int idb_sql_trigger_drop(idb_txn *t, const char *name, int if_exists, char *msg, size_t cap)
{
    const char *stored;
    idb_schema *s = NULL;
    size_t mark;
    int rc;

    if (msg && cap)
        msg[0] = '\0';
    if (!t || !name)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    stored = idb_sql_trigger_name(t, name);
    if (!stored)
        return if_exists ? 0 : fail(msg, cap, IDB_ENOTFOUND, "no such trigger: %s", name);
    mark = idb_undo_call_begin(t);
    rc = idb_txn_schema_edit(t, &s);
    if (rc == 0) {
        rc = idb_schema_drop_obj(s, IDB_SOBJ_TRIGGER, stored);
        if (rc == 0)
            rc = idb_txn_schema_set(t, s);
        else
            idb_schema_free(s);
    }
    return idb_undo_call_end(t, mark, rc);
}
