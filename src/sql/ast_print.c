/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ast_print.c
 * @brief idb_sql_print: a statement tree back to SQL text that parses to the same tree.
 *
 * @status Complete for every node in ast.h.
 * @issues None
 * @todo None
 *
 * Rules that keep the round trip exact: every compound sub-expression is parenthesised (SQLite's
 * parser keeps no node for parentheses, so they change nothing); a name is printed bare only when
 * it is a plain identifier that is not a keyword, double-quoted when it was written that way (the
 * binder's double-quoted-string rule depends on it), else in backticks; literals keep their text.
 */
#include <string.h>
#include <strings.h>

#include "sql/ast_print_int.h"
#include "sql/tok.h"


static int is_bare_name(const char *z)
{
    size_t n = strlen(z);
    if (n == 0 || (z[0] >= '0' && z[0] <= '9') || z[0] == '$')
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!idb_sql_id_char((unsigned char)z[i]))
            return 0;
    return idb_sql_keyword_code(z, n) == TK_ID;
}

void p_name(idb_sql_sbuf *b, const idb_sql_name *n)
{
    if (n->quote == '"')
        sb_quoted(b, n->z, '"');
    else if (is_bare_name(n->z))
        sb_puts(b, n->z);
    else
        sb_quoted(b, n->z, '`');
}

void p_names(idb_sql_sbuf *b, const idb_sql_name *v, int n)
{
    for (int i = 0; i < n; i++) {
        if (i)
            sb_puts(b, ", ");
        p_name(b, &v[i]);
    }
}

/* A type name SQLite reads back unchanged: plain words, optional "(n)" / "(n,m)". */
static int is_plain_type(const char *z)
{
    int words = 0;
    while (*z && *z != '(') {
        const char *w = z;
        while (*z && idb_sql_id_char((unsigned char)*z))
            z++;
        /* a word must read back as one identifier: not a keyword, not starting with a digit
         * (a number) or '$' (a parameter) */
        if (z == w || idb_sql_keyword_code(w, (size_t)(z - w)) != TK_ID || (*w >= '0' && *w <= '9') ||
            *w == '$')
            return 0;
        words++;
        if (*z == ' ')
            z++;
        else if (*z && *z != '(')
            return 0;
    }
    if (!words || z[-1] == ' ')
        return 0;
    if (!*z)
        return 1;
    for (z++; *z && *z != ')'; z++)
        if (!((*z >= '0' && *z <= '9') || *z == ',' || *z == '.' || *z == '-' || *z == '+'))
            return 0;
    return *z == ')' && z[1] == '\0';
}

static int ends_with_always(const char *z)
{
    size_t n = strlen(z);
    return n >= 16 && strncasecmp(z + n - 6, "always", 6) == 0;
}

/* A declared (column) or CAST type, printed so SQLite's rules give back the same text. Column
 * types: sqlite3AddColumn drops a trailing "generated always", strips outer quotes only when no
 * other quote is inside, canonicalises the six standard names, then dequotes. So a standard name
 * that is not canonical (it came from a quoted spelling) is printed as "x" "" - the second, empty
 * quoted word keeps the standard-name check off and the dequote returns x. */
void p_type(idb_sql_sbuf *b, const char *type, int column)
{
    static const char *const std[] = {"ANY", "BLOB", "INT", "INTEGER", "REAL", "TEXT"};

    if (!type || !*type)
        return;
    if (column) {
        for (size_t i = 0; i < sizeof std / sizeof std[0]; i++) {
            if (strcasecmp(type, std[i]) == 0) {
                if (strcmp(type, std[i]) == 0) {
                    sb_puts(b, type);
                } else {
                    sb_quoted(b, type, '"');
                    sb_puts(b, " \"\"");
                }
                return;
            }
        }
    }
    if (is_plain_type(type) && !(column && ends_with_always(type)))
        sb_puts(b, type);
    else
        sb_quoted(b, type, '"');
}

void p_list(idb_sql_sbuf *b, const idb_sql_list *l)
{
    for (int i = 0; l && i < l->n; i++) {
        if (i)
            sb_puts(b, ", ");
        p_expr(b, l->items[i].expr);
    }
}

void p_sortlist(idb_sql_sbuf *b, const idb_sql_list *l)
{
    for (int i = 0; l && i < l->n; i++) {
        const idb_sql_item *it = &l->items[i];
        if (i)
            sb_puts(b, ", ");
        p_expr(b, it->expr);
        if (it->sort)
            sb_puts(b, it->sort == IDB_SQL_SORT_ASC ? " ASC" : " DESC");
        if (it->nulls)
            sb_puts(b, it->nulls == IDB_SQL_NULLS_FIRST ? " NULLS FIRST" : " NULLS LAST");
    }
}

/* ---- expressions ---- */

static const char *binary_text(int op)
{
    static const char *const t[] = {
        [IDB_SQL_OP_OR] = "OR", [IDB_SQL_OP_AND] = "AND", [IDB_SQL_OP_EQ] = "=",
        [IDB_SQL_OP_NE] = "<>", [IDB_SQL_OP_IS] = "IS", [IDB_SQL_OP_ISNOT] = "IS NOT",
        [IDB_SQL_OP_LT] = "<", [IDB_SQL_OP_LE] = "<=", [IDB_SQL_OP_GT] = ">",
        [IDB_SQL_OP_GE] = ">=", [IDB_SQL_OP_BITAND] = "&", [IDB_SQL_OP_BITOR] = "|",
        [IDB_SQL_OP_LSHIFT] = "<<", [IDB_SQL_OP_RSHIFT] = ">>", [IDB_SQL_OP_ADD] = "+",
        [IDB_SQL_OP_SUB] = "-", [IDB_SQL_OP_MUL] = "*", [IDB_SQL_OP_DIV] = "/",
        [IDB_SQL_OP_REM] = "%", [IDB_SQL_OP_CONCAT] = "||", [IDB_SQL_OP_PTR] = "->",
        [IDB_SQL_OP_PTR2] = "->>",
    };
    return op > 0 && op <= IDB_SQL_OP_PTR2 && t[op] ? t[op] : "?";
}

static void p_bound(idb_sql_sbuf *b, int type, const idb_sql_expr *x)
{
    switch (type) {
    case IDB_SQL_BOUND_UNBOUNDED_PRECEDING: sb_puts(b, "UNBOUNDED PRECEDING"); break;
    case IDB_SQL_BOUND_UNBOUNDED_FOLLOWING: sb_puts(b, "UNBOUNDED FOLLOWING"); break;
    case IDB_SQL_BOUND_CURRENT_ROW: sb_puts(b, "CURRENT ROW"); break;
    default:
        p_expr(b, x);
        sb_puts(b, type == IDB_SQL_BOUND_PRECEDING ? " PRECEDING" : " FOLLOWING");
    }
}

static void p_window_body(idb_sql_sbuf *b, const idb_sql_window *w)
{
    static const char *const frames[] = {"", "RANGE", "ROWS", "GROUPS"};
    static const char *const excl[] = {"", " EXCLUDE NO OTHERS", " EXCLUDE CURRENT ROW",
                                       " EXCLUDE GROUP", " EXCLUDE TIES"};
    const char *sep = "";

    if (w->base.z) {
        p_name(b, &w->base);
        sep = " ";
    }
    if (w->partition) {
        sb_puts(b, sep);
        sb_puts(b, "PARTITION BY ");
        p_list(b, w->partition);
        sep = " ";
    }
    if (w->order) {
        sb_puts(b, sep);
        sb_puts(b, "ORDER BY ");
        p_sortlist(b, w->order);
        sep = " ";
    }
    if (w->frame) {
        sb_puts(b, sep);
        sb_puts(b, frames[w->frame]);
        sb_puts(b, w->between ? " BETWEEN " : " ");
        p_bound(b, w->start, w->start_expr);
        if (w->between) {
            sb_puts(b, " AND ");
            p_bound(b, w->end, w->end_expr);
        }
        sb_puts(b, excl[w->exclude]);
    }
}

static void p_function(idb_sql_sbuf *b, const idb_sql_expr *e)
{
    if (e->flags & IDB_SQL_F_CTIME) {
        sb_puts(b, e->names[0].z);
        return;
    }
    p_name(b, &e->names[0]);
    sb_putc(b, '(');
    if (e->flags & IDB_SQL_F_STAR) {
        sb_putc(b, '*');
    } else {
        if (e->flags & IDB_SQL_F_DISTINCT)
            sb_puts(b, e->list || e->order_by ? "DISTINCT " : "DISTINCT");
        else if (e->flags & IDB_SQL_F_ALL)
            sb_puts(b, e->list || e->order_by ? "ALL " : "ALL");
        p_list(b, e->list);
        if (e->order_by) {
            sb_puts(b, e->list ? " ORDER BY " : "ORDER BY ");
            p_sortlist(b, e->order_by);
        }
    }
    sb_putc(b, ')');
    if (e->filter) {
        sb_puts(b, " FILTER (WHERE ");
        p_expr(b, e->filter);
        sb_putc(b, ')');
    }
    if (e->window) {
        sb_puts(b, " OVER ");
        if (e->window->is_ref) {
            p_name(b, &e->window->base);
        } else {
            sb_putc(b, '(');
            p_window_body(b, e->window);
            sb_putc(b, ')');
        }
    }
}

static void p_in(idb_sql_sbuf *b, const idb_sql_expr *e)
{
    p_expr(b, e->left);
    sb_puts(b, e->flags & IDB_SQL_F_NEGATED ? " NOT IN " : " IN ");
    if (e->flags & IDB_SQL_F_IN_TABLE) {
        p_name(b, &e->names[0]);
        if (e->nnames > 1) {
            sb_putc(b, '.');
            p_name(b, &e->names[1]);
        }
        if (e->flags & IDB_SQL_F_IN_ARGS) {
            sb_putc(b, '(');
            p_list(b, e->list);
            sb_putc(b, ')');
        }
        return;
    }
    sb_putc(b, '(');
    if (e->select)
        p_select(b, e->select);
    else
        p_list(b, e->list);
    sb_putc(b, ')');
}

static void p_case(idb_sql_sbuf *b, const idb_sql_expr *e)
{
    sb_puts(b, "CASE");
    if (e->left) {
        sb_putc(b, ' ');
        p_expr(b, e->left);
    }
    for (int i = 0; i + 1 < e->list->n; i += 2) {
        sb_puts(b, " WHEN ");
        p_expr(b, e->list->items[i].expr);
        sb_puts(b, " THEN ");
        p_expr(b, e->list->items[i + 1].expr);
    }
    if (e->right) {
        sb_puts(b, " ELSE ");
        p_expr(b, e->right);
    }
    sb_puts(b, " END");
}

static void p_operator_expr(idb_sql_sbuf *b, const idb_sql_expr *e)
{
    switch (e->kind) {
    case IDB_SQL_E_UNARY:
        sb_puts(b, e->op == IDB_SQL_OP_NOT ? "NOT " : e->op == IDB_SQL_OP_NEG ? "-"
                   : e->op == IDB_SQL_OP_POS ? "+" : "~");
        p_expr(b, e->left);
        return;
    case IDB_SQL_E_BINARY:
        p_expr(b, e->left);
        sb_printf(b, " %s ", binary_text(e->op));
        p_expr(b, e->right);
        return;
    case IDB_SQL_E_LIKE:
        p_expr(b, e->left);
        sb_puts(b, e->flags & IDB_SQL_F_NEGATED ? " NOT " : " ");
        sb_puts(b, e->names[0].z);
        sb_putc(b, ' ');
        p_expr(b, e->right);
        if (e->third) {
            sb_puts(b, " ESCAPE ");
            p_expr(b, e->third);
        }
        return;
    case IDB_SQL_E_ISNULL:
        p_expr(b, e->left);
        sb_puts(b, " ISNULL");
        return;
    case IDB_SQL_E_NOTNULL:
        p_expr(b, e->left);
        sb_puts(b, e->op == IDB_SQL_POSTFIX_NOT_NULL ? " NOT NULL" : " NOTNULL");
        return;
    case IDB_SQL_E_BETWEEN:
        p_expr(b, e->left);
        sb_puts(b, e->flags & IDB_SQL_F_NEGATED ? " NOT BETWEEN " : " BETWEEN ");
        p_expr(b, e->right);
        sb_puts(b, " AND ");
        p_expr(b, e->third);
        return;
    case IDB_SQL_E_IN:
        p_in(b, e);
        return;
    case IDB_SQL_E_COLLATE:
        p_expr(b, e->left);
        sb_puts(b, " COLLATE ");
        p_name(b, &e->names[0]);
        return;
    default:
        sb_puts(b, "?");
    }
}

void p_expr(idb_sql_sbuf *b, const idb_sql_expr *e)
{
    switch (e->kind) {
    case IDB_SQL_E_INTEGER:
    case IDB_SQL_E_FLOAT:
    case IDB_SQL_E_VARIABLE:
        sb_puts(b, e->text);
        return;
    case IDB_SQL_E_STRING:
        sb_quoted(b, e->text, '\'');
        return;
    case IDB_SQL_E_BLOB:
        sb_puts(b, "X'");
        sb_puts(b, e->text);
        sb_putc(b, '\'');
        return;
    case IDB_SQL_E_NULL:
        sb_puts(b, "NULL");
        return;
    case IDB_SQL_E_ID:
        for (int i = 0; i < e->nnames; i++) {
            if (i)
                sb_putc(b, '.');
            p_name(b, &e->names[i]);
        }
        return;
    case IDB_SQL_E_STAR:
        if (e->nnames) {
            p_name(b, &e->names[0]);
            sb_putc(b, '.');
        }
        sb_putc(b, '*');
        return;
    case IDB_SQL_E_FUNCTION:
        p_function(b, e);
        return;
    case IDB_SQL_E_SUBQUERY:
    case IDB_SQL_E_EXISTS:
        sb_puts(b, e->kind == IDB_SQL_E_EXISTS ? "EXISTS (" : "(");
        p_select(b, e->select);
        sb_putc(b, ')');
        return;
    case IDB_SQL_E_CASE:
        p_case(b, e);
        return;
    case IDB_SQL_E_CAST:
        sb_puts(b, "CAST(");
        p_expr(b, e->left);
        sb_puts(b, " AS");
        if (*e->text) {
            sb_putc(b, ' ');
            p_type(b, e->text, 0);
        }
        sb_putc(b, ')');
        return;
    case IDB_SQL_E_VECTOR:
        sb_putc(b, '(');
        p_list(b, e->list);
        sb_putc(b, ')');
        return;
    case IDB_SQL_E_RAISE:
        if (e->op == IDB_SQL_RAISE_IGNORE) {
            sb_puts(b, "RAISE(IGNORE)");
            return;
        }
        sb_puts(b, e->op == IDB_SQL_RAISE_ROLLBACK ? "RAISE(ROLLBACK, "
                   : e->op == IDB_SQL_RAISE_ABORT ? "RAISE(ABORT, " : "RAISE(FAIL, ");
        p_expr(b, e->left);
        sb_putc(b, ')');
        return;
    default:
        sb_putc(b, '(');
        p_operator_expr(b, e);
        sb_putc(b, ')');
    }
}

/* ---- SELECT ---- */

void p_with(idb_sql_sbuf *b, const idb_sql_with *w)
{
    sb_puts(b, w->recursive ? "WITH RECURSIVE " : "WITH ");
    for (int i = 0; i < w->n; i++) {
        const idb_sql_cte *c = &w->ctes[i];
        if (i)
            sb_puts(b, ", ");
        p_name(b, &c->name);
        if (c->has_columns) {
            sb_putc(b, '(');
            p_names(b, c->columns, c->ncolumns);
            sb_putc(b, ')');
        }
        sb_puts(b, c->materialized == IDB_SQL_MAT_YES ? " AS MATERIALIZED ("
                   : c->materialized == IDB_SQL_MAT_NO ? " AS NOT MATERIALIZED (" : " AS (");
        p_select(b, c->select);
        sb_putc(b, ')');
    }
    sb_putc(b, ' ');
}

void p_result(idb_sql_sbuf *b, const idb_sql_list *l)
{
    for (int i = 0; i < l->n; i++) {
        if (i)
            sb_puts(b, ", ");
        p_expr(b, l->items[i].expr);
        if (l->items[i].name.z) {
            sb_puts(b, " AS ");
            p_name(b, &l->items[i].name);
        }
    }
}

void p_src(idb_sql_sbuf *b, const idb_sql_src *s)
{
    for (int i = 0; i < s->n; i++) {
        const idb_sql_src_item *it = &s->items[i];
        if (i) {
            if (it->join & IDB_SQL_JOIN_COMMA) {
                sb_puts(b, ", ");
            } else {
                sb_putc(b, ' ');
                /* in a statement that parsed, every word is a bare join keyword */
                for (int k = 0; k < it->njoin_words; k++) {
                    sb_puts(b, it->join_words[k].z);
                    sb_putc(b, ' ');
                }
                sb_puts(b, "JOIN ");
            }
        }
        if (it->subquery || it->nested) {
            sb_putc(b, '(');
            if (it->subquery)
                p_select(b, it->subquery);
            else
                p_src(b, it->nested);
            sb_putc(b, ')');
        } else {
            if (it->schema.z) {
                p_name(b, &it->schema);
                sb_putc(b, '.');
            }
            p_name(b, &it->table);
            if (it->has_args) {
                sb_putc(b, '(');
                p_list(b, it->args);
                sb_putc(b, ')');
            }
        }
        if (it->alias.z) {
            sb_puts(b, " AS ");
            p_name(b, &it->alias);
        }
        if (it->indexed_by.z) {
            sb_puts(b, " INDEXED BY ");
            p_name(b, &it->indexed_by);
        } else if (it->not_indexed) {
            sb_puts(b, " NOT INDEXED");
        }
        if (it->on) {
            sb_puts(b, " ON ");
            p_expr(b, it->on);
        } else if (it->has_using) {
            sb_puts(b, " USING (");
            p_names(b, it->using_names, it->nusing);
            sb_putc(b, ')');
        }
    }
}

static void p_windows(idb_sql_sbuf *b, const idb_sql_window *w)
{
    sb_puts(b, " WINDOW ");
    for (; w; w = w->next) {
        p_name(b, &w->name);
        sb_puts(b, " AS (");
        p_window_body(b, w);
        sb_putc(b, ')');
        if (w->next)
            sb_puts(b, ", ");
    }
}

static void p_core(idb_sql_sbuf *b, const idb_sql_select *s)
{
    if (s->is_values) {
        sb_puts(b, "VALUES ");
        for (int i = 0; i < s->nrows; i++) {
            sb_puts(b, i ? ", (" : "(");
            p_list(b, s->rows[i]);
            sb_putc(b, ')');
        }
        return;
    }
    sb_puts(b, s->distinct == IDB_SQL_DISTINCT_DISTINCT ? "SELECT DISTINCT "
               : s->distinct == IDB_SQL_DISTINCT_ALL ? "SELECT ALL " : "SELECT ");
    p_result(b, s->result);
    if (s->from) {
        sb_puts(b, " FROM ");
        p_src(b, s->from);
    }
    if (s->where) {
        sb_puts(b, " WHERE ");
        p_expr(b, s->where);
    }
    if (s->group_by) {
        sb_puts(b, " GROUP BY ");
        p_list(b, s->group_by);
    }
    if (s->having) {
        sb_puts(b, " HAVING ");
        p_expr(b, s->having);
    }
    if (s->windows)
        p_windows(b, s->windows);
    if (s->order_by) {
        sb_puts(b, " ORDER BY ");
        p_sortlist(b, s->order_by);
    }
    if (s->limit) {
        sb_puts(b, " LIMIT ");
        if (s->limit_form == IDB_SQL_LIMIT_COMMA) {
            p_expr(b, s->offset);
            sb_puts(b, ", ");
            p_expr(b, s->limit);
        } else {
            p_expr(b, s->limit);
            if (s->offset) {
                sb_puts(b, " OFFSET ");
                p_expr(b, s->offset);
            }
        }
    }
}

void p_select(idb_sql_sbuf *b, const idb_sql_select *s)
{
    static const char *const ops[] = {"", " UNION ", " UNION ALL ", " INTERSECT ", " EXCEPT "};
    int n = 0;

    if (s->with)
        p_with(b, s->with);
    for (const idb_sql_select *x = s; x; x = x->prior)
        n++;
    /* left to right without recursion or a bound: walk to the i-th term each time */
    for (int i = n - 1; i >= 0; i--) {
        const idb_sql_select *x = s;
        for (int k = 0; k < i; k++)
            x = x->prior;
        if (i != n - 1)
            sb_puts(b, ops[x->compound_op]);
        p_core(b, x);
    }
}

