/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_run.h
 * @brief The expression test bench (test-only): runs "SELECT <exprs> [FROM t]" on IngotDB's
 *        binder and evaluator over an in-memory typed table, writes the result in a canonical
 *        one-line form that the SQLite oracle side (expr_oracle.c) writes too, and generates
 *        random expressions (expr_gen.c) from a seed.
 *
 * @status Test tool; shared by tests/test_sql_expr.c (no SQLite) and tests/sql/expr_oracle.c.
 * @issues None
 * @todo None (expr_vm.c runs the same statements over real SQL tables through the VM)
 *
 * Canonical result: "ok" then one "[v,v,...]" per row, then " error: <msg>" if a step failed;
 * or "error@<offset>: <msg>" when the statement did not prepare. Values: n (NULL), i:<decimal>,
 * r:<16 hex digits of the IEEE bits>, t:'<text>' and b:<hex> (text bytes outside printable
 * ASCII, and ' and \, as \xHH).
 */
#ifndef IDB_TEST_EXPR_RUN_H
#define IDB_TEST_EXPR_RUN_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "sql/func.h"
#include "sql/value.h"

#define ER_MAX_COLS 16

/** A growable text buffer. */
typedef struct {
    char *z;
    size_t n, cap;
} er_buf;

void er_buf_reset(er_buf *b);
void er_buf_free(er_buf *b);
void er_buf_add(er_buf *b, const char *z, size_t n);
void er_buf_printf(er_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/** Append one value in canonical form. */
void er_buf_value(er_buf *b, const idb_sql_value *v);

/** The fixture table "t" (columns, declared types, rows stored with column affinity). */
typedef struct {
    int ncols;
    char name[ER_MAX_COLS][32];
    char type[ER_MAX_COLS][48];
    int aff[ER_MAX_COLS];
    int nrows, caprows;
    idb_sql_value *rows;   /* nrows * ncols */
    idb_sql_env env;       /* last_insert_rowid / changes / total_changes after the inserts */
} er_table;

void er_table_init(er_table *t);
void er_table_free(er_table *t);
/** Run "CREATE TABLE t(...)" and "INSERT INTO t VALUES (...), ..." statements (literal values,
 *  evaluated by IngotDB). Returns 0, or -1 with a message in err. */
int er_table_load(er_table *t, const char *sql, char *err, size_t errcap);
/** Append one row of values (copied, column affinity applied). */
int er_table_add_row(er_table *t, const idb_sql_value *vals);

/* ---- time (spec §26.2): both sides read the same clock and the same zone ---- */

/** The pinned 'now': 2026-12-25 15:04:05.678 UTC, as julian day * 86400000. */
#define ER_NOW_JDMS INT64_C(212664971045678)
/** The bench's TZ: a POSIX rule string, so no time zone database is read (same on every libc). */
#define ER_TZ "IDB6IDT,M3.2.0,M11.1.0"

/** setenv TZ=ER_TZ and tzset (each bench main calls it first). */
void er_pin_time(void);
/** 1 (the default): local time on both sides is er_localtime; 0: the C library under ER_TZ. */
extern int er_fake_zone;
/** The fake zone: UTC-5:30, and UTC-4:30 from day 69 to day 306 of the UTC year, plus (year % 4)
 *  minutes (so SQLite's 1970-2037 year mapping, which keeps year % 4, shows); it fails
 *  ('local time unavailable') for any time in December 2037 UTC. SQLite's xAltLocaltime shape
 *  is (t, tm); this one takes the env's user pointer first. */
int er_localtime(void *user, const time_t *t, struct tm *out);
/** SQLITE_LIMIT_LENGTH the runner gives its statements (0 = the default); the oracle's
 *  printf-small stream lowers it on both sides to reach the limit with small strings. */
extern int64_t er_max_length;
/** The lowered SQLITE_LIMIT_LENGTH of the limit stream. */
#define ER_SMALL_LIMIT INT64_C(4096)
/** The bench clock (ER_NOW_JDMS) and the number of times it has been read. */
int64_t er_clock(void *user);
extern long er_clock_reads;

/** Run one SELECT (no FROM, or FROM t) on IngotDB; the canonical result goes into out. */
void er_run_ingot(const char *sql, const er_table *t, const idb_sql_value *params, int nparams,
                  er_buf *out);

/** A small seeded generator (splitmix64). */
typedef struct {
    uint64_t s;
} er_rng;

uint64_t er_next(er_rng *r);
int er_below(er_rng *r, int n);

/** Edge values for parameters and table cells (spec v2 §26.4). */
int er_edge_count(void);
void er_edge_value(int i, idb_sql_value *out);
/** A random value: an edge value, or a random number / text / blob. */
void er_random_value(er_rng *r, idb_sql_value *out);

/** Generation modes. */
enum { ER_GEN_SCALAR = 0, ER_GEN_AGG = 1 };

/** A random statement "SELECT e1[, e2] [FROM t]" into out (t NULL: no FROM). */
void er_gen_select(er_rng *r, const er_table *t, int nparams, int mode, er_buf *out);

/** Called with each table the fuzz stream makes: the schema in t (no rows yet), then each raw
 *  row (before affinity) as it is added. */
typedef struct {
    void (*schema)(void *user, const er_table *t);
    void (*row)(void *user, const er_table *t, const idb_sql_value *raw);
    void *user;
} er_table_sink;

/** A random table t: 1-5 columns of random declared types, 0-6 rows of random values. */
void er_gen_table(er_rng *r, er_table *t, const er_table_sink *sink);

/* ---- the same statements through the VM (expr_vm.c, Phase 14b) ---- */

/** A store with the table t in a real SQL table, and a connection on it. */
typedef struct er_vm er_vm;

/** A VM bench in a fresh store under dir (removed by er_vm_free). NULL on failure. */
er_vm *er_vm_new(const char *dir);
void er_vm_free(er_vm *vm);
/** Run the fixture SQL (CREATE TABLE t + INSERTs) through the VM; 0 or -1 (message in err). */
int er_vm_load(er_vm *vm, const char *sql, char *err, size_t errcap);
/** A sink that mirrors each fuzz-stream table into the VM's store (a new store per table). */
er_table_sink er_vm_sink(er_vm *vm);
/** Set the connection's changes() / last_insert_rowid() state to t's (as the in-memory bench). */
void er_vm_env(er_vm *vm, const er_table *t);
/** Run one statement through the VM; the canonical result (er_run_ingot's form) into out.
 *  planner flags: 1 = IDB_SQL_PLAN_SCAN. */
void er_run_vm(er_vm *vm, const char *sql, const idb_sql_value *params, int nparams, er_buf *out);

/** The fuzz stream both the oracle and the golden test walk, statement by statement. */
typedef struct {
    er_table t;
    idb_sql_value params[6];
    int nparams;
    int from_table;     /* the statement reads t */
    er_buf sql;
} er_fuzz;

void er_fuzz_init(er_fuzz *f);
void er_fuzz_free(er_fuzz *f);
/** Statement i of the stream: every 40th starts a new table (reported to sink). */
void er_fuzz_next(er_fuzz *f, er_rng *r, long i, const er_table_sink *sink);

/** A random date/time call (Phase 12b): "SELECT f(...)" over SQLite 3.54.0's whole date surface
 *  (time values, modifiers, strftime formats, timediff), arguments as literals and parameters
 *  (params[0..*nparams), at most 6, overwritten). */
void er_gen_date(er_rng *r, er_buf *sql, idb_sql_value *params, int *nparams);
/** A random printf()/format() call: random conversions, flags, widths and precisions (literal
 *  and '*'), and random arguments as parameters. Never asks for more than a few MB. */
void er_gen_printf(er_rng *r, er_buf *sql, idb_sql_value *params, int *nparams);

/** A random double for the real -> text test: random bits, decimals, powers of 2 and 10 and
 *  their neighbours, subnormals, round-trip edges. Never NaN. */
double er_gen_double(er_rng *r);
/** A random numeric-looking text (for text -> number casts), from d's rendering, mutated. */
int er_gen_numtext(er_rng *r, double d, char *out, int cap);

/** FNV-1a 64 over bytes (result digests). */
uint64_t er_fnv(uint64_t h, const char *z, size_t n);

#endif /* IDB_TEST_EXPR_RUN_H */
