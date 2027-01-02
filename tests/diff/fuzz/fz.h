/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz.h
 * @brief The SQL grammar fuzzer (spec v2 §26.4, `idb_sqlfuzz`): what its parts share. A schema
 *        (from a .sql file or a store's corpora), a generator of random statements over it, a
 *        runner that executes each statement on the SQLite oracle and on IngotDB (planner on and
 *        off) and compares them by the §26.3 rules, the logic oracles on IngotDB alone (TLP,
 *        NoREC), and the minimizer that shrinks a failing case to a regression file.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * A case is a list of SQL statements: the schema, the data, then random statements. Every
 * statement runs on both sides; the first difference ends the case and is saved, as the
 * statements up to it, one per line (tests/diff/fuzz/regress/ holds the minimized ones).
 */
#ifndef IDB_FZ_H
#define IDB_FZ_H

#include <stdint.h>
#include <stdio.h>

#include "diff_util.h"

/* ---- random source (seeded; every case replays from its seed) ---- */

typedef struct {
    uint64_t s;
} fz_rng;

uint64_t fz_next(fz_rng *r);
int fz_below(fz_rng *r, int n);    /* 0..n-1 (0 when n <= 0) */
int fz_chance(fz_rng *r, int pct); /* true pct times in 100 */

/* ---- schema ---- */

enum { FZ_TABLE = 1, FZ_VIEW, FZ_FTS };
enum { FZ_AFF_BLOB = 0, FZ_AFF_TEXT, FZ_AFF_NUMERIC, FZ_AFF_INTEGER, FZ_AFF_REAL };

typedef struct {
    char *name;
    int aff, notnull, pk;
} fz_col;

typedef struct {
    int n;
    int col[8];
} fz_key;

typedef struct {
    char *name;
    int kind;   /* FZ_TABLE / FZ_VIEW / FZ_FTS */
    int ncol;
    fz_col *cols;
    int rowid;  /* has a rowid (tables and fts tables) */
    int nkey;   /* unique keys: the PRIMARY KEY and each UNIQUE index (ON CONFLICT targets) */
    fz_key *keys;
} fz_tab;

typedef struct {
    char *name;   /* for messages and case files */
    char **ddl;   /* the statements that make it, in order */
    int nddl;
    fz_tab *t;
    int nt;
    int fk;       /* the schema has REFERENCES: cases turn foreign_keys on half the time */
} fz_schema;

/* From a file of SQL statements; 0 or -1 (message on stderr). */
int fz_schema_load_sql(fz_schema *s, const char *path);
/* From recorded corpora (tests/diff corpus format): every CREATE / ALTER ... ADD COLUMN they
 * ran, replayed on SQLite in order; the schema is what SQLite holds at the end. */
int fz_schema_load_corpora(fz_schema *s, const char *name, char **paths, int n);
/* From a list of statements (run on SQLite in order, each must succeed). */
int fz_schema_from_ddl(fz_schema *s, const char *name, char *const *ddl, int n);
/* Write s->ddl, one statement per line, to path (a store schema for a scheduled job). */
int fz_schema_write(const fz_schema *s, const char *path);
void fz_schema_free(fz_schema *s);

/* ---- a case: statements, one per entry ---- */

typedef struct {
    char **sql;
    int n, cap;
} fz_case;

void fz_case_add(fz_case *c, const char *sql);
void fz_case_free(fz_case *c);
/* Keep the first n statements. */
void fz_case_truncate(fz_case *c, int n);
/* Read / write a case file: statements one per line (a statement may span lines until it is
 * complete), "--" lines are comments. */
int fz_case_read(fz_case *c, const char *path);
int fz_case_write(const fz_case *c, const char *path, const char *header);

/* ---- generator ---- */

typedef struct fz_gen fz_gen;

/* The parts of a plain SELECT the logic oracles rebuild: SELECT <list> FROM <from> [WHERE w]. */
typedef struct {
    dbuf list, from, where;
    int plain; /* no aggregate, DISTINCT, GROUP BY, compound, LIMIT: TLP and NoREC apply */
    void *scope; /* the FROM items (the generator's), for the predicate */
} fz_parts;

fz_gen *fz_gen_new(const fz_schema *s, uint64_t seed);
void fz_gen_free(fz_gen *g);
/* The data statements of a case (rows for every table; fts rows). */
void fz_gen_data(fz_gen *g, fz_case *c);
/* One random statement into b; parts (when not NULL) gets a plain SELECT's parts. */
void fz_gen_stmt(fz_gen *g, dbuf *b, fz_parts *parts);
/* A random condition over the FROM of parts (for TLP / NoREC). */
void fz_gen_pred(fz_gen *g, const fz_parts *parts, dbuf *b);
void fz_parts_free(fz_parts *p);

/* ---- runner: the two sides ---- */

typedef struct fz_run fz_run;

enum { FZ_SAME = 0, FZ_DIFF, FZ_REFUSED, FZ_TIE, FZ_PLAN };

typedef struct {
    long stmts, selects, writes, errors, refused, ties, plandep, planoff, tlp, norec, tlp_oracle, diffs;
} fz_stats;

/* A fresh pair of databases under work (the IngotDB store in work/<n>). */
fz_run *fz_run_open(const char *work, fz_stats *st);
void fz_run_close(fz_run *r);
/* Run sql on both sides and compare; why gets a line on FZ_DIFF / FZ_REFUSED. */
int fz_run_stmt(fz_run *r, const char *sql, dbuf *why);
/* SQLite ran the last fz_run_stmt statement without an error. */
int fz_run_last_ok(const fz_run *r);
/* Prepare sql on both sides (no step): FZ_SAME (both prepare, or both fail with one message),
 * FZ_DIFF, or FZ_REFUSED. */
int fz_run_prepare(fz_run *r, const char *sql, dbuf *why);
/* The logic oracles for a plain SELECT: FZ_SAME, or FZ_DIFF with the statement that shows the
 * difference against SQLite in repro (the TLP / NoREC part that differs). */
int fz_run_tlp(fz_run *r, const fz_parts *p, const char *pred, dbuf *repro, dbuf *why);
int fz_run_norec(fz_run *r, const fz_parts *p, const char *pred, dbuf *repro, dbuf *why);
/* Run a whole case: index of the first statement that differs (why filled), -1 when none, or
 * -2 when a statement is refused (why filled). */
int fz_run_case(const char *work, const fz_case *c, fz_stats *st, dbuf *why);

/* ---- minimizer ---- */

/* Shrink c (its last statement differs) in place: drop statements, shrink the last one, drop
 * VALUES rows. attempts bounds the case runs. */
void fz_minimize(const char *work, fz_case *c, int attempts);

/* ---- small helpers ---- */

/* Remove the directory tree at path (only under the fuzzer's work root; refuses anything else). */
void fz_rmtree(const char *root, const char *path);
/* mkdir -p (no shell). */
int fz_mkdirs(const char *path);
/* A statement is a SELECT (or WITH ... SELECT) by its first keyword. */
int fz_is_query(const char *sql);

#endif /* IDB_FZ_H */
