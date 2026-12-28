/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen.h
 * @brief The code generator (spec v2 §23.2-§23.4): binds a parsed statement against the
 *        schema a transaction sees and compiles it to a VM program (vdbe.h). Internal to
 *        src/sql (codegen_*.c, plan.c, stmt.c).
 *
 * @status Complete for Phase 15: SELECT over any number of tables (inner, LEFT and comma joins,
 *         ON / USING), subqueries in FROM, non-recursive CTEs, scalar / EXISTS / IN (SELECT)
 *         subqueries (correlated or not), WHERE, GROUP BY / HAVING, aggregates, DISTINCT,
 *         ORDER BY (an index or a sorter), LIMIT / OFFSET, UNION / UNION ALL, VALUES,
 *         INSERT ... VALUES / SELECT, UPDATE, DELETE, CREATE TABLE / INDEX, SAVEPOINT /
 *         RELEASE / ROLLBACK TO. Everything else fails at prepare with "unsupported: <what>"
 *         (features.def).
 * @issues None
 * @todo Phase 16: constraints, conflicts, UPSERT, triggers. Phase 17: DDL, transactions,
 *       pragmas. Views wait for a stored view object.
 *
 * Scopes: each SELECT being compiled is a scope (its FROM items, its result columns, its
 * aggregates); a subquery's scope points at the one it is written in. A column reference binds
 * to (cursor, slot): the cursor of the FROM item that holds it. A subquery is compiled as a
 * subroutine when it is bound; a reference it makes to an outer scope's column reads a
 * parameter register its caller loads before each call (so the caller's own rules apply: a
 * GROUP BY group's saved values, an outer subquery's parameters).
 */
#ifndef IDB_SQL_CODEGEN_H
#define IDB_SQL_CODEGEN_H

#include <stdint.h>

#include "idb_key.h"
#include "sql/expr.h"
#include "sql/parse.h"
#include "sql/tabinfo.h"
#include "sql/vdbe.h"

/* Planner flags (idb_sql_compile). */
enum { IDB_SQL_PLAN_SCAN = 1u << 0 /* every table a full scan, written join order (tests: spec v2 §23.3) */ };

#define IDB_MAX_COLS_SQL 2000 /* SQLITE_MAX_COLUMN */
#define IDB_CG_MAX_SRC 64     /* FROM items in one SELECT (SQLite's BMS) */

/* Binder slots beyond the declared columns. */
#define IDB_CG_ROWID_SLOT (1 << 20)
#define IDB_CG_ALIAS_SLOT (1 << 21) /* + k: result column k, named by its alias */

/* FROM item kinds. */
enum {
    IDB_CG_SRC_TABLE = 1, /* a table: read through a TABLE cursor */
    IDB_CG_SRC_ROWS       /* a subquery or CTE materialized in a sorter: read through registers */
};

/** One FROM item (or an INSERT / UPDATE / DELETE target). */
typedef struct {
    int kind;                   /* IDB_CG_SRC_* */
    int cur;                    /* TABLE: its cursor; ROWS: the sorter it is materialized in */
    const char *name;           /* what qualified names must say: the alias, else the name */
    idb_sql_tabinfo *ti;        /* TABLE */
    int ncols;                  /* declared columns (ROWS: result columns) */
    const char **colnames;      /* ROWS */
    uint8_t *colaff;            /* ROWS: each column's affinity */
    int reg;                    /* ROWS: the current row (ncols registers) */
    uint32_t join;              /* IDB_SQL_JOIN_* joining it to the item before */
    const idb_sql_expr *on;
    idb_sql_bx *on_bx;          /* ON, and USING's equalities, bound */
    const idb_sql_name *using_names; /* USING (...): the right side's columns * skips */
    int nusing;
    uint64_t dep;               /* LEFT: the FROM items its ON may reference (it and before) */
} idb_cg_src;

/** (cursor, slot) -> register: a subquery's outer references, a GROUP BY's saved columns. */
typedef struct {
    int cur, slot, reg;
} idb_cg_ref;

typedef struct idb_cg_scope idb_cg_scope;

struct idb_cg_scope {
    idb_cg_scope *outer;
    int boundary;               /* a subquery's subroutine: its parameters are loaded by the caller */
    idb_cg_src *src;
    int nsrc;
    const idb_sql_with *with;   /* CTEs this scope and its subqueries see (then outer's) */
    idb_sql_binder b;           /* this SELECT's aggregates */
    /* result columns, for aliases in WHERE / GROUP BY / HAVING / ORDER BY */
    const idb_sql_list *result;
    idb_sql_bx **res;
    const char **resnames;      /* the result columns' names */
    int nres;
    int alias_ok;
    /* aggregates: slot (binder order) -> the register of its final value */
    int agg_base;               /* program slot of this scope's first aggregate */
    int *agg_reg;
    int nagg_reg;
    /* outer references (a boundary scope's parameters; nested scopes of the same subroutine
     * read the nearest boundary's) */
    idb_cg_ref *params;
    int nparams, capparams;
    /* while compiling an aggregate's output: column reads come from these registers */
    idb_cg_ref *map;
    int nmap;
};

typedef struct {
    idb_vprog *p;
    idb_txn *txn;
    const char *sql;
    unsigned flags;
    idb_cg_scope *sc;           /* the scope being compiled */
    idb_cg_scope top;           /* the statement's own */
    /* an INSERT / UPDATE / DELETE target (and the single table DEFAULT / CHECK code reads) */
    idb_sql_tabinfo ti;
    int have_table;
    int cur;
    int ti_keep;                /* the program's kept parse of ti's CREATE text (DEFAULTs) */
    /* labels: -1 - k is label k */
    int *labels;
    int nlabels, caplabels;
    int depth;                  /* nested SELECTs (SQLite's expression-depth limit) */
    /* each SELECT core's bound results (a materialized compound's column affinities) */
    struct idb_cg_bound {
        const idb_sql_select *s;
        idb_sql_bx **res;
        int nres;
    } *bound;
    int nbound, capbound;
    const void *busy[64];       /* CTEs being compiled (a reference to one is circular) */
    int nbusy;
    /* the first error */
    int rc;
    int off;
    char msg[512];
} idb_cg;

/** Compile parsed (one statement) against what t sees into out (initialised by the caller).
 *  @return IDB_SQL_OK, or an error code with msg (and *off, -1 = none) set */
int idb_sql_compile(idb_txn *t, const idb_sql_parsed *parsed, unsigned flags, idb_vprog *out,
                    char *msg, size_t cap, int *off);

/* ---- shared by the codegen files (codegen.c) ---- */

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
/** Zeroed memory in the program's arena (NULL and the error set on failure). */
void *idb_cg_alloc(idb_cg *g, size_t n);
/** A constant value op (copied into the program). */
void idb_cg_value(idb_cg *g, const idb_sql_value *v, int target);
/** r[reg..reg+n) take affinities aff[0..n) (p5 1: as a comparison applies them). */
void idb_cg_affinity(idb_cg *g, int reg, int n, const uint8_t *aff, int compare);

/** The resolver (idb_sql_resolve_fn) over g's scopes. */
int idb_cg_resolve(void *user, const idb_sql_expr *id, int *slot, int *aff, int *cur);
/** Bind e in the current scope (aggregates allowed when allow_agg). */
int idb_cg_bind(idb_cg *g, const idb_sql_expr *e, int allow_agg, idb_sql_bx **out);
/** Load a table's description into ti (errors "no such table: x" style). writing: the target of
 *  a write (CHECK constraints refused until Phase 16). */
int idb_cg_load_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name, int writing,
                      idb_sql_tabinfo *ti);
/** Load the write target into g->ti and make it the current scope's one FROM item. */
int idb_cg_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name,
                 const idb_sql_name *alias, int writing);
/** Push a new scope inside the current one (its binder shares the statement's settings). */
void idb_cg_push(idb_cg *g, idb_cg_scope *s, const idb_sql_with *with);
/** Pop it (its binder's late errors are raised). */
int idb_cg_pop(idb_cg *g, idb_cg_scope *s);
/** Add a FROM item to the current scope (returns it zeroed but for kind and cur, or NULL). */
idb_cg_src *idb_cg_add_src(idb_cg *g, int kind);
/** The FROM item of the current scope with this cursor, or NULL. */
idb_cg_src *idb_cg_src_of(idb_cg *g, int cur);
/** The index of the FROM item with this cursor in the current scope, -1 = an outer scope's. */
int idb_cg_src_index(const idb_cg *g, int cur);
/** A declared column's name / affinity of a FROM item (slot as bound; the rowid included). */
const char *idb_cg_src_colname(const idb_cg_src *s, int slot);

/* codegen_expr.c */
void idb_cg_expr(idb_cg *g, const idb_sql_bx *e, int target);
void idb_cg_if_true(idb_cg *g, const idb_sql_bx *e, int label, int jnull);
void idb_cg_if_false(idb_cg *g, const idb_sql_bx *e, int label, int jnull);
/** Read (cur, slot) into target as the current scope sees it (a map, its row, a parameter). */
void idb_cg_column(idb_cg *g, int cur, int slot, int target, uint32_t off);
/** 1 if e contains an aggregate (of the current scope). */
int idb_cg_has_agg(const idb_sql_bx *e);
/** 1 if a and b are the same expression (SQLite's sqlite3ExprCompare == 0, for ORDER BY). */
int idb_cg_same(const idb_sql_bx *a, const idb_sql_bx *b);
/** The FROM items of the current scope e reads (bit i = item i); *ok = 0 when e cannot be
 *  evaluated early (a non-deterministic call, an aggregate). */
uint64_t idb_cg_deps(const idb_cg *g, const idb_sql_bx *e, int *ok);
/** Call f(user, cur, slot) for every column e reads outside aggregate arguments (with_aggs:
 *  inside them too), and for every outer reference of its subqueries. */
void idb_cg_walk_columns(const idb_sql_bx *e, int with_aggs, void (*f)(void *, int, int), void *user);

/* Destinations of a SELECT's rows (SQLite's SelectDest). */
enum {
    IDB_CG_DEST_OUTPUT = 1, /* result rows */
    IDB_CG_DEST_MEM,        /* a scalar subquery: column 0 of the first row into reg */
    IDB_CG_DEST_EXISTS,     /* reg = 1 on the first row */
    IDB_CG_DEST_SET,        /* IN (SELECT): column 0 into set cursor cur (affinity aff); reg = 1
                             * once a NULL went in */
    IDB_CG_DEST_ROWS,       /* every row into sorter cursor cur (materialized, insertion order) */
    IDB_CG_DEST_UNION       /* every row into the UNION set / sorter (codegen_compound.c) */
};

typedef struct {
    int kind;
    int reg;
    int cur;
    int cur2;                   /* UNION: the sorter that keeps the rows in order */
    int aff;
    int stop;                   /* MEM / EXISTS: where the select ends after its first row */
    int ncols;                  /* the column count it expects (0 = any) */
    int lhs_aff;                /* SET: the left side's affinity */
    char *affstr;               /* SET: the affinity every inserted value takes (set once the
                                 * rightmost arm is bound) */
    /* filled when a core's results are bound (the last one bound) */
    idb_sql_bx **res;
    const char **names;
    int nres;
} idb_cg_dest;

/* codegen_select.c */
/** Compile s (a SELECT, a compound or VALUES) sending its rows to d. */
int idb_cg_select_to(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d);
int idb_cg_select(idb_cg *g, const idb_sql_select *s);
/** One SELECT core or VALUES to d (arm: a compound's arm, without its ORDER BY / LIMIT / WITH). */
int idb_cg_select_arm(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d, int arm);
/** One row in R[0..n) to d (the end of a select's row code). */
void idb_cg_dest_put(idb_cg *g, const idb_cg_dest *d, int R, int n);
/** LIMIT / OFFSET into r[rL], r[rL + 1] (0 = none); jumps to end when LIMIT is 0. */
int idb_cg_limit(idb_cg *g, const idb_sql_select *s, int end);
/** Bind the result list of s (expanding * and t.*) into the current scope's res / resnames. */
int idb_cg_bind_results(idb_cg *g, const idb_sql_list *list);

/* codegen_from.c */
/** The current scope's FROM items for from (tables, subqueries and CTEs materialized here). */
int idb_cg_from(idb_cg *g, const idb_sql_src *from);
/** Bind every ON / USING of the current scope's FROM items. */
int idb_cg_bind_joins(idb_cg *g);
/** Materialize a subquery or CTE into a new ROWS item named name (columns named by cols when
 *  given). */
idb_cg_src *idb_cg_rows_src(idb_cg *g, const idb_sql_select *sel, const char *name,
                            const idb_sql_name *cols, int ncols);

/* codegen_subq.c */
/** The binder's subquery hook (idb_sql_subquery_fn). */
int idb_cg_subquery(void *user, const idb_sql_expr *e, idb_sql_bx *x);
/** Code a SUBQUERY node's value into target. */
void idb_cg_subquery_code(idb_cg *g, const idb_sql_bx *x, int target);
/** The outer references a SUBQUERY node reads (its parameters). */
const idb_cg_ref *idb_cg_subquery_params(const idb_sql_bx *x, int *n);

/* codegen_compound.c */
int idb_cg_compound(idb_cg *g, const idb_sql_select *s, idb_cg_dest *d);
/** The affinity of each column of a materialized subquery (sqlite3SubqueryColumnTypes). */
void idb_cg_rows_affinity(idb_cg *g, const idb_sql_select *s, uint8_t *aff, int n);

/* codegen_agg.c: the rows of a scope's loop body go through an aggregate. */
typedef struct {
    int R, n;                   /* result registers */
    int distinct;               /* ephemeral set cursor, -1 none */
    int sorter;                 /* ORDER BY sorter cursor, -1 none */
    int nkey;
    const idb_sql_bx **key;     /* ORDER BY expressions (key_col < 0) */
    int *key_col;               /* ORDER BY term = result column k, else -1 */
    int K;                      /* key registers */
    int rL;                     /* LIMIT (rL + 1 = OFFSET), 0 = none */
    int done;
    const idb_cg_dest *dest;
} idb_cg_output;

/** One row whose results are in o->R: DISTINCT, then the sorter or the destination. */
void idb_cg_emit_row(idb_cg *g, idb_cg_output *o, int skip);

typedef struct idb_cg_agg idb_cg_agg;
/** Set up the current scope's aggregates (GROUP BY: group by, NULL = none). */
idb_cg_agg *idb_cg_agg_begin(idb_cg *g, const idb_sql_bx *const *group, int ngroup, const idb_sql_bx *having,
                             idb_cg_output *o);
/** In the loop body: step (no GROUP BY) or feed the group sorter. */
void idb_cg_agg_step(idb_cg *g, idb_cg_agg *a);
/** After the loop: the groups' output rows (HAVING, then idb_cg_emit_row). */
void idb_cg_agg_end(idb_cg *g, idb_cg_agg *a);

/* plan.c: access paths and the loop nest. */
typedef struct {
    int kind;                   /* IDB_PLAN_SCAN / ROWID_EQ / ROWID_RANGE / INDEX / ROWS */
    const idb_sql_idxinfo *index;
    int neq;                    /* INDEX: leading columns bound by = */
    int range;                  /* INDEX / ROWID_RANGE: 1 a lower bound, 2 an upper, 3 both */
    int hi_incl;                /* the upper bound includes equality (<=) */
    int reverse;                /* scan from the highest key (ORDER BY ... DESC by the index) */
    const idb_sql_bx *eq[IDB_KEY_MAXCOLS]; /* the = values (or the rowid's) */
    const idb_sql_bx *lo, *hi;  /* range bounds */
    int key_aff[IDB_KEY_MAXCOLS + 1];
    int lo_aff, hi_aff;
    struct idb_fts_plan *fts;   /* FTS: the constraints FTS5 takes (codegen_fts.c) */
} idb_plan;

enum { IDB_PLAN_SCAN = 0, IDB_PLAN_ROWID_EQ, IDB_PLAN_ROWID_RANGE, IDB_PLAN_INDEX, IDB_PLAN_ROWS, IDB_PLAN_FTS };

/** Choose the access path of FROM item s of the current scope for the conjuncts term[0..n),
 *  using only the items in avail (bit i = item i; outer scopes are always available). */
void idb_plan_choose(idb_cg *g, const idb_cg_src *s, const idb_sql_bx *const *term, int n, uint64_t avail,
                     idb_plan *pl);
/** The rank of a plan (higher = fewer rows): what the join order compares. */
int idb_plan_rank(const idb_plan *pl);
/** Open a loop over FROM item s: emit the seek; each row starts at *body (placed here); `done`
 *  is where the loop exits; jump to *next to skip a row. Then the caller emits the body, then
 *  idb_plan_end. The body must still test every term (seeks are conservative). */
void idb_plan_begin(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, int done, int *next, int *body);
/** Close the loop: place next, step, jump back to body. */
void idb_plan_end(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, int next, int body);
/** Append the plan's line ("SCAN t", "SEARCH t USING ...") to the program's plan text. */
void idb_plan_describe(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, const char *extra, int indent);
/** 1 when the plan delivers rows in the order of ORDER BY terms key[0..n) (directions desc,
 *  'A' / 'D'); sets pl->reverse for a DESC order. */
int idb_plan_orders(idb_cg *g, const idb_cg_src *s, idb_plan *pl, const idb_sql_bx *const *key, int n,
                    const char *desc);

/* codegen_where.c: the loop nest of a SELECT / UPDATE / DELETE. */
typedef struct {
    int n;                      /* levels, outermost first */
    int order[IDB_CG_MAX_SRC];  /* FROM item of each level */
    idb_plan plan[IDB_CG_MAX_SRC];
    int next[IDB_CG_MAX_SRC], body[IDB_CG_MAX_SRC], done[IDB_CG_MAX_SRC];
    int after_on[IDB_CG_MAX_SRC], nomatch[IDB_CG_MAX_SRC];
    int match[IDB_CG_MAX_SRC], nullrow[IDB_CG_MAX_SRC]; /* LEFT: registers */
    const idb_sql_bx **terms;   /* WHERE / inner ON conjuncts */
    int nterms;
    int *term_level;            /* where each is tested */
    int skip;                   /* the innermost body's "next row" label */
    int end;                    /* after the whole nest */
} idb_cg_where;

/** Plan and open the loops over the current scope's FROM items with where; the innermost body
 *  follows (jump to w->skip to drop a row). order_key / norder / desc: an ORDER BY the outermost
 *  loop may deliver (*ordered = 1 when it does; NULL = none asked). */
int idb_cg_where_begin(idb_cg *g, idb_cg_where *w, const idb_sql_bx *where, const idb_sql_bx *const *order_key,
                       int norder, const char *desc, int *ordered);
/** Close the loops. */
void idb_cg_where_end(idb_cg *g, idb_cg_where *w);

/* codegen_fts.c: fts5 tables (fts_sql.h). plan.c calls the plan functions for an fts5 item. */
void idb_plan_fts_choose(idb_cg *g, const idb_cg_src *s, const idb_sql_bx *const *conj, int nterm, uint64_t avail,
                         idb_plan *pl);
int idb_plan_fts_rank(const idb_plan *pl);
void idb_plan_fts_begin(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, int done, int *next, int *body);
int idb_plan_fts_orders(idb_cg *g, const idb_cg_src *s, idb_plan *pl, const idb_sql_bx *const *key, int n,
                        const char *desc);
void idb_plan_fts_describe(const idb_cg_src *s, const idb_plan *pl, char *line, size_t cap);
/** bm25(f, ...) on an fts5 item: code it (1), or 0 when e is not such a call. */
int idb_cg_fts_call(idb_cg *g, const idb_sql_bx *e, int target);
/** 1 when the named table is an fts5 table. */
int idb_cg_fts_target(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name);
/** INSERT into the fts5 table loaded as g->ti. */
int idb_cg_fts_insert(idb_cg *g, const idb_sql_insert *ins);

/* codegen_dml.c */
int idb_cg_insert(idb_cg *g, const idb_sql_insert *ins);
int idb_cg_update(idb_cg *g, const idb_sql_update *up);
int idb_cg_delete(idb_cg *g, const idb_sql_delete *del);

#endif /* IDB_SQL_CODEGEN_H */
