/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file features.c
 * @brief Feature scan over a statement tree and the "unsupported: <what>" check (features.h).
 *
 * @status Complete for every node in ast.h.
 * @issues None
 * @todo None
 */
#include <stdio.h>
#include <string.h>

#include "sql/features.h"

static const struct { const char *what; int phase; } table[] = {
#define X(tag, what, phase) {what, phase},
#include "sql/features.def"
#undef X
};

const char *idb_sql_feature_name(int f)
{
    return f >= 0 && f < IDB_SQL_FEAT_COUNT ? table[f].what : "?";
}

int idb_sql_feature_phase(int f)
{
    return f >= 0 && f < IDB_SQL_FEAT_COUNT ? table[f].phase : 0;
}

/* ASCII case-insensitive equality (table names). */
static int ieq_ascii(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y)
            return 0;
    }
    return *a == *b;
}

static void set(idb_sql_features *u, int f)
{
    u->bits[f / 64] |= 1ULL << (f % 64);
}

int idb_sql_features_has(const idb_sql_features *u, int f)
{
    return (u->bits[f / 64] >> (f % 64)) & 1;
}

static void scan_expr(idb_sql_features *u, const idb_sql_expr *e);
static void scan_select(idb_sql_features *u, const idb_sql_select *s);
static void scan_stmt(idb_sql_features *u, const idb_sql_stmt *s);

static void scan_list(idb_sql_features *u, const idb_sql_list *l)
{
    for (int i = 0; l && i < l->n; i++) {
        if (l->items[i].nulls)
            set(u, IDB_SQL_FEAT_SEL_NULLS_ORDER);
        if (l->items[i].expr)
            scan_expr(u, l->items[i].expr);
    }
}

static void scan_window(idb_sql_features *u, const idb_sql_window *w)
{
    scan_list(u, w->partition);
    scan_list(u, w->order);
    if (w->start_expr)
        scan_expr(u, w->start_expr);
    if (w->end_expr)
        scan_expr(u, w->end_expr);
}

static void scan_expr_kind(idb_sql_features *u, const idb_sql_expr *e)
{
    switch (e->kind) {
    case IDB_SQL_E_VARIABLE:
        if (e->text[0] != '?')
            set(u, IDB_SQL_FEAT_EXPR_NAMED_PARAM);
        break;
    case IDB_SQL_E_BINARY:
        if (e->op == IDB_SQL_OP_PTR || e->op == IDB_SQL_OP_PTR2)
            set(u, IDB_SQL_FEAT_EXPR_JSON_ARROW);
        break;
    case IDB_SQL_E_LIKE: {
        const char *w = e->names[0].z;
        set(u, strcmp(w, "GLOB") == 0     ? IDB_SQL_FEAT_EXPR_GLOB
               : strcmp(w, "REGEXP") == 0 ? IDB_SQL_FEAT_EXPR_REGEXP
               : strcmp(w, "MATCH") == 0  ? IDB_SQL_FEAT_EXPR_MATCH
                                          : IDB_SQL_FEAT_EXPR_LIKE);
        if (e->third)
            set(u, IDB_SQL_FEAT_EXPR_ESCAPE);
        break;
    }
    case IDB_SQL_E_IN:
        if (e->select)
            set(u, IDB_SQL_FEAT_EXPR_IN_SELECT);
        if (e->flags & IDB_SQL_F_IN_TABLE)
            set(u, IDB_SQL_FEAT_EXPR_IN_TABLE);
        break;
    case IDB_SQL_E_SUBQUERY: set(u, IDB_SQL_FEAT_EXPR_SUBQUERY); break;
    case IDB_SQL_E_EXISTS: set(u, IDB_SQL_FEAT_EXPR_EXISTS); break;
    case IDB_SQL_E_CASE: set(u, IDB_SQL_FEAT_EXPR_CASE); break;
    case IDB_SQL_E_CAST: set(u, IDB_SQL_FEAT_EXPR_CAST); break;
    case IDB_SQL_E_COLLATE: set(u, IDB_SQL_FEAT_EXPR_COLLATE); break;
    case IDB_SQL_E_VECTOR: set(u, IDB_SQL_FEAT_EXPR_ROW_VALUE); break;
    case IDB_SQL_E_RAISE: set(u, IDB_SQL_FEAT_EXPR_RAISE); break;
    case IDB_SQL_E_FUNCTION:
        if (e->window)
            set(u, IDB_SQL_FEAT_EXPR_WINDOW_FUNCTION);
        if (e->filter)
            set(u, IDB_SQL_FEAT_EXPR_FILTER);
        if (e->order_by)
            set(u, IDB_SQL_FEAT_EXPR_ORDERED_AGGREGATE);
        if (e->flags & IDB_SQL_F_DISTINCT)
            set(u, IDB_SQL_FEAT_EXPR_DISTINCT_AGGREGATE);
        break;
    default:
        break;
    }
}

static void scan_expr(idb_sql_features *u, const idb_sql_expr *e)
{
    /* the left spine (a + b + c + ...) iteratively, the rest recursively */
    for (; e; e = e->left) {
        scan_expr_kind(u, e);
        if (e->right)
            scan_expr(u, e->right);
        if (e->third)
            scan_expr(u, e->third);
        scan_list(u, e->list);
        scan_list(u, e->order_by);
        if (e->select)
            scan_select(u, e->select);
        if (e->filter)
            scan_expr(u, e->filter);
        if (e->window)
            scan_window(u, e->window);
    }
}

static void scan_src(idb_sql_features *u, const idb_sql_src *s)
{
    for (int i = 0; s && i < s->n; i++) {
        const idb_sql_src_item *it = &s->items[i];
        if (i) {
            set(u, IDB_SQL_FEAT_FROM_JOIN);
            if (it->join & IDB_SQL_JOIN_RIGHT)
                set(u, IDB_SQL_FEAT_FROM_RIGHT_JOIN);
            else if (it->join & IDB_SQL_JOIN_LEFT)
                set(u, IDB_SQL_FEAT_FROM_LEFT_JOIN);
            if (it->join & IDB_SQL_JOIN_NATURAL)
                set(u, IDB_SQL_FEAT_FROM_NATURAL);
        }
        if (it->has_using)
            set(u, IDB_SQL_FEAT_FROM_USING);
        if (it->subquery || it->nested)
            set(u, IDB_SQL_FEAT_FROM_SUBQUERY);
        if (it->has_args)
            set(u, it->table.z && !it->schema.z && ieq_ascii(it->table.z, "pragma_table_info")
                       ? IDB_SQL_FEAT_FROM_PRAGMA_TABLE_INFO : IDB_SQL_FEAT_FROM_TABLE_FUNCTION);
        if (it->indexed_by.z || it->not_indexed)
            set(u, IDB_SQL_FEAT_FROM_INDEXED_BY);
        scan_list(u, it->args);
        if (it->subquery)
            scan_select(u, it->subquery);
        scan_src(u, it->nested);
        if (it->on)
            scan_expr(u, it->on);
    }
}

static void scan_with(idb_sql_features *u, const idb_sql_with *w)
{
    if (!w)
        return;
    set(u, IDB_SQL_FEAT_SEL_CTE);
    if (w->recursive)
        set(u, IDB_SQL_FEAT_SEL_CTE_RECURSIVE);
    for (int i = 0; i < w->n; i++) {
        if (w->ctes[i].materialized)
            set(u, IDB_SQL_FEAT_SEL_CTE_MATERIALIZED);
        scan_select(u, w->ctes[i].select);
    }
}

static void scan_select(idb_sql_features *u, const idb_sql_select *s)
{
    static const int compound[] = {0, IDB_SQL_FEAT_SEL_UNION, IDB_SQL_FEAT_SEL_UNION_ALL,
                                   IDB_SQL_FEAT_SEL_INTERSECT, IDB_SQL_FEAT_SEL_EXCEPT};
    for (; s; s = s->prior) {
        scan_with(u, s->with);
        if (s->compound_op)
            set(u, compound[s->compound_op]);
        if (s->is_values)
            set(u, IDB_SQL_FEAT_SEL_VALUES);
        for (int i = 0; i < s->nrows; i++)
            scan_list(u, s->rows[i]);
        if (s->distinct == IDB_SQL_DISTINCT_DISTINCT)
            set(u, IDB_SQL_FEAT_SEL_DISTINCT);
        scan_list(u, s->result);
        scan_src(u, s->from);
        if (s->where)
            scan_expr(u, s->where);
        if (s->group_by)
            set(u, IDB_SQL_FEAT_SEL_GROUP_BY);
        scan_list(u, s->group_by);
        if (s->having) {
            set(u, IDB_SQL_FEAT_SEL_HAVING);
            scan_expr(u, s->having);
        }
        if (s->windows)
            set(u, IDB_SQL_FEAT_SEL_WINDOW_CLAUSE);
        for (const idb_sql_window *w = s->windows; w; w = w->next)
            scan_window(u, w);
        if (s->order_by)
            set(u, IDB_SQL_FEAT_SEL_ORDER_BY);
        scan_list(u, s->order_by);
        if (s->limit) {
            set(u, IDB_SQL_FEAT_SEL_LIMIT);
            scan_expr(u, s->limit);
        }
        if (s->offset) {
            set(u, IDB_SQL_FEAT_SEL_OFFSET);
            scan_expr(u, s->offset);
        }
    }
}

static void scan_fk(idb_sql_features *u, const idb_sql_fk *fk, int defer)
{
    set(u, IDB_SQL_FEAT_DDL_FOREIGN_KEY);
    if (fk->defer == IDB_SQL_DEFER_YES || defer == IDB_SQL_DEFER_YES)
        set(u, IDB_SQL_FEAT_DDL_DEFERRABLE);
}

static void scan_column(idb_sql_features *u, const idb_sql_column *c)
{
    for (int i = 0; i < c->ncons; i++) {
        const idb_sql_col_constraint *k = &c->cons[i];
        switch (k->kind) {
        case IDB_SQL_CC_GENERATED: set(u, IDB_SQL_FEAT_DDL_GENERATED_COLUMN); break;
        case IDB_SQL_CC_COLLATE: set(u, IDB_SQL_FEAT_DDL_COLUMN_COLLATE); break;
        case IDB_SQL_CC_CHECK: set(u, IDB_SQL_FEAT_DDL_CHECK); break;
        case IDB_SQL_CC_REFERENCES: scan_fk(u, &k->fk, 0); break;
        case IDB_SQL_CC_DEFER:
            if (k->defer == IDB_SQL_DEFER_YES)
                set(u, IDB_SQL_FEAT_DDL_DEFERRABLE);
            break;
        case IDB_SQL_CC_PRIMARY_KEY:
            if (k->autoincrement)
                set(u, IDB_SQL_FEAT_DDL_AUTOINCREMENT);
            break;
        default:
            break;
        }
        if (k->expr)
            scan_expr(u, k->expr);
    }
}

static void scan_create_table(idb_sql_features *u, const idb_sql_create_table *ct)
{
    if (ct->temp)
        set(u, IDB_SQL_FEAT_DDL_TEMP);
    if (ct->as_select) {
        set(u, IDB_SQL_FEAT_DDL_CREATE_AS_SELECT);
        scan_select(u, ct->as_select);
    }
    if (ct->options & IDB_SQL_TABLE_WITHOUT_ROWID)
        set(u, IDB_SQL_FEAT_DDL_WITHOUT_ROWID);
    if (ct->options & IDB_SQL_TABLE_STRICT)
        set(u, IDB_SQL_FEAT_DDL_STRICT);
    for (int i = 0; i < ct->ncolumns; i++)
        scan_column(u, &ct->columns[i]);
    for (int i = 0; i < ct->ncons; i++) {
        const idb_sql_table_constraint *c = &ct->cons[i];
        if (c->kind == IDB_SQL_TC_CHECK)
            set(u, IDB_SQL_FEAT_DDL_CHECK);
        if (c->kind == IDB_SQL_TC_FOREIGN_KEY)
            scan_fk(u, &c->fk, 0);
        if (c->autoincrement)
            set(u, IDB_SQL_FEAT_DDL_AUTOINCREMENT);
        if (c->expr)
            scan_expr(u, c->expr);
        if (c->kind != IDB_SQL_TC_FOREIGN_KEY)
            scan_list(u, c->columns);
    }
}

static void scan_dml(idb_sql_features *u, const idb_sql_stmt *s)
{
    if (s->kind == IDB_SQL_STMT_INSERT) {
        const idb_sql_insert *x = &s->u.insert;
        set(u, IDB_SQL_FEAT_STMT_INSERT);
        if (x->with)
            set(u, IDB_SQL_FEAT_DML_WITH);
        scan_with(u, x->with);
        if (x->conflict && !x->replace_into)
            set(u, IDB_SQL_FEAT_DML_OR_CONFLICT);
        if (x->replace_into)
            set(u, IDB_SQL_FEAT_DML_OR_CONFLICT);
        if (x->default_values)
            set(u, IDB_SQL_FEAT_DML_DEFAULT_VALUES);
        if (x->select) {
            if (!x->select->is_values || x->select->prior)
                set(u, IDB_SQL_FEAT_DML_INSERT_SELECT);
            for (const idb_sql_select *v = x->select; v; v = v->prior)
                for (int i = 0; i < v->nrows; i++)
                    scan_list(u, v->rows[i]);
            if (!x->select->is_values || x->select->prior || x->select->with)
                scan_select(u, x->select);
        }
        for (const idb_sql_upsert *up = x->upsert; up; up = up->next) {
            set(u, IDB_SQL_FEAT_DML_UPSERT);
            scan_list(u, up->target);
            if (up->target_where)
                scan_expr(u, up->target_where);
            scan_list(u, up->set);
            if (up->where)
                scan_expr(u, up->where);
        }
        if (x->returning) {
            set(u, IDB_SQL_FEAT_DML_RETURNING);
            scan_list(u, x->returning);
        }
    } else if (s->kind == IDB_SQL_STMT_UPDATE) {
        const idb_sql_update *x = &s->u.update;
        set(u, IDB_SQL_FEAT_STMT_UPDATE);
        if (x->with)
            set(u, IDB_SQL_FEAT_DML_WITH);
        scan_with(u, x->with);
        if (x->conflict)
            set(u, IDB_SQL_FEAT_DML_OR_CONFLICT);
        if (x->indexed_by.z || x->not_indexed)
            set(u, IDB_SQL_FEAT_FROM_INDEXED_BY);
        for (int i = 0; i < x->set->n; i++)
            if (x->set->items[i].set_names)
                set(u, IDB_SQL_FEAT_DML_ROW_VALUE_SET);
        scan_list(u, x->set);
        if (x->from) {
            set(u, IDB_SQL_FEAT_DML_UPDATE_FROM);
            scan_src(u, x->from);
        }
        if (x->where)
            scan_expr(u, x->where);
        if (x->returning) {
            set(u, IDB_SQL_FEAT_DML_RETURNING);
            scan_list(u, x->returning);
        }
    } else {
        const idb_sql_delete *x = &s->u.del;
        set(u, IDB_SQL_FEAT_STMT_DELETE);
        if (x->with)
            set(u, IDB_SQL_FEAT_DML_WITH);
        scan_with(u, x->with);
        if (x->indexed_by.z || x->not_indexed)
            set(u, IDB_SQL_FEAT_FROM_INDEXED_BY);
        if (x->where)
            scan_expr(u, x->where);
        if (x->returning) {
            set(u, IDB_SQL_FEAT_DML_RETURNING);
            scan_list(u, x->returning);
        }
    }
}

static void scan_ddl(idb_sql_features *u, const idb_sql_stmt *s)
{
    switch (s->kind) {
    case IDB_SQL_STMT_CREATE_TABLE:
        set(u, IDB_SQL_FEAT_STMT_CREATE_TABLE);
        scan_create_table(u, &s->u.create_table);
        return;
    case IDB_SQL_STMT_CREATE_INDEX: {
        const idb_sql_create_index *x = &s->u.create_index;
        set(u, IDB_SQL_FEAT_STMT_CREATE_INDEX);
        if (x->where) {
            set(u, IDB_SQL_FEAT_DDL_PARTIAL_INDEX);
            scan_expr(u, x->where);
        }
        for (int i = 0; i < x->columns->n; i++) {
            const idb_sql_expr *c = x->columns->items[i].expr;
            if (c->kind == IDB_SQL_E_COLLATE)
                c = c->left;
            if (c->kind != IDB_SQL_E_ID || c->nnames != 1)
                set(u, IDB_SQL_FEAT_DDL_EXPRESSION_INDEX);
        }
        return;
    }
    case IDB_SQL_STMT_CREATE_VIEW:
        set(u, IDB_SQL_FEAT_STMT_CREATE_VIEW);
        if (s->u.create_view.temp)
            set(u, IDB_SQL_FEAT_DDL_TEMP);
        scan_select(u, s->u.create_view.select);
        return;
    case IDB_SQL_STMT_CREATE_TRIGGER: {
        const idb_sql_create_trigger *x = &s->u.create_trigger;
        set(u, IDB_SQL_FEAT_STMT_CREATE_TRIGGER);
        if (x->temp)
            set(u, IDB_SQL_FEAT_DDL_TEMP);
        if (x->time == IDB_SQL_TRIG_INSTEAD_OF)
            set(u, IDB_SQL_FEAT_DDL_TRIGGER_INSTEAD_OF);
        if (x->when)
            scan_expr(u, x->when);
        for (int i = 0; i < x->nsteps; i++)
            scan_stmt(u, x->steps[i]);
        return;
    }
    case IDB_SQL_STMT_CREATE_VTAB:
        set(u, IDB_SQL_FEAT_STMT_CREATE_VTAB);
        return;
    case IDB_SQL_STMT_DROP:
        set(u, IDB_SQL_FEAT_STMT_DROP);
        return;
    default: {
        const idb_sql_alter *x = &s->u.alter;
        switch (x->action) {
        case IDB_SQL_ALTER_ADD_COLUMN:
            set(u, IDB_SQL_FEAT_STMT_ALTER_ADD_COLUMN);
            scan_column(u, &x->column);
            break;
        case IDB_SQL_ALTER_RENAME_TABLE:
        case IDB_SQL_ALTER_RENAME_COLUMN: set(u, IDB_SQL_FEAT_STMT_ALTER_RENAME); break;
        case IDB_SQL_ALTER_DROP_COLUMN: set(u, IDB_SQL_FEAT_STMT_ALTER_DROP_COLUMN); break;
        default:
            set(u, IDB_SQL_FEAT_STMT_ALTER_CONSTRAINT);
            if (x->check)
                scan_expr(u, x->check);
            break;
        }
        return;
    }
    }
}

static void scan_stmt(idb_sql_features *u, const idb_sql_stmt *s)
{
    if (s->explain)
        set(u, s->explain == IDB_SQL_EXPLAIN_QUERY_PLAN ? IDB_SQL_FEAT_EXPLAIN_QUERY_PLAN
                                                        : IDB_SQL_FEAT_EXPLAIN);
    switch (s->kind) {
    case IDB_SQL_STMT_SELECT:
        set(u, IDB_SQL_FEAT_STMT_SELECT);
        scan_select(u, s->u.select);
        return;
    case IDB_SQL_STMT_INSERT: case IDB_SQL_STMT_UPDATE: case IDB_SQL_STMT_DELETE:
        scan_dml(u, s);
        return;
    case IDB_SQL_STMT_BEGIN: case IDB_SQL_STMT_COMMIT:
        set(u, IDB_SQL_FEAT_STMT_TRANSACTION);
        return;
    case IDB_SQL_STMT_ROLLBACK:
        set(u, s->u.txn.savepoint.z ? IDB_SQL_FEAT_STMT_SAVEPOINT : IDB_SQL_FEAT_STMT_TRANSACTION);
        return;
    case IDB_SQL_STMT_SAVEPOINT: case IDB_SQL_STMT_RELEASE:
        set(u, IDB_SQL_FEAT_STMT_SAVEPOINT);
        return;
    case IDB_SQL_STMT_PRAGMA: set(u, IDB_SQL_FEAT_STMT_PRAGMA); return;
    case IDB_SQL_STMT_VACUUM:
        set(u, s->u.misc.expr ? IDB_SQL_FEAT_STMT_VACUUM_INTO : IDB_SQL_FEAT_STMT_VACUUM);
        return;
    case IDB_SQL_STMT_ATTACH: case IDB_SQL_STMT_DETACH: set(u, IDB_SQL_FEAT_STMT_ATTACH); return;
    case IDB_SQL_STMT_REINDEX: set(u, IDB_SQL_FEAT_STMT_REINDEX); return;
    case IDB_SQL_STMT_ANALYZE: set(u, IDB_SQL_FEAT_STMT_ANALYZE); return;
    default:
        scan_ddl(u, s);
        return;
    }
}

void idb_sql_features_scan(const idb_sql_stmt *stmt, idb_sql_features *used)
{
    memset(used, 0, sizeof *used);
    if (stmt)
        scan_stmt(used, stmt);
}

int idb_sql_first_unsupported(const idb_sql_features *used, int built_phase)
{
    for (int f = 0; f < IDB_SQL_FEAT_COUNT; f++)
        if (idb_sql_features_has(used, f) && table[f].phase > built_phase)
            return f;
    return -1;
}

int idb_sql_unsupported_message(int feature, char *buf, unsigned long cap)
{
    return snprintf(buf, cap, "unsupported: %s", idb_sql_feature_name(feature));
}
