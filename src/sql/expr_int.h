/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_int.h
 * @brief Internal to the expression binder and evaluator (expr_bind.c, expr_bind_call.c,
 *        expr_eval.c, expr_agg.c): the binder's walk state and the helpers its files share.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_EXPR_INT_H
#define IDB_SQL_EXPR_INT_H

#include "sql/expr.h"

typedef struct {
    idb_sql_binder *b;
    int abort;          /* unwinding to the nearest enclosing call (SQLite's WRC_Abort, which a
                         * function's argument walk swallows) */
    int fatal;          /* stop everything ("unsupported: ...", IngotDB's own refusal) */
    int oom;
    int allow_agg;      /* an aggregate may appear here (cleared inside an aggregate's arguments) */
} bind_state;

/** A zeroed bound node in the binder's arena (NULL and s->oom on failure). */
idb_sql_bx *idb_sql_bind_new(bind_state *s, int kind, uint32_t off);

/** A shallow copy without affinity or always-flags, opaque to conditions (unary +, likely()). */
idb_sql_bx *idb_sql_bind_strip(bind_state *s, idb_sql_bx *x);

/** 1 (and the error set, walk aborted) when feature is above the binder's built phase. */
int idb_sql_bind_unsupported(bind_state *s, int feature, uint32_t off);

/** A SUBQUERY node through the code generator's hook (left: IN's bound left side). */
idb_sql_bx *idb_sql_bind_subquery(bind_state *s, const idb_sql_expr *e, int kind, idb_sql_bx *left);

/** Bind one node and its children; NULL after an abort or out of memory. */
idb_sql_bx *idb_sql_bind_node(bind_state *s, const idb_sql_expr *e);

/** Record a binding error (replaces an earlier one). */
void idb_sql_bind_error(idb_sql_binder *b, long off, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/** A comparison node with SQLite's binaryCompareP5 affinity. */
idb_sql_bx *idb_sql_bind_compare(bind_state *s, int op, uint32_t off, idb_sql_bx *l,
                                 idb_sql_bx *r, int nulleq);

/* expr_bind_call.c */
/** EP_HasFunc: a call (function or LIKE / GLOB) anywhere in e. */
int idb_sql_calls_function(const idb_sql_expr *e);
idb_sql_bx *idb_sql_bind_like(bind_state *s, const idb_sql_expr *e);
idb_sql_bx *idb_sql_bind_between(bind_state *s, const idb_sql_expr *e);
idb_sql_bx *idb_sql_bind_in(bind_state *s, const idb_sql_expr *e);
idb_sql_bx *idb_sql_bind_case(bind_state *s, const idb_sql_expr *e);
idb_sql_bx *idb_sql_bind_function(bind_state *s, const idb_sql_expr *e);
/* a -> b and a ->> b: calls of the functions named "->" and "->>" (parse.y) */
idb_sql_bx *idb_sql_bind_arrow(bind_state *s, const idb_sql_expr *e);

/* expr_eval.c: a condition as SQLite's jump code tests it (sqlite3ExprIfTrue / IfFalse). */
int idb_sql_eval_if_true(idb_sql_eval *ev, const idb_sql_bx *e, int jump_if_null);
int idb_sql_eval_if_false(idb_sql_eval *ev, const idb_sql_bx *e, int jump_if_null);

#endif /* IDB_SQL_EXPR_INT_H */
