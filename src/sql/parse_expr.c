/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_expr.c
 * @brief Expressions: precedence climbing over SQLite's operator table, terms, function calls,
 *        CASE / CAST / RAISE / EXISTS / IN / BETWEEN / LIKE / IS, parameters, expression lists.
 *
 * @status Complete for SQLite 3.54.0's expression grammar.
 * @issues None
 * @todo None
 *
 * Precedence levels (parse.y, low to high): OR 1, AND 2, NOT 3, IS MATCH LIKE BETWEEN IN ISNULL
 * NOTNULL NE EQ 4, GT LE LT GE 5, ESCAPE 6, BITAND BITOR LSHIFT RSHIFT 7, PLUS MINUS 8, STAR SLASH
 * REM 9, CONCAT PTR 10, COLLATE 11, unary BITNOT / + / - 12. Binary operators are left-associative;
 * a NOT-led operator (NOT NULL, NOT LIKE, NOT IN, NOT BETWEEN) is taken at level 3, as the LALR
 * parser shifts NOT by its own precedence, and its right side binds at level 4.
 */
#include <string.h>

#include "sql/parse_int.h"

enum { PREC_OR = 1, PREC_AND, PREC_NOT, PREC_EQ, PREC_CMP, PREC_ESCAPE, PREC_BIT, PREC_ADD,
       PREC_MUL, PREC_CONCAT, PREC_COLLATE, PREC_UNARY };

static idb_sql_expr *parse_expr_prec(idb_sql_parser *p, int minprec, int stop_at_and);

/* parse_expr_prec inside a construct that holds `cells` parser-stack cells (see enter()). */
static idb_sql_expr *nested(idb_sql_parser *p, int cells, int minprec, int stop_at_and)
{
    enter(p, cells);
    idb_sql_expr *e = parse_expr_prec(p, minprec, stop_at_and);
    leave(p, cells);
    return e;
}

static idb_sql_select *nested_select(idb_sql_parser *p, int cells)
{
    enter(p, cells);
    idb_sql_select *s = parse_select(p);
    leave(p, cells);
    return s;
}

static idb_sql_expr *new_expr(idb_sql_parser *p, int kind, uint32_t off)
{
    idb_sql_expr *e = palloc(p, sizeof *e);
    e->kind = (uint8_t)kind;
    e->off = off;
    e->height = 1;
    return e;
}

/* ---- heights (SQLite's exprSetHeight / heightOfSelect) ---- */

static int max_int(int a, int b) { return a > b ? a : b; }

static int list_height(const idb_sql_list *l)
{
    int h = 0;
    for (int i = 0; l && i < l->n; i++)
        if (l->items[i].expr)
            h = max_int(h, l->items[i].expr->height);
    return h;
}

static int select_height(const idb_sql_select *s)
{
    int h = 0;
    for (; s; s = s->prior) {
        if (s->where) h = max_int(h, s->where->height);
        if (s->having) h = max_int(h, s->having->height);
        if (s->limit) h = max_int(h, s->limit->height + 1);
        if (s->offset) h = max_int(h, s->offset->height + 1);
        h = max_int(h, list_height(s->result));
        h = max_int(h, list_height(s->group_by));
        h = max_int(h, list_height(s->order_by));
        for (int i = 0; i < s->nrows; i++)
            h = max_int(h, list_height(s->rows[i]));
    }
    return h;
}

int expr_height(const idb_sql_expr *e)
{
    int h = 0;
    if (e->left) h = max_int(h, e->left->height);
    if (e->right) h = max_int(h, e->right->height);
    if (e->third) h = max_int(h, e->third->height);
    if (e->select) h = max_int(h, select_height(e->select));
    h = max_int(h, list_height(e->list));
    return h + 1;
}

void check_height(idb_sql_parser *p, const idb_sql_expr *e)
{
    if (e->height > p->max_expr_depth)
        fail_action(p, -1, "Expression tree is too large (maximum depth %d)", p->max_expr_depth);
}

static idb_sql_expr *finish(idb_sql_parser *p, idb_sql_expr *e)
{
    e->height = expr_height(e);
    check_height(p, e);
    return e;
}

/* ---- terms ---- */

static int is_dec_digit(char c) { return c >= '0' && c <= '9'; }

static int is_hex_digit(char c)
{
    return is_dec_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* SQLite's sqlite3DequoteNumber, including its in-place error text. */
static void dequote_number(idb_sql_parser *p, idb_sql_expr *e, const ptoken *t)
{
    char *z = palloc(p, t->len + 1);
    memcpy(z, p->z + t->off, t->len);
    int hex = z[0] == '0' && (z[1] == 'x' || z[1] == 'X');
    int is_float = 0;
    char *in = z, *out = z;

    do {
        if (*in != '_') {
            *out++ = *in;
            if (*in == 'e' || *in == 'E' || *in == '.')
                is_float = 1;
        } else {
            int ok = hex ? is_hex_digit(in[-1]) && is_hex_digit(in[1])
                         : is_dec_digit(in[-1]) && is_dec_digit(in[1]);
            if (!ok)
                fail_action(p, -1, "unrecognized token: \"%s\"", z);
        }
    } while (*in++);
    e->kind = (uint8_t)(is_float && !hex ? IDB_SQL_E_FLOAT : IDB_SQL_E_INTEGER);
    e->text = z;
}

static int parse_int_strict(const char *z, long long *v)
{
    long long r = 0;
    if (!*z)
        return 0;
    for (; *z; z++) {
        if (*z < '0' || *z > '9' || r > (9223372036854775807LL - (*z - '0')) / 10)
            return 0;
        r = r * 10 + (*z - '0');
    }
    *v = r;
    return 1;
}

static void add_param(idb_sql_parser *p, const char *name, int index)
{
    p->params = grow(p, p->params, p->nparams, &p->cap_params, sizeof *p->params);
    p->params[p->nparams].name = name;
    p->params[p->nparams].index = index;
    p->nparams++;
}

static int param_by_name(idb_sql_parser *p, const char *name)
{
    for (int i = 0; i < p->nparams; i++)
        if (strcmp(p->params[i].name, name) == 0)
            return p->params[i].index;
    return 0;
}

static int param_has_index(idb_sql_parser *p, int index)
{
    for (int i = 0; i < p->nparams; i++)
        if (p->params[i].index == index)
            return 1;
    return 0;
}

/* SQLite's sqlite3ExprAssignVarNumber (runs after the token is consumed, as its reduce does). */
static void assign_variable(idb_sql_parser *p, idb_sql_expr *e, const ptoken *t)
{
    const char *z = e->text;
    int x;

    if (z[0] == '#' && z[1] >= '0' && z[1] <= '9') {
        fail_action(p, (int)t->off, "near \"%s\": syntax error", z);
        return;
    }
    if (z[1] == 0) {
        x = ++p->nvar;
    } else if (z[0] == '?') {
        long long i = 0;
        if (!parse_int_strict(z + 1, &i) || i < 1 || i > p->max_vars) {
            fail_action(p, (int)t->off, "variable number must be between ?1 and ?%d", p->max_vars);
            return;
        }
        x = (int)i;
        if (x > p->nvar) {
            p->nvar = x;
            add_param(p, z, x);
        } else if (!param_has_index(p, x)) {
            add_param(p, z, x);
        }
    } else {
        x = param_by_name(p, z);
        if (x == 0) {
            x = ++p->nvar;
            add_param(p, z, x);
        }
    }
    e->var_index = x;
    if (x > p->max_vars)
        fail_action(p, (int)t->off, "too many SQL variables");
}

static idb_sql_expr *parse_literal(idb_sql_parser *p)
{
    ptoken t = CUR(p);
    static const int kinds[TK_COUNT] = {
        [TK_INTEGER] = IDB_SQL_E_INTEGER, [TK_FLOAT] = IDB_SQL_E_FLOAT,
        [TK_STRING] = IDB_SQL_E_STRING, [TK_BLOB] = IDB_SQL_E_BLOB, [TK_NULL] = IDB_SQL_E_NULL,
        [TK_VARIABLE] = IDB_SQL_E_VARIABLE, [TK_QNUMBER] = IDB_SQL_E_INTEGER,
    };
    idb_sql_expr *e = new_expr(p, kinds[t.type], t.off);

    if (t.type == TK_STRING) {
        e->text = name_from_token(p, &t).z;
    } else if (t.type == TK_BLOB) {
        e->text = idb_sql_arena_strndup(p->arena, (const char *)p->z + t.off + 2, t.len - 3);
    } else if (t.type != TK_NULL) {
        e->text = tok_text(p, &t);
    }
    advance(p);
    if (t.type == TK_QNUMBER)
        dequote_number(p, e, &t);
    else if (t.type == TK_VARIABLE)
        assign_variable(p, e, &t);
    return e;
}

/* nm DOT nm [DOT nm], or a lone identifier. */
static idb_sql_expr *parse_column_ref(idb_sql_parser *p)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_ID, CUR(p).off);

    e->names[0] = name_from_token(p, &CUR(p));
    e->nnames = 1;
    advance(p);
    while (e->nnames < 3 && CUR(p).type == TK_DOT) {
        advance(p);
        e->names[e->nnames++] = parse_nm(p);
    }
    return e;
}

/* ---- function calls and windows ---- */

static void parse_frame_bound(idb_sql_parser *p, int is_start, uint8_t *type, idb_sql_expr **x)
{
    if (accept(p, TK_UNBOUNDED)) {
        expect(p, is_start ? TK_PRECEDING : TK_FOLLOWING);
        *type = is_start ? IDB_SQL_BOUND_UNBOUNDED_PRECEDING : IDB_SQL_BOUND_UNBOUNDED_FOLLOWING;
        return;
    }
    if (accept(p, TK_CURRENT)) {
        expect(p, TK_ROW);
        *type = IDB_SQL_BOUND_CURRENT_ROW;
        return;
    }
    *x = parse_expr(p);
    if (accept(p, TK_PRECEDING))
        *type = IDB_SQL_BOUND_PRECEDING;
    else if (accept(p, TK_FOLLOWING))
        *type = IDB_SQL_BOUND_FOLLOWING;
    else
        fail_syntax(p);
}

static void parse_frame(idb_sql_parser *p, idb_sql_window *w)
{
    int t = CUR(p).type;

    if (t != TK_RANGE && t != TK_ROWS && t != TK_GROUPS)
        return;
    w->frame = (uint8_t)(t == TK_RANGE ? IDB_SQL_FRAME_RANGE
                         : t == TK_ROWS ? IDB_SQL_FRAME_ROWS : IDB_SQL_FRAME_GROUPS);
    advance(p);
    if (accept(p, TK_BETWEEN)) {
        w->between = 1;
        parse_frame_bound(p, 1, &w->start, &w->start_expr);
        expect(p, TK_AND);
        parse_frame_bound(p, 0, &w->end, &w->end_expr);
    } else {
        parse_frame_bound(p, 1, &w->start, &w->start_expr);
    }
    if (accept(p, TK_EXCLUDE)) {
        if (accept(p, TK_NO)) {
            expect(p, TK_OTHERS);
            w->exclude = IDB_SQL_EXCLUDE_NO_OTHERS;
        } else if (accept(p, TK_CURRENT)) {
            expect(p, TK_ROW);
            w->exclude = IDB_SQL_EXCLUDE_CURRENT_ROW;
        } else if (accept(p, TK_GROUP)) {
            w->exclude = IDB_SQL_EXCLUDE_GROUP;
        } else if (accept(p, TK_TIES)) {
            w->exclude = IDB_SQL_EXCLUDE_TIES;
        } else {
            fail_syntax(p);
        }
    }
    /* sqlite3WindowAlloc: the start may not come after the end */
    int s = w->start, e = w->between ? w->end : IDB_SQL_BOUND_CURRENT_ROW;
    if ((s == IDB_SQL_BOUND_CURRENT_ROW && e == IDB_SQL_BOUND_PRECEDING) ||
        (s == IDB_SQL_BOUND_FOLLOWING &&
         (e == IDB_SQL_BOUND_PRECEDING || e == IDB_SQL_BOUND_CURRENT_ROW)))
        fail_action(p, -1, "unsupported frame specification");
}

/* window ::= [nm] [PARTITION BY nexprlist] [ORDER BY sortlist] frame_opt */
idb_sql_window *parse_window_body(idb_sql_parser *p)
{
    idb_sql_window *w = palloc(p, sizeof *w);
    int t = CUR(p).type;

    if (tk_is_nm(t) && t != TK_PARTITION && t != TK_RANGE && t != TK_ROWS && t != TK_GROUPS) {
        w->base_raw = tok_text(p, &CUR(p));
        w->base = parse_nm(p);
    }
    if (accept(p, TK_PARTITION)) {
        expect(p, TK_BY);
        w->partition = parse_nexprlist(p);
        if (accept(p, TK_ORDER)) {
            expect(p, TK_BY);
            w->order = parse_sortlist(p);
        }
    } else if (accept(p, TK_ORDER)) {
        expect(p, TK_BY);
        w->order = parse_sortlist(p);
    }
    parse_frame(p, w);
    return w;
}

static void parse_filter_over(idb_sql_parser *p, idb_sql_expr *e)
{
    if (accept(p, TK_FILTER)) {
        expect(p, TK_LP);
        expect(p, TK_WHERE);
        e->filter = parse_expr(p);
        expect(p, TK_RP);
    }
    if (accept(p, TK_OVER)) {
        if (accept(p, TK_LP)) {
            e->window = parse_window_body(p);
            expect(p, TK_RP);
        } else {
            e->window = palloc(p, sizeof *e->window);
            e->window->is_ref = 1;
            e->window->base_raw = tok_text(p, &CUR(p));
            e->window->base = parse_nm(p);
        }
    }
}

static idb_sql_expr *parse_function(idb_sql_parser *p)
{
    ptoken name = CUR(p);
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_FUNCTION, name.off);

    e->names[0] = name_from_token(p, &name);
    e->nnames = 1;
    advance(p);
    expect(p, TK_LP);
    if (accept(p, TK_STAR)) {
        e->flags |= IDB_SQL_F_STAR;
    } else {
        if (accept(p, TK_DISTINCT))
            e->flags |= IDB_SQL_F_DISTINCT;
        else if (accept(p, TK_ALL))
            e->flags |= IDB_SQL_F_ALL;
        enter(p, 3);
        if (CUR(p).type != TK_RP && CUR(p).type != TK_ORDER)
            e->list = parse_nexprlist(p);
        if (accept(p, TK_ORDER)) {
            expect(p, TK_BY);
            e->order_by = parse_sortlist(p);
        }
        leave(p, 3);
    }
    expect(p, TK_RP);
    enter(p, 6);
    parse_filter_over(p, e);
    leave(p, 6);
    if (e->list && e->list->n > p->max_fn_args)
        fail_action(p, (int)name.off, "too many arguments on function %.*s", (int)name.len,
                    (const char *)p->z + name.off);
    finish(p, e);
    if ((e->flags & IDB_SQL_F_DISTINCT) && e->window)
        fail_action(p, -1, "DISTINCT is not supported for window functions");
    return e;
}

/* ---- the other prefix forms ---- */

static idb_sql_expr *parse_paren(idb_sql_parser *p)
{
    uint32_t off = CUR(p).off;
    idb_sql_expr *e;

    advance(p);
    if (is_select_start(CUR(p).type)) {
        e = new_expr(p, IDB_SQL_E_SUBQUERY, off);
        e->select = nested_select(p, 1);
        expect(p, TK_RP);
        return finish(p, e);
    }
    idb_sql_expr *first = nested(p, 1, 1, 0);
    if (CUR(p).type != TK_COMMA) {
        expect(p, TK_RP);
        first->flags |= IDB_SQL_F_PAREN;
        return first;
    }
    e = new_expr(p, IDB_SQL_E_VECTOR, off);
    list_push(p, &e->list)->expr = first;
    while (accept(p, TK_COMMA))
        list_push(p, &e->list)->expr = nested(p, 3, 1, 0);
    expect(p, TK_RP);
    return finish(p, e);
}

/* CAST's type: sqlite3ExprAlloc copies the typetoken text and dequotes it when it is quoted. */
static idb_sql_expr *parse_cast(idb_sql_parser *p)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_CAST, CUR(p).off);
    uint32_t off, len;

    advance(p);
    expect(p, TK_LP);
    e->left = nested(p, 2, 1, 0);
    expect(p, TK_AS);
    parse_typetoken(p, &off, &len);
    ptoken tt = {TK_ID, off, len};
    e->text = len ? name_from_token(p, &tt).z : "";
    expect(p, TK_RP);
    return finish(p, e);
}

static idb_sql_expr *parse_case(idb_sql_parser *p)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_CASE, CUR(p).off);

    advance(p);
    if (CUR(p).type != TK_WHEN)
        e->left = nested(p, 1, 1, 0);
    expect(p, TK_WHEN);
    do {
        list_push(p, &e->list)->expr = nested(p, 3, 1, 0);
        expect(p, TK_THEN);
        list_push(p, &e->list)->expr = nested(p, 5, 1, 0);
    } while (accept(p, TK_WHEN));
    if (accept(p, TK_ELSE))
        e->right = nested(p, 4, 1, 0);
    expect(p, TK_END);
    return finish(p, e);
}

static idb_sql_expr *parse_raise(idb_sql_parser *p)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_RAISE, CUR(p).off);

    advance(p);
    expect(p, TK_LP);
    if (accept(p, TK_IGNORE)) {
        e->op = IDB_SQL_RAISE_IGNORE;
    } else {
        if (accept(p, TK_ROLLBACK))
            e->op = IDB_SQL_RAISE_ROLLBACK;
        else if (accept(p, TK_ABORT))
            e->op = IDB_SQL_RAISE_ABORT;
        else if (accept(p, TK_FAIL))
            e->op = IDB_SQL_RAISE_FAIL;
        else
            fail_syntax(p);
        expect(p, TK_COMMA);
        e->left = nested(p, 4, 1, 0);
    }
    expect(p, TK_RP);
    return finish(p, e);
}

static idb_sql_expr *parse_unary(idb_sql_parser *p, int op, int operand_prec)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_UNARY, CUR(p).off);

    e->op = (uint8_t)op;
    advance(p);
    e->left = nested(p, 1, operand_prec, 0);
    return finish(p, e);
}

static idb_sql_expr *parse_primary(idb_sql_parser *p)
{
    int t = CUR(p).type;

    switch (t) {
    case TK_INTEGER: case TK_FLOAT: case TK_QNUMBER: case TK_BLOB: case TK_NULL:
    case TK_VARIABLE:
        return parse_literal(p);
    case TK_STRING:
        return peek(p, 1)->type == TK_DOT ? parse_column_ref(p) : parse_literal(p);
    case TK_CTIME_KW: {
        idb_sql_expr *e = new_expr(p, IDB_SQL_E_FUNCTION, CUR(p).off);
        e->flags |= IDB_SQL_F_CTIME;
        e->names[0] = name_from_token(p, &CUR(p));
        e->nnames = 1;
        advance(p);
        return finish(p, e);
    }
    case TK_LP:
        return parse_paren(p);
    case TK_CAST:
        return parse_cast(p);
    case TK_CASE:
        return parse_case(p);
    case TK_RAISE:
        return parse_raise(p);
    case TK_EXISTS: {
        idb_sql_expr *e = new_expr(p, IDB_SQL_E_EXISTS, CUR(p).off);
        advance(p);
        expect(p, TK_LP);
        e->select = nested_select(p, 2);
        expect(p, TK_RP);
        return finish(p, e);
    }
    case TK_NOT:
        return parse_unary(p, IDB_SQL_OP_NOT, PREC_NOT);
    case TK_BITNOT:
        return parse_unary(p, IDB_SQL_OP_BITNOT, PREC_UNARY);
    case TK_PLUS:
        return parse_unary(p, IDB_SQL_OP_POS, PREC_UNARY);
    case TK_MINUS:
        return parse_unary(p, IDB_SQL_OP_NEG, PREC_UNARY);
    default:
        break;
    }
    if (!tk_is_idj(t))
        fail_syntax(p);
    int next = peek(p, 1)->type;
    if (next == TK_LP)
        return parse_function(p);
    return parse_column_ref(p);
}

idb_sql_expr *parse_term(idb_sql_parser *p)
{
    switch (CUR(p).type) {
    case TK_INTEGER: case TK_FLOAT: case TK_QNUMBER: case TK_BLOB: case TK_NULL:
    case TK_STRING:
        return parse_literal(p);
    case TK_CTIME_KW:
        return parse_primary(p);
    default:
        fail_syntax(p);
    }
}

int is_expr_start(idb_sql_parser *p)
{
    int t = CUR(p).type;
    switch (t) {
    case TK_INTEGER: case TK_FLOAT: case TK_QNUMBER: case TK_BLOB: case TK_NULL:
    case TK_VARIABLE: case TK_STRING: case TK_CTIME_KW: case TK_LP: case TK_CAST: case TK_CASE:
    case TK_RAISE: case TK_EXISTS: case TK_NOT: case TK_BITNOT: case TK_PLUS: case TK_MINUS:
        return 1;
    default:
        return tk_is_idj(t);
    }
}

/* ---- operators ---- */

static int binary_op(int t, int *prec)
{
    switch (t) {
    case TK_OR: *prec = PREC_OR; return IDB_SQL_OP_OR;
    case TK_AND: *prec = PREC_AND; return IDB_SQL_OP_AND;
    case TK_EQ: *prec = PREC_EQ; return IDB_SQL_OP_EQ;
    case TK_NE: *prec = PREC_EQ; return IDB_SQL_OP_NE;
    case TK_LT: *prec = PREC_CMP; return IDB_SQL_OP_LT;
    case TK_LE: *prec = PREC_CMP; return IDB_SQL_OP_LE;
    case TK_GT: *prec = PREC_CMP; return IDB_SQL_OP_GT;
    case TK_GE: *prec = PREC_CMP; return IDB_SQL_OP_GE;
    case TK_BITAND: *prec = PREC_BIT; return IDB_SQL_OP_BITAND;
    case TK_BITOR: *prec = PREC_BIT; return IDB_SQL_OP_BITOR;
    case TK_LSHIFT: *prec = PREC_BIT; return IDB_SQL_OP_LSHIFT;
    case TK_RSHIFT: *prec = PREC_BIT; return IDB_SQL_OP_RSHIFT;
    case TK_PLUS: *prec = PREC_ADD; return IDB_SQL_OP_ADD;
    case TK_MINUS: *prec = PREC_ADD; return IDB_SQL_OP_SUB;
    case TK_STAR: *prec = PREC_MUL; return IDB_SQL_OP_MUL;
    case TK_SLASH: *prec = PREC_MUL; return IDB_SQL_OP_DIV;
    case TK_REM: *prec = PREC_MUL; return IDB_SQL_OP_REM;
    case TK_CONCAT: *prec = PREC_CONCAT; return IDB_SQL_OP_CONCAT;
    case TK_PTR: *prec = PREC_CONCAT; return IDB_SQL_OP_PTR;
    default: return 0;
    }
}

static int op_prec(int t)
{
    int prec = 0;
    if (binary_op(t, &prec))
        return prec;
    switch (t) {
    case TK_NOT: return PREC_NOT;
    case TK_IS: case TK_MATCH: case TK_LIKE_KW: case TK_BETWEEN: case TK_IN: case TK_ISNULL:
    case TK_NOTNULL:
        return PREC_EQ;
    case TK_COLLATE: return PREC_COLLATE;
    default: return 0;
    }
}

/* x [NOT] IN (list) | (select) | name[.name][(args)] */
static idb_sql_expr *parse_in(idb_sql_parser *p, idb_sql_expr *lhs, int negated)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_IN, lhs->off);

    e->left = lhs;
    if (negated)
        e->flags |= IDB_SQL_F_NEGATED;
    if (accept(p, TK_LP)) {
        enter(p, 3);
        if (is_select_start(CUR(p).type)) {
            e->select = parse_select(p);
        } else {
            e->list = palloc(p, sizeof *e->list);
            if (CUR(p).type != TK_RP)
                e->list = parse_nexprlist(p);
        }
        leave(p, 3);
        expect(p, TK_RP);
    } else {
        e->flags |= IDB_SQL_F_IN_TABLE;
        e->names[0] = parse_nm(p);
        e->nnames = 1;
        if (accept(p, TK_DOT)) {
            e->names[1] = parse_nm(p);
            e->nnames = 2;
        }
        if (accept(p, TK_LP)) {
            e->flags |= IDB_SQL_F_IN_ARGS;
            e->list = parse_exprlist_until_rp(p);
            expect(p, TK_RP);
        }
    }
    finish(p, e);
    /* sqlite3ExprListToValues: a row value on the left needs rows of the same width */
    if (lhs->kind == IDB_SQL_E_VECTOR && e->list && e->list->n > 0 &&
        !(e->flags & IDB_SQL_F_IN_TABLE) &&
        !(e->list->n == 1 && e->list->items[0].expr->kind == IDB_SQL_E_SUBQUERY)) {
        int want = lhs->list->n;
        for (int i = 0; i < e->list->n; i++) {
            const idb_sql_expr *x = e->list->items[i].expr;
            int got = x->kind == IDB_SQL_E_VECTOR ? x->list->n : 1;
            if (got != want) {
                fail_action(p, -1, "IN(...) element has %d term%s - expected %d", got,
                            got > 1 ? "s" : "", want);
                break;
            }
        }
    }
    return e;
}

static idb_sql_expr *parse_like(idb_sql_parser *p, idb_sql_expr *lhs, int negated)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_LIKE, lhs->off);
    ptoken op = CUR(p);

    e->left = lhs;
    if (negated)
        e->flags |= IDB_SQL_F_NEGATED;
    char *w = (char *)tok_text(p, &op);
    for (char *c = w; *c; c++)
        if (*c >= 'a' && *c <= 'z')
            *c = (char)(*c - 'a' + 'A');
    e->names[0].z = w;
    e->nnames = 1;
    advance(p);
    e->right = nested(p, 2, PREC_EQ + 1, 0);
    if (accept(p, TK_ESCAPE))
        e->third = nested(p, 4, PREC_EQ + 1, 0);
    return finish(p, e);
}

static idb_sql_expr *parse_between(idb_sql_parser *p, idb_sql_expr *lhs, int negated)
{
    idb_sql_expr *e = new_expr(p, IDB_SQL_E_BETWEEN, lhs->off);

    e->left = lhs;
    if (negated)
        e->flags |= IDB_SQL_F_NEGATED;
    advance(p);
    /* the middle runs to its first top-level AND (the LALR parser's resolution) */
    e->right = nested(p, 2, PREC_OR, 1);
    expect(p, TK_AND);
    e->third = nested(p, 4, PREC_EQ + 1, 0);
    return finish(p, e);
}

static idb_sql_expr *parse_postfix_null(idb_sql_parser *p, idb_sql_expr *lhs, int kind, int how)
{
    idb_sql_expr *e = new_expr(p, kind, lhs->off);
    e->left = lhs;
    e->op = (uint8_t)how;
    return finish(p, e);
}

/* The operator at cur applies to lhs; returns the new tree. */
static idb_sql_expr *apply_operator(idb_sql_parser *p, idb_sql_expr *lhs)
{
    int t = CUR(p).type, prec = 0;
    int op = binary_op(t, &prec);
    idb_sql_expr *e;

    if (op) {
        int ptr2 = t == TK_PTR && CUR(p).len == 3;
        advance(p);
        e = new_expr(p, IDB_SQL_E_BINARY, lhs->off);
        e->op = (uint8_t)(ptr2 ? IDB_SQL_OP_PTR2 : op);
        e->left = lhs;
        e->right = nested(p, 2, prec + 1, 0);
        return finish(p, e);
    }
    switch (t) {
    case TK_ISNULL:
    case TK_NOTNULL:
        advance(p);
        return parse_postfix_null(p, lhs, t == TK_ISNULL ? IDB_SQL_E_ISNULL : IDB_SQL_E_NOTNULL,
                                  IDB_SQL_POSTFIX_KEYWORD);
    case TK_NOT:
        advance(p);
        switch (CUR(p).type) {
        case TK_NULL:
            advance(p);
            return parse_postfix_null(p, lhs, IDB_SQL_E_NOTNULL, IDB_SQL_POSTFIX_NOT_NULL);
        case TK_LIKE_KW:
        case TK_MATCH:
            return parse_like(p, lhs, 1);
        case TK_BETWEEN:
            return parse_between(p, lhs, 1);
        case TK_IN:
            advance(p);
            return parse_in(p, lhs, 1);
        default:
            fail_syntax(p);
        }
    case TK_LIKE_KW:
    case TK_MATCH:
        return parse_like(p, lhs, 0);
    case TK_BETWEEN:
        return parse_between(p, lhs, 0);
    case TK_IN:
        advance(p);
        return parse_in(p, lhs, 0);
    case TK_IS: {
        int negated = 0;
        advance(p);
        if (accept(p, TK_NOT))
            negated = 1;
        if (accept(p, TK_DISTINCT)) {
            expect(p, TK_FROM);
            negated = !negated;
        }
        e = new_expr(p, IDB_SQL_E_BINARY, lhs->off);
        e->op = (uint8_t)(negated ? IDB_SQL_OP_ISNOT : IDB_SQL_OP_IS);
        e->left = lhs;
        e->right = nested(p, 2, PREC_EQ + 1, 0);
        return finish(p, e);
    }
    case TK_COLLATE:
        advance(p);
        if (!tk_is_ids(CUR(p).type))
            fail_syntax(p);
        e = new_expr(p, IDB_SQL_E_COLLATE, lhs->off);
        e->left = lhs;
        e->names[0] = name_from_token(p, &CUR(p));
        e->nnames = 1;
        advance(p);
        e->height = 1;  /* sqlite3ExprAddCollateToken: a fresh node of height 1 */
        return e;
    default:
        fail_syntax(p);
    }
}

static idb_sql_expr *parse_expr_prec(idb_sql_parser *p, int minprec, int stop_at_and)
{
    idb_sql_expr *lhs;

    enter(p, 0);
    lhs = parse_primary(p);
    for (;;) {
        int t = CUR(p).type;
        int prec = op_prec(t);
        if (prec == 0 || prec < minprec || (stop_at_and && t == TK_AND))
            break;
        lhs = apply_operator(p, lhs);
    }
    leave(p, 0);
    return lhs;
}

idb_sql_expr *parse_expr(idb_sql_parser *p)
{
    return parse_expr_prec(p, PREC_OR, 0);
}

/* ---- lists ---- */

idb_sql_list *parse_nexprlist(idb_sql_parser *p)
{
    idb_sql_list *l = NULL;
    list_push(p, &l)->expr = parse_expr(p);
    while (accept(p, TK_COMMA))
        list_push(p, &l)->expr = nested(p, 2, 1, 0);  /* nexprlist COMMA expr */
    return l;
}

idb_sql_list *parse_exprlist_until_rp(idb_sql_parser *p)
{
    if (CUR(p).type == TK_RP)
        return palloc(p, sizeof(idb_sql_list));
    return parse_nexprlist(p);
}

/* sortlist ::= expr [ASC|DESC] [NULLS FIRST|LAST] {, ...} */
idb_sql_list *parse_sortlist(idb_sql_parser *p)
{
    idb_sql_list *l = NULL;
    do {
        idb_sql_item *it = list_push(p, &l);
        it->expr = parse_expr(p);
        if (accept(p, TK_ASC))
            it->sort = IDB_SQL_SORT_ASC;
        else if (accept(p, TK_DESC))
            it->sort = IDB_SQL_SORT_DESC;
        if (accept(p, TK_NULLS)) {
            if (accept(p, TK_FIRST))
                it->nulls = IDB_SQL_NULLS_FIRST;
            else if (accept(p, TK_LAST))
                it->nulls = IDB_SQL_NULLS_LAST;
            else
                fail_syntax(p);
        }
    } while (accept(p, TK_COMMA));
    return l;
}

/* typetoken ::= [typename [( signed ) | ( signed , signed )]]; typename ::= ids {ids}.
 * Returns the raw source span (SQLite keeps the text from the first to the last token). */
const char *parse_typetoken(idb_sql_parser *p, uint32_t *raw_off, uint32_t *raw_len)
{
    *raw_off = CUR(p).off;
    *raw_len = 0;
    if (!tk_is_ids(CUR(p).type))
        return "";
    while (tk_is_ids(CUR(p).type))
        advance(p);
    if (accept(p, TK_LP)) {
        for (int i = 0; i < 2; i++) {
            if (!accept(p, TK_PLUS))
                accept(p, TK_MINUS);
            if (!accept(p, TK_INTEGER) && !accept(p, TK_FLOAT))
                fail_syntax(p);
            if (i == 0 && !accept(p, TK_COMMA))
                break;
        }
        expect(p, TK_RP);
    }
    *raw_len = p->prev.off + p->prev.len - *raw_off;
    return NULL;
}
