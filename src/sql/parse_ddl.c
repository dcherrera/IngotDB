/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_ddl.c
 * @brief CREATE TABLE (columns, every column and table constraint, AS SELECT, WITHOUT ROWID,
 *        STRICT), CREATE INDEX / VIEW / VIRTUAL TABLE, DROP, and every ALTER TABLE form of
 *        SQLite 3.54.0 (RENAME, ADD/DROP COLUMN, DROP CONSTRAINT, ALTER COLUMN NOT NULL, ADD CHECK).
 *
 * @status Complete for the 3.54.0 grammar.
 * @issues None
 * @todo None
 */
#include <string.h>
#include <strings.h>

#include "sql/parse_int.h"

void parse_ifnotexists(idb_sql_parser *p, int *flag)
{
    if (accept(p, TK_IF)) {
        expect(p, TK_NOT);
        expect(p, TK_EXISTS);
        *flag = 1;
    }
}

static void parse_ifexists(idb_sql_parser *p, int *flag)
{
    if (accept(p, TK_IF)) {
        expect(p, TK_EXISTS);
        *flag = 1;
    }
}

/* fullname / nm dbnm ::= nm [. nm] */
void parse_fullname(idb_sql_parser *p, idb_sql_name *schema, idb_sql_name *name)
{
    *name = parse_nm(p);
    if (accept(p, TK_DOT)) {
        *schema = *name;
        *name = parse_nm(p);
    }
}

int parse_onconf(idb_sql_parser *p)
{
    if (!accept(p, TK_ON))
        return IDB_SQL_CONFLICT_NONE;
    expect(p, TK_CONFLICT);
    return parse_resolvetype(p);
}

/* ---- column types (sqlite3AddColumn's rules) ---- */

static int is_quote(char c) { return c == '"' || c == '\'' || c == '[' || c == '`'; }

/* The declared type as SQLite stores it: trailing "GENERATED ALWAYS" (taken into the type by
 * the keyword fallback) dropped, outer quotes removed, the six standard names canonical. */
static const char *column_type(idb_sql_parser *p, uint32_t off, uint32_t len)
{
    static const char *const std[] = {"ANY", "BLOB", "INT", "INTEGER", "REAL", "TEXT"};
    const char *z = (const char *)p->z + off;
    size_t n = len;

    if (n >= 16 && strncasecmp(z + n - 6, "always", 6) == 0) {
        n -= 6;
        while (n > 0 && (z[n - 1] == ' ' || (z[n - 1] >= 9 && z[n - 1] <= 13)))
            n--;
        if (n >= 9 && strncasecmp(z + n - 9, "generated", 9) == 0) {
            n -= 9;
            while (n > 0 && (z[n - 1] == ' ' || (z[n - 1] >= 9 && z[n - 1] <= 13)))
                n--;
        }
    }
    if (n >= 3 && is_quote(z[0])) {
        size_t i;
        for (i = 1; i < n - 1 && !is_quote(z[i]); i++) {
        }
        if (i == n - 1) {
            z++;
            n -= 2;
        }
    }
    if (n >= 3)
        for (size_t i = 0; i < sizeof std / sizeof std[0]; i++)
            if (strlen(std[i]) == n && strncasecmp(z, std[i], n) == 0)
                return std[i];
    ptoken t = {TK_ID, (uint32_t)(z - (const char *)p->z), (uint32_t)n};
    return name_from_token(p, &t).z;
}

/* ---- foreign keys ---- */

static int parse_refact(idb_sql_parser *p)
{
    if (accept(p, TK_SET)) {
        if (accept(p, TK_NULL))
            return IDB_SQL_FK_SET_NULL;
        expect(p, TK_DEFAULT);
        return IDB_SQL_FK_SET_DEFAULT;
    }
    if (accept(p, TK_CASCADE))
        return IDB_SQL_FK_CASCADE;
    if (accept(p, TK_RESTRICT))
        return IDB_SQL_FK_RESTRICT;
    expect(p, TK_NO);
    expect(p, TK_ACTION);
    return IDB_SQL_FK_NO_ACTION;
}

static int parse_defer(idb_sql_parser *p, int negated, int *initially)
{
    expect(p, TK_DEFERRABLE);
    *initially = IDB_SQL_INIT_NONE;
    if (accept(p, TK_INITIALLY)) {
        if (accept(p, TK_DEFERRED))
            *initially = IDB_SQL_INIT_DEFERRED;
        else if (accept(p, TK_IMMEDIATE))
            *initially = IDB_SQL_INIT_IMMEDIATE;
        else
            fail_syntax(p);
    }
    return negated ? IDB_SQL_DEFER_NOT : IDB_SQL_DEFER_YES;
}

/* REFERENCES nm [(eidlist)] refargs */
static void parse_references(idb_sql_parser *p, idb_sql_fk *fk)
{
    int cap = 0;

    expect(p, TK_REFERENCES);
    fk->table = parse_nm(p);
    if (accept(p, TK_LP)) {
        fk->has_columns = 1;
        fk->columns = parse_eidlist(p, &fk->ncolumns);
        expect(p, TK_RP);
    }
    for (;;) {
        struct idb_sql_fk_arg a = {0, 0, {NULL, 0}};
        if (accept(p, TK_MATCH)) {
            a.kind = IDB_SQL_FK_ARG_MATCH;
            a.name = parse_nm(p);
        } else if (accept(p, TK_ON)) {
            if (accept(p, TK_INSERT))
                a.kind = IDB_SQL_FK_ARG_INSERT;
            else if (accept(p, TK_DELETE))
                a.kind = IDB_SQL_FK_ARG_DELETE;
            else if (accept(p, TK_UPDATE))
                a.kind = IDB_SQL_FK_ARG_UPDATE;
            else
                fail_syntax(p);
            a.action = parse_refact(p);
            if (a.kind == IDB_SQL_FK_ARG_DELETE)
                fk->on_delete = a.action;
            else if (a.kind == IDB_SQL_FK_ARG_UPDATE)
                fk->on_update = a.action;
            else
                fk->on_insert = 1;
        } else {
            break;
        }
        fk->args = grow(p, fk->args, fk->nargs, &cap, sizeof *fk->args);
        fk->args[fk->nargs++] = a;
    }
}

/* ---- column constraints (carglist) ---- */

static void parse_default(idb_sql_parser *p, idb_sql_col_constraint *c)
{
    int t = CUR(p).type;

    if (t == TK_LP) {
        uint32_t lp = CUR(p).off;
        advance(p);
        c->expr = parse_expr(p);
        uint32_t rp = CUR(p).off;
        expect(p, TK_RP);
        c->text.off = lp + 1;
        c->text.len = rp - lp - 1;
        return;
    }
    uint32_t start = CUR(p).off;
    int sign = 0;
    if (t == TK_PLUS || t == TK_MINUS) {
        sign = t;
        advance(p);
        t = CUR(p).type;
    }
    switch (t) {
    case TK_NULL: case TK_FLOAT: case TK_BLOB: case TK_STRING: case TK_INTEGER:
    case TK_CTIME_KW: case TK_QNUMBER:
        c->expr = parse_term(p);  /* DEFAULT takes the bare term: DEFAULT 1 + 2 is an error */
        break;
    default:
        if (sign || !tk_is_id(t))
            fail_syntax(p);
        c->expr = palloc(p, sizeof *c->expr);
        c->expr->kind = IDB_SQL_E_ID;
        c->expr->off = CUR(p).off;
        c->expr->height = 1;
        c->expr->names[0] = parse_nm(p);
        c->expr->nnames = 1;
        break;
    }
    if (sign == TK_MINUS) {
        idb_sql_expr *neg = palloc(p, sizeof *neg);
        neg->kind = IDB_SQL_E_UNARY;
        neg->op = IDB_SQL_OP_NEG;
        neg->off = start;
        neg->left = c->expr;
        neg->height = c->expr->height + 1;
        c->expr = neg;
    }
    c->text = span_from(p, start);
}

static void parse_generated(idb_sql_parser *p, idb_sql_col_constraint *c)
{
    c->kind = IDB_SQL_CC_GENERATED;
    uint32_t lp = CUR(p).off;
    expect(p, TK_LP);
    c->expr = parse_expr(p);
    uint32_t rp = CUR(p).off;
    expect(p, TK_RP);
    c->text.off = lp + 1;
    c->text.len = rp - lp - 1;
    if (CUR(p).type == TK_ID || idb_sql_token_fallback(CUR(p).type)) {
        c->gen_type = tok_text(p, &CUR(p));
        advance(p);
    }
}

/* One column constraint at cur; 0 when cur starts none. */
static int parse_ccons(idb_sql_parser *p, idb_sql_col_constraint *c)
{
    switch (CUR(p).type) {
    case TK_CONSTRAINT:
        advance(p);
        c->kind = IDB_SQL_CC_NAME;
        c->name = parse_nm(p);
        return 1;
    case TK_DEFAULT:
        advance(p);
        c->kind = IDB_SQL_CC_DEFAULT;
        parse_default(p, c);
        return 1;
    case TK_NULL:
        advance(p);
        c->kind = IDB_SQL_CC_NULL;
        c->conflict = parse_onconf(p);
        return 1;
    case TK_NOT:
        advance(p);
        if (accept(p, TK_NULL)) {
            c->kind = IDB_SQL_CC_NOT_NULL;
            c->conflict = parse_onconf(p);
        } else if (CUR(p).type == TK_DEFERRABLE) {
            c->kind = IDB_SQL_CC_DEFER;
            c->defer = parse_defer(p, 1, &c->initially);
        } else {
            fail_syntax(p);
        }
        return 1;
    case TK_PRIMARY:
        advance(p);
        expect(p, TK_KEY);
        c->kind = IDB_SQL_CC_PRIMARY_KEY;
        if (accept(p, TK_ASC))
            c->sort = IDB_SQL_SORT_ASC;
        else if (accept(p, TK_DESC))
            c->sort = IDB_SQL_SORT_DESC;
        c->conflict = parse_onconf(p);
        c->autoincrement = accept(p, TK_AUTOINCR);
        return 1;
    case TK_UNIQUE:
        advance(p);
        c->kind = IDB_SQL_CC_UNIQUE;
        c->conflict = parse_onconf(p);
        return 1;
    case TK_CHECK: {
        advance(p);
        c->kind = IDB_SQL_CC_CHECK;
        uint32_t lp = CUR(p).off;
        expect(p, TK_LP);
        c->expr = parse_expr(p);
        uint32_t rp = CUR(p).off;
        expect(p, TK_RP);
        c->text.off = lp + 1;
        c->text.len = rp - lp - 1;
        return 1;
    }
    case TK_REFERENCES:
        c->kind = IDB_SQL_CC_REFERENCES;
        parse_references(p, &c->fk);
        return 1;
    case TK_DEFERRABLE:
        c->kind = IDB_SQL_CC_DEFER;
        c->defer = parse_defer(p, 0, &c->initially);
        return 1;
    case TK_COLLATE:
        advance(p);
        if (!tk_is_ids(CUR(p).type))
            fail_syntax(p);
        c->kind = IDB_SQL_CC_COLLATE;
        c->name = parse_nm(p);
        return 1;
    case TK_GENERATED:
        advance(p);
        expect(p, TK_ALWAYS);
        expect(p, TK_AS);
        c->gen_always = 1;
        parse_generated(p, c);
        return 1;
    case TK_AS:
        advance(p);
        parse_generated(p, c);
        return 1;
    default:
        return 0;
    }
}

void parse_column_constraints(idb_sql_parser *p, idb_sql_column *col)
{
    int cap = 0;
    idb_sql_col_constraint c;

    for (;;) {
        memset(&c, 0, sizeof c);
        if (!parse_ccons(p, &c))
            return;
        col->cons = grow(p, col->cons, col->ncons, &cap, sizeof *col->cons);
        col->cons[col->ncons++] = c;
    }
}

/* columnname carglist: nm typetoken {ccons} */
static void parse_column_def(idb_sql_parser *p, idb_sql_column *col)
{
    uint32_t off, len;

    col->name = parse_nm(p);
    parse_typetoken(p, &off, &len);
    col->type = len ? column_type(p, off, len) : "";
    parse_column_constraints(p, col);
}

/* ---- table constraints ---- */

static int is_tcons_start(int t)
{
    return t == TK_CONSTRAINT || t == TK_PRIMARY || t == TK_UNIQUE || t == TK_CHECK ||
           t == TK_FOREIGN;
}

static void parse_tcons(idb_sql_parser *p, idb_sql_table_constraint *c)
{
    switch (CUR(p).type) {
    case TK_CONSTRAINT:
        advance(p);
        c->kind = IDB_SQL_TC_NAME;
        c->name = parse_nm(p);
        return;
    case TK_PRIMARY:
        advance(p);
        expect(p, TK_KEY);
        c->kind = IDB_SQL_TC_PRIMARY_KEY;
        expect(p, TK_LP);
        c->columns = parse_sortlist(p);
        c->autoincrement = accept(p, TK_AUTOINCR);
        expect(p, TK_RP);
        c->conflict = parse_onconf(p);
        return;
    case TK_UNIQUE:
        advance(p);
        c->kind = IDB_SQL_TC_UNIQUE;
        expect(p, TK_LP);
        c->columns = parse_sortlist(p);
        expect(p, TK_RP);
        c->conflict = parse_onconf(p);
        return;
    case TK_CHECK: {
        advance(p);
        c->kind = IDB_SQL_TC_CHECK;
        uint32_t lp = CUR(p).off;
        expect(p, TK_LP);
        c->expr = parse_expr(p);
        uint32_t rp = CUR(p).off;
        expect(p, TK_RP);
        c->text.off = lp + 1;
        c->text.len = rp - lp - 1;
        c->conflict = parse_onconf(p);
        return;
    }
    default: {  /* FOREIGN */
        advance(p);
        expect(p, TK_KEY);
        c->kind = IDB_SQL_TC_FOREIGN_KEY;
        expect(p, TK_LP);
        int n = 0;
        idb_sql_name *cols = parse_eidlist(p, &n);
        for (int i = 0; i < n; i++)
            list_push(p, &c->columns)->name = cols[i];
        expect(p, TK_RP);
        parse_references(p, &c->fk);
        int t = CUR(p).type;
        if (t == TK_DEFERRABLE) {
            c->fk.defer = parse_defer(p, 0, &c->fk.initially);
        } else if (t == TK_NOT && peek(p, 1)->type == TK_DEFERRABLE) {
            advance(p);
            c->fk.defer = parse_defer(p, 1, &c->fk.initially);
        }
        return;
    }
    }
}

/* table_option_set ::= [table_option] {, table_option}: the grammar's empty first element lets a
 * list start with a comma (CREATE TABLE t(a), STRICT). Options are matched on their raw text. */
static void parse_table_option(idb_sql_parser *p, idb_sql_create_table *ct, int *cap)
{
    int without = accept(p, TK_WITHOUT);
    ptoken t = CUR(p);
    idb_sql_name nm = parse_nm(p);
    const char *z = (const char *)p->z + t.off;

    ct->opts = grow(p, ct->opts, ct->noptions, cap, sizeof *ct->opts);
    ct->opts[ct->noptions].name = nm;
    ct->opts[ct->noptions++].without = without;
    if (without && t.len == 5 && strncasecmp(z, "rowid", 5) == 0)
        ct->options |= IDB_SQL_TABLE_WITHOUT_ROWID;
    else if (!without && t.len == 6 && strncasecmp(z, "strict", 6) == 0)
        ct->options |= IDB_SQL_TABLE_STRICT;
    else
        fail_action(p, -1, "unknown table option: %.*s", (int)t.len, z);
}

static void parse_table_options(idb_sql_parser *p, idb_sql_create_table *ct)
{
    int cap = 0;

    if (CUR(p).type != TK_COMMA) {
        if (!tk_is_nm(CUR(p).type))
            return;
        parse_table_option(p, ct, &cap);
    }
    while (accept(p, TK_COMMA))
        parse_table_option(p, ct, &cap);
}

static void parse_create_table(idb_sql_parser *p, idb_sql_stmt *s, int temp)
{
    idb_sql_create_table *ct = &s->u.create_table;
    int ccap = 0, tcap = 0, comma = 0;

    s->kind = IDB_SQL_STMT_CREATE_TABLE;
    ct->temp = temp;
    expect(p, TK_TABLE);
    parse_ifnotexists(p, &ct->if_not_exists);
    parse_fullname(p, &ct->schema, &ct->name);
    if (accept(p, TK_AS)) {
        ct->as_select = parse_select(p);
        return;
    }
    expect(p, TK_LP);
    do {
        ct->columns = grow(p, ct->columns, ct->ncolumns, &ccap, sizeof *ct->columns);
        idb_sql_column *col = &ct->columns[ct->ncolumns++];
        memset(col, 0, sizeof *col);
        parse_column_def(p, col);
        comma = accept(p, TK_COMMA);
    } while (comma && !is_tcons_start(CUR(p).type));
    /* conslist_opt ::= COMMA conslist; inside it the separating comma is optional */
    if (comma) {
        do {
            if (!is_tcons_start(CUR(p).type))
                fail_syntax(p);
            ct->cons = grow(p, ct->cons, ct->ncons, &tcap, sizeof *ct->cons);
            idb_sql_table_constraint *c = &ct->cons[ct->ncons++];
            memset(c, 0, sizeof *c);
            c->comma_before = comma;
            parse_tcons(p, c);
            comma = accept(p, TK_COMMA);
        } while (comma || is_tcons_start(CUR(p).type));
    }
    expect(p, TK_RP);
    parse_table_options(p, ct);
}

static void parse_create_index(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_create_index *ci = &s->u.create_index;

    s->kind = IDB_SQL_STMT_CREATE_INDEX;
    ci->unique = accept(p, TK_UNIQUE);
    expect(p, TK_INDEX);
    parse_ifnotexists(p, &ci->if_not_exists);
    parse_fullname(p, &ci->schema, &ci->name);
    expect(p, TK_ON);
    ci->table = parse_nm(p);
    expect(p, TK_LP);
    ci->columns = parse_sortlist(p);
    expect(p, TK_RP);
    if (accept(p, TK_WHERE))
        ci->where = parse_expr(p);
}

static void parse_create_view(idb_sql_parser *p, idb_sql_stmt *s, int temp)
{
    idb_sql_create_view *cv = &s->u.create_view;

    s->kind = IDB_SQL_STMT_CREATE_VIEW;
    cv->temp = temp;
    expect(p, TK_VIEW);
    parse_ifnotexists(p, &cv->if_not_exists);
    parse_fullname(p, &cv->schema, &cv->name);
    if (accept(p, TK_LP)) {
        cv->has_columns = 1;
        cv->columns = parse_eidlist(p, &cv->ncolumns);
        expect(p, TK_RP);
    }
    expect(p, TK_AS);
    cv->select = parse_select(p);
}

/* USING nm [( vtabarg {, vtabarg} )]: each argument is any token run, parentheses balanced. */
static void parse_create_vtab(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_create_vtab *cv = &s->u.create_vtab;
    int cap = 0;

    s->kind = IDB_SQL_STMT_CREATE_VTAB;
    expect(p, TK_VIRTUAL);
    expect(p, TK_TABLE);
    parse_ifnotexists(p, &cv->if_not_exists);
    parse_fullname(p, &cv->schema, &cv->name);
    expect(p, TK_USING);
    cv->module = parse_nm(p);
    if (!accept(p, TK_LP))
        return;
    cv->has_args = 1;
    for (;;) {
        uint32_t start = 0, end = 0;
        int depth = 0, any = 0;
        for (;;) {
            int t = CUR(p).type;
            if (t == TK_EOF)
                fail_syntax(p);
            if (depth == 0 && (t == TK_COMMA || t == TK_RP))
                break;
            if (t == TK_LP)
                depth++;
            else if (t == TK_RP)
                depth--;
            if (!any)
                start = CUR(p).off;
            any = 1;
            end = CUR(p).off + CUR(p).len;
            advance(p);
        }
        if (any) {
            int tcap = cap;
            cv->args = grow(p, cv->args, cv->nargs, &cap, sizeof *cv->args);
            cv->arg_text = grow(p, cv->arg_text, cv->nargs, &tcap, sizeof *cv->arg_text);
            cv->args[cv->nargs].off = start;
            cv->args[cv->nargs].len = end - start;
            cv->arg_text[cv->nargs] =
                idb_sql_arena_strndup(p->arena, (const char *)p->z + start, end - start);
            cv->nargs++;
        }
        if (accept(p, TK_RP))
            return;
        expect(p, TK_COMMA);
    }
}

void parse_create(idb_sql_parser *p, idb_sql_stmt *s)
{
    expect(p, TK_CREATE);
    int temp = accept(p, TK_TEMP);
    switch (CUR(p).type) {
    case TK_TABLE:
        parse_create_table(p, s, temp);
        return;
    case TK_VIEW:
        parse_create_view(p, s, temp);
        return;
    case TK_TRIGGER:
        parse_create_trigger(p, s, temp);
        return;
    case TK_UNIQUE:
    case TK_INDEX:
        if (temp)
            fail_syntax(p);
        parse_create_index(p, s);
        return;
    case TK_VIRTUAL:
        if (temp)
            fail_syntax(p);
        parse_create_vtab(p, s);
        return;
    default:
        fail_syntax(p);
    }
}

void parse_drop(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_drop *d = &s->u.drop;

    s->kind = IDB_SQL_STMT_DROP;
    expect(p, TK_DROP);
    if (accept(p, TK_TABLE))
        d->what = IDB_SQL_DROP_TABLE;
    else if (accept(p, TK_INDEX))
        d->what = IDB_SQL_DROP_INDEX;
    else if (accept(p, TK_VIEW))
        d->what = IDB_SQL_DROP_VIEW;
    else if (accept(p, TK_TRIGGER))
        d->what = IDB_SQL_DROP_TRIGGER;
    else
        fail_syntax(p);
    parse_ifexists(p, &d->if_exists);
    parse_fullname(p, &d->schema, &d->name);
}

static void parse_add_check(idb_sql_parser *p, idb_sql_alter *a)
{
    a->action = IDB_SQL_ALTER_ADD_CHECK;
    uint32_t lp = CUR(p).off;
    expect(p, TK_LP);
    a->check = parse_expr(p);
    uint32_t rp = CUR(p).off;
    expect(p, TK_RP);
    a->check_text.off = lp + 1;
    a->check_text.len = rp - lp - 1;
    a->conflict = parse_onconf(p);
}

static void parse_alter_add(idb_sql_parser *p, idb_sql_alter *a)
{
    if (accept(p, TK_CONSTRAINT)) {
        a->constraint_name = parse_nm(p);
        expect(p, TK_CHECK);
        parse_add_check(p, a);
        return;
    }
    if (accept(p, TK_CHECK)) {
        parse_add_check(p, a);
        return;
    }
    a->action = IDB_SQL_ALTER_ADD_COLUMN;
    a->column_kw = accept(p, TK_COLUMNKW);
    uint32_t start = CUR(p).off;
    parse_column_def(p, &a->column);
    /* SQLite takes the text up to the end of the token after the definition, then trims ';' */
    a->def_text.off = start;
    a->def_text.len = CUR(p).off + CUR(p).len - start;
}

void parse_alter(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_alter *a = &s->u.alter;

    s->kind = IDB_SQL_STMT_ALTER;
    expect(p, TK_ALTER);
    expect(p, TK_TABLE);
    parse_fullname(p, &a->schema, &a->table);
    if (accept(p, TK_RENAME)) {
        if (accept(p, TK_TO)) {
            a->action = IDB_SQL_ALTER_RENAME_TABLE;
            a->new_name = parse_nm(p);
            return;
        }
        a->action = IDB_SQL_ALTER_RENAME_COLUMN;
        a->column_kw = accept(p, TK_COLUMNKW);
        a->name = parse_nm(p);
        expect(p, TK_TO);
        a->new_name = parse_nm(p);
    } else if (accept(p, TK_ADD)) {
        parse_alter_add(p, a);
    } else if (accept(p, TK_DROP)) {
        if (accept(p, TK_CONSTRAINT)) {
            a->action = IDB_SQL_ALTER_DROP_CONSTRAINT;
            a->name = parse_nm(p);
            return;
        }
        a->action = IDB_SQL_ALTER_DROP_COLUMN;
        a->column_kw = accept(p, TK_COLUMNKW);
        a->name = parse_nm(p);
    } else if (accept(p, TK_ALTER)) {
        a->column_kw = accept(p, TK_COLUMNKW);
        a->name = parse_nm(p);
        if (accept(p, TK_DROP)) {
            a->action = IDB_SQL_ALTER_DROP_NOT_NULL;
        } else {
            expect(p, TK_SET);
            a->action = IDB_SQL_ALTER_SET_NOT_NULL;
        }
        expect(p, TK_NOT);
        expect(p, TK_NULL);
        if (a->action == IDB_SQL_ALTER_SET_NOT_NULL)
            a->conflict = parse_onconf(p);
    } else {
        fail_syntax(p);
    }
}
