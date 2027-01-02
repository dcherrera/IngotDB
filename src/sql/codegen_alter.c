/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file codegen_alter.c
 * @brief DROP TABLE / INDEX / VIEW and ALTER TABLE ADD COLUMN (codegen.h), with SQLite 3.54.0's
 *        checks in its order (build.c sqlite3DropTable / sqlite3DropIndex, alter.c
 *        sqlite3AlterBeginAddColumn / sqlite3AlterFinishAddColumn, fkey.c sqlite3FkDropTable).
 *
 * @status Complete for Phase 17 (spec v2 §24.7). RENAME / DROP COLUMN are Phase 28's.
 * @issues None
 * @todo None
 *
 * ADD COLUMN: PRIMARY KEY, UNIQUE and a rowid name fail at prepare. NOT NULL without a default, a
 * REFERENCES column with a default (foreign keys on) and a default sqlite3ValueFromExpr cannot
 * make fail only when the table has a row (SQLite's sqlite3ErrorIfNotEmpty: "SELECT raise(ABORT,
 * msg) FROM t"). Old rows read the default, with the column's affinity (the storage default). A
 * CHECK on the new column makes the statement check every row (the AddColumn op, p2).
 */
#include <stdio.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/affinity.h"
#include "sql/codegen.h"
#include "sql/table.h"
#include "sql/view.h"

/* ---- shared ---- */

/* "no such table: x" / "no such table: db.x" (sqlite3LocateTable's message). */
static int no_such(idb_cg *g, const char *what, const idb_sql_name *schema, const idb_sql_name *name)
{
    if (schema->z)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such %s: %s.%s", what, schema->z, name->z);
    return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such %s: %s", what, name->z);
}

static int has_autoinc(const idb_txn *t)
{
    for (int i = 0; i < t->schema->ntables; i++) {
        const idb_stable *tab = &t->schema->tables[i];
        if ((tab->flags & IDB_TABLE_SQL) && (tab->flags & IDB_KEY_AUTO))
            return 1;
    }
    return 0;
}

/* The system table a name is in SQLite ("sqlite_master" for both schema names), or NULL. */
static const char *system_table(const idb_txn *t, const char *name)
{
    if (idb_sql_ieq(name, "sqlite_schema") || idb_sql_ieq(name, "sqlite_master"))
        return "sqlite_master";
    if (idb_sql_ieq(name, "sqlite_sequence") && has_autoinc(t))
        return "sqlite_sequence";
    return NULL;
}

/* Load the SQL or fts5 table name into ti. 1 found, 0 not, < 0 error (g->rc). */
static int find_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name, idb_sql_tabinfo *ti)
{
    int rc;

    if (schema->z && !idb_sql_ieq(schema->z, "main"))
        return 0; /* temp and attached databases: none */
    memset(ti, 0, sizeof *ti);
    rc = idb_sql_tabinfo_load(g->txn, &g->p->arena, name->z, ti);
    if (rc == IDB_ENOTFOUND || rc == IDB_EARG)
        return 0;
    if (rc) {
        if (rc == IDB_ENOMEM)
            idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        else
            idb_cg_error(g, IDB_VM_CORRUPT, -1, "malformed database schema (%s)", name->z);
        return -1;
    }
    if (idb_cg_keep(g->p, ti->parsed)) {
        idb_sql_tabinfo_free(ti);
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return -1;
    }
    ti->parsed = NULL;
    return 1;
}

/* ---- DROP TABLE / DROP VIEW ---- */

static int drop_table(idb_cg *g, const idb_sql_drop *d)
{
    int view = d->what == IDB_SQL_DROP_VIEW, f;
    const char *sys = d->schema.z && !idb_sql_ieq(d->schema.z, "main") ? NULL : system_table(g->txn, d->name.z);
    idb_sql_tabinfo ti;

    if (sys)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s may not be dropped", sys);
    f = find_table(g, &d->schema, &d->name, &ti);
    if (f < 0)
        return g->rc;
    if (f == 0) {
        const char *v = d->schema.z && !idb_sql_ieq(d->schema.z, "main") ? NULL : idb_sql_view_name(g->txn, d->name.z);
        if (v && !view)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "use DROP VIEW to delete view %s", v);
        if (v)
            return idb_cg_drop_view(g, v);
        if (!d->if_exists)
            no_such(g, view ? "view" : "table", &d->schema, &d->name);
        idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
        return g->rc;
    }
    if (view)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "use DROP TABLE to delete table %s", ti.name);
    g->p->readonly = 0;
    g->p->destroys = 1;
    if (idb_cg_fk_parent(g, &ti)) { /* sqlite3FkDropTable: an implicit DELETE, its triggers off */
        idb_sql_delete del;
        unsigned flags = g->flags;

        memset(&del, 0, sizeof del);
        del.target.table = d->name;
        del.target.schema = d->schema;
        g->flags |= IDB_SQL_NO_TRIGGERS;
        idb_cg_delete(g, &del);
        g->flags = flags;
        if (g->rc)
            return g->rc;
    }
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, 6, 0, 0))->p4.z = ti.name;
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

/* ---- DROP INDEX ---- */

static int drop_index(idb_cg *g, const idb_sql_drop *d)
{
    const idb_schema *s = g->txn->schema;
    const idb_sidx *found = NULL;

    for (int i = 0; !found && (!d->schema.z || idb_sql_ieq(d->schema.z, "main")) && i < s->ntables; i++) {
        const idb_stable *tab = &s->tables[i];

        for (int x = 0; (tab->flags & IDB_TABLE_SQL) && x < tab->nidx && !found; x++) {
            if (idb_sql_ieq(tab->idx[x].name, d->name.z))
                found = &tab->idx[x];
        }
    }
    if (!found) {
        if (!d->if_exists)
            no_such(g, "index", &d->schema, &d->name);
    } else if (!found->sql) {
        return idb_cg_error(g, IDB_SQL_ERROR, -1,
                            "index associated with UNIQUE or PRIMARY KEY constraint cannot be dropped");
    } else {
        g->p->readonly = 0;
        g->p->destroys = 1;
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, 7, 0, 0))->p4.z = idb_cg_str(g, found->name, strlen(found->name));
    }
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_drop(idb_cg *g, const idb_sql_stmt *s)
{
    switch (s->u.drop.what) {
    case IDB_SQL_DROP_TRIGGER:
        return idb_cg_drop_trigger(g, s);
    case IDB_SQL_DROP_INDEX:
        return drop_index(g, &s->u.drop);
    default:
        return drop_table(g, &s->u.drop);
    }
}

/* ---- ALTER TABLE ADD COLUMN ---- */

int idb_cg_value_expr(const idb_sql_expr *e)
{
    if (!e)
        return 0;
    while (e->kind == IDB_SQL_E_UNARY && e->op == IDB_SQL_OP_POS)
        e = e->left;
    switch (e->kind) {
    case IDB_SQL_E_INTEGER: case IDB_SQL_E_FLOAT: case IDB_SQL_E_STRING: case IDB_SQL_E_BLOB:
    case IDB_SQL_E_NULL:
        return 1;
    case IDB_SQL_E_ID: /* TRUE / FALSE */
        return e->nnames == 1 && !e->names[0].quote &&
               (idb_sql_ieq(e->names[0].z, "true") || idb_sql_ieq(e->names[0].z, "false"));
    case IDB_SQL_E_UNARY:
        return e->op == IDB_SQL_OP_NEG && idb_cg_value_expr(e->left);
    case IDB_SQL_E_CAST:
        return idb_cg_value_expr(e->left);
    default:
        return 0;
    }
}

/* sqlite3ExprIsConstantOrFunction(e, 0): no column, parameter, subquery or RAISE. */
static int const_or_func(const idb_sql_expr *e)
{
    if (!e)
        return 1;
    switch (e->kind) {
    case IDB_SQL_E_ID:
        return e->nnames == 1 && !e->names[0].quote &&
               (idb_sql_ieq(e->names[0].z, "true") || idb_sql_ieq(e->names[0].z, "false"));
    case IDB_SQL_E_VARIABLE: case IDB_SQL_E_SUBQUERY: case IDB_SQL_E_EXISTS: case IDB_SQL_E_RAISE:
        return 0;
    case IDB_SQL_E_IN:
        if (e->select || (e->flags & IDB_SQL_F_IN_TABLE))
            return 0;
        break;
    case IDB_SQL_E_FUNCTION:
        if (e->window)
            return 0;
        break;
    default:
        break;
    }
    if (!const_or_func(e->left) || !const_or_func(e->right) || !const_or_func(e->third) || !const_or_func(e->filter))
        return 0;
    for (int i = 0; e->list && i < e->list->n; i++) {
        if (!const_or_func(e->list->items[i].expr))
            return 0;
    }
    return 1;
}

typedef struct {
    int pk, unique, notnull, check, refs;
    const idb_sql_expr *dflt;   /* NULL also for a literal NULL (SQLite's pDflt = 0) */
    const idb_sql_col_constraint *dflt_cc;
} newcol;

/* The column's constraints, with the errors SQLite's parser actions raise. */
static int scan_column(idb_cg *g, const idb_sql_column *c, const char *sql, newcol *n)
{
    memset(n, 0, sizeof *n);
    for (int k = 0; k < c->ncons; k++) {
        const idb_sql_col_constraint *cc = &c->cons[k];

        switch (cc->kind) {
        case IDB_SQL_CC_NOT_NULL:
            n->notnull = 1;
            break;
        case IDB_SQL_CC_PRIMARY_KEY:
            if (cc->autoincrement && !(idb_sql_ieq(c->type ? c->type : "", "INTEGER") && cc->sort != IDB_SQL_SORT_DESC))
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
            n->pk = 1;
            break;
        case IDB_SQL_CC_UNIQUE:
            n->unique = 1;
            break;
        case IDB_SQL_CC_CHECK:
            n->check = 1;
            break;
        case IDB_SQL_CC_REFERENCES:
            if (cc->fk.has_columns && cc->fk.ncolumns != 1)
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "foreign key on %s should reference only one column of table %s",
                                    c->name.z, cc->fk.table.z);
            n->refs = 1;
            break;
        case IDB_SQL_CC_DEFAULT: {
            /* DEFAULT (x) is an expression; a bare DEFAULT x is the string 'x' */
            int paren = cc->text.off > 0 && sql[cc->text.off - 1] == '(';
            if (paren && !const_or_func(cc->expr))
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "default value of column [%s] is not constant", c->name.z);
            n->dflt = cc->expr && cc->expr->kind == IDB_SQL_E_NULL ? NULL : cc->expr;
            n->dflt_cc = cc;
            break;
        }
        case IDB_SQL_CC_COLLATE:
            if (!idb_sql_ieq(cc->name.z, "BINARY"))
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: COLLATE %s", cc->name.z);
            break;
        case IDB_SQL_CC_GENERATED:
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: generated columns");
        default:
            break;
        }
    }
    return 0;
}

/* The default as a value: bound without columns (a bare name is a string, as in a CREATE). */
static int default_reg(idb_cg *g, const idb_sql_expr *e, int aff)
{
    idb_sql_binder b;
    idb_sql_bx *x = NULL;
    int r = idb_cg_reg(g, 1);
    uint8_t a = (uint8_t)aff;

    if (e->kind == IDB_SQL_E_ID && !idb_cg_value_expr(e)) { /* DEFAULT name */
        idb_sql_value v;
        idb_sql_value_init(&v);
        v.type = IDB_SQL_TEXT;
        v.z = (char *)idb_cg_str(g, e->names[0].z, strlen(e->names[0].z));
        v.n = (int)strlen(e->names[0].z);
        idb_cg_value(g, &v, r);
    } else {
        idb_sql_binder_init(&b, &g->p->arena, g->sql, NULL, NULL, 0);
        if (idb_sql_bind_expr(&b, e, &x) || idb_sql_bind_finish(&b)) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "%s", b.msg[0] ? b.msg : b.err.msg ? b.err.msg : "bad DEFAULT");
            return 0;
        }
        idb_cg_expr(g, x, r);
    }
    idb_cg_affinity(g, r, 1, &a, 0); /* what an INSERT stores (a REAL column reads an INTEGER as REAL) */
    return r;
}

/* The definition text SQLite adds: the span, with trailing ';' and spaces cut. */
static const char *coldef_text(idb_cg *g, idb_sql_span sp)
{
    size_t n = sp.len;
    const char *z = g->sql + sp.off;

    while (n > 1 && (z[n - 1] == ';' || z[n - 1] == ' ' || (z[n - 1] >= '\t' && z[n - 1] <= '\r')))
        n--;
    return idb_cg_str(g, z, n);
}

int idb_cg_alter(idb_cg *g, const idb_sql_parsed *parsed)
{
    const idb_sql_alter *a = &parsed->stmt->u.alter;
    const idb_sql_column *c = &a->column;
    const char *sys = a->schema.z && !idb_sql_ieq(a->schema.z, "main") ? NULL : system_table(g->txn, a->table.z);
    const char *def, *msg = NULL;
    idb_sql_tabinfo *ti = NULL;
    newcol n;
    int f, reg = 0, cur, empty, aff;
    size_t lt, lc, ld;
    char *packed;

    if (a->action != IDB_SQL_ALTER_ADD_COLUMN)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this ALTER TABLE form");
    if (sys)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s may not be altered", sys);
    if (a->schema.z && !idb_sql_ieq(a->schema.z, "main"))
        return no_such(g, "table", &a->schema, &a->table);
    if (idb_sql_view_name(g->txn, a->table.z))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "Cannot add a column to a view");
    if (idb_cg_table(g, &a->schema, &a->table, NULL, 0)) /* "no such table: x" */
        return g->rc;
    ti = &g->ti;
    if (ti->fts)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "virtual tables may not be altered");
    for (int j = 0; j < ti->ncols; j++) { /* sqlite3AddColumn */
        if (idb_sql_ieq(ti->cols[j].name, c->name.z))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "duplicate column name: %s", c->name.z);
    }
    if (scan_column(g, c, g->sql, &n))
        return g->rc;
    if (n.pk)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "Cannot add a PRIMARY KEY column");
    if (n.unique)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "Cannot add a UNIQUE column");
    if (idb_sql_ieq(c->name.z, "rowid") || idb_sql_ieq(c->name.z, "oid") || idb_sql_ieq(c->name.z, "_rowid_"))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "cannot add rowid alias: %s", c->name.z);
    if ((g->flags & IDB_SQL_FK_ON) && n.refs && n.dflt)
        msg = "Cannot add a REFERENCES column with non-NULL default value";
    else if (n.notnull && !n.dflt)
        msg = "Cannot add a NOT NULL column with default value NULL";
    else if (n.dflt && !idb_cg_value_expr(n.dflt) && !(n.dflt->kind == IDB_SQL_E_ID && n.dflt->nnames == 1))
        msg = "Cannot add a column with non-constant default";
    g->p->readonly = 0;
    cur = g->cur;
    if (msg) { /* sqlite3ErrorIfNotEmpty */
        empty = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_OpenRead, cur, 0, 0);
        idb_cg_op(g, IDB_OP_Rewind, cur, empty, 0);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Halt, IDB_VM_ERROR, 0, 0))->p4.z = msg;
        idb_cg_here(g, empty);
    }
    aff = idb_sql_column_affinity(c->type ? c->type : "");
    if (n.dflt && !msg)
        reg = default_reg(g, n.dflt, aff);
    if (g->rc)
        return g->rc;
    def = coldef_text(g, a->def_text);
    lt = strlen(ti->name);
    lc = strlen(c->name.z);
    ld = def ? strlen(def) : 0;
    packed = idb_cg_alloc(g, lt + lc + ld + 3);
    if (!packed || !def)
        return g->rc;
    memcpy(packed, ti->name, lt + 1);
    memcpy(packed + lt + 1, c->name.z, lc + 1);
    memcpy(packed + lt + lc + 2, def, ld + 1);
    f = n.check;
    idb_cg_at(g, idb_cg_op(g, IDB_OP_AddColumn, reg, f, 0))->p4.z = packed;
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}
