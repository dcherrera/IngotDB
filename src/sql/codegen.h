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
 *         RELEASE / ROLLBACK TO; Phase 16's constraints, OR conflicts, UPSERT, foreign keys,
 *         CREATE / DROP TRIGGER, PRAGMA foreign_keys. Everything else fails at prepare with
 *         "unsupported: <what>" (features.def).
 * @issues None
 * @todo Phase 17: DDL, transactions, pragmas. Views wait for a stored view object.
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
enum {
    IDB_SQL_PLAN_SCAN = 1u << 0, /* every table a full scan, written join order (tests: spec v2 §23.3) */
    IDB_SQL_FK_ON = 1u << 1,     /* foreign keys enforced (the connection's PRAGMA foreign_keys) */
    IDB_SQL_NO_TRIGGERS = 1u << 2, /* triggers do not fire (SQLITE_DBCONFIG_ENABLE_TRIGGER off) */
    IDB_SQL_IN_TXN = 1u << 3       /* prepared inside BEGIN ... COMMIT (PRAGMA synchronous = x fails) */
};

#define IDB_MAX_COLS_SQL 2000 /* SQLITE_MAX_COLUMN */
#define IDB_CG_MAX_SRC 64     /* FROM items in one SELECT (SQLite's BMS) */

/* Binder slots beyond the declared columns. */
#define IDB_CG_ROWID_SLOT (1 << 20)
#define IDB_CG_ALIAS_SLOT (1 << 21) /* + k: result column k, named by its alias */

/* FROM item kinds. */
enum {
    IDB_CG_SRC_TABLE = 1, /* a table: read through a TABLE cursor */
    IDB_CG_SRC_ROWS,      /* a subquery or CTE materialized in a sorter: read through registers */
    IDB_CG_SRC_REG        /* a row of a table in registers (reg: rowid, then the columns): a
                           * trigger's NEW / OLD, an upsert's excluded, a CHECK's own row */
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
    const uint8_t *mixed;       /* ROWS: 1 where a pushed-down term would meet another affinity */
    int reg;                    /* ROWS: the current row (ncols registers) */
    uint32_t join;              /* IDB_SQL_JOIN_* joining it to the item before */
    const idb_sql_expr *on;
    idb_sql_bx *on_bx;          /* ON, and USING's equalities, bound */
    const idb_sql_name *using_names; /* USING (...): the right side's columns * skips */
    int nusing;
    uint64_t dep;               /* LEFT: the FROM items its ON may reference (it and before) */
    int qualified;              /* REG: only a qualified name (new.x) reads it */
    int noaff;                  /* REG: its columns have no affinity, SQLite's new.k = 0 being false for
                                 * the text '0' in a TEXT column: 1 NEW / OLD (TK_TRIGGER; the rowid
                                 * stays INTEGER), 2 excluded (the rowid too) */
    int mat_body, mat_ret, mat_flag; /* ROWS: the subroutine that materializes it, its return register
                                 * and its done flag (mat_body 0: made where the FROM is) */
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

typedef struct idb_cg_root idb_cg_root;

/** One trigger of a table, as a write statement fires it (codegen_trig.c). */
typedef struct {
    const char *name;           /* the stored name */
    int time;                   /* IDB_SQL_TRIG_BEFORE / AFTER (not written = BEFORE) */
    int event;                  /* IDB_SQL_TRIG_DELETE / INSERT / UPDATE */
    const char **of;            /* UPDATE OF columns, as written */
    int nof;
} idb_cg_trig;

typedef struct {
    idb_vprog *p;
    idb_txn *txn;
    const char *sql;
    unsigned flags;
    idb_cg_root *root;          /* the statement's compile (trigger programs, foreign keys) */
    idb_cg_scope *sc;           /* the scope being compiled */
    idb_cg_scope top;           /* the statement's own */
    /* an INSERT / UPDATE / DELETE target (and the single table DEFAULT / CHECK code reads) */
    idb_sql_tabinfo ti;
    int have_table;
    int cur;
    int ti_keep;                /* the program's kept parse of ti's CREATE text (DEFAULTs) */
    /* a trigger program being compiled (SQLite's pParse->pTriggerTab / eOrconf) */
    const idb_sql_tabinfo *trig_ti; /* the table its trigger is on, NULL = the statement itself */
    int orconf;                 /* the firing statement's OR conflict (0 = each step's own) */
    int multi_write;            /* SQLite's isMultiWrite (a single-row INSERT leaves it 0) */
    int may_abort;              /* SQLite's mayAbort where no op shows it (idb_cg_finish scans the rest) */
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
    const void *busy[64];       /* CTEs and views being compiled (a reference to one is circular) */
    int nbusy;
    int in_view;                /* compiling a view's body: its tables are "main.x" in errors */
    /* ROWS items with columns a pushed-down term would read with another affinity (codegen_from.c) */
    struct idb_cg_mixmap {
        int cur, n;
        const uint8_t *mixed;
    } *mixmap;
    int nmixmap, capmixmap;
    /* the first error */
    int rc;
    int off;
    char msg[512];
} idb_cg;

/** One FOREIGN KEY of the schema, as the code generator uses it (codegen_fk.c). */
typedef struct {
    idb_sql_tabinfo *child;
    int fkno;                   /* its index in child->fks */
    int state;                  /* 0 not resolved, 1 resolved, 2 the parent is missing or no key */
    idb_sql_tabinfo *parent;
    int pidx;                   /* the parent key's index in parent->idx, -1 = the rowid */
    int aicol[IDB_KEY_MAXCOLS]; /* the child column for each parent key column (index order) */
    idb_vfkey *vk;
    int action[2];              /* its ON DELETE / ON UPDATE program (root->subs), -1 = none yet */
} idb_cg_fkref;

/** A trigger program waiting to be compiled (no C recursion: the root compiles them in order). */
typedef struct {
    idb_vprog *prog;
    const char *name;           /* trigger: its stored name; NULL = an FK action */
    int orconf;
    const idb_sql_tabinfo *ti;  /* the table it fires on */
    int fk;                     /* FK action: root->fks index; which: 0 ON DELETE, 1 ON UPDATE */
    int which;
    int depth;                  /* trigger programs between it and the statement */
} idb_cg_pending;

/** What a statement's compile shares with the trigger programs it needs. */
struct idb_cg_root {
    idb_txn *txn;
    unsigned flags;
    idb_vprog *top;             /* the statement's program (owns every trigger program) */
    idb_cg_pending *subs;       /* every trigger program made, in order (compiled from `next`) */
    int nsubs, capsubs, next;
    int depth;                  /* the depth of the program being compiled */
    idb_cg_fkref *fks;          /* every FOREIGN KEY of the schema (IDB_SQL_FK_ON only) */
    int nfks, fks_loaded;
};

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
/** r[reg..reg+n) take affinities aff[0..n) (compare 0: as a store, 1: as a comparison applies them, 2: as
 * an IN set's key: IDB_OP_Affinity). */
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
    IDB_CG_DEST_UNION,      /* every row into the UNION set / sorter (codegen_compound.c) */
    IDB_CG_DEST_DISCARD     /* nothing (a trigger's SELECT step: its RAISE() calls run) */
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
/** One of v[0..n) holds a subquery (a multi-row VALUES that reads a table is made in full first). */
int idb_cg_any_subquery(idb_sql_bx *const *v, int n);
/** e holds a subquery (SQLite's EP_Subquery: operand order and the subquery's skip). */
int idb_cg_has_subquery(const idb_sql_bx *e);
/** LIMIT / OFFSET into r[rL], r[rL + 1] (0 = none); jumps to end when LIMIT is 0. */
int idb_cg_limit(idb_cg *g, const idb_sql_select *s, int end);
/** Bind the result list of s (expanding * and t.*) into the current scope's res / resnames. */
int idb_cg_bind_results(idb_cg *g, const idb_sql_list *list);

/* codegen_from.c */
/** The current scope's FROM items for from (tables, subqueries and CTEs materialized here). */
int idb_cg_from(idb_cg *g, const idb_sql_src *from);
/** SQLite copies a WHERE (on_item < 0) or ON term that reads one compound FROM item, and no outer
 *  query, into each of its arms (pushDownWhereTerms), where the arms' own affinities apply: a term
 *  reading a column whose arms differ in affinity is refused ("unsupported: ..."), not answered
 *  with the compound's. Returns g->rc. */
int idb_cg_pushdown_check(idb_cg *g, const idb_sql_bx *e, int on_item);
/** SQLite expands a compound's FROM items before it compiles any arm, rightmost arm first: the
 *  first missing table that walk meets is the error ("no such table: x"; in a view "main.x").
 *  Returns g->rc (0 for a plain SELECT). */
int idb_cg_compound_names(idb_cg *g, const idb_sql_select *s);
/** Bind every ON / USING of the current scope's FROM items. */
int idb_cg_bind_joins(idb_cg *g);
/** Materialize a subquery, CTE or view (view: its body sees no outer scope or CTE) into a new
 *  ROWS item named name (columns named by cols when given). */
idb_cg_src *idb_cg_rows_src(idb_cg *g, const idb_sql_select *sel, const char *name,
                            const idb_sql_name *cols, int ncols, int view);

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

/* codegen_dml.c: INSERT / UPDATE / DELETE (no Halt: a trigger program runs several). */
int idb_cg_insert(idb_cg *g, const idb_sql_insert *ins);
int idb_cg_update(idb_cg *g, const idb_sql_update *up);
int idb_cg_delete(idb_cg *g, const idb_sql_delete *del);

#define IDB_CG_UPSERT_UPDATE 100 /* a conflict action beside IDB_SQL_CONFLICT_*: DO UPDATE */
#define IDB_CG_MAX_INDEX 256     /* indexes on one written table */

/** An INSERT's ON CONFLICT clauses, matched to their targets (codegen_upsert.c). */
typedef struct {
    const idb_sql_upsert *u;
    int target;                 /* -1 none (the catch-all), -2 the rowid, else ti->idx's index */
    int dup;                    /* an earlier clause has the same target (never runs) */
} idb_cg_upclause;

typedef struct idb_cg_upsert {
    idb_cg_upclause *c;
    int n;
} idb_cg_upsert;

/** The constraint checks of one new row (codegen_cons.c). */
typedef struct {
    const idb_sql_tabinfo *ti;  /* the table (g->ti: its DEFAULT / CHECK texts are kept) */
    int cur;                    /* its write cursor */
    const idb_vtable *wt;
    const idb_cg_trig *trigs;   /* its triggers (an UPSERT's UPDATE fires them) */
    int ntrigs;
    int base;                   /* the new row: rowid, then the declared columns */
    int old;                    /* UPDATE: r[old] = the old rowid; 0 = INSERT */
    int pk_chng;                /* the rowid may be taken (an explicit rowid, an UPDATE of it) */
    int chng_rowid;             /* UPDATE: the rowid is SET */
    int oe;                     /* the statement's OR conflict (IDB_SQL_CONFLICT_*, 0 = none) */
    int ignore;                 /* the label IGNORE / DO NOTHING / DO UPDATE go on at */
    const int *xref;            /* UPDATE: declared column -> SET item, -1 = unchanged */
    int has_fk;                 /* UPDATE: idb_cg_fk_required's answer */
    idb_cg_upsert *up;
    /* set while coding */
    int replaced;               /* a REPLACE may delete rows (SQLite's bMayReplace) */
    int replace_trig;
    int affinity_done;
} idb_cg_cons;

/** One row an UPDATE (or an UPSERT's DO UPDATE) changes: the cursor stands on it and r[old]
 *  holds its rowid; the OLD block (old .. old + ncols) is followed by the NEW one. */
typedef struct {
    const idb_sql_tabinfo *ti;
    int cur;
    const idb_vtable *wt;
    const idb_cg_trig *trigs;
    int ntrigs;
    const idb_sql_list *changes; /* the SET list (UPDATE OF) */
    idb_sql_bx **set;
    const int *xref;
    const idb_sql_bx *rowid_x;  /* the new rowid's expression, NULL = unchanged */
    int chng_rowid;
    const idb_sql_bx *where;    /* DO UPDATE ... WHERE: tested first */
    int oe;
    int has_fk;
    int old;
    int cont;                   /* where the next row starts */
} idb_cg_urow;

/** The rest of one UPDATE row, in sqlite3Update's order (codegen_dml.c). */
void idb_cg_update_row(idb_cg *g, idb_cg_urow *u);

/* codegen_cons.c */
/** The write descriptor of table ti (its storage layout, affinities, unique indexes). */
idb_vtable *idb_cg_write_table(idb_cg *g, const idb_sql_tabinfo *ti);
/** sqlite3GenerateConstraintChecks for c. */
void idb_cg_constraints(idb_cg *g, idb_cg_cons *c);
/** Column j's DEFAULT of g->ti into target (NULL without one). */
void idb_cg_default(idb_cg *g, const idb_sql_tabinfo *ti, int j, int target);
/** sqlite3GenerateRowDelete: the row r[key] (seek: look it up first; gone = nothing), its
 *  DELETE triggers, foreign keys and actions; count: it counts for changes(). */
void idb_cg_row_delete(idb_cg *g, const idb_sql_tabinfo *ti, int cur, const idb_vtable *wt, const idb_cg_trig *trigs,
                       int ntrigs, int key, int count, int onconf, int seek);

/* codegen_upsert.c */
/** Match each ON CONFLICT target of list to table ti (cursor cur, in the current scope). */
idb_cg_upsert *idb_cg_upsert_analyze(idb_cg *g, const idb_sql_upsert *list, const idb_sql_tabinfo *ti, int cur);
/** DO UPDATE of clause cl for the conflicting row the cursor stands on (x: the index, -1 the
 *  rowid). The caller jumps to c->ignore after. */
void idb_cg_upsert_do_update(idb_cg *g, idb_cg_cons *c, int cl, int x);

/* codegen_trig.c */
/** Table's triggers, newest first (the order they fire in), into the program's arena. */
int idb_cg_triggers(idb_cg *g, const char *table, idb_cg_trig **out, int *n);
/** The times (1 BEFORE, 2 AFTER) at which t[0..n) fire on event (UPDATE: the SET list). */
int idb_cg_trig_mask(const idb_cg_trig *t, int n, int event, const idb_sql_list *changes);
/** sqlite3CodeRowTrigger: a Program op for each trigger of t[0..n) firing on event at time,
 *  OLD at r[old..] and NEW at r[new_row..] (0 = none); RAISE(IGNORE) goes on at ignore. */
void idb_cg_fire(idb_cg *g, const idb_cg_trig *t, int n, int event, const idb_sql_list *changes, int time,
                 const idb_sql_tabinfo *ti, int old, int new_row, int orconf, int ignore);
/** The root's trigger program for (name, orconf) on table ti (made and queued once); name NULL:
 *  the action program of FK root->fks[fk] (which: 0 ON DELETE, 1 ON UPDATE). -1 on error. */
int idb_cg_sub_add(idb_cg *g, const char *name, int orconf, const idb_sql_tabinfo *ti, int fk, int which);
/** A Program op calling root program k (recursive: skip it while it runs). */
void idb_cg_program(idb_cg *g, int k, int old, int new_row, int ignore, int recursive);
/** Compile every queued trigger program. @return IDB_SQL_OK or the error (msg, *off). */
int idb_cg_compile_subs(idb_cg_root *r, char *msg, size_t cap, int *off);

/* codegen_fk.c (all no-ops without IDB_SQL_FK_ON) */
/** sqlite3FkRequired: 0 none, 1 foreign key work, 2 the row must be deleted and put again
 *  (ch: UPDATE's changed columns, NULL = a DELETE). */
int idb_cg_fk_required(idb_cg *g, const idb_sql_tabinfo *ti, const int *ch, int chng_rowid);
/** sqlite3FkReferences: 1 when a foreign key names ti as its parent (foreign keys on). */
int idb_cg_fk_parent(idb_cg *g, const idb_sql_tabinfo *ti);
/** sqlite3FkCheck for a row leaving (old) and / or coming (new_row). */
void idb_cg_fk_check(idb_cg *g, const idb_sql_tabinfo *ti, int old, int new_row, const int *ch, int chng_rowid);
/** sqlite3FkActions after a parent row was deleted (update 0) or changed (1). */
void idb_cg_fk_actions(idb_cg *g, const idb_sql_tabinfo *ti, int update, int old, const int *ch, int chng_rowid);
/** The CREATE TRIGGER text of FK root->fks[k]'s action (malloc'ed, NULL = out of memory). */
char *idb_cg_fk_action_sql(idb_cg_root *r, int k, int which);

/** Keep parsed x with program p (freed with it; its constants point into it). 0 or NOMEM. */
int idb_cg_keep(idb_vprog *p, idb_sql_parsed *x);
/** Start the next statement of a trigger program: forget the last one's write target. */
void idb_cg_reset_stmt(idb_cg *g);

/* codegen_ddl.c */
/** The foreign key and CHECK errors SQLite raises while it parses a CREATE TABLE. */
int idb_cg_validate_table(idb_cg *g, const idb_sql_create_table *ct);
int idb_cg_create_trigger(idb_cg *g, const idb_sql_parsed *parsed);
int idb_cg_drop_trigger(idb_cg *g, const idb_sql_stmt *s);

/* codegen_alter.c */
/** DROP TABLE / INDEX / VIEW (TRIGGER: idb_cg_drop_trigger). */
int idb_cg_drop(idb_cg *g, const idb_sql_stmt *s);
/** ALTER TABLE ... ADD COLUMN. */
int idb_cg_alter(idb_cg *g, const idb_sql_parsed *parsed);

/* codegen_pragma.c */
/** PRAGMA journal_mode, synchronous, foreign_keys, user_version, busy_timeout, table_info. */
int idb_cg_pragma(idb_cg *g, const idb_sql_stmt *s);
/** BEGIN / COMMIT / END / ROLLBACK (not TO). */
int idb_cg_txn(idb_cg *g, const idb_sql_stmt *s);
/** 1 when the PRAGMA is one Phase 17 builds (the features check lets it through). */
int idb_cg_pragma_built(const idb_sql_pragma *pr);
/** sqlite_schema / sqlite_master, pragma_table_info(...) in FROM: a ROWS source (1), not one
 *  (0), or an error (< 0, g->rc set). */
int idb_cg_system_src(idb_cg *g, const idb_sql_src_item *it, const char *alias, idb_cg_src **out);
/** DEFAULT-value helpers shared with CREATE: SQLite's sqlite3ValueFromExpr can make a value. */
int idb_cg_value_expr(const idb_sql_expr *e);

/* codegen_view.c */
/** CREATE VIEW: SQLite's checks at prepare, then the schema change (IF NOT EXISTS on a taken name:
 *  nothing). */
int idb_cg_create_view(idb_cg *g, const idb_sql_parsed *parsed);
/** DROP VIEW of the view stored as stored. */
int idb_cg_drop_view(idb_cg *g, const char *stored);
/** A view in FROM: a ROWS source made from its stored text (1, or 1 with g->rc set), or not a
 *  view (0). */
int idb_cg_view_src(idb_cg *g, const idb_sql_src_item *it, const char *alias, idb_cg_src **out);
/** A write to name: "cannot modify x because it is a view" when it is a view (g->rc), else 0. */
int idb_cg_view_write(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name);

#endif /* IDB_SQL_CODEGEN_H */
