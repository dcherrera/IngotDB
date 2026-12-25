/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ast_print_stmt.c
 * @brief idb_sql_print for every statement other than SELECT's own clauses: DML, DDL,
 *        transactions, PRAGMA and the rest (expressions and SELECT are in ast_print.c).
 *
 * @status Complete for every statement in ast.h.
 * @issues None
 * @todo None
 */
#include "sql/ast_print_int.h"

static const char *const conflict_words[] = {"", "ROLLBACK", "ABORT", "FAIL", "IGNORE", "REPLACE"};

static void p_qualified(idb_sql_sbuf *b, const idb_sql_qualified *q)
{
    if (q->schema.z) {
        p_name(b, &q->schema);
        sb_putc(b, '.');
    }
    p_name(b, &q->table);
    if (q->alias.z) {
        sb_puts(b, " AS ");
        p_name(b, &q->alias);
    }
}

static void p_two_part(idb_sql_sbuf *b, const idb_sql_name *schema, const idb_sql_name *name)
{
    if (schema->z) {
        p_name(b, schema);
        sb_putc(b, '.');
    }
    p_name(b, name);
}

static void p_setlist(idb_sql_sbuf *b, const idb_sql_list *l)
{
    for (int i = 0; i < l->n; i++) {
        const idb_sql_item *it = &l->items[i];
        if (i)
            sb_puts(b, ", ");
        if (it->set_names) {
            sb_putc(b, '(');
            p_names(b, it->set_names, it->nset_names);
            sb_putc(b, ')');
        } else {
            p_name(b, &it->name);
        }
        sb_puts(b, " = ");
        p_expr(b, it->expr);
    }
}

static void p_returning(idb_sql_sbuf *b, const idb_sql_list *l)
{
    if (l) {
        sb_puts(b, " RETURNING ");
        p_result(b, l);
    }
}

static void p_onconf(idb_sql_sbuf *b, int conflict)
{
    if (conflict) {
        sb_puts(b, " ON CONFLICT ");
        sb_puts(b, conflict_words[conflict]);
    }
}

/* ---- DML ---- */

static void p_insert(idb_sql_sbuf *b, const idb_sql_insert *ins)
{
    if (ins->with)
        p_with(b, ins->with);
    if (ins->replace_into) {
        sb_puts(b, "REPLACE INTO ");
    } else {
        sb_puts(b, "INSERT ");
        if (ins->conflict) {
            sb_puts(b, "OR ");
            sb_puts(b, conflict_words[ins->conflict]);
            sb_putc(b, ' ');
        }
        sb_puts(b, "INTO ");
    }
    p_qualified(b, &ins->target);
    if (ins->has_columns) {
        sb_puts(b, " (");
        p_names(b, ins->columns, ins->ncolumns);
        sb_putc(b, ')');
    }
    if (ins->default_values) {
        sb_puts(b, " DEFAULT VALUES");
        p_returning(b, ins->returning);
        return;
    }
    sb_putc(b, ' ');
    p_select(b, ins->select);
    /* a SELECT with a FROM and nothing after it would take ON as a join constraint */
    const idb_sql_select *s = ins->select;
    if (ins->upsert && !s->is_values && s->from && !s->where && !s->group_by && !s->having &&
        !s->windows && !s->order_by && !s->limit)
        sb_puts(b, " WHERE true");
    for (const idb_sql_upsert *u = ins->upsert; u; u = u->next) {
        sb_puts(b, " ON CONFLICT");
        if (u->target) {
            sb_puts(b, " (");
            p_sortlist(b, u->target);
            sb_putc(b, ')');
            if (u->target_where) {
                sb_puts(b, " WHERE ");
                p_expr(b, u->target_where);
            }
        }
        if (u->do_nothing) {
            sb_puts(b, " DO NOTHING");
        } else {
            sb_puts(b, " DO UPDATE SET ");
            p_setlist(b, u->set);
            if (u->where) {
                sb_puts(b, " WHERE ");
                p_expr(b, u->where);
            }
        }
    }
    p_returning(b, ins->returning);
}

static void p_indexed(idb_sql_sbuf *b, const idb_sql_name *by, int not_indexed)
{
    if (by->z) {
        sb_puts(b, " INDEXED BY ");
        p_name(b, by);
    } else if (not_indexed) {
        sb_puts(b, " NOT INDEXED");
    }
}

static void p_update(idb_sql_sbuf *b, const idb_sql_update *u)
{
    if (u->with)
        p_with(b, u->with);
    sb_puts(b, "UPDATE ");
    if (u->conflict) {
        sb_puts(b, "OR ");
        sb_puts(b, conflict_words[u->conflict]);
        sb_putc(b, ' ');
    }
    p_qualified(b, &u->target);
    p_indexed(b, &u->indexed_by, u->not_indexed);
    sb_puts(b, " SET ");
    p_setlist(b, u->set);
    if (u->from) {
        sb_puts(b, " FROM ");
        p_src(b, u->from);
    }
    if (u->where) {
        sb_puts(b, " WHERE ");
        p_expr(b, u->where);
    }
    p_returning(b, u->returning);
}

static void p_delete(idb_sql_sbuf *b, const idb_sql_delete *d)
{
    if (d->with)
        p_with(b, d->with);
    sb_puts(b, "DELETE FROM ");
    p_qualified(b, &d->target);
    p_indexed(b, &d->indexed_by, d->not_indexed);
    if (d->where) {
        sb_puts(b, " WHERE ");
        p_expr(b, d->where);
    }
    p_returning(b, d->returning);
}

/* ---- CREATE TABLE ---- */

static void p_defer(idb_sql_sbuf *b, int defer, int initially)
{
    if (!defer)
        return;
    sb_puts(b, defer == IDB_SQL_DEFER_NOT ? " NOT DEFERRABLE" : " DEFERRABLE");
    if (initially)
        sb_puts(b, initially == IDB_SQL_INIT_DEFERRED ? " INITIALLY DEFERRED"
                                                      : " INITIALLY IMMEDIATE");
}

static void p_fk(idb_sql_sbuf *b, const idb_sql_fk *fk)
{
    static const char *const actions[] = {"", "SET NULL", "SET DEFAULT", "CASCADE", "RESTRICT",
                                          "NO ACTION"};
    sb_puts(b, " REFERENCES ");
    p_name(b, &fk->table);
    if (fk->has_columns) {
        sb_putc(b, '(');
        p_names(b, fk->columns, fk->ncolumns);
        sb_putc(b, ')');
    }
    for (int i = 0; i < fk->nargs; i++) {
        const struct idb_sql_fk_arg *a = &fk->args[i];
        if (a->name.z) {
            sb_puts(b, " MATCH ");
            p_name(b, &a->name);
            continue;
        }
        sb_puts(b, a->kind == IDB_SQL_FK_ARG_INSERT ? " ON INSERT "
                   : a->kind == IDB_SQL_FK_ARG_DELETE ? " ON DELETE " : " ON UPDATE ");
        sb_puts(b, actions[a->action]);
    }
}

static void p_default(idb_sql_sbuf *b, const idb_sql_expr *e)
{
    const idb_sql_expr *t = e->kind == IDB_SQL_E_UNARY ? e->left : e;
    int term = t->kind == IDB_SQL_E_INTEGER || t->kind == IDB_SQL_E_FLOAT ||
               t->kind == IDB_SQL_E_STRING || t->kind == IDB_SQL_E_BLOB ||
               t->kind == IDB_SQL_E_NULL ||
               (t->kind == IDB_SQL_E_FUNCTION && (t->flags & IDB_SQL_F_CTIME));
    sb_puts(b, " DEFAULT ");
    if (e->kind == IDB_SQL_E_ID) {
        p_name(b, &e->names[0]);
    } else if (term && (e == t || e->op == IDB_SQL_OP_NEG)) {
        if (e != t)
            sb_putc(b, '-');
        p_expr(b, t);
    } else {
        sb_putc(b, '(');
        p_expr(b, e);
        sb_putc(b, ')');
    }
}

static void p_col_constraint(idb_sql_sbuf *b, const idb_sql_col_constraint *c)
{
    switch (c->kind) {
    case IDB_SQL_CC_NAME: sb_puts(b, " CONSTRAINT "); p_name(b, &c->name); return;
    case IDB_SQL_CC_NULL: sb_puts(b, " NULL"); p_onconf(b, c->conflict); return;
    case IDB_SQL_CC_NOT_NULL: sb_puts(b, " NOT NULL"); p_onconf(b, c->conflict); return;
    case IDB_SQL_CC_PRIMARY_KEY:
        sb_puts(b, " PRIMARY KEY");
        if (c->sort)
            sb_puts(b, c->sort == IDB_SQL_SORT_ASC ? " ASC" : " DESC");
        p_onconf(b, c->conflict);
        if (c->autoincrement)
            sb_puts(b, " AUTOINCREMENT");
        return;
    case IDB_SQL_CC_UNIQUE: sb_puts(b, " UNIQUE"); p_onconf(b, c->conflict); return;
    case IDB_SQL_CC_CHECK:
        sb_puts(b, " CHECK (");
        p_expr(b, c->expr);
        sb_putc(b, ')');
        return;
    case IDB_SQL_CC_DEFAULT: p_default(b, c->expr); return;
    case IDB_SQL_CC_COLLATE: sb_puts(b, " COLLATE "); p_name(b, &c->name); return;
    case IDB_SQL_CC_REFERENCES: p_fk(b, &c->fk); return;
    case IDB_SQL_CC_DEFER: p_defer(b, c->defer, c->initially); return;
    case IDB_SQL_CC_GENERATED:
        /* always the AS form: after a type, GENERATED ALWAYS would be read as more type words */
        sb_puts(b, " AS (");
        p_expr(b, c->expr);
        sb_putc(b, ')');
        if (c->gen_type) {
            sb_putc(b, ' ');
            sb_puts(b, c->gen_type);
        }
        return;
    default:
        return;
    }
}

static void p_column(idb_sql_sbuf *b, const idb_sql_column *col)
{
    p_name(b, &col->name);
    if (col->type && *col->type) {
        sb_putc(b, ' ');
        p_type(b, col->type, 1);
    }
    for (int i = 0; i < col->ncons; i++)
        p_col_constraint(b, &col->cons[i]);
}

static void p_table_constraint(idb_sql_sbuf *b, const idb_sql_table_constraint *c)
{
    sb_puts(b, c->comma_before ? ", " : " ");
    switch (c->kind) {
    case IDB_SQL_TC_NAME: sb_puts(b, "CONSTRAINT "); p_name(b, &c->name); return;
    case IDB_SQL_TC_PRIMARY_KEY:
    case IDB_SQL_TC_UNIQUE:
        sb_puts(b, c->kind == IDB_SQL_TC_UNIQUE ? "UNIQUE (" : "PRIMARY KEY (");
        p_sortlist(b, c->columns);
        if (c->autoincrement)
            sb_puts(b, " AUTOINCREMENT");
        sb_putc(b, ')');
        p_onconf(b, c->conflict);
        return;
    case IDB_SQL_TC_CHECK:
        sb_puts(b, "CHECK (");
        p_expr(b, c->expr);
        sb_putc(b, ')');
        p_onconf(b, c->conflict);
        return;
    default:
        sb_puts(b, "FOREIGN KEY (");
        for (int i = 0; i < c->columns->n; i++) {
            if (i)
                sb_puts(b, ", ");
            p_name(b, &c->columns->items[i].name);
        }
        sb_putc(b, ')');
        p_fk(b, &c->fk);
        p_defer(b, c->fk.defer, c->fk.initially);
        return;
    }
}

static void p_create_table(idb_sql_sbuf *b, const idb_sql_create_table *ct)
{
    sb_puts(b, ct->temp ? "CREATE TEMP TABLE " : "CREATE TABLE ");
    if (ct->if_not_exists)
        sb_puts(b, "IF NOT EXISTS ");
    p_two_part(b, &ct->schema, &ct->name);
    if (ct->as_select) {
        sb_puts(b, " AS ");
        p_select(b, ct->as_select);
        return;
    }
    sb_puts(b, " (");
    for (int i = 0; i < ct->ncolumns; i++) {
        if (i)
            sb_puts(b, ", ");
        p_column(b, &ct->columns[i]);
    }
    for (int i = 0; i < ct->ncons; i++)
        p_table_constraint(b, &ct->cons[i]);
    sb_putc(b, ')');
    for (int i = 0; i < ct->noptions; i++) {
        sb_puts(b, i ? ", " : " ");
        if (ct->opts[i].without)
            sb_puts(b, "WITHOUT ");
        p_name(b, &ct->opts[i].name);
    }
}

/* ---- the other DDL ---- */

static void p_create_other(idb_sql_sbuf *b, const idb_sql_stmt *s)
{
    if (s->kind == IDB_SQL_STMT_CREATE_INDEX) {
        const idb_sql_create_index *ci = &s->u.create_index;
        sb_puts(b, ci->unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ");
        if (ci->if_not_exists)
            sb_puts(b, "IF NOT EXISTS ");
        p_two_part(b, &ci->schema, &ci->name);
        sb_puts(b, " ON ");
        p_name(b, &ci->table);
        sb_puts(b, " (");
        p_sortlist(b, ci->columns);
        sb_putc(b, ')');
        if (ci->where) {
            sb_puts(b, " WHERE ");
            p_expr(b, ci->where);
        }
    } else if (s->kind == IDB_SQL_STMT_CREATE_VIEW) {
        const idb_sql_create_view *cv = &s->u.create_view;
        sb_puts(b, cv->temp ? "CREATE TEMP VIEW " : "CREATE VIEW ");
        if (cv->if_not_exists)
            sb_puts(b, "IF NOT EXISTS ");
        p_two_part(b, &cv->schema, &cv->name);
        if (cv->has_columns) {
            sb_puts(b, " (");
            p_names(b, cv->columns, cv->ncolumns);
            sb_putc(b, ')');
        }
        sb_puts(b, " AS ");
        p_select(b, cv->select);
    } else {
        const idb_sql_create_vtab *cv = &s->u.create_vtab;
        sb_puts(b, "CREATE VIRTUAL TABLE ");
        if (cv->if_not_exists)
            sb_puts(b, "IF NOT EXISTS ");
        p_two_part(b, &cv->schema, &cv->name);
        sb_puts(b, " USING ");
        p_name(b, &cv->module);
        if (cv->has_args) {
            sb_putc(b, '(');
            for (int i = 0; i < cv->nargs; i++) {
                if (i)
                    sb_puts(b, ", ");
                sb_putn(b, cv->arg_text[i], cv->args[i].len);
            }
            sb_putc(b, ')');
        }
    }
}

static void p_trigger(idb_sql_sbuf *b, const idb_sql_stmt *s)
{
    const idb_sql_create_trigger *tr = &s->u.create_trigger;
    static const char *const times[] = {"", " BEFORE", " AFTER", " INSTEAD OF"};
    static const char *const events[] = {"", " DELETE", " INSERT", " UPDATE"};

    sb_puts(b, tr->temp ? "CREATE TEMP TRIGGER " : "CREATE TRIGGER ");
    if (tr->if_not_exists)
        sb_puts(b, "IF NOT EXISTS ");
    p_two_part(b, &tr->schema, &tr->name);
    sb_puts(b, times[tr->time]);
    sb_puts(b, events[tr->event]);
    if (tr->nof_columns) {
        sb_puts(b, " OF ");
        p_names(b, tr->of_columns, tr->nof_columns);
    }
    sb_puts(b, " ON ");
    p_two_part(b, &tr->table_schema, &tr->table);
    if (tr->for_each_row)
        sb_puts(b, " FOR EACH ROW");
    if (tr->when) {
        sb_puts(b, " WHEN ");
        p_expr(b, tr->when);
    }
    sb_puts(b, " BEGIN ");
    for (int i = 0; i < tr->nsteps; i++) {
        idb_sql_stmt step = *tr->steps[i];
        step.explain = 0;
        idb_sql_print_into(b, &step);
        sb_puts(b, "; ");
    }
    sb_puts(b, "END");
}

static void p_alter(idb_sql_sbuf *b, const idb_sql_alter *a)
{
    const char *col = a->column_kw ? "COLUMN " : "";

    sb_puts(b, "ALTER TABLE ");
    p_two_part(b, &a->schema, &a->table);
    switch (a->action) {
    case IDB_SQL_ALTER_RENAME_TABLE: sb_puts(b, " RENAME TO "); p_name(b, &a->new_name); return;
    case IDB_SQL_ALTER_RENAME_COLUMN:
        sb_printf(b, " RENAME %s", col);
        p_name(b, &a->name);
        sb_puts(b, " TO ");
        p_name(b, &a->new_name);
        return;
    case IDB_SQL_ALTER_ADD_COLUMN: sb_printf(b, " ADD %s", col); p_column(b, &a->column); return;
    case IDB_SQL_ALTER_DROP_COLUMN: sb_printf(b, " DROP %s", col); p_name(b, &a->name); return;
    case IDB_SQL_ALTER_DROP_CONSTRAINT: sb_puts(b, " DROP CONSTRAINT "); p_name(b, &a->name); return;
    case IDB_SQL_ALTER_DROP_NOT_NULL:
    case IDB_SQL_ALTER_SET_NOT_NULL:
        sb_printf(b, " ALTER %s", col);
        p_name(b, &a->name);
        sb_puts(b, a->action == IDB_SQL_ALTER_DROP_NOT_NULL ? " DROP NOT NULL" : " SET NOT NULL");
        p_onconf(b, a->conflict);
        return;
    default:
        sb_puts(b, " ADD ");
        if (a->constraint_name.z) {
            sb_puts(b, "CONSTRAINT ");
            p_name(b, &a->constraint_name);
            sb_putc(b, ' ');
        }
        sb_puts(b, "CHECK (");
        p_expr(b, a->check);
        sb_putc(b, ')');
        p_onconf(b, a->conflict);
    }
}

/* ---- transactions, PRAGMA, the rest ---- */

static void p_txn(idb_sql_sbuf *b, const idb_sql_stmt *s)
{
    const idb_sql_txn *t = &s->u.txn;
    static const char *const modes[] = {"", " DEFERRED", " IMMEDIATE", " EXCLUSIVE"};

    switch (s->kind) {
    case IDB_SQL_STMT_BEGIN: sb_puts(b, "BEGIN"); sb_puts(b, modes[t->mode]); break;
    case IDB_SQL_STMT_COMMIT: sb_puts(b, t->end_kw ? "END" : "COMMIT"); break;
    case IDB_SQL_STMT_ROLLBACK: sb_puts(b, "ROLLBACK"); break;
    case IDB_SQL_STMT_SAVEPOINT: sb_puts(b, "SAVEPOINT "); p_name(b, &t->savepoint); return;
    default:
        sb_puts(b, t->savepoint_kw ? "RELEASE SAVEPOINT " : "RELEASE ");
        p_name(b, &t->savepoint);
        return;
    }
    if (t->transaction_kw) {
        sb_puts(b, " TRANSACTION");
        if (t->txn_name.z) {
            sb_putc(b, ' ');
            p_name(b, &t->txn_name);
        }
    }
    if (s->kind == IDB_SQL_STMT_ROLLBACK && t->savepoint.z) {
        sb_puts(b, t->savepoint_kw ? " TO SAVEPOINT " : " TO ");
        p_name(b, &t->savepoint);
    }
}

static void p_pragma(idb_sql_sbuf *b, const idb_sql_pragma *pr)
{
    sb_puts(b, "PRAGMA ");
    p_two_part(b, &pr->schema, &pr->name);
    if (!pr->has_value)
        return;
    sb_puts(b, pr->paren ? "(" : " = ");
    if (pr->negative)
        sb_putc(b, '-');
    if (pr->value_quote || pr->value_is_name) {
        idb_sql_name n = {pr->value, pr->value_quote};
        p_name(b, &n);
    } else {
        sb_puts(b, pr->value);
    }
    if (pr->paren)
        sb_putc(b, ')');
}

static void p_misc(idb_sql_sbuf *b, const idb_sql_stmt *s)
{
    const idb_sql_misc *m = &s->u.misc;

    switch (s->kind) {
    case IDB_SQL_STMT_VACUUM:
        sb_puts(b, "VACUUM");
        if (m->has_name) {
            sb_putc(b, ' ');
            p_name(b, &m->name);
        }
        if (m->expr) {
            sb_puts(b, " INTO ");
            p_expr(b, m->expr);
        }
        return;
    case IDB_SQL_STMT_ATTACH:
        sb_puts(b, m->database_kw ? "ATTACH DATABASE " : "ATTACH ");
        p_expr(b, m->expr);
        sb_puts(b, " AS ");
        p_expr(b, m->expr2);
        if (m->key) {
            sb_puts(b, " KEY ");
            p_expr(b, m->key);
        }
        return;
    case IDB_SQL_STMT_DETACH:
        sb_puts(b, m->database_kw ? "DETACH DATABASE " : "DETACH ");
        p_expr(b, m->expr);
        return;
    default:
        sb_puts(b, s->kind == IDB_SQL_STMT_REINDEX ? "REINDEX" : "ANALYZE");
        if (m->has_name) {
            sb_putc(b, ' ');
            p_two_part(b, &m->schema, &m->name);
        }
    }
}

void idb_sql_print_into(idb_sql_sbuf *b, const idb_sql_stmt *s)
{
    static const char *const drops[] = {"", "DROP TABLE ", "DROP INDEX ", "DROP VIEW ",
                                        "DROP TRIGGER "};

    if (s->explain)
        sb_puts(b, s->explain == IDB_SQL_EXPLAIN_QUERY_PLAN ? "EXPLAIN QUERY PLAN " : "EXPLAIN ");
    switch (s->kind) {
    case IDB_SQL_STMT_SELECT: p_select(b, s->u.select); return;
    case IDB_SQL_STMT_INSERT: p_insert(b, &s->u.insert); return;
    case IDB_SQL_STMT_UPDATE: p_update(b, &s->u.update); return;
    case IDB_SQL_STMT_DELETE: p_delete(b, &s->u.del); return;
    case IDB_SQL_STMT_CREATE_TABLE: p_create_table(b, &s->u.create_table); return;
    case IDB_SQL_STMT_CREATE_INDEX:
    case IDB_SQL_STMT_CREATE_VIEW:
    case IDB_SQL_STMT_CREATE_VTAB: p_create_other(b, s); return;
    case IDB_SQL_STMT_CREATE_TRIGGER: p_trigger(b, s); return;
    case IDB_SQL_STMT_DROP:
        sb_puts(b, drops[s->u.drop.what]);
        if (s->u.drop.if_exists)
            sb_puts(b, "IF EXISTS ");
        p_two_part(b, &s->u.drop.schema, &s->u.drop.name);
        return;
    case IDB_SQL_STMT_ALTER: p_alter(b, &s->u.alter); return;
    case IDB_SQL_STMT_PRAGMA: p_pragma(b, &s->u.pragma); return;
    case IDB_SQL_STMT_VACUUM: case IDB_SQL_STMT_ATTACH: case IDB_SQL_STMT_DETACH:
    case IDB_SQL_STMT_REINDEX: case IDB_SQL_STMT_ANALYZE: p_misc(b, s); return;
    default: p_txn(b, s); return;
    }
}

size_t idb_sql_print(const idb_sql_stmt *stmt, char *buf, size_t cap)
{
    idb_sql_sbuf b;

    sb_init(&b, buf, cap);
    if (stmt)
        idb_sql_print_into(&b, stmt);
    return b.len;
}
