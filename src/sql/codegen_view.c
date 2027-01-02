/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file codegen_view.c
 * @brief Views in the code generator (codegen.h, spec v2 §24.6): CREATE VIEW, and a view read in
 *        FROM (expanded from its stored text).
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo Flattening a view into the query (speed only: it is materialized, as a FROM subquery).
 *
 * A view in FROM is its stored SELECT, parsed again from the schema's text, compiled where the
 * FROM item is and materialized like a FROM subquery (codegen_from.c), named by the view (the
 * stored name) and its column list, else its SELECT's result names. As in SQLite, the body sees
 * nothing of the statement that reads it (no outer columns, no CTEs), a table it names is
 * "main.x" in errors, and a view that reaches itself is "view x is circularly defined".
 */
#include <stdlib.h>
#include <string.h>

#include "sql/codegen.h"
#include "sql/table.h"
#include "sql/view.h"

int idb_cg_create_view(idb_cg *g, const idb_sql_parsed *parsed)
{
    const idb_sql_stmt *s = parsed->stmt;
    char m[512];
    int exists = 0;

    if (idb_sql_view_check(g->txn, &s->u.create_view, parsed->nvar, m, sizeof m, &exists))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "%s", m);
    if (!exists) { /* IF NOT EXISTS on a taken name compiles to nothing */
        g->p->readonly = 0;
        /* the text to the ";" or the end: SQLite keeps a view's trailing comments (view.c) */
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, 8, 0, 0))->p4.z =
            idb_cg_str(g, parsed->sql + s->text.off, parsed->tail - s->text.off);
    }
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_drop_view(idb_cg *g, const char *stored)
{
    g->p->readonly = 0;
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, 9, 0, 0))->p4.z = idb_cg_str(g, stored, strlen(stored));
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_view_src(idb_cg *g, const idb_sql_src_item *it, const char *alias, idb_cg_src **out)
{
    const char *stored, *text, *sql;
    idb_sql_parsed *p;
    idb_sql_error e = {0};
    const idb_sql_create_view *cv;

    *out = NULL;
    if (it->schema.z && !idb_sql_ieq(it->schema.z, "main"))
        return 0;
    stored = idb_sql_view_name(g->txn, it->table.z);
    if (!stored)
        return 0;
    for (int k = 0; k < g->nbusy; k++) {
        if (g->busy[k] == stored) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "view %s is circularly defined", stored);
            return 1;
        }
    }
    if (g->nbusy >= 64) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: views nested this deep");
        return 1;
    }
    text = idb_sql_view_text(g->txn, stored);
    p = calloc(1, sizeof *p);
    if (!p || idb_cg_keep(g->p, p)) {
        free(p);
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return 1;
    }
    if (idb_sql_parse(text, -1, NULL, p, &e) != IDB_SQL_OK || !p->stmt || p->stmt->kind != IDB_SQL_STMT_CREATE_VIEW) {
        idb_cg_error(g, IDB_VM_CORRUPT, -1, "malformed database schema (%s)", stored);
        return 1;
    }
    cv = &p->stmt->u.create_view;
    sql = g->sql;
    g->sql = p->sql; /* result names come from the view's own text */
    g->busy[g->nbusy++] = stored;
    g->in_view++;
    *out = idb_cg_rows_src(g, cv->select, alias ? alias : idb_cg_str(g, stored, strlen(stored)),
                           cv->has_columns ? cv->columns : NULL, cv->ncolumns, 1);
    g->in_view--;
    g->nbusy--;
    g->sql = sql;
    if (g->rc && g->off >= 0)
        g->off = -1; /* an error in a view's text has no offset in the statement */
    return 1;
}

int idb_cg_view_write(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name)
{
    idb_sql_src_item it;
    idb_cg_src *s;
    const char *stored;

    if (schema && schema->z && !idb_sql_ieq(schema->z, "main"))
        return 0;
    stored = idb_sql_view_name(g->txn, name->z);
    if (!stored)
        return 0;
    memset(&it, 0, sizeof it);
    it.table = *name;
    idb_cg_view_src(g, &it, NULL, &s); /* sqlite3ViewGetColumnNames first: the body's own errors */
    if (g->rc)
        return g->rc;
    return idb_cg_error(g, IDB_SQL_ERROR, -1, "cannot modify %s because it is a view", stored);
}
