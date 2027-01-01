/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_ddl.c
 * @brief Phase 16's statements without a loop (codegen.h): CREATE TRIGGER, DROP TRIGGER,
 *        PRAGMA foreign_keys, and the checks SQLite 3.54.0 makes on a CREATE TABLE's foreign
 *        keys (sqlite3CreateForeignKey) and CHECK constraints (sqlite3ResolveSelfReference)
 *        while it parses, so they fail at prepare as there.
 *
 * @status Complete for Phase 16 (the other pragmas are Phase 17's).
 * @issues None
 * @todo None
 *
 * PRAGMA foreign_keys [= value]: the value is SQLite's boolean (a number, on / yes / true, off
 * / no / false; anything else is off); setting it inside a transaction does nothing, as SQLite;
 * reading it gives one row, column "foreign_keys". A statement compiled with the other setting
 * compiles again before it runs (stmt.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"
#include "sql/trigger.h"

/* ---- CREATE TABLE ---- */

static int check_resolve(void *user, const idb_sql_expr *id, int *slot, int *aff, int *cur)
{
    const idb_sql_create_table *ct = user;
    const char *col = id->names[id->nnames - 1].z;

    if (id->nnames >= 2 && !idb_sql_ieq(id->names[id->nnames - 2].z, ct->name.z))
        return 0; /* a database name is ignored, another table's is not */
    *cur = 0;
    for (int j = 0; j < ct->ncolumns; j++) {
        if (idb_sql_ieq(ct->columns[j].name.z, col)) {
            *slot = j;
            *aff = idb_sql_column_affinity(ct->columns[j].type ? ct->columns[j].type : "");
            return 1;
        }
    }
    if (idb_sql_ieq(col, "rowid") || idb_sql_ieq(col, "oid") || idb_sql_ieq(col, "_rowid_")) {
        *slot = IDB_CG_ROWID_SLOT;
        *aff = IDB_SQL_AFF_INTEGER;
        return 1;
    }
    return 0;
}

static int check_subquery(void *user, const idb_sql_expr *e, idb_sql_bx *x)
{
    idb_sql_binder *b = user;

    (void)e;
    (void)x;
    snprintf(b->msg, sizeof b->msg, "subqueries prohibited in CHECK constraints");
    b->err.code = IDB_SQL_ERROR;
    b->err.offset = -1;
    b->err.msg = b->msg;
    return IDB_SQL_ERROR;
}

static int has_param(const idb_sql_bx *e)
{
    if (!e)
        return 0;
    if (e->kind == IDB_SQL_BX_VARIABLE)
        return 1;
    if (has_param(e->a) || has_param(e->b) || (e->c != e && has_param(e->c))) /* AND / OR: c may be itself */
        return 1;
    for (int i = 0; i < e->nargs; i++) {
        if (has_param(e->args[i]))
            return 1;
    }
    return 0;
}

static int check_expr(idb_cg *g, const idb_sql_create_table *ct, const idb_sql_expr *e)
{
    idb_sql_binder b;
    idb_sql_bx *x = NULL;
    int rc;

    idb_sql_binder_init(&b, &g->p->arena, g->sql, check_resolve, (void *)ct, 0);
    b.subquery = check_subquery;
    b.subquery_user = &b;
    rc = idb_sql_bind_expr(&b, e, &x);
    if (rc == IDB_SQL_OK && has_param(x))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "parameters prohibited in CHECK constraints");
    if (rc == IDB_SQL_OK)
        rc = idb_sql_bind_finish(&b);
    if (rc)
        return idb_cg_error(g, rc, b.err.offset, "%s", b.msg[0] ? b.msg : b.err.msg ? b.err.msg : "error");
    return 0;
}

int idb_cg_validate_table(idb_cg *g, const idb_sql_create_table *ct)
{
    for (int j = 0; j < ct->ncolumns && !g->rc; j++) {
        const idb_sql_column *c = &ct->columns[j];
        for (int k = 0; k < c->ncons && !g->rc; k++) {
            const idb_sql_col_constraint *cc = &c->cons[k];
            if (cc->kind == IDB_SQL_CC_REFERENCES && cc->fk.has_columns && cc->fk.ncolumns != 1)
                idb_cg_error(g, IDB_SQL_ERROR, -1, "foreign key on %s should reference only one column of table %s",
                             c->name.z, cc->fk.table.z);
            else if (cc->kind == IDB_SQL_CC_CHECK)
                check_expr(g, ct, cc->expr);
        }
    }
    for (int k = 0; k < ct->ncons && !g->rc; k++) {
        const idb_sql_table_constraint *tc = &ct->cons[k];
        int n = tc->columns ? tc->columns->n : 0;
        if (tc->kind == IDB_SQL_TC_CHECK) {
            check_expr(g, ct, tc->expr);
        } else if (tc->kind == IDB_SQL_TC_FOREIGN_KEY) {
            if (tc->fk.has_columns && tc->fk.ncolumns != n)
                return idb_cg_error(g, IDB_SQL_ERROR, -1,
                                    "number of columns in foreign key does not match the number of columns in the "
                                    "referenced table");
            for (int i = 0; i < n; i++) {
                const char *nm = tc->columns->items[i].name.z;
                int j;
                for (j = 0; j < ct->ncolumns && !idb_sql_ieq(ct->columns[j].name.z, nm); j++)
                    ;
                if (j == ct->ncolumns)
                    return idb_cg_error(g, IDB_SQL_ERROR, -1, "unknown column \"%s\" in foreign key definition", nm);
            }
        }
    }
    return g->rc;
}

/* ---- CREATE / DROP TRIGGER ---- */

int idb_cg_create_trigger(idb_cg *g, const idb_sql_parsed *parsed)
{
    const idb_sql_stmt *s = parsed->stmt;
    char m[512];
    int exists = 0;

    if (idb_sql_trigger_check(g->txn, &s->u.create_trigger, m, sizeof m, &exists))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "%s", m);
    if (!exists) { /* IF NOT EXISTS on a taken name compiles to nothing */
        g->p->readonly = 0;
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, 4, 0, 0))->p4.z = idb_cg_str(g, parsed->sql + s->text.off, s->text.len);
    }
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_drop_trigger(idb_cg *g, const idb_sql_stmt *s)
{
    const idb_sql_drop *d = &s->u.drop;
    int other = d->schema.z && !idb_sql_ieq(d->schema.z, "main");

    if (other || !idb_sql_trigger_name(g->txn, d->name.z)) {
        if (!d->if_exists || other)
            return d->schema.z ? idb_cg_error(g, IDB_SQL_ERROR, -1, "no such trigger: %s.%s", d->schema.z, d->name.z)
                               : idb_cg_error(g, IDB_SQL_ERROR, -1, "no such trigger: %s", d->name.z);
    } else {
        g->p->readonly = 0;
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, 5, d->if_exists, 0))->p4.z = idb_cg_str(g, d->name.z, strlen(d->name.z));
    }
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

/* ---- PRAGMA foreign_keys ---- */

/* sqlite3GetBoolean(z, 0) */
static int pragma_bool(const idb_sql_pragma *pr)
{
    const char *z = pr->value ? pr->value : "";

    if (pr->negative)
        return 0;
    if (*z >= '0' && *z <= '9')
        return atoi(z) != 0;
    return idb_sql_ieq(z, "on") || idb_sql_ieq(z, "yes") || idb_sql_ieq(z, "true");
}

int idb_cg_pragma(idb_cg *g, const idb_sql_stmt *s)
{
    const idb_sql_pragma *pr = &s->u.pragma;

    g->p->notxn = 1;
    if (!pr->has_value) {
        int r = idb_cg_reg(g, 1);
        const char **names = idb_cg_alloc(g, sizeof *names);
        idb_cg_op(g, IDB_OP_FkPragma, -1, r, 0);
        idb_cg_op(g, IDB_OP_ResultRow, r, 1, 0);
        if (names) {
            names[0] = "foreign_keys";
            g->p->colnames = names;
            g->p->ncolumns = 1;
        }
    } else {
        idb_cg_op(g, IDB_OP_FkPragma, pragma_bool(pr), 0, 0);
    }
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}
