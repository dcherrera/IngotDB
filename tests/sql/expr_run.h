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
 * @todo Phase 14b replaces the in-memory table with real SQL tables and the runner with the VM.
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

/** A random double for the real -> text test: random bits, decimals, powers of 2 and 10 and
 *  their neighbours, subnormals, round-trip edges. Never NaN. */
double er_gen_double(er_rng *r);
/** A random numeric-looking text (for text -> number casts), from d's rendering, mutated. */
int er_gen_numtext(er_rng *r, double d, char *out, int cap);

/* ---- JSON (Phase 13: json_gen.c, json_stream.c) ---- */

/** A random "SELECT <json call>[, typeof(<json call>)]": literals only (table 0), or also the
 *  columns of the json fixture table and its aggregates, FROM t (table 1). */
void er_gen_json_select(er_rng *r, er_buf *out, int table);
/** A random JSON document as raw bytes: text (*is_blob 0) or JSONB (1). */
void er_gen_json_doc(er_rng *r, er_buf *out, int *is_blob);
/** A random JSON path (raw text, sometimes malformed). */
void er_gen_json_path(er_rng *r, er_buf *out);

/** One json_each / json_tree scan: the document, and no root (root_kind 0), a root path (1) or
 *  a NULL root (2). */
typedef struct {
    er_buf doc, root;
    int is_blob, root_kind, recursive;
} er_each_case;

/** Scan i of the stream (the first ones are fixed cases). */
void er_each_next(er_rng *r, long i, er_each_case *c);
/** The SQL SQLite runs: every column, then json_array(value) (the value's JSON subtype). */
void er_each_sql(const er_each_case *c, er_buf *sql);
/** The bound parameters (?1, ?2); returns their count. */
int er_each_params(const er_each_case *c, idb_sql_value *params);
/** The same scan on IngotDB's cursor, canonical. */
void er_run_each_ingot(const er_each_case *c, er_buf *out);
void er_each_free(er_each_case *c);

/** FNV-1a 64 over bytes (result digests). */
uint64_t er_fnv(uint64_t h, const char *z, size_t n);

#endif /* IDB_TEST_EXPR_RUN_H */
