/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ast_dump.c
 * @brief idb_sql_dump: a statement tree as indented text, one node per line, for golden tests and
 *        for comparing two trees (print -> re-parse must dump identically).
 *
 * @status Complete for every node in ast.h.
 * @issues None
 * @todo None
 *
 * The dump holds what the tree means and nothing about how it was spelled: no source offsets,
 * no printer-only flags (parentheses, keyword case), and of a name's quoting only whether it was
 * double-quoted (the one quoting the binder treats differently). With IDB_SQL_DUMP_SPANS it adds
 * the source text SQLite keeps (result-column names, DEFAULT / CHECK / generated text).
 */
#include "sql/parse.h"
#include "sql/sbuf.h"

typedef struct {
    idb_sql_sbuf *b;
    const char *sql;
    unsigned flags;
    int depth;
} dumper;

static void d_stmt(dumper *d, const idb_sql_stmt *s);
static void d_expr(dumper *d, const char *role, const idb_sql_expr *e);
static void d_select(dumper *d, const char *role, const idb_sql_select *s);

static void line(dumper *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void line(dumper *d, const char *fmt, ...)
{
    char tmp[256];
    va_list ap;

    if (d->b->len)
        sb_putc(d->b, '\n');
    for (int i = 0; i < d->depth; i++)
        sb_puts(d->b, "  ");
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0)
        sb_putn(d->b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void str(dumper *d, const char *z)
{
    sb_putc(d->b, '"');
    for (; z && *z; z++) {
        unsigned char c = (unsigned char)*z;
        if (c == '"' || c == '\\')
            sb_printf(d->b, "\\%c", c);
        else if (c < 0x20 || c == 0x7f)
            sb_printf(d->b, "\\x%02x", c);
        else
            sb_putc(d->b, (char)c);
    }
    sb_putc(d->b, '"');
}

/* attribute ` key="value"` (dq marks a double-quoted name) */
static void attr_name(dumper *d, const char *key, const idb_sql_name *n)
{
    if (!n->z)
        return;
    sb_printf(d->b, " %s=", key);
    str(d, n->z);
    if (n->quote == '"')
        sb_puts(d->b, "/dq");
}

static void attr_str(dumper *d, const char *key, const char *v)
{
    if (!v)
        return;
    sb_printf(d->b, " %s=", key);
    str(d, v);
}

static void attr_int(dumper *d, const char *key, int v)
{
    if (v)
        sb_printf(d->b, " %s=%d", key, v);
}

static void attr_span(dumper *d, const char *key, idb_sql_span s)
{
    if (!(d->flags & IDB_SQL_DUMP_SPANS) || !d->sql)
        return;
    sb_printf(d->b, " %s=", key);
    sb_putc(d->b, '"');
    for (uint32_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)d->sql[s.off + i];
        if (c == '"' || c == '\\')
            sb_printf(d->b, "\\%c", c);
        else if (c < 0x20)
            sb_printf(d->b, "\\x%02x", c);
        else
            sb_putc(d->b, (char)c);
    }
    sb_putc(d->b, '"');
}

static void names(dumper *d, const char *key, const idb_sql_name *v, int n, int present)
{
    if (!present && n == 0)
        return;
    line(d, "%s", key);
    for (int i = 0; i < n; i++)
        attr_name(d, "", &v[i]);
}

static void d_list(dumper *d, const char *role, const idb_sql_list *l)
{
    if (!l)
        return;
    line(d, "%s n=%d", role, l->n);
    d->depth++;
    for (int i = 0; i < l->n; i++) {
        const idb_sql_item *it = &l->items[i];
        line(d, "item");
        attr_name(d, "name", &it->name);
        attr_int(d, "sort", it->sort);
        attr_int(d, "nulls", it->nulls);
        if (it->span.len)
            attr_span(d, "span", it->span);
        if (it->set_names) {
            d->depth++;
            names(d, "set", it->set_names, it->nset_names, 1);
            d->depth--;
        }
        if (it->expr) {
            d->depth++;
            d_expr(d, "", it->expr);
            d->depth--;
        }
    }
    d->depth--;
}

/* ---- expressions ---- */

static const char *const kind_names[] = {
    "?", "integer", "float", "string", "blob", "null", "id", "variable", "unary", "binary",
    "like", "isnull", "notnull", "between", "in", "subquery", "exists", "case", "cast",
    "collate", "function", "vector", "raise", "star",
};

static const char *const op_names[] = {
    "", "OR", "AND", "EQ", "NE", "IS", "ISNOT", "LT", "LE", "GT", "GE", "BITAND", "BITOR",
    "LSHIFT", "RSHIFT", "ADD", "SUB", "MUL", "DIV", "REM", "CONCAT", "PTR", "PTR2", "NEG",
    "POS", "NOT", "BITNOT",
};

static void d_window(dumper *d, const char *role, const idb_sql_window *w)
{
    line(d, "%swindow", role);
    attr_name(d, "name", &w->name);
    attr_name(d, "base", &w->base);
    attr_int(d, "ref", w->is_ref);
    attr_int(d, "frame", w->frame);
    attr_int(d, "between", w->between);
    attr_int(d, "start", w->start);
    attr_int(d, "end", w->end);
    attr_int(d, "exclude", w->exclude);
    d->depth++;
    d_list(d, "partition", w->partition);
    d_list(d, "order", w->order);
    if (w->start_expr)
        d_expr(d, "start:", w->start_expr);
    if (w->end_expr)
        d_expr(d, "end:", w->end_expr);
    d->depth--;
}

static void d_expr(dumper *d, const char *role, const idb_sql_expr *e)
{
    int kind = e->kind < (int)(sizeof kind_names / sizeof kind_names[0]) ? e->kind : 0;

    line(d, "%s%s", role, kind_names[kind]);
    if (e->kind == IDB_SQL_E_UNARY || e->kind == IDB_SQL_E_BINARY)
        sb_printf(d->b, " op=%s", e->op < sizeof op_names / sizeof op_names[0] ? op_names[e->op] : "?");
    else if (e->kind == IDB_SQL_E_RAISE || e->kind == IDB_SQL_E_NOTNULL)
        attr_int(d, "op", e->op);
    for (int i = 0; i < e->nnames; i++)
        attr_name(d, "name", &e->names[i]);
    if (e->kind != IDB_SQL_E_VARIABLE || e->text)
        attr_str(d, "text", e->text);
    attr_int(d, "var", e->var_index);
    attr_int(d, "flags", e->flags & ~IDB_SQL_F_PAREN);
    d->depth++;
    if (e->left) d_expr(d, "left:", e->left);
    if (e->right) d_expr(d, "right:", e->right);
    if (e->third) d_expr(d, "third:", e->third);
    d_list(d, "list", e->list);
    if (e->select) d_select(d, "select:", e->select);
    d_list(d, "order_by", e->order_by);
    if (e->filter) d_expr(d, "filter:", e->filter);
    if (e->window) d_window(d, "", e->window);
    d->depth--;
}

/* ---- SELECT ---- */

static void d_with(dumper *d, const idb_sql_with *w)
{
    line(d, "with");
    attr_int(d, "recursive", w->recursive);
    d->depth++;
    for (int i = 0; i < w->n; i++) {
        const idb_sql_cte *c = &w->ctes[i];
        line(d, "cte");
        attr_name(d, "name", &c->name);
        attr_int(d, "materialized", c->materialized);
        d->depth++;
        names(d, "columns", c->columns, c->ncolumns, c->has_columns);
        d_select(d, "", c->select);
        d->depth--;
    }
    d->depth--;
}

static void d_src(dumper *d, const idb_sql_src *s)
{
    line(d, "from n=%d", s->n);
    d->depth++;
    for (int i = 0; i < s->n; i++) {
        const idb_sql_src_item *it = &s->items[i];
        line(d, "table");
        attr_int(d, "join", (int)(it->join & ~(uint32_t)IDB_SQL_JOIN_COMMA));
        attr_name(d, "schema", &it->schema);
        attr_name(d, "name", &it->table);
        attr_name(d, "alias", &it->alias);
        attr_name(d, "indexed_by", &it->indexed_by);
        attr_int(d, "not_indexed", it->not_indexed);
        attr_int(d, "args", it->has_args);
        d->depth++;
        d_list(d, "args", it->args);
        if (it->subquery)
            d_select(d, "", it->subquery);
        if (it->nested)
            d_src(d, it->nested);
        if (it->on)
            d_expr(d, "on:", it->on);
        names(d, "using", it->using_names, it->nusing, it->has_using);
        d->depth--;
    }
    d->depth--;
}

static void d_core(dumper *d, const idb_sql_select *s)
{
    line(d, s->is_values ? "values" : "core");
    attr_int(d, "distinct", s->distinct);
    attr_int(d, "compound", s->compound_op);
    d->depth++;
    for (int i = 0; i < s->nrows; i++)
        d_list(d, "row", s->rows[i]);
    d_list(d, "result", s->result);
    if (s->from) d_src(d, s->from);
    if (s->where) d_expr(d, "where:", s->where);
    d_list(d, "group_by", s->group_by);
    if (s->having) d_expr(d, "having:", s->having);
    for (const idb_sql_window *w = s->windows; w; w = w->next)
        d_window(d, "def:", w);
    d_list(d, "order_by", s->order_by);
    if (s->limit) d_expr(d, "limit:", s->limit);
    if (s->offset) d_expr(d, "offset:", s->offset);
    d->depth--;
}

static void d_select(dumper *d, const char *role, const idb_sql_select *s)
{
    int n = 0;

    for (const idb_sql_select *x = s; x; x = x->prior)
        n++;
    line(d, "%sselect terms=%d", role, n);
    d->depth++;
    if (s->with)
        d_with(d, s->with);
    for (int i = n - 1; i >= 0; i--) {
        const idb_sql_select *x = s;
        for (int k = 0; k < i; k++)
            x = x->prior;
        d_core(d, x);
    }
    d->depth--;
}

/* ---- statements ---- */

static void d_qualified(dumper *d, const char *role, const idb_sql_qualified *q)
{
    line(d, "%s", role);
    attr_name(d, "schema", &q->schema);
    attr_name(d, "name", &q->table);
    attr_name(d, "alias", &q->alias);
}

static void d_fk(dumper *d, const idb_sql_fk *fk)
{
    line(d, "references");
    attr_name(d, "table", &fk->table);
    attr_int(d, "on_delete", fk->on_delete);
    attr_int(d, "on_update", fk->on_update);
    attr_int(d, "on_insert", fk->on_insert);
    attr_int(d, "defer", fk->defer);
    attr_int(d, "initially", fk->initially);
    d->depth++;
    names(d, "columns", fk->columns, fk->ncolumns, fk->has_columns);
    for (int i = 0; i < fk->nargs; i++) {
        line(d, "arg kind=%d", fk->args[i].kind);
        attr_int(d, "action", fk->args[i].action);
        attr_name(d, "name", &fk->args[i].name);
    }
    d->depth--;
}

static void d_column(dumper *d, const idb_sql_column *c)
{
    line(d, "column");
    attr_name(d, "name", &c->name);
    attr_str(d, "type", c->type);
    d->depth++;
    for (int i = 0; i < c->ncons; i++) {
        const idb_sql_col_constraint *k = &c->cons[i];
        line(d, "cons kind=%d", k->kind);
        attr_name(d, "name", &k->name);
        attr_int(d, "conflict", k->conflict);
        attr_int(d, "sort", k->sort);
        attr_int(d, "autoinc", k->autoincrement);
        attr_int(d, "defer", k->defer);
        attr_int(d, "initially", k->initially);
        attr_int(d, "always", k->gen_always);
        attr_str(d, "gen_type", k->gen_type);
        if (k->text.len)
            attr_span(d, "text", k->text);
        d->depth++;
        if (k->expr)
            d_expr(d, "", k->expr);
        if (k->kind == IDB_SQL_CC_REFERENCES)
            d_fk(d, &k->fk);
        d->depth--;
    }
    d->depth--;
}

static void d_create_table(dumper *d, const idb_sql_create_table *ct)
{
    line(d, "create_table");
    attr_int(d, "temp", ct->temp);
    attr_int(d, "if_not_exists", ct->if_not_exists);
    attr_name(d, "schema", &ct->schema);
    attr_name(d, "name", &ct->name);
    attr_int(d, "options", (int)ct->options);
    d->depth++;
    for (int i = 0; i < ct->noptions; i++) {
        line(d, "option without=%d", ct->opts[i].without);
        attr_name(d, "name", &ct->opts[i].name);
    }
    for (int i = 0; i < ct->ncolumns; i++)
        d_column(d, &ct->columns[i]);
    for (int i = 0; i < ct->ncons; i++) {
        const idb_sql_table_constraint *c = &ct->cons[i];
        line(d, "table_cons kind=%d", c->kind);
        attr_name(d, "name", &c->name);
        attr_int(d, "conflict", c->conflict);
        attr_int(d, "autoinc", c->autoincrement);
        if (c->text.len)
            attr_span(d, "text", c->text);
        d->depth++;
        d_list(d, "columns", c->columns);
        if (c->expr)
            d_expr(d, "", c->expr);
        if (c->kind == IDB_SQL_TC_FOREIGN_KEY)
            d_fk(d, &c->fk);
        d->depth--;
    }
    if (ct->as_select)
        d_select(d, "as:", ct->as_select);
    d->depth--;
}

static void d_dml(dumper *d, const idb_sql_stmt *s)
{
    if (s->kind == IDB_SQL_STMT_INSERT) {
        const idb_sql_insert *x = &s->u.insert;
        line(d, "insert");
        attr_int(d, "conflict", x->conflict);
        attr_int(d, "default_values", x->default_values);
        d->depth++;
        if (x->with) d_with(d, x->with);
        d_qualified(d, "target", &x->target);
        names(d, "columns", x->columns, x->ncolumns, x->has_columns);
        if (x->select) d_select(d, "", x->select);
        for (const idb_sql_upsert *u = x->upsert; u; u = u->next) {
            line(d, "upsert");
            attr_int(d, "do_nothing", u->do_nothing);
            d->depth++;
            d_list(d, "target", u->target);
            if (u->target_where) d_expr(d, "target_where:", u->target_where);
            d_list(d, "set", u->set);
            if (u->where) d_expr(d, "where:", u->where);
            d->depth--;
        }
        d_list(d, "returning", x->returning);
        d->depth--;
    } else if (s->kind == IDB_SQL_STMT_UPDATE) {
        const idb_sql_update *x = &s->u.update;
        line(d, "update");
        attr_int(d, "conflict", x->conflict);
        attr_name(d, "indexed_by", &x->indexed_by);
        attr_int(d, "not_indexed", x->not_indexed);
        d->depth++;
        if (x->with) d_with(d, x->with);
        d_qualified(d, "target", &x->target);
        d_list(d, "set", x->set);
        if (x->from) d_src(d, x->from);
        if (x->where) d_expr(d, "where:", x->where);
        d_list(d, "returning", x->returning);
        d->depth--;
    } else {
        const idb_sql_delete *x = &s->u.del;
        line(d, "delete");
        attr_name(d, "indexed_by", &x->indexed_by);
        attr_int(d, "not_indexed", x->not_indexed);
        d->depth++;
        if (x->with) d_with(d, x->with);
        d_qualified(d, "target", &x->target);
        if (x->where) d_expr(d, "where:", x->where);
        d_list(d, "returning", x->returning);
        d->depth--;
    }
}

static void d_other_ddl(dumper *d, const idb_sql_stmt *s)
{
    switch (s->kind) {
    case IDB_SQL_STMT_CREATE_INDEX: {
        const idb_sql_create_index *x = &s->u.create_index;
        line(d, "create_index");
        attr_int(d, "unique", x->unique);
        attr_int(d, "if_not_exists", x->if_not_exists);
        attr_name(d, "schema", &x->schema);
        attr_name(d, "name", &x->name);
        attr_name(d, "table", &x->table);
        d->depth++;
        d_list(d, "columns", x->columns);
        if (x->where) d_expr(d, "where:", x->where);
        d->depth--;
        return;
    }
    case IDB_SQL_STMT_CREATE_VIEW: {
        const idb_sql_create_view *x = &s->u.create_view;
        line(d, "create_view");
        attr_int(d, "temp", x->temp);
        attr_int(d, "if_not_exists", x->if_not_exists);
        attr_name(d, "schema", &x->schema);
        attr_name(d, "name", &x->name);
        d->depth++;
        names(d, "columns", x->columns, x->ncolumns, x->has_columns);
        d_select(d, "", x->select);
        d->depth--;
        return;
    }
    case IDB_SQL_STMT_CREATE_VTAB: {
        const idb_sql_create_vtab *x = &s->u.create_vtab;
        line(d, "create_vtab");
        attr_int(d, "if_not_exists", x->if_not_exists);
        attr_name(d, "schema", &x->schema);
        attr_name(d, "name", &x->name);
        attr_name(d, "module", &x->module);
        attr_int(d, "args", x->has_args);
        d->depth++;
        for (int i = 0; i < x->nargs; i++) {
            line(d, "arg");
            attr_str(d, "text", x->arg_text[i]);
        }
        d->depth--;
        return;
    }
    case IDB_SQL_STMT_CREATE_TRIGGER: {
        const idb_sql_create_trigger *x = &s->u.create_trigger;
        line(d, "create_trigger");
        attr_int(d, "temp", x->temp);
        attr_int(d, "if_not_exists", x->if_not_exists);
        attr_name(d, "schema", &x->schema);
        attr_name(d, "name", &x->name);
        attr_int(d, "time", x->time);
        attr_int(d, "event", x->event);
        attr_name(d, "table_schema", &x->table_schema);
        attr_name(d, "table", &x->table);
        attr_int(d, "for_each_row", x->for_each_row);
        d->depth++;
        names(d, "of", x->of_columns, x->nof_columns, 0);
        if (x->when) d_expr(d, "when:", x->when);
        for (int i = 0; i < x->nsteps; i++)
            d_stmt(d, x->steps[i]);
        d->depth--;
        return;
    }
    case IDB_SQL_STMT_DROP:
        line(d, "drop what=%d", s->u.drop.what);
        attr_int(d, "if_exists", s->u.drop.if_exists);
        attr_name(d, "schema", &s->u.drop.schema);
        attr_name(d, "name", &s->u.drop.name);
        return;
    default: {
        const idb_sql_alter *x = &s->u.alter;
        line(d, "alter action=%d", x->action);
        attr_name(d, "schema", &x->schema);
        attr_name(d, "table", &x->table);
        attr_name(d, "name", &x->name);
        attr_name(d, "new_name", &x->new_name);
        attr_name(d, "constraint", &x->constraint_name);
        attr_int(d, "conflict", x->conflict);
        if (x->def_text.len)
            attr_span(d, "def", x->def_text);
        d->depth++;
        if (x->action == IDB_SQL_ALTER_ADD_COLUMN)
            d_column(d, &x->column);
        if (x->check)
            d_expr(d, "check:", x->check);
        d->depth--;
        return;
    }
    }
}

static void d_rest(dumper *d, const idb_sql_stmt *s)
{
    static const char *const kinds[] = {
        [IDB_SQL_STMT_BEGIN] = "begin", [IDB_SQL_STMT_COMMIT] = "commit",
        [IDB_SQL_STMT_ROLLBACK] = "rollback", [IDB_SQL_STMT_SAVEPOINT] = "savepoint",
        [IDB_SQL_STMT_RELEASE] = "release", [IDB_SQL_STMT_PRAGMA] = "pragma",
        [IDB_SQL_STMT_VACUUM] = "vacuum", [IDB_SQL_STMT_ANALYZE] = "analyze",
        [IDB_SQL_STMT_REINDEX] = "reindex", [IDB_SQL_STMT_ATTACH] = "attach",
        [IDB_SQL_STMT_DETACH] = "detach",
    };
    line(d, "%s", kinds[s->kind]);
    if (s->kind <= IDB_SQL_STMT_RELEASE) {
        const idb_sql_txn *t = &s->u.txn;
        attr_int(d, "mode", t->mode);
        attr_name(d, "savepoint", &t->savepoint);
        return;
    }
    if (s->kind == IDB_SQL_STMT_PRAGMA) {
        const idb_sql_pragma *x = &s->u.pragma;
        attr_name(d, "schema", &x->schema);
        attr_name(d, "name", &x->name);
        attr_int(d, "negative", x->negative);
        attr_str(d, "value", x->value);
        if (x->value_quote == '"')
            sb_puts(d->b, "/dq");
        return;
    }
    const idb_sql_misc *m = &s->u.misc;
    attr_name(d, "schema", &m->schema);
    attr_name(d, "name", &m->name);
    d->depth++;
    if (m->expr) d_expr(d, "expr:", m->expr);
    if (m->expr2) d_expr(d, "as:", m->expr2);
    if (m->key) d_expr(d, "key:", m->key);
    d->depth--;
}

static void d_stmt(dumper *d, const idb_sql_stmt *s)
{
    line(d, "stmt kind=%d", s->kind);
    attr_int(d, "explain", s->explain);
    d->depth++;
    switch (s->kind) {
    case IDB_SQL_STMT_SELECT: d_select(d, "", s->u.select); break;
    case IDB_SQL_STMT_INSERT: case IDB_SQL_STMT_UPDATE: case IDB_SQL_STMT_DELETE: d_dml(d, s); break;
    case IDB_SQL_STMT_CREATE_TABLE: d_create_table(d, &s->u.create_table); break;
    case IDB_SQL_STMT_CREATE_INDEX: case IDB_SQL_STMT_CREATE_VIEW: case IDB_SQL_STMT_CREATE_VTAB:
    case IDB_SQL_STMT_CREATE_TRIGGER: case IDB_SQL_STMT_DROP: case IDB_SQL_STMT_ALTER:
        d_other_ddl(d, s);
        break;
    default: d_rest(d, s); break;
    }
    d->depth--;
}

size_t idb_sql_dump(const idb_sql_stmt *stmt, const char *sql, unsigned flags, char *buf,
                    size_t cap)
{
    idb_sql_sbuf b;
    dumper d = {&b, sql, flags, 0};

    sb_init(&b, buf, cap);
    if (stmt)
        d_stmt(&d, stmt);
    else
        line(&d, "empty");
    return b.len;
}
