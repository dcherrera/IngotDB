/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_int.h
 * @brief Internal state and helpers shared by the parser's files (parse_*.c); not an API.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * Token stream: `cur` is the lookahead token; peek(p, k) looks k tokens further without reporting
 * anything about them. At the end of input the stream yields one zero-length SEMI (SQLite feeds
 * its parser the same), then TK_EOF.
 *
 * Error model (SQLite's, measured on 3.54.0):
 * - fail_syntax: "near \"X\": syntax error" (or "incomplete input" on the end-of-input SEMI) at
 *   the lookahead; final, unwinds with longjmp.
 * - reading an ILLEGAL token: "unrecognized token: \"X\"", final.
 * - fail_action: a message from a grammar action (SQLite raises them while reducing on the
 *   lookahead). It is pending: a syntax error on the same lookahead replaces it, a later action
 *   error on the same lookahead replaces it, and consuming that lookahead makes it final.
 */
#ifndef IDB_SQL_PARSE_INT_H
#define IDB_SQL_PARSE_INT_H

#include <setjmp.h>
#include <stdint.h>

#include "sql/parse.h"
#include "sql/tok.h"

/* Short names inside the parser's files; the linked symbols carry the idb_sqlp_ prefix. */
#define peek idb_sqlp_peek
#define advance idb_sqlp_advance
#define accept idb_sqlp_accept
#define expect idb_sqlp_expect
#define tok_text idb_sqlp_tok_text
#define fail_syntax idb_sqlp_fail_syntax
#define fail_oom idb_sqlp_fail_oom
#define fail_final idb_sqlp_fail_final
#define fail_action idb_sqlp_fail_action
#define tk_is_id idb_sqlp_tk_is_id
#define tk_is_ids idb_sqlp_tk_is_ids
#define tk_is_idj idb_sqlp_tk_is_idj
#define tk_is_nm idb_sqlp_tk_is_nm
#define parse_nm idb_sqlp_parse_nm
#define name_from_token idb_sqlp_name_from_token
#define palloc idb_sqlp_palloc
#define grow idb_sqlp_grow
#define list_push idb_sqlp_list_push
#define span_from idb_sqlp_span_from
#define enter idb_sqlp_enter
#define leave idb_sqlp_leave
#define parse_expr idb_sqlp_parse_expr
#define parse_term idb_sqlp_parse_term
#define parse_nexprlist idb_sqlp_parse_nexprlist
#define parse_exprlist_until_rp idb_sqlp_parse_exprlist_until_rp
#define parse_sortlist idb_sqlp_parse_sortlist
#define parse_window_body idb_sqlp_parse_window_body
#define parse_typetoken idb_sqlp_parse_typetoken
#define expr_height idb_sqlp_expr_height
#define check_height idb_sqlp_check_height
#define is_expr_start idb_sqlp_is_expr_start
#define parse_select idb_sqlp_parse_select
#define parse_select_after_with idb_sqlp_parse_select_after_with
#define parse_with idb_sqlp_parse_with
#define parse_selcollist idb_sqlp_parse_selcollist
#define parse_from idb_sqlp_parse_from
#define parse_idlist idb_sqlp_parse_idlist
#define parse_eidlist idb_sqlp_parse_eidlist
#define is_select_start idb_sqlp_is_select_start
#define parse_insert idb_sqlp_parse_insert
#define parse_update idb_sqlp_parse_update
#define parse_delete idb_sqlp_parse_delete
#define parse_setlist idb_sqlp_parse_setlist
#define parse_orconf idb_sqlp_parse_orconf
#define parse_resolvetype idb_sqlp_parse_resolvetype
#define parse_qualified idb_sqlp_parse_qualified
#define parse_create idb_sqlp_parse_create
#define parse_drop idb_sqlp_parse_drop
#define parse_alter idb_sqlp_parse_alter
#define parse_column_constraints idb_sqlp_parse_column_constraints
#define parse_create_trigger idb_sqlp_parse_create_trigger
#define parse_transaction idb_sqlp_parse_transaction
#define parse_pragma idb_sqlp_parse_pragma
#define parse_misc_command idb_sqlp_parse_misc_command
#define parse_onconf idb_sqlp_parse_onconf
#define parse_ifnotexists idb_sqlp_parse_ifnotexists
#define parse_fullname idb_sqlp_parse_fullname

typedef struct {
    int type;        /* TK_* (WINDOW/OVER/FILTER already resolved) */
    uint32_t off;    /* byte offset in the statement buffer */
    uint32_t len;    /* 0 only for the end-of-input SEMI and TK_EOF */
} ptoken;

#define PARSE_LOOKAHEAD 4

typedef struct {
    idb_sql_parsed *out;
    idb_sql_arena *arena;
    const unsigned char *z;    /* NUL-terminated input copy */
    uint32_t zlen;
    uint32_t scan;             /* next byte the tokenizer reads */
    int last_type;             /* type of the last token produced (OVER/FILTER rule) */
    int eof_semi_done;         /* the end-of-input SEMI has been produced */
    ptoken la[PARSE_LOOKAHEAD];
    int nla;                   /* tokens buffered in la (la[0] = cur) */
    uint32_t cur_index;        /* ordinal of la[0] in the stream */
    ptoken prev;               /* the token consumed last */

    int max_vars, max_expr_depth, max_fn_args, max_compound, max_column, max_nesting;
    int legacy_schema;
    int depth;                 /* C recursion of the nested constructs */
    int cells;                 /* SQLite parser-stack cells the open constructs would hold */

    idb_sql_error *err;
    int pending;               /* an action error waits on lookahead pending_index */
    uint32_t pending_index;
    jmp_buf jmp;

    int nvar;                  /* SQLite's pParse->nVar */
    idb_sql_param *params;
    int nparams, cap_params;
} idb_sql_parser;

#define CUR(p) ((p)->la[0])

/* ---- token stream (parse_core.c) ---- */
const ptoken *peek(idb_sql_parser *p, int k);   /* k = 0 is cur */
void advance(idb_sql_parser *p);
int accept(idb_sql_parser *p, int type);        /* consume cur if it is type */
void expect(idb_sql_parser *p, int type);       /* consume cur or fail_syntax */
const char *tok_text(idb_sql_parser *p, const ptoken *t);  /* arena copy of the raw text */

/* ---- errors ---- */
_Noreturn void fail_syntax(idb_sql_parser *p);
_Noreturn void fail_oom(idb_sql_parser *p);
_Noreturn void fail_final(idb_sql_parser *p, int offset, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
void fail_action(idb_sql_parser *p, int offset, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* ---- token classes (SQLite's %token_class sets plus the %fallback keywords) ---- */
int tk_is_id(int t);    /* id:  ID | INDEXED | fallback keyword */
int tk_is_ids(int t);   /* ids: ID | STRING | fallback keyword */
int tk_is_idj(int t);   /* idj: ID | INDEXED | JOIN_KW | fallback keyword */
int tk_is_nm(int t);    /* nm:  idj | STRING */

/* ---- names and allocation ---- */
idb_sql_name parse_nm(idb_sql_parser *p);        /* consume one nm or fail_syntax */
idb_sql_name name_from_token(idb_sql_parser *p, const ptoken *t);
void *palloc(idb_sql_parser *p, size_t n);
void *grow(idb_sql_parser *p, void *arr, int n, int *cap, size_t elem);  /* room for n+1 */
idb_sql_item *list_push(idb_sql_parser *p, idb_sql_list **list);
idb_sql_span span_from(idb_sql_parser *p, uint32_t start);  /* start .. end of prev token */

/* ---- nesting guard ---- */
void enter(idb_sql_parser *p, int cells);   /* nested construct holding `cells` LALR cells */
void leave(idb_sql_parser *p, int cells);

/* ---- expressions (parse_expr.c) ---- */
idb_sql_expr *parse_expr(idb_sql_parser *p);
idb_sql_expr *parse_term(idb_sql_parser *p);   /* NULL FLOAT BLOB STRING INTEGER QNUMBER CTIME_KW */
idb_sql_list *parse_nexprlist(idb_sql_parser *p);
idb_sql_list *parse_exprlist_until_rp(idb_sql_parser *p);   /* exprlist; empty if RP */
idb_sql_list *parse_sortlist(idb_sql_parser *p);
idb_sql_window *parse_window_body(idb_sql_parser *p);     /* inside OVER ( ... ) */
const char *parse_typetoken(idb_sql_parser *p, uint32_t *raw_off, uint32_t *raw_len);
int expr_height(const idb_sql_expr *e);
void check_height(idb_sql_parser *p, const idb_sql_expr *e);
int is_expr_start(idb_sql_parser *p);

/* ---- SELECT (parse_select.c) ---- */
idb_sql_select *parse_select(idb_sql_parser *p);          /* [WITH ...] selectnowith */
idb_sql_select *parse_select_after_with(idb_sql_parser *p, idb_sql_with *with);
idb_sql_with *parse_with(idb_sql_parser *p);               /* at WITH */
idb_sql_list *parse_selcollist(idb_sql_parser *p);
idb_sql_src *parse_from(idb_sql_parser *p);                /* at FROM */
idb_sql_name *parse_idlist(idb_sql_parser *p, int *n);     /* nm {, nm} */
idb_sql_name *parse_eidlist(idb_sql_parser *p, int *n);    /* nm collate sortorder {, ...} */
int is_select_start(int t);

/* ---- DML (parse_dml.c) ---- */
void parse_insert(idb_sql_parser *p, idb_sql_stmt *s, idb_sql_with *with, int in_trigger);
void parse_update(idb_sql_parser *p, idb_sql_stmt *s, idb_sql_with *with, int in_trigger);
void parse_delete(idb_sql_parser *p, idb_sql_stmt *s, idb_sql_with *with, int in_trigger);
idb_sql_list *parse_setlist(idb_sql_parser *p);
int parse_orconf(idb_sql_parser *p);
int parse_resolvetype(idb_sql_parser *p);
void parse_qualified(idb_sql_parser *p, idb_sql_qualified *q, int allow_alias);

/* ---- DDL (parse_ddl.c) and the rest (parse_misc.c) ---- */
void parse_create(idb_sql_parser *p, idb_sql_stmt *s);
void parse_drop(idb_sql_parser *p, idb_sql_stmt *s);
void parse_alter(idb_sql_parser *p, idb_sql_stmt *s);
void parse_column_constraints(idb_sql_parser *p, idb_sql_column *col);
void parse_create_trigger(idb_sql_parser *p, idb_sql_stmt *s, int temp);
void parse_transaction(idb_sql_parser *p, idb_sql_stmt *s);
void parse_pragma(idb_sql_parser *p, idb_sql_stmt *s);
void parse_misc_command(idb_sql_parser *p, idb_sql_stmt *s);
int parse_onconf(idb_sql_parser *p);
void parse_ifnotexists(idb_sql_parser *p, int *flag);
void parse_fullname(idb_sql_parser *p, idb_sql_name *schema, idb_sql_name *name);

#endif /* IDB_SQL_PARSE_INT_H */
