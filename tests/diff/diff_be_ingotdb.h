/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_be_ingotdb.h
 * @brief Internal to the ingotdb backends (diff_be_ingotdb.c, diff_be_ingotdb_sync.c): the
 *        connection, statement and file state they share.
 *
 * @status Test tool (spec v2 §26.2).
 * @issues None
 * @todo Phase 15-19: as the engine grows, fewer statements take the shadow path.
 *
 * The backend answers every statement the SQL engine runs (src/sql/stmt.h) from IngotDB, and
 * every statement the engine refuses ("unsupported: ...", BEGIN / COMMIT / ROLLBACK and
 * PRAGMA until Phase 17, objects it cannot hold: views, virtual tables, TEMP) from a private
 * SQLite copy of the database, the shadow. The shadow runs every write too (an engine write
 * runs there first), so it always holds SQLite's state: after a shadowed write, or an engine
 * write whose outcome differs from the shadow's, the store is brought back to the shadow's
 * content (resync), or rebuilt from it when the schema moved. So every engine statement starts
 * from the state SQLite has, and the runner compares what the engine answers.
 */
#ifndef DIFF_BE_INGOTDB_H
#define DIFF_BE_INGOTDB_H

#include <stdint.h>

#include "diff_backend.h"
#include "sqlite3.h"
#include "sql/stmt.h"

typedef struct ib_file ib_file;
typedef struct ib_conn ib_conn;
typedef struct ib_stmt ib_stmt;

struct ib_file {
    char *path;          /* the shadow's file ("" / ":memory:" = per connection) */
    char store[1200];    /* the IngotDB store directory */
    int refs;
    int gen;             /* +1 per rebuild: engine statements prepared before re-prepare */
    int stale;           /* the schema moved inside a transaction: rebuild once none is open */
    ib_conn *conns;
    ib_file *next;
};

/* IDB_DIFF_SEAL: auto (the default, v1's background sealing), sync (seal after every
 * autocommit statement, logs frozen at 64 KiB: the same states, no seal thread), off.
 * IDB_DIFF_SPILL=N: every engine connection spills a statement's sorters and ephemeral tables
 * past N bytes (1 forces the spill path on every temporary; spec v2 §23.4.1). */
enum { IB_SEAL_AUTO = 0, IB_SEAL_SYNC, IB_SEAL_OFF };

typedef struct {
    unsigned plan;       /* IDB_SQL_PLAN_SCAN for ingotdb-planoff */
    int seal;            /* IB_SEAL_* */
    size_t spill;        /* IDB_DIFF_SPILL: each statement's memory budget before it spills (0 = 64 MiB) */
    uint64_t spills;     /* statements whose temporaries spilled, summed at each engine close */
    int64_t now_ms;      /* the corpus's pinned 'now' (unix ms; 0 = the real clock) */
    ib_file *files;
    int memseq;
    char workdir[1100];
    /* counts (printed at destroy) */
    long engine, shadow_unsupported, shadow_object, shadow_txn, shadow_stale, resyncs, rebuilds,
        diverged, state_diffs;
} ib_ctx;

struct ib_conn {
    diff_conn base;
    ib_file *f;
    sqlite3 *sq;         /* the shadow connection */
    idb *db;
    idb_sql_conn *c;
    ib_conn *next;       /* on f */
    ib_stmt *stmts;
    int closed, nstmt;
    int side;            /* where the last error came from: 0 engine, 1 shadow */
    int errcode;
    char errmsg[700];
};

enum { IB_ENGINE = 1, IB_SHADOW, IB_TXN };
enum { IB_BEGIN = 1, IB_COMMIT, IB_ROLLBACK };

struct ib_stmt {
    diff_stmt base;
    ib_stmt *next, *prev;
    sqlite3_stmt *sh;
    idb_sql_prep *en;
    int mode, txn, gen;
    int active;          /* this execution's side is chosen (stepped since the last reset) */
    int run_shadow;      /* this execution answers from the shadow */
    char *sql;
    size_t nsql;
    diff_value *binds;   /* every bound value (owned), for a re-prepare */
    char **owned;
    int nbinds;
    idb_sql_value tmp;   /* col() of the engine side */
};

/* diff_be_ingotdb_sync.c */
/** Open the IngotDB side of c on its file's store (the store exists). */
int ib_open_engine(ib_ctx *x, ib_conn *c);
/** Close the IngotDB side of every connection of f (engine statements are dropped first). */
void ib_close_engines(ib_file *f);
/** Build f's store from the shadow (seen through c), reopen every connection's engine side. */
int ib_rebuild(ib_ctx *x, ib_file *f, ib_conn *c);
/** Make the store's content (and AUTOINCREMENT counters) the shadow's, seen through c, inside
 *  c's transaction. A moved schema rebuilds (or marks f stale inside a transaction). */
int ib_resync(ib_ctx *x, ib_conn *c);
/** IB_SEAL_SYNC: seal c's store now (outside a transaction). */
void ib_seal_sync(ib_ctx *x, ib_conn *c);
/** The committed state compared both ways: "" when IngotDB and the shadow agree, else the first
 *  difference (malloc'ed). */
char *ib_state_diff(ib_ctx *x, ib_conn *c);

#endif /* DIFF_BE_INGOTDB_H */
