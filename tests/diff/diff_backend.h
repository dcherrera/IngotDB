/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_backend.h
 * @brief The backend vtable the differential runner replays a corpus through, the value type
 *        it compares, and the backends that exist (the SQLite oracle and its perturbations).
 *
 * @status Oracle, the ten red-proof perturbations, and the ingotdb / ingotdb-planoff backends
 *         (the Phase 14b engine, with a SQLite shadow for what it does not run yet).
 * @issues None
 * @todo None
 *
 * Every call mirrors the SQLite C API the stores use, with SQLite's result codes (0 OK, 100 ROW,
 * 101 DONE, primary error codes 1-28 and their extended forms), so a corpus recorded from
 * sqlite3_* calls replays one event per call on any backend. A backend owns its connections and
 * statements; values it returns stay valid until the next step/reset/finalize of that statement.
 */
#ifndef DIFF_BACKEND_H
#define DIFF_BACKEND_H

#include <stddef.h>
#include <stdint.h>

/* SQLite's storage classes and the result codes the runner looks at. */
enum { DV_INT = 1, DV_REAL = 2, DV_TEXT = 3, DV_BLOB = 4, DV_NULL = 5 };
enum { DRC_OK = 0, DRC_ERROR = 1, DRC_CONSTRAINT = 19, DRC_MISUSE = 21, DRC_ROW = 100,
       DRC_DONE = 101 };

/** One value. For TEXT and BLOB, p/n are the bytes (TEXT carries a NUL at p[n] too). */
typedef struct {
    int cls;
    int64_t i;
    double r;
    const char *p;
    size_t n;
} diff_value;

typedef struct diff_backend diff_backend;

/* Every backend's connection and statement begin with these (the backend casts to its own). */
typedef struct diff_conn { diff_backend *be; } diff_conn;
typedef struct diff_stmt { diff_conn *conn; } diff_stmt;

struct diff_backend {
    const char *name;
    void *ctx;  /* backend-private (a perturbation keeps its inner backend here) */

    int (*open)(diff_backend *be, const char *path, int flags, diff_conn **out);
    /* v2 = 0: SQLite's close() (BUSY while statements are live; the connection stays open);
     * v2 = 1: close_v2() (the close completes when the last statement is finalized). A closed
     * connection's memory stays valid until then. */
    int (*close)(diff_conn *c, int v2);
    /* Prepare the first statement of sql[0..n); *used = bytes consumed (the tail starts there). */
    int (*prepare)(diff_conn *c, const char *sql, size_t n, diff_stmt **out, size_t *used);
    int (*bind)(diff_stmt *s, int idx, const diff_value *v);
    int (*bind_index)(diff_stmt *s, const char *name);
    int (*step)(diff_stmt *s);
    int (*reset)(diff_stmt *s);
    int (*clear)(diff_stmt *s);
    int (*finalize)(diff_stmt *s);
    int (*col_count)(diff_stmt *s);
    int (*col)(diff_stmt *s, int i, diff_value *out);
    const char *(*col_name)(diff_stmt *s, int i);
    int (*readonly)(diff_stmt *s);
    int (*exec)(diff_conn *c, const char *sql);
    int64_t (*changes)(diff_conn *c);
    int64_t (*last_rowid)(diff_conn *c);
    int (*errcode)(diff_conn *c);         /* extended code of the last failed call */
    const char *(*errmsg)(diff_conn *c);
    int (*autocommit)(diff_conn *c);
    /* Canonical dump of the connection's main database: one line per schema row, table row,
     * index entry and text-index posting, each newline-terminated, into a malloc'd buffer. */
    int (*dump)(diff_conn *c, char **out, size_t *len);
    void (*destroy)(diff_backend *be);
};

/** Settings that apply to every backend of one replay. */
typedef struct {
    int64_t now_ms;      /* 'now' pinned here (unix ms); 0 = the real clock */
    int platform_darwin; /* apply macOS's DEFAULT_WAL_SYNCHRONOUS=1 (spec §31.2) */
    const char *work;    /* this backend's directory of the replay (its database copies) */
} diff_env;

/* Backend names: "sqlite", "pert-like", "pert-lower", "pert-coalesce", "pert-droplast",
 * "pert-swap", "pert-null-empty", "pert-changes", "pert-extcode", "pert-realbit",
 * "pert-reorder", "ingotdb", "ingotdb-planoff". NULL (and a message on stderr) for an unknown
 * name. */
diff_backend *diff_backend_new(const char *name, const diff_env *env);
const char *const *diff_backend_names(void);

/* The oracle (diff_be_sqlite.c). like_cs/lower_id/coalesce_first install the SQL-function
 * perturbations (spec §26.5.1) on every connection it opens. */
enum { DIFF_SQ_LIKE_CS = 1, DIFF_SQ_LOWER_ID = 2, DIFF_SQ_COALESCE_FIRST = 4 };
diff_backend *diff_be_sqlite_new(const char *name, const diff_env *env, unsigned perturb);
int diff_be_sqlite_pin_clock(int64_t now_ms);

/* The SQL engine (diff_be_ingotdb.c): plan = 1 runs every table as a full scan. */
diff_backend *diff_be_ingotdb_new(const char *name, const diff_env *env, unsigned plan);

/* The wrapper perturbations (diff_be_perturb.c) around any inner backend. */
enum { DIFF_P_DROPLAST = 1, DIFF_P_SWAP, DIFF_P_NULL_EMPTY, DIFF_P_CHANGES, DIFF_P_EXTCODE,
       DIFF_P_REALBIT, DIFF_P_REORDER };
diff_backend *diff_be_perturb_new(const char *name, diff_backend *inner, int kind);

#endif /* DIFF_BACKEND_H */
