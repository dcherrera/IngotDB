/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe.h
 * @brief The SQL virtual machine (spec v2 §23.4): one register program per statement, the
 *        opcodes, the cursors programs open over v1 storage, sorters and ephemeral tables, and
 *        the run state a prepared statement steps.
 *
 * @status Complete for Phase 16: the Phase 14b-15 statements, constraint ops (NoConflict,
 *         Halt with a conflict action), foreign key ops (FkCounter, FkIfZero, FkParent,
 *         FkChildren) and trigger programs (Program, ResetCount, Raise) run in frames.
 * @issues None
 * @todo None
 *
 * Execution has no C recursion: expressions are compiled to opcodes (codegen_expr.c), so a
 * deep expression costs registers, not stack. Index maintenance is storage's (idb_put keeps
 * every secondary index), so there are no IdxInsert / IdxDelete opcodes.
 *
 * Registers are idb_sql_value; a program's registers, cursors and constants are fixed at
 * prepare. Ephemeral tables and sorters are held in memory up to the statement's budget
 * (64 MiB by default), then spill to a temporary IngotDB under <store>/tmp/ (vdbe_sort.c).
 */
#ifndef IDB_SQL_VDBE_H
#define IDB_SQL_VDBE_H

#include <stddef.h>
#include <stdint.h>

#include "ingotdb.h"
#include "sql/arena.h"
#include "sql/compare.h"
#include "sql/expr.h"
#include "sql/func.h"
#include "sql/value.h"

/* Opcodes: X(name, "operands" as the explain listing describes them). */
#define IDB_VDBE_OPCODES \
    X(Goto, "jump p2") \
    X(Halt, "end: rc p1, extended code p2, message p4, conflict action p3 (0: ABORT)") \
    X(Gosub, "r[p1] = return address; jump p2") \
    X(Return, "jump to r[p1]") \
    X(Once, "jump p2 if r[p1] is set; else set it") \
    X(Null, "r[p2..p3] = NULL") \
    X(Integer, "r[p2] = p1") \
    X(Value, "r[p2] = constant p4") \
    X(Variable, "r[p2] = parameter p1") \
    X(Copy, "r[p2..p2+p3) = r[p1..p1+p3)") \
    X(Arith, "r[p3] = r[p1] op(p5) r[p2]") \
    X(Bit, "r[p3] = r[p1] bitop(p5) r[p2]") \
    X(Concat, "r[p3] = r[p1] || r[p2]") \
    X(Not, "r[p2] = NOT r[p1]") \
    X(BitNot, "r[p2] = ~r[p1]") \
    X(IsNullValue, "r[p2] = r[p1] IS NULL (p5: NOT NULL)") \
    X(IsTrue, "r[p2] = r[p1] IS [NOT] TRUE/FALSE (p3 is_true, p5 is_not)") \
    X(Cast, "r[p1] = CAST(r[p1] AS affinity p2)") \
    X(Truth, "r[p2] = truth of r[p1] (1, 0 or NULL)") \
    X(And, "r[p3] = r[p1] AND r[p2] (three-valued)") \
    X(Or, "r[p3] = r[p1] OR r[p2] (three-valued)") \
    X(Eq, "compare r[p1] = r[p2]: jump p3 or store into r[p3]") \
    X(Ne, "compare r[p1] <> r[p2]") \
    X(Lt, "compare r[p1] < r[p2]") \
    X(Le, "compare r[p1] <= r[p2]") \
    X(Gt, "compare r[p1] > r[p2]") \
    X(Ge, "compare r[p1] >= r[p2]") \
    X(TriJump, "jump p2 on the three-valued r[p1] (p5: on true / on NULL)") \
    X(If, "jump p2 if r[p1] is true (NULL: jump if p3)") \
    X(IfNot, "jump p2 if r[p1] is false (NULL: jump if p3)") \
    X(IsNull, "jump p2 if r[p1] is NULL") \
    X(NotNull, "jump p2 if r[p1] is not NULL") \
    X(InCmp, "IN step: r[p1] = r[p2]? TRUE: r[p3] = 1, jump p4; NULL: r[p3] = NULL") \
    X(InEnd, "IN end: r[p2] = NULL if it is 0 and r[p1] is NULL") \
    X(BetweenSkip, "jump p2 if r[p1] is false (or NULL and p5)") \
    X(Function, "r[p3] = function p4(r[p1..p1+p2))") \
    X(MustBeInt, "r[p1] to an INTEGER, else jump p2 (p2 0: datatype mismatch)") \
    X(LimitPrep, "r[p1]: LIMIT (p5 0: negative = none) / OFFSET (p5 1: negative = 0)") \
    X(IfZero, "jump p2 if r[p1] == 0") \
    X(IfPosDecr, "if r[p1] > 0: r[p1] -= 1, jump p2") \
    X(DecrJumpZero, "if r[p1] > 0: r[p1] -= 1, jump p2 when it reaches 0") \
    X(OpenRead, "open cursor p1 for reading") \
    X(OpenWrite, "open cursor p1 for writing") \
    X(Rewind, "cursor p1 to its first row; jump p2 if none") \
    X(Next, "cursor p1 to its next row; jump p2 if there is one") \
    X(SeekRowid, "cursor p1 to rowid r[p3]; jump p2 if absent") \
    X(SeekGE, "cursor p1 to the first entry >= r[p3..p3+p4); jump p2 if none") \
    X(SeekRev, "cursor p1 to the last entry with prefix r[p3..p3+p4), reading backwards; jump p2 if none") \
    X(IdxEnd, "jump p2 if cursor p1's key is past r[p3..p3+p4) (p5 1: at or past)") \
    X(Column, "r[p3] = column p2 of cursor p1") \
    X(Rowid, "r[p2] = rowid of cursor p1") \
    X(SaveRow, "pseudo cursor p2 = a copy of cursor p1's row") \
    X(NewRowid, "r[p2] = a new rowid for cursor p1's table") \
    X(Affinity, "apply affinities p4 to r[p1..p1+p2) (p5 0: as stored, 1: as compared)") \
    X(HaltIfNull, "if r[p1] is NULL: end with NOT NULL failure p4 (extended code p2, action p3)") \
    X(Insert, "put new row r[p2] (rowid), r[p2+1..] into table p4 (checked before)") \
    X(Update, "row r[p2] (old rowid) := r[p3] (rowid), r[p3+1..] in table p4 (checked before)") \
    X(Delete, "delete rowid r[p2] from table p4") \
    X(NoConflict, "jump p2 unless unique index p4 holds a row with r[p3..]'s values (its rowid into r[p1])") \
    X(RealAffinity, "r[p1] INTEGER becomes REAL") \
    X(AutoincStep, "cursor p1's AUTOINCREMENT counter (sqlite_sequence) rises to r[p2]") \
    X(Program, "run trigger program p4 on OLD r[p1..], NEW r[p3..]; RAISE(IGNORE) jumps p2; p5 1: not when running") \
    X(ResetCount, "changes() = the rows this program changed so far; total_changes() += them; count again") \
    X(Raise, "RAISE(p1: IGNORE / ROLLBACK / ABORT / FAIL, message r[p2])") \
    X(FkCounter, "the statement's foreign key counter += p2") \
    X(FkIfZero, "jump p2 if the foreign key counter is 0") \
    X(FkParent, "jump p2 if row r[p3..] has the parent foreign key p4 needs, or a NULL key (p5 1: may be its own)") \
    X(FkChildren, "counter += p1 per child row of foreign key p4 that parent row r[p3..] has (p5 1: not itself)") \
    X(AggStep, "aggregate slot p3 steps with r[p1..p1+p2) (min / max: r[p4] = 1 when not a new extreme)") \
    X(AggFinal, "r[p2] = aggregate slot p1's final value") \
    X(SorterOpen, "sorter p1: p2 key columns (p4 directions), top-N r[p3] + r[p3+1] (p3 0 none)") \
    X(SorterInsert, "sorter p1 += key r[p2..], payload r[p3..p3+p4)") \
    X(SorterSort, "sort sorter p1; jump p2 if empty") \
    X(SorterData, "r[p2..] = sorter p1's current payload") \
    X(SorterNext, "sorter p1 to its next record; jump p2 if there is one") \
    X(EphemOpen, "ephemeral set p1") \
    X(Found, "jump p2 if r[p3..p3+p4) is in ephemeral set p1") \
    X(EphemInsert, "ephemeral set p1 += r[p2..p2+p3)") \
    X(RowSetAdd, "rowid list p1 += r[p2]") \
    X(RowSetRead, "r[p3] = next rowid of list p1; jump p2 when exhausted") \
    X(NullRow, "cursor p1 stands on a row of NULLs (a LEFT JOIN with no match)") \
    X(AggReset, "aggregate slot p1 starts over (a new group, a subquery run again)") \
    X(ResultRow, "output r[p1..p1+p2)") \
    X(Ddl, "run DDL statement p4 (p1 1 table, 2 index, 3 virtual table, 4 trigger, 5 DROP TRIGGER, 6 DROP TABLE p4, 7 DROP INDEX p4, 8 view, 9 DROP VIEW p4)") \
    X(AddColumn, "ALTER TABLE ADD COLUMN: p4 = table NUL column NUL definition; old rows read r[p1] (p1 0: NULL)") \
    X(Txn, "BEGIN (p1 0, mode p2) / COMMIT (p1 1) / ROLLBACK (p1 2)") \
    X(Pragma, "PRAGMA p1: r[p2] = its value (p2 0: none); p3 non-0: set it to r[p3] first") \
    X(SchemaFill, "sorter p1 += the rows of p2 (1 sqlite_schema, 2 table_info of table r[p3]), key = row number") \
    X(Savepoint, "savepoint p4: p1 0 open, 1 release, 2 rollback to") \
    X(FkPragma, "PRAGMA foreign_keys: p1 -1 r[p2] = it, else set it to p1 (not inside a transaction)") \
    X(Noop, "nothing") \
    X(FtsFilter, "fts cursor p1: start on constraints r[p3..] (kinds p4), p5 1 descending; jump p2 if no row") \
    X(FtsBm25, "r[p3] = bm25 of fts cursor p1's row, column weights r[p2..p2+p4)") \
    X(FtsWrite, "fts cursor p1: insert or command r[p2] (rowid), r[p2+1..] (columns, table, rank); p3 1 OR REPLACE")

enum {
#define X(name, what) IDB_OP_##name,
    IDB_VDBE_OPCODES
#undef X
    IDB_OP_COUNT
};

/* Compare-opcode flags (p5). */
enum {
    IDB_CMP_STORE = 1u << 0,  /* store the three-valued result into r[p3] (else jump to p3) */
    IDB_CMP_ONTRUE = 1u << 1, /* jump mode: jump when TRUE (else when FALSE) */
    IDB_CMP_JNULL = 1u << 2,  /* jump mode: jump when NULL */
    IDB_CMP_NULLEQ = 1u << 3  /* IS / IS NOT */
};

/* Insert / Update / Delete flags (p5). */
enum {
    IDB_WR_COUNT = 1u << 0,     /* counts for changes() */
    IDB_WR_LASTROWID = 1u << 1, /* sets last_insert_rowid() */
    IDB_WR_KEEPSEQ = 1u << 2    /* Insert of an UPDATE's new row: the AUTOINCREMENT counter does not move */
};

typedef struct idb_vtable idb_vtable;
typedef struct idb_vunique idb_vunique;
typedef struct idb_vfkey idb_vfkey;
typedef struct idb_vprog idb_vprog;

typedef struct {
    uint8_t op;          /* IDB_OP_* */
    uint8_t aff;         /* comparison / affinity (compare ops, InCmp) */
    uint16_t p5;
    int p1, p2, p3;
    const idb_sql_collation *coll; /* compare ops, InCmp; NULL = BINARY */
    union {
        const idb_sql_value *val; /* Value */
        const idb_sql_bx *bx;     /* Function, AggStep: the bound node */
        const char *z;            /* Halt message, Affinity string, SorterOpen directions, SQL */
        int64_t i;                /* jump targets and counts that need a fourth operand */
        const idb_vtable *wt;     /* Insert, Update, Delete */
        const idb_vunique *uq;    /* NoConflict */
        const idb_vfkey *fk;      /* FkParent, FkChildren */
        const idb_vprog *sub;     /* Program */
    } p4;
} idb_vop;

/* Cursor kinds. */
enum { IDB_VC_TABLE = 1, IDB_VC_PSEUDO, IDB_VC_SORTER, IDB_VC_SET, IDB_VC_ROWSET, IDB_VC_FTS };

/** What a program's cursor is (fixed at prepare). */
typedef struct {
    int kind;            /* IDB_VC_* */
    const char *table;   /* TABLE: the v1 table (and the table PSEUDO copies) */
    const char *index;   /* TABLE: NULL = by rowid, else the secondary index scanned */
    int ncols;           /* TABLE / PSEUDO: storage columns (rowid first) */
    int nidx;            /* TABLE over an index: its key columns */
    int *idx_cols;       /* ... their storage columns */
    int nkey;            /* SORTER: key columns */
    int npay;            /* SORTER: payload columns */
    const char *desc;    /* SORTER: 'A' / 'D' per key column */
    const struct idb_fts_config_s *fts; /* FTS: the fts5 table (ncols: rowid + its columns) */
    int reverse;         /* TABLE: scanned highest key first (SeekRev) */
} idb_vcursor_def;

/** A unique index the constraint checks test (NoConflict). */
struct idb_vunique {
    const char *table;
    const char *name;
    int ncols;
    int *cols;           /* storage columns */
    int primary;         /* the PRIMARY KEY's index: SQLITE_CONSTRAINT_PRIMARYKEY */
    int onerror;         /* its ON CONFLICT (IDB_SQL_CONFLICT_*, 0 = none) */
    const char *msg;     /* "UNIQUE constraint failed: t.a, t.b" */
};

/** A table a program writes. */
struct idb_vtable {
    const char *name;
    int ncols;           /* storage columns (rowid first) */
    int ipk;             /* storage column of the INTEGER PRIMARY KEY (holds NULL), 0 = none */
    const char *aff;     /* each storage column's affinity (REAL columns store an INTEGER as REAL) */
    const char *rowid_msg; /* "UNIQUE constraint failed: t.id" (or t.rowid) */
    int rowid_code;      /* 1555 PRIMARYKEY (an IPK) or 2579 ROWID */
    idb_vunique *uniq;   /* unique indexes, SQLite's pIndex order (newest first) */
    int nuniq;
};

/** A FOREIGN KEY as the FK ops test it (codegen_fk.c): pairs (parent column, child column) in the
 *  order of the parent key's index. */
struct idb_vfkey {
    const char *parent;  /* the parent table */
    const char *pindex;  /* the parent key's unique index, NULL = the rowid */
    const char *child;   /* the child table */
    int cncols;          /* its storage columns (rowid first) */
    int ncols;
    int *pcols;          /* parent storage columns (0 = the rowid) */
    int *ccols;          /* child storage columns */
    const char *paff;    /* the parent key index's affinity (FkParent) */
    const char *cmpaff;  /* parent = child comparison affinities (FkChildren) */
    int self;            /* parent and child are one table */
};

/** A compiled statement or trigger program. Everything it points at lives in arena (or in the
 *  parsed texts it keeps). */
struct idb_vprog {
    idb_sql_arena arena;
    idb_vop *ops;
    int nops, capops;
    int nmem;            /* registers */
    idb_vcursor_def *curs;
    int ncurs;
    const idb_sql_bx **aggs; /* aggregate slots (bound nodes) */
    int naggs;
    int ncolumns;        /* result columns */
    const char **colnames;
    int kind;            /* IDB_SQL_STMT_* */
    int readonly;        /* no writes: runs in a read transaction */
    int notxn;           /* SAVEPOINT / RELEASE: manage the transaction themselves */
    int counts_changes;  /* INSERT / UPDATE / DELETE: sets changes() at its end */
    int fk_on;           /* compiled with foreign keys enforced (recompiled when that changes) */
    int trig_off;        /* compiled with triggers off (idb_sql_conn_set_triggers) */
    int destroys;        /* DROP TABLE / INDEX: refused while another statement runs (LOCKED) */
    int may_abort;       /* SQLite's mayAbort: it can stop midway (a function call, an ABORT constraint, ...) */
    int stmt_journal;    /* SQLite's usesStmtJournal (isMultiWrite && mayAbort, its trigger programs'
                          * included): SQLITE_FULL / NOMEM roll back only the statement, else the transaction */
    char *plan;          /* idb_sql_prep_explain's plan lines (NUL-terminated, malloc'ed) */
    idb_sql_parsed **keep;     /* parsed texts the program's constants point into */
    int nkeep;
    /* trigger programs (codegen_trig.c): a statement's program owns every one it runs */
    idb_vprog **subs;
    int nsubs;
    const void *token;   /* a trigger program: its trigger (recursion check), NULL = FK action */
    int nold;            /* a trigger program: registers 1.. hold OLD then NEW (nold each) */
};

void idb_vprog_init(idb_vprog *p);
void idb_vprog_free(idb_vprog *p);
/** Append an op; returns its address (-1 out of memory). */
int idb_vprog_add(idb_vprog *p, int op, int p1, int p2, int p3);
/** Name of an opcode. */
const char *idb_vdbe_opname(int op);

/* ---- run state ---- */

typedef struct idb_vcursor idb_vcursor;
typedef struct idb_vtemp idb_vtemp;

/** Where temporary spill stores go and how much memory a statement may hold first. */
typedef struct {
    const char *dir;     /* <store>/tmp ("" = no spill: past the budget is out of memory) */
    size_t budget;       /* bytes; 0 = 64 MiB */
    uint64_t tag;        /* unique per statement run (names its spill store) */
} idb_vspill;

typedef struct idb_vm idb_vm;
typedef struct idb_vframe idb_vframe;

/** An AUTOINCREMENT table the statement inserted into: its counter as the statement found it, and
 *  the largest rowid the statement took (SQLite's regAutoinc). */
typedef struct {
    uint64_t id;
    int existed;
    int64_t start, max;
} idb_vainc;

/** What one running program (the statement's or a trigger program) holds. */
typedef struct {
    const idb_vprog *prog;
    idb_sql_value *mem;
    idb_vcursor *cur;
    idb_sql_func_ctx *agg;       /* per aggregate slot */
    idb_vtemp **agg_seen;        /* DISTINCT aggregates: values already stepped */
    idb_sql_value *agg_best;     /* min() / max(): the value so far (SQLite's skip rule) */
    uint8_t *agg_best_set;
} idb_vstate;

struct idb_vm {
    /* the program running now (a trigger program while one runs: vdbe_frame.c) */
    const idb_vprog *prog;
    idb_sql_value *mem;
    idb_vcursor *cur;
    idb_sql_func_ctx *agg;
    idb_vtemp **agg_seen;
    idb_sql_value *agg_best;
    uint8_t *agg_best_set;
    idb_vframe *frame;           /* the programs it was called from, innermost first */
    int nframe;
    idb_txn *txn;
    const idb_sql_value *params; /* bound parameters (params[i - 1] is ?i) */
    int nparams;
    idb_sql_env *env;
    idb_vspill spill;
    size_t held;                 /* bytes held in memory by sorters and ephemeral tables */
    void *spill_store;           /* the statement's temporary IngotDB (vdbe_sort.c) */
    int spill_seq;
    int pc;
    int started, halted;
    int64_t nchange;             /* rows changed (IDB_WR_COUNT) by the running program */
    int64_t fk;                  /* the statement's foreign key counter (SQLite's nFkConstraint) */
    idb_vainc *ainc;             /* AUTOINCREMENT counters the statement moves at its end */
    int nainc;
    const idb_sql_value *row;    /* ResultRow: the output registers */
    int nrow;
    int (*savepoint_fn)(idb_vm *vm, int what, const char *name); /* Savepoint (stmt.c) */
    int (*fk_fn)(idb_vm *vm, int set);  /* FkPragma (stmt.c): set -1 reads, else sets; the value */
    int (*txn_fn)(idb_vm *vm, int what, int mode); /* Txn (stmt_txn.c) */
    int (*pragma_fn)(idb_vm *vm, int id, const idb_sql_value *set, idb_sql_value *out); /* Pragma: the
                                    connection's (stmt_txn.c); out NULL when nothing is read */
    void *owner;                 /* the statement running this (savepoint_fn's) */
    int rc;                      /* IDB_SQL_* primary code */
    int ext;                     /* extended code */
    int action;                  /* the failed constraint's IDB_SQL_CONFLICT_* (0 = ABORT) */
    char errmsg[512];
};

/* Pragma ids (the Pragma op's p1). */
enum { IDB_PRAGMA_JOURNAL_MODE = 1, IDB_PRAGMA_SYNCHRONOUS, IDB_PRAGMA_BUSY_TIMEOUT, IDB_PRAGMA_USER_VERSION };
/* Txn op's p1. */
enum { IDB_TXN_BEGIN = 0, IDB_TXN_COMMIT, IDB_TXN_ROLLBACK };

/** AddColumn, Txn, Pragma, SchemaFill (vdbe_schema.c). */
int idb_vx_schema_op(idb_vm *vm, const idb_vop *o);

/* Run results (SQLite's numbers). */
enum {
    IDB_VM_OK = 0, IDB_VM_ERROR = 1, IDB_VM_ABORT = 4, IDB_VM_BUSY = 5, IDB_VM_LOCKED = 6, IDB_VM_NOMEM = 7, IDB_VM_READONLY = 8,
    IDB_VM_IOERR = 10, IDB_VM_CORRUPT = 11, IDB_VM_FULL = 13, IDB_VM_CONSTRAINT = 19,
    IDB_VM_MISMATCH = 20, IDB_VM_MISUSE = 21, IDB_VM_RANGE = 25, IDB_VM_ROW = 100,
    IDB_VM_DONE = 101
};

/** Set up a run of prog in transaction txn (registers NULL, cursors closed). */
int idb_vm_init(idb_vm *vm, const idb_vprog *prog, idb_txn *txn, const idb_sql_value *params,
                int nparams, idb_sql_env *env, const idb_vspill *spill);
/** Run until the next result row (IDB_VM_ROW, vm->row), the end (IDB_VM_DONE) or an error
 *  (rc, vm->ext, vm->errmsg). */
int idb_vm_step(idb_vm *vm);
/** Close cursors, free registers and every temporary (the spill store is deleted). */
void idb_vm_free(idb_vm *vm);
/** Fail the run with rc / extended code and a message (printf rules). Returns rc. */
int idb_vm_error(idb_vm *vm, int rc, int ext, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
/** An IDB_E* storage code as a run error. */
int idb_vm_storage_error(idb_vm *vm, int code);

/* vdbe_cursor.c: the cursor and write opcodes. Each returns 0, or the error (vm->rc set);
 * *jump = 1 when the op's branch is taken. */
int idb_vc_open(idb_vm *vm, int c);
void idb_vc_close(idb_vm *vm, int c);
int idb_vc_rewind(idb_vm *vm, int c, int *empty);
int idb_vc_next(idb_vm *vm, int c, int *more);
int idb_vc_seek_rowid(idb_vm *vm, int c, const idb_sql_value *key, int *absent);
int idb_vc_seek_ge(idb_vm *vm, int c, const idb_sql_value *keys, int n, int *none);
int idb_vc_seek_rev(idb_vm *vm, int c, const idb_sql_value *keys, int n, int *none);
int idb_vc_idx_end(idb_vm *vm, int c, const idb_sql_value *keys, int n, int at_or_past, int *past);
int idb_vc_column(idb_vm *vm, int c, int col, idb_sql_value *out);
int idb_vc_rowid(idb_vm *vm, int c, idb_sql_value *out);
int idb_vc_save_row(idb_vm *vm, int from, int to);
void idb_vc_null_row(idb_vm *vm, int c);
int idb_vc_new_rowid(idb_vm *vm, int c, idb_sql_value *out);
int idb_vc_insert(idb_vm *vm, const idb_vtable *w, idb_sql_value *base, int flags);
int idb_vc_update(idb_vm *vm, const idb_vtable *w, const idb_sql_value *old_rowid, idb_sql_value *base,
                  int flags);
/** Delete a row (*deleted = 1 if it was there). */
int idb_vc_delete(idb_vm *vm, const idb_vtable *w, const idb_sql_value *rowid, int flags);
/** *conflict = 1 when unique index u holds a row with base's values (none NULL); *rowid = its rowid. */
int idb_vc_no_conflict(idb_vm *vm, const idb_vunique *u, idb_sql_value *base, int64_t *rowid, int *conflict);
/** sqlite3AutoincrementEnd: ok, the counters rise to what the statement took; else (a failed OR
 *  FAIL statement) they go back to what it found. */
int idb_vm_autoinc_end(idb_vm *vm, int ok);
/** SQLite's autoIncStep: an AUTOINCREMENT table's counter rises to rowid (the row may still be
 *  ignored: the value stays taken). */
int idb_vc_autoinc_step(idb_vm *vm, int c, const idb_sql_value *rowid);
/** The cursor runtime state is private to vdbe_cursor.c; these size and free it. */
size_t idb_vc_size(void);
idb_vcursor *idb_vc_at(idb_vm *vm, int c);
/** The sorter / set / list a SORTER, SET or ROWSET cursor holds. */
idb_vtemp **idb_vc_temp(idb_vm *vm, int c);
/** An idb_sql_value as a storage value (borrows its bytes). */
void idb_vc_to_val(idb_sql_value *v, idb_val *out);
/** A storage value into an idb_sql_value (copies the bytes). */
int idb_vc_from_val(const idb_val *v, idb_sql_value *out);

/* vdbe_sort.c: sorters, ephemeral sets, rowid lists, spill. */
enum { IDB_VT_SORT = 1, IDB_VT_SET, IDB_VT_LIST };
int idb_vt_new(idb_vm *vm, int mode, int nkey, const char *desc, int64_t limit, idb_vtemp **out);
void idb_vt_free(idb_vm *vm, idb_vtemp *t);
/** SORT: add (key r[k..k+nkey), payload r[p..p+npay)). */
int idb_vt_sort_add(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, const idb_sql_value *p,
                    int npay);
/** SORT: sort; *empty = no record. Then idb_vt_sort_payload / idb_vt_sort_next. */
int idb_vt_sort(idb_vm *vm, idb_vtemp *t, int *empty);
int idb_vt_sort_payload(idb_vm *vm, idb_vtemp *t, idb_sql_value *out, int npay);
int idb_vt_sort_next(idb_vm *vm, idb_vtemp *t, int *more);
/** SET: *found = r[k..k+n) is in the set; insert adds it (no-op if present). */
int idb_vt_set_found(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, int n, int *found);
int idb_vt_set_insert(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, int n);
/** SET: test and insert in one call (*found = it was there). */
int idb_vt_set_add(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, int n, int *found);
/** LIST: append a rowid; read them back in order (*done when exhausted). */
int idb_vt_list_add(idb_vm *vm, idb_vtemp *t, int64_t rowid);
int idb_vt_list_read(idb_vm *vm, idb_vtemp *t, int64_t *rowid, int *done);
/** 1 once t has moved to the spill store (tests). */
int idb_vt_spilled(const idb_vtemp *t);
/** Delete the statement's spill store (idb_vm_free calls it). */
void idb_vt_spill_drop(idb_vm *vm);
/** Remove a directory tree (spill stores, <store>/tmp at open and close). Never follows links. */
int idb_vt_rmtree(const char *path);

/* vdbe_frame.c: trigger programs (Program) and the per-program run state. */
/** Allocate the registers, cursors and aggregate state prog needs into st. @return 0 or
 *  IDB_VM_NOMEM */
int idb_vstate_alloc(const idb_vprog *prog, idb_sql_env *env, idb_vstate *st);
/** Close st's cursors and free everything it holds (the vm runs prog). */
void idb_vstate_free(idb_vm *vm, idb_vstate *st);
/** Program: start trigger program o->p4.sub (or skip it); vm->pc is where to go on. */
int idb_vframe_push(idb_vm *vm, const idb_vop *o);
/** Halt of a trigger program: back to its caller (ignore: at the RAISE(IGNORE) target). */
void idb_vframe_pop(idb_vm *vm, int ignore);
/** Free every frame still open (an error inside a trigger program). */
void idb_vframe_free_all(idb_vm *vm);

/* vdbe_fk.c: the foreign key ops. */
/** *found = 1 when row base (rowid, storage columns) has fk's parent row or a NULL key part
 *  (may_self: base is a new row of the same table, which can be its own parent). */
int idb_vfk_parent(idb_vm *vm, const idb_vfkey *fk, const idb_sql_value *base, int may_self, int *found);
/** *n = the child rows of fk that parent row base has (not_self: not base's own rowid). */
int idb_vfk_children(idb_vm *vm, const idb_vfkey *fk, const idb_sql_value *base, int not_self, int64_t *n);

/* vdbe_explain.c */
/** The program listing, one op per line ("addr opcode p1 p2 p3 p4 p5"), snprintf rules. */
size_t idb_vprog_listing(const idb_vprog *p, char *buf, size_t cap);

#endif /* IDB_SQL_VDBE_H */
