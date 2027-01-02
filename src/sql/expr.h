/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr.h
 * @brief Bound expressions (spec v2 §23.2 for expressions, §22): the binder turns a parsed
 *        expression (ast.h) into a tree with literals as values, columns and parameters resolved,
 *        functions looked up, affinities computed and SQLite's rewrites applied; the evaluator
 *        computes it over one row (and runs aggregates over many).
 *
 * @status Complete for 12a: every operator, CASE, CAST, LIKE/GLOB/ESCAPE, IN (list), BETWEEN,
 *         IS [NOT] TRUE/FALSE, parameters, the core functions and the aggregates (DISTINCT
 *         included). Features of later phases are refused at bind with "unsupported: <what>".
 * @issues None
 * @todo None (codegen_expr.c compiles these trees for the VM; the evaluator stays the reference)
 *
 * Errors follow SQLite's resolver: "no such column" stops binding at once; function errors
 * ("no such function", "wrong number of arguments", "misuse of aggregate function") are kept and
 * the last one wins; "hex literal too big" and "DISTINCT aggregates must have exactly one
 * argument" come after binding (code generation in SQLite). Offsets match sqlite3_error_offset.
 *
 * Evaluation follows SQLite's generated code: value context evaluates both sides of AND / OR
 * (unless an always-true/false literal simplifies it away, or one side holds a subquery:
 * codegen_expr.c); conditions (CASE WHEN, iif) jump and
 * short-circuit; coalesce / ifnull / CASE branches are lazy; an IN list of 3 or more constants
 * is evaluated in full before the match (SQLite builds an ephemeral index).
 */
#ifndef IDB_SQL_EXPR_H
#define IDB_SQL_EXPR_H

#include "sql/arena.h"
#include "sql/ast.h"
#include "sql/func.h"
#include "sql/parse.h"
#include "sql/value.h"

enum {
    IDB_SQL_BX_LITERAL = 1, /* lit */
    IDB_SQL_BX_COLUMN,      /* index (row slot), aff */
    IDB_SQL_BX_VARIABLE,    /* index (1-based parameter number) */
    IDB_SQL_BX_NEG,         /* 0 - a */
    IDB_SQL_BX_NOT,
    IDB_SQL_BX_BITNOT,
    IDB_SQL_BX_ARITH,       /* sub: IDB_SQL_ARITH_* */
    IDB_SQL_BX_BIT,         /* sub: IDB_SQL_BIT_* */
    IDB_SQL_BX_CONCAT,
    IDB_SQL_BX_COMPARE,     /* sub: IDB_SQL_CMP_*; cmp_aff; nulleq */
    IDB_SQL_BX_AND,         /* a AND b; c = the simplified form (c != this: evaluate c instead) */
    IDB_SQL_BX_OR,
    IDB_SQL_BX_TRUTH,       /* a IS [NOT] TRUE / FALSE: is_true, is_not */
    IDB_SQL_BX_ISNULL,
    IDB_SQL_BX_NOTNULL,
    IDB_SQL_BX_BETWEEN,     /* a BETWEEN b AND c; cmp_aff (a >= b), cmp_aff2 (a <= c) */
    IDB_SQL_BX_IN,          /* a IN (args); cmp_aff; eager */
    IDB_SQL_BX_CASE,        /* [a] WHEN args[2i] THEN args[2i+1] ... ELSE b; case_aff[i] */
    IDB_SQL_BX_CAST,        /* a; cast_aff */
    IDB_SQL_BX_FUNCTION,    /* func(args) */
    IDB_SQL_BX_COALESCE,    /* first non-NULL of args, lazily */
    IDB_SQL_BX_AGG,         /* aggregate: func(args), slot, distinct; reads its final value */
    IDB_SQL_BX_SUBQUERY,    /* sub: IDB_SQL_SUBQ_*; IN: a = the left side, cmp_aff; ext = the
                             * code generator's subquery (codegen_subq.c) */
    IDB_SQL_BX_RAISE        /* RAISE(sub = IDB_SQL_RAISE_*, a = the message or NULL): trigger programs */
};

typedef struct idb_sql_bx idb_sql_bx;

struct idb_sql_bx {
    uint8_t kind;           /* IDB_SQL_BX_* */
    uint8_t sub;            /* operator */
    uint8_t aff;            /* the expression's affinity (sqlite3ExprAffinity), 0 = none */
    uint8_t cmp_aff, cmp_aff2;
    uint8_t nulleq;         /* IS / IS NOT */
    uint8_t is_true, is_not;
    uint8_t always;         /* 1 always true, 2 always false (SQLite's EP_IsTrue / EP_IsFalse) */
    uint8_t constant;       /* no columns, no non-deterministic calls (parameters allowed) */
    uint8_t eager;          /* IN: evaluate the whole list first */
    uint8_t distinct;       /* AGG: DISTINCT */
    uint8_t cast_aff;
    uint8_t opaque;         /* a unary + or likely() over this node: conditions test its value */
    int index;              /* COLUMN slot, VARIABLE number, AGG slot */
    int nargs;
    idb_sql_bx **args;
    idb_sql_bx *a, *b, *c;
    uint8_t *case_aff;      /* CASE x: the affinity of x = WHEN i */
    const idb_sql_func_def *func;
    const idb_sql_collation *coll;
    idb_sql_value lit;      /* LITERAL (bytes borrowed from the arena) */
    uint32_t off;           /* source offset of the expression */
    const char *name;       /* function name as written (messages) */
    int cur;                /* COLUMN: the code generator's cursor (-1 = the evaluator's row) */
    void *ext;              /* SUBQUERY: the code generator's subquery */
};

enum { IDB_SQL_SUBQ_SCALAR = 1, IDB_SQL_SUBQ_EXISTS, IDB_SQL_SUBQ_IN };

/**
 * Resolve a column reference (E_ID, names as written). Return 1 and fill *slot (the row index
 * the evaluator reads), *aff (the column's affinity) and *cur (the code generator's cursor; it
 * starts -1), or 0 when no column has the name.
 */
typedef int (*idb_sql_resolve_fn)(void *user, const idb_sql_expr *id, int *slot, int *aff, int *cur);

/**
 * Bind a subquery (the code generator's): e is the E_SUBQUERY, E_EXISTS or E_IN node, x the
 * SUBQUERY node made for it (sub, and for IN the bound left side in x->a). Fill x->ext and the
 * affinities (x->aff for a scalar, x->cmp_aff for IN). Return 0, or an error the hook keeps
 * itself (binding stops).
 */
typedef int (*idb_sql_subquery_fn)(void *user, const idb_sql_expr *e, idb_sql_bx *x);

typedef struct {
    idb_sql_arena *arena;       /* bound nodes live here */
    const char *sql;            /* the statement text (literal spellings, offsets) */
    idb_sql_resolve_fn resolve; /* NULL: no tables (every name is "no such column") */
    void *resolve_user;
    idb_sql_subquery_fn subquery; /* NULL: subqueries are "unsupported" */
    void *subquery_user;
    int allow_agg;              /* aggregates allowed here (result columns, HAVING) */
    int built_phase;            /* features above this phase are "unsupported" (13 now) */
    /* filled by binding */
    idb_sql_bx **aggs;          /* aggregate nodes, slot order */
    int naggs, cap_aggs;
    idb_sql_error err;
    char msg[256];
    int late_set;               /* a code-generation error waits (raised by idb_sql_bind_finish) */
    long late_off;
    char late_msg[200];
} idb_sql_binder;

/** Start a binder (built_phase: the phases built so far, 13). */
void idb_sql_binder_init(idb_sql_binder *b, idb_sql_arena *arena, const char *sql,
                         idb_sql_resolve_fn resolve, void *resolve_user, int allow_agg);

/** Bind e. Returns IDB_SQL_OK with *out set, or an error with b->err filled (msg in b->msg).
 *  Bind every expression of a statement (in order, stopping at the first error), then call
 *  idb_sql_bind_finish. */
int idb_sql_bind_expr(idb_sql_binder *b, const idb_sql_expr *e, idb_sql_bx **out);

/** What SQLite's parser makes an integer (the value, or -1 for anything else): <literal> IS [NOT]
 *  NULL is 0 / 1 (sqlite3PExprIsNull); x AND y is 0 when either side is the literal 0 (or one of
 *  these) and neither holds a function call outside a subquery (sqlite3ExprAnd). The other side
 *  is then never resolved, and an ORDER BY / GROUP BY term of either form is a column number. */
int idb_sql_fold_isnull(const idb_sql_expr *e);
int idb_sql_fold_and(const idb_sql_expr *e);

/** The errors SQLite raises after name resolution: a DISTINCT aggregate without exactly one
 *  argument, then "hex literal too big" (the last one). */
int idb_sql_bind_finish(idb_sql_binder *b);

/** What evaluation reads and reports. */
typedef struct {
    const idb_sql_value *params; /* params[i - 1] is ?i; past nparams = NULL */
    int nparams;
    const idb_sql_value *row;    /* the current row's column values (COLUMN slots) */
    int ncols;
    const idb_sql_value *agg;    /* aggregate results by slot (after idb_sql_agg_finish) */
    idb_sql_env *env;
    int rc;                      /* first error */
    const char *errmsg;
    char *errbuf;                /* errmsg when a function built it at run time (freed by
                                    idb_sql_eval_free) */
} idb_sql_eval;

/** Evaluate e into out (out is overwritten). Returns IDB_SQL_OK or the error (also in ev). */
int idb_sql_eval_expr(idb_sql_eval *ev, const idb_sql_bx *e, idb_sql_value *out);

/** Free what an evaluation holds (a run-time error text); ev can be used again. */
void idb_sql_eval_free(idb_sql_eval *ev);

/** The running state of a binder's aggregates over a group of rows. */
typedef struct {
    int n;
    idb_sql_func_ctx *ctx;       /* per slot */
    idb_sql_value *results;      /* per slot, filled by idb_sql_agg_finish */
    idb_sql_value **seen;        /* DISTINCT: sorted values already stepped, per slot */
    int *nseen, *capseen;
} idb_sql_agg_run;

int idb_sql_agg_begin(idb_sql_agg_run *run, const idb_sql_binder *b, idb_sql_env *env);
/** Step every aggregate with the current row (ev->row). */
int idb_sql_agg_step(idb_sql_agg_run *run, const idb_sql_binder *b, idb_sql_eval *ev);
/** Finalize: run->results hold each aggregate's value; set ev->agg = run->results. */
int idb_sql_agg_finish(idb_sql_agg_run *run, idb_sql_eval *ev);
/** Free everything (also after an error, finalizing what was not finished). */
void idb_sql_agg_free(idb_sql_agg_run *run);

#endif /* IDB_SQL_EXPR_H */
