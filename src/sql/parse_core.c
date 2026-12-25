/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_core.c
 * @brief Parser core: token stream with lookahead, SQLite's error model, names, the statement
 *        dispatcher (cmd / ecmd of parse.y) and idb_sql_parse.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/parse_int.h"

/* ---- token stream ---- */

/* Produce the next token after the buffered ones, as SQLite's sqlite3RunParser loop does. */
static ptoken next_raw_token(idb_sql_parser *p)
{
    ptoken t = {TK_EOF, p->zlen, 0};

    for (;;) {
        int type;
        size_t n;

        if (p->scan >= p->zlen || p->z[p->scan] == 0) {
            if (!p->eof_semi_done && p->last_type != TK_SEMI) {
                t.type = TK_SEMI;  /* SQLite feeds a zero-length SEMI, then 0 */
                p->eof_semi_done = 1;
            }
            t.off = p->zlen;
            break;
        }
        n = idb_sql_get_token(p->z + p->scan, &type);
        if (type == TK_SPACE || type == TK_COMMENT) {
            p->scan += (uint32_t)n;
            continue;
        }
        if (type == TK_WINDOW || type == TK_OVER || type == TK_FILTER)
            type = idb_sql_window_keyword(type, p->z + p->scan + n, p->last_type);
        t.type = type;
        t.off = p->scan;
        t.len = (uint32_t)n;
        p->scan += (uint32_t)n;
        break;
    }
    p->last_type = t.type;
    return t;
}

static void fill(idb_sql_parser *p, int k)
{
    while (p->nla <= k)
        p->la[p->nla++] = next_raw_token(p);
}

const ptoken *peek(idb_sql_parser *p, int k)
{
    fill(p, k);
    return &p->la[k];
}

static void check_illegal_cur(idb_sql_parser *p)
{
    const ptoken *t = &p->la[0];

    if (t->type == TK_ILLEGAL)
        fail_final(p, (int)t->off, "unrecognized token: \"%.*s\"", (int)t->len,
                   (const char *)p->z + t->off);
}

void advance(idb_sql_parser *p)
{
    if (p->pending && p->pending_index == p->cur_index)
        longjmp(p->jmp, 1);  /* SQLite stops after the token its action error was raised on */
    p->prev = p->la[0];
    memmove(p->la, p->la + 1, sizeof(ptoken) * (PARSE_LOOKAHEAD - 1));
    p->nla--;
    p->cur_index++;
    fill(p, 0);
    check_illegal_cur(p);
}

int accept(idb_sql_parser *p, int type)
{
    if (CUR(p).type != type)
        return 0;
    advance(p);
    return 1;
}

void expect(idb_sql_parser *p, int type)
{
    if (!accept(p, type))
        fail_syntax(p);
}

const char *tok_text(idb_sql_parser *p, const ptoken *t)
{
    return idb_sql_arena_strndup(p->arena, (const char *)p->z + t->off, t->len);
}

/* ---- errors ---- */

__attribute__((format(printf, 3, 0))) static void set_message(idb_sql_parser *p, int offset,
                                                          const char *fmt, va_list ap)
{
    va_list ap2;
    char small[1];

    va_copy(ap2, ap);
    int n = vsnprintf(small, sizeof small, fmt, ap);
    char *m = n >= 0 ? idb_sql_arena_alloc(p->arena, (size_t)n + 1) : NULL;
    if (m)
        vsnprintf(m, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    p->err->msg = m ? m : "out of memory";
    p->err->code = m ? IDB_SQL_ERROR : IDB_SQL_NOMEM;
    p->err->offset = offset;
}

_Noreturn void fail_final(idb_sql_parser *p, int offset, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    set_message(p, offset, fmt, ap);
    va_end(ap);
    p->pending = 0;
    longjmp(p->jmp, 1);
}

void fail_action(idb_sql_parser *p, int offset, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    set_message(p, offset, fmt, ap);
    va_end(ap);
    p->pending = 1;
    p->pending_index = p->cur_index;
}

_Noreturn void fail_syntax(idb_sql_parser *p)
{
    const ptoken *t = &CUR(p);

    if (t->len == 0)
        fail_final(p, -1, "incomplete input");
    fail_final(p, (int)t->off, "near \"%.*s\": syntax error", (int)t->len,
               (const char *)p->z + t->off);
}

_Noreturn void fail_oom(idb_sql_parser *p)
{
    p->err->msg = "out of memory";
    p->err->code = IDB_SQL_NOMEM;
    p->err->offset = -1;
    p->pending = 0;
    longjmp(p->jmp, 1);
}

/* ---- token classes ---- */

int tk_is_id(int t) { return t == TK_ID || t == TK_INDEXED || idb_sql_token_fallback(t); }
int tk_is_ids(int t) { return t == TK_ID || t == TK_STRING || idb_sql_token_fallback(t); }
int tk_is_idj(int t) { return tk_is_id(t) || t == TK_JOIN_KW; }
int tk_is_nm(int t) { return tk_is_idj(t) || t == TK_STRING; }

/* ---- allocation ---- */

void *palloc(idb_sql_parser *p, size_t n)
{
    void *m = idb_sql_arena_alloc(p->arena, n);
    if (!m)
        fail_oom(p);
    return m;
}

void *grow(idb_sql_parser *p, void *arr, int n, int *cap, size_t elem)
{
    if (n < *cap)
        return arr;
    int ncap = *cap ? *cap * 2 : 4;
    void *m = palloc(p, (size_t)ncap * elem);
    if (n)
        memcpy(m, arr, (size_t)n * elem);
    *cap = ncap;
    return m;
}

idb_sql_item *list_push(idb_sql_parser *p, idb_sql_list **list)
{
    if (!*list)
        *list = palloc(p, sizeof **list);
    idb_sql_list *l = *list;
    l->items = grow(p, l->items, l->n, &l->cap, sizeof *l->items);
    return &l->items[l->n++];
}

idb_sql_span span_from(idb_sql_parser *p, uint32_t start)
{
    idb_sql_span s = {start, 0};
    uint32_t end = p->prev.off + p->prev.len;
    if (end > start)
        s.len = end - start;
    return s;
}

/* SQLite's parser stack holds at most SQLITE_LIMIT_PARSER_DEPTH (2500) cells; past that it reports
 * "Recursion limit". Each nested construct adds the cells its LALR prefix keeps on that stack
 * (measured on 3.54.0: a parenthesis or unary operator 1, a binary operator 2, a call 3, a
 * subquery 5, ...), so deep input fails where SQLite's does. depth bounds the C recursion. */
#define PARSE_BASE_CELLS 3

void enter(idb_sql_parser *p, int cells)
{
    p->cells += cells;
    if (p->cells + PARSE_BASE_CELLS > p->max_nesting || ++p->depth > 2 * p->max_nesting)
        fail_final(p, -1, "Recursion limit");
}

void leave(idb_sql_parser *p, int cells)
{
    p->cells -= cells;
    p->depth--;
}

/* ---- names ---- */

/* SQLite's sqlite3Dequote on a copy: strip the quotes of '..', "..", `..` or [..]. */
idb_sql_name name_from_token(idb_sql_parser *p, const ptoken *t)
{
    const char *z = (const char *)p->z + t->off;
    idb_sql_name nm = {NULL, 0};
    char q = z[0];

    if (q != '\'' && q != '"' && q != '`' && q != '[') {
        nm.z = idb_sql_arena_strndup(p->arena, z, t->len);
        if (!nm.z)
            fail_oom(p);
        return nm;
    }
    char close = q == '[' ? ']' : q;
    char *out = palloc(p, t->len + 1);
    size_t j = 0;
    for (size_t i = 1; i < t->len; i++) {
        if (z[i] == close) {
            if (i + 1 < t->len && z[i + 1] == close) {
                out[j++] = close;
                i++;
            } else {
                break;
            }
        } else {
            out[j++] = z[i];
        }
    }
    out[j] = '\0';
    nm.z = out;
    nm.quote = (uint8_t)q;
    return nm;
}

idb_sql_name parse_nm(idb_sql_parser *p)
{
    if (!tk_is_nm(CUR(p).type))
        fail_syntax(p);
    idb_sql_name nm = name_from_token(p, &CUR(p));
    advance(p);
    return nm;
}

/* ---- statements ---- */

static void parse_cmd(idb_sql_parser *p, idb_sql_stmt *s)
{
    int t = CUR(p).type;

    switch (t) {
    case TK_SELECT:
    case TK_VALUES:
        s->kind = IDB_SQL_STMT_SELECT;
        s->u.select = parse_select(p);
        return;
    case TK_WITH: {
        idb_sql_with *with = parse_with(p);
        int n = CUR(p).type;
        if (n == TK_SELECT || n == TK_VALUES) {
            s->kind = IDB_SQL_STMT_SELECT;
            s->u.select = parse_select_after_with(p, with);
        } else if (n == TK_INSERT || n == TK_REPLACE) {
            parse_insert(p, s, with, 0);
        } else if (n == TK_UPDATE) {
            parse_update(p, s, with, 0);
        } else if (n == TK_DELETE) {
            parse_delete(p, s, with, 0);
        } else {
            fail_syntax(p);
        }
        return;
    }
    case TK_INSERT:
    case TK_REPLACE:
        parse_insert(p, s, NULL, 0);
        return;
    case TK_UPDATE:
        parse_update(p, s, NULL, 0);
        return;
    case TK_DELETE:
        parse_delete(p, s, NULL, 0);
        return;
    case TK_CREATE:
        parse_create(p, s);
        return;
    case TK_DROP:
        parse_drop(p, s);
        return;
    case TK_ALTER:
        parse_alter(p, s);
        return;
    case TK_BEGIN: case TK_COMMIT: case TK_END: case TK_ROLLBACK: case TK_SAVEPOINT:
    case TK_RELEASE:
        parse_transaction(p, s);
        return;
    case TK_PRAGMA:
        parse_pragma(p, s);
        return;
    case TK_VACUUM: case TK_ATTACH: case TK_DETACH: case TK_REINDEX: case TK_ANALYZE:
        parse_misc_command(p, s);
        return;
    default:
        fail_syntax(p);
    }
}

/* ecmd ::= SEMI | cmdx SEMI | explain cmdx SEMI; leading empty statements are skipped. */
static idb_sql_stmt *parse_statement(idb_sql_parser *p)
{
    while (CUR(p).type == TK_SEMI) {
        if (CUR(p).len == 0)
            return NULL;  /* only space / ';' before the end */
        advance(p);
    }
    if (CUR(p).type == TK_EOF)
        return NULL;

    idb_sql_stmt *s = palloc(p, sizeof *s);
    uint32_t start = CUR(p).off;
    if (accept(p, TK_EXPLAIN)) {
        s->explain = IDB_SQL_EXPLAIN;
        if (accept(p, TK_QUERY)) {
            expect(p, TK_PLAN);
            s->explain = IDB_SQL_EXPLAIN_QUERY_PLAN;
        }
    }
    parse_cmd(p, s);
    s->text = span_from(p, start);
    if (CUR(p).type != TK_SEMI)
        fail_syntax(p);
    /* Consume the ';' (or the end) without reading on: SQLite stops here, so whatever follows
     * (even an unrecognized token) belongs to the tail. A pending action error is final now. */
    if (p->pending)
        longjmp(p->jmp, 1);
    p->prev = CUR(p);
    return s;
}

static void resolve_limits(idb_sql_parser *p, const idb_sql_parse_opts *o)
{
    idb_sql_parse_opts d = {0};

    if (!o)
        o = &d;
    p->max_vars = o->max_variable_number > 0 ? o->max_variable_number : 32766;
    p->max_expr_depth = o->max_expr_depth > 0 ? o->max_expr_depth : 1000;
    p->max_fn_args = o->max_function_arg > 0 ? o->max_function_arg : 1000;
    p->max_compound = o->max_compound_select > 0 ? o->max_compound_select : 500;
    p->max_column = o->max_column > 0 ? o->max_column : 2000;
    p->max_nesting = o->max_nesting > 0 ? o->max_nesting : 2500;
    p->legacy_schema = o->legacy_schema;
}

static size_t input_length(const char *sql, long long nbytes)
{
    if (nbytes < 0)
        return strlen(sql);
    const void *nul = memchr(sql, 0, (size_t)nbytes);
    return nul ? (size_t)((const char *)nul - sql) : (size_t)nbytes;
}

int idb_sql_parse(const char *sql, long long nbytes, const idb_sql_parse_opts *o,
                  idb_sql_parsed *out, idb_sql_error *err)
{
    idb_sql_parser ps;
    idb_sql_parser *volatile p = &ps;
    long long max_len = o && o->max_sql_length > 0 ? o->max_sql_length : 1000000000LL;

    memset(out, 0, sizeof *out);
    memset(err, 0, sizeof *err);
    err->offset = -1;
    err->msg = "";
    idb_sql_arena_init(&out->arena);
    if (!sql) {
        err->code = IDB_SQL_ERROR;
        err->msg = "bad parameter or other API misuse";
        return err->code;
    }
    size_t n = input_length(sql, nbytes);
    if ((long long)n > max_len || n > UINT32_MAX - 8) {
        err->code = IDB_SQL_TOOBIG;
        err->msg = "string or blob too big";
        return err->code;
    }
    memset(&ps, 0, sizeof ps);
    ps.out = out;
    ps.arena = &out->arena;
    ps.err = err;
    ps.last_type = TK_EOF;
    resolve_limits(&ps, o);
    char *copy = idb_sql_arena_strndup(&out->arena, sql, n);
    if (!copy) {
        err->code = IDB_SQL_NOMEM;
        err->msg = "out of memory";
        return err->code;
    }
    out->sql = copy;
    out->sql_len = n;
    ps.z = (const unsigned char *)copy;
    ps.zlen = (uint32_t)n;

    if (setjmp(ps.jmp)) {
        out->stmt = NULL;
        if (err->code == IDB_SQL_OK)
            err->code = IDB_SQL_ERROR;
        return err->code;
    }
    fill(p, 0);
    check_illegal_cur(p);
    out->stmt = parse_statement(p);
    if (p->pending)
        longjmp(p->jmp, 1);
    out->tail = p->prev.type == TK_SEMI && p->prev.len ? p->prev.off + 1 : n;
    if (!out->stmt)
        out->tail = n;
    out->nvar = p->nvar;
    out->params = p->params;
    out->nparams = p->nparams;
    return IDB_SQL_OK;
}

void idb_sql_parsed_free(idb_sql_parsed *p)
{
    if (!p)
        return;
    idb_sql_arena_free(&p->arena);
    memset(p, 0, sizeof *p);
}
