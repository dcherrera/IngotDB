/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen.h
 * @brief The code generator (spec v2 §23.2-§23.4): binds a parsed statement against the
 *        schema a transaction sees and compiles it to a VM program (vdbe.h). Internal to
 *        src/sql (codegen_*.c, plan.c, stmt.c).
 *
 * @status Complete for Phase 14b: SELECT over one table or none (WHERE, DISTINCT, aggregates
 *         without GROUP BY, ORDER BY, LIMIT / OFFSET), VALUES, INSERT ... VALUES (multi-row),
 *         UPDATE, DELETE, CREATE TABLE / INDEX, SAVEPOINT / RELEASE / ROLLBACK TO. Everything
 *         else fails at prepare with "unsupported: <what>" (features.def).
 * @issues None
 * @todo Phase 15: joins, subqueries, GROUP BY / HAVING, compounds, CTEs, views, INSERT ...
 *       SELECT and the full access-path ranking (IN, index order for ORDER BY).
 */
#ifndef IDB_SQL_CODEGEN_H
#define IDB_SQL_CODEGEN_H

#include "idb_key.h"
#include "sql/expr.h"
#include "sql/parse.h"
#include "sql/tabinfo.h"
#include "sql/vdbe.h"

/* Planner flags (idb_sql_compile). */
enum { IDB_SQL_PLAN_SCAN = 1u << 0 /* every table is a full scan (tests: spec v2 §23.3) */ };

#define IDB_MAX_COLS_SQL 2000 /* SQLITE_MAX_COLUMN */

/* Binder slots beyond the declared columns. */
#define IDB_CG_ROWID_SLOT (1 << 20)
#define IDB_CG_ALIAS_SLOT (1 << 21) /* + k: result column k, named by its alias */

typedef struct {
    idb_vprog *p;
    idb_txn *txn;
    const char *sql;
    unsigned flags;
    idb_sql_binder b;
    /* the table in scope (FROM, or the statement's target) */
    idb_sql_tabinfo ti;
    int have_table;
    const char *tname;          /* what qualified names must say: the alias, else the name */
    int cur;                    /* the cursor COLUMN references read */
    /* result columns, for aliases in WHERE / ORDER BY */
    const idb_sql_list *result;
    idb_sql_bx **res;
    int nres;
    int alias_ok;
    int *agg_reg;               /* aggregate slot -> the register of its final value */
    int nagg_reg;
    /* labels: -1 - k is label k */
    int *labels;
    int nlabels, caplabels;
    /* the first error */
    int rc;
    int off;
    char msg[512];
} idb_cg;

/** Compile parsed (one statement) against what t sees into out (initialised by the caller).
 *  @return IDB_SQL_OK, or an error code with msg (and *off, -1 = none) set */
int idb_sql_compile(idb_txn *t, const idb_sql_parsed *parsed, unsigned flags, idb_vprog *out,
                    char *msg, size_t cap, int *off);

/* ---- shared by the codegen files ---- */

/** Record an error (the first one wins). Returns g->rc. */
int idb_cg_error(idb_cg *g, int rc, int off, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
/** Append an op (g->rc set on failure; returns its address or -1). */
int idb_cg_op(idb_cg *g, int op, int p1, int p2, int p3);
/** The op at addr (a scratch op after a failure, so callers need not check). */
idb_vop *idb_cg_at(idb_cg *g, int addr);
/** n fresh registers; the first one's number. */
int idb_cg_reg(idb_cg *g, int n);
/** A new label (an operand that jumps there until idb_cg_finish resolves it). */
int idb_cg_label(idb_cg *g);
/** The label's address is the next op. */
void idb_cg_here(idb_cg *g, int label);
/** A cursor slot of a kind. */
int idb_cg_cursor(idb_cg *g, int kind);
/** Resolve labels, finish the program. */
int idb_cg_finish(idb_cg *g);
/** A NUL-terminated copy in the program's arena. */
const char *idb_cg_str(idb_cg *g, const char *s, size_t n);
/** A constant value op (copied into the program). */
void idb_cg_value(idb_cg *g, const idb_sql_value *v, int target);

/** The single-table resolver (idb_sql_resolve_fn) over g->ti. */
int idb_cg_resolve(void *user, const idb_sql_expr *id, int *slot, int *aff);
/** Bind e with g's binder (aggregates allowed when allow_agg). */
int idb_cg_bind(idb_cg *g, const idb_sql_expr *e, int allow_agg, idb_sql_bx **out);

/* codegen_expr.c */
void idb_cg_expr(idb_cg *g, const idb_sql_bx *e, int target);
void idb_cg_if_true(idb_cg *g, const idb_sql_bx *e, int label, int jnull);
void idb_cg_if_false(idb_cg *g, const idb_sql_bx *e, int label, int jnull);
/** 1 if e contains an aggregate. */
int idb_cg_has_agg(const idb_sql_bx *e);
/** 1 if a and b are the same expression (SQLite's sqlite3ExprCompare == 0, for ORDER BY). */
int idb_cg_same(const idb_sql_bx *a, const idb_sql_bx *b);

/* plan.c: the access path of a single-table loop over g->ti through cursor g->cur. */
typedef struct {
    int kind;                   /* IDB_PLAN_SCAN / ROWID_EQ / ROWID_RANGE / INDEX */
    const idb_sql_idxinfo *index;
    int neq;                    /* INDEX: leading columns bound by = */
    int range;                  /* INDEX / ROWID_RANGE: 1 a lower bound, 2 an upper, 3 both */
    int hi_incl;                /* the upper bound includes equality (<=) */
    const idb_sql_bx *eq[IDB_KEY_MAXCOLS]; /* the = values (or the rowid's) */
    const idb_sql_bx *lo, *hi;  /* range bounds */
    int key_aff[IDB_KEY_MAXCOLS + 1];
    int lo_aff, hi_aff;
} idb_plan;

enum { IDB_PLAN_SCAN = 0, IDB_PLAN_ROWID_EQ, IDB_PLAN_ROWID_RANGE, IDB_PLAN_INDEX };

/** Choose the access path for where (may be NULL). */
void idb_plan_choose(idb_cg *g, const idb_sql_bx *where, idb_plan *pl);
/** Open the loop over cursor g->cur: emit the seek; each row starts at *body (placed here);
 *  `done` is where the loop exits; jump to *next to skip a row. Then the caller emits the body,
 *  then idb_plan_end. The body must still test the whole WHERE (seeks are conservative). */
void idb_plan_begin(idb_cg *g, const idb_plan *pl, int done, int *next, int *body);
/** Close the loop: place next, step, jump back to body. */
void idb_plan_end(idb_cg *g, const idb_plan *pl, int next, int body);
/** Append the plan's line ("SCAN t", "SEARCH t USING ...") to the program's plan text. */
void idb_plan_describe(idb_cg *g, const idb_plan *pl, const char *extra);

/* codegen_select.c / codegen_dml.c */
int idb_cg_select(idb_cg *g, const idb_sql_select *s);
int idb_cg_insert(idb_cg *g, const idb_sql_insert *ins);
int idb_cg_update(idb_cg *g, const idb_sql_update *up);
int idb_cg_delete(idb_cg *g, const idb_sql_delete *del);
/** Load the table name into g->ti (errors "no such table: main.x" style). */
int idb_cg_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name,
                 const idb_sql_name *alias, int writing);

#endif /* IDB_SQL_CODEGEN_H */
