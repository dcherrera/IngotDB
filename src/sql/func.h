/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func.h
 * @brief SQL functions (spec v2 §21.4, v3 §32.3-§32.4): the registry the binder resolves names
 *        against, and the call context a scalar function or aggregate step/final receives (the
 *        shape of SQLite's sqlite3_context, so Phase 38's user functions plug into the same slot).
 *
 * @status Complete for 12a and 12b: the core scalars, the seven aggregates, printf/format and the
 *         date/time functions. Every other SQLite 3.54.0 built-in is listed without an
 *         implementation and refused as "unsupported: name()".
 * @issues None
 * @todo Phase 33a: math and the rest; Phase 33b: JSONB.
 */
#ifndef IDB_SQL_FUNC_H
#define IDB_SQL_FUNC_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "sql/compare.h"
#include "sql/value.h"

typedef struct idb_sql_func_ctx idb_sql_func_ctx;

typedef void (*idb_sql_func_fn)(idb_sql_func_ctx *ctx, int argc, idb_sql_value **argv);
typedef void (*idb_sql_final_fn)(idb_sql_func_ctx *ctx);

enum {
    IDB_SQL_FUNC_AGG = 1u << 0,      /* aggregate: fn = step, final = finalizer */
    IDB_SQL_FUNC_NEEDCOLL = 1u << 1, /* uses the collation of its arguments (min, max, nullif) */
    IDB_SQL_FUNC_CONST = 1u << 2,    /* same arguments, same result (may be evaluated once) */
    IDB_SQL_FUNC_COALESCE = 1u << 3, /* inline: arguments evaluated left to right, lazily */
    IDB_SQL_FUNC_IIF = 1u << 4,      /* inline: CASE WHEN a THEN b ... */
    IDB_SQL_FUNC_UNLIKELY = 1u << 5, /* inline: the first argument (likely / unlikely / likelihood) */
    IDB_SQL_FUNC_COUNT_STAR = 1u << 6 /* count() with no argument */
};

typedef struct {
    const char *name;
    int min_args, max_args;  /* max_args < 0: no upper bound */
    unsigned flags;          /* IDB_SQL_FUNC_* */
    int user;                /* per-entry constant (trim side, min or max, ...) */
    idb_sql_func_fn fn;      /* scalar body or aggregate step; NULL = not built yet */
    idb_sql_final_fn final;  /* aggregate finalizer */
} idb_sql_func_def;

/** The connection state a few functions read (last_insert_rowid(), changes(), random(), the
 *  date functions' 'now' and local time). */
typedef struct {
    int64_t last_insert_rowid;
    int64_t changes;
    int64_t total_changes;
    uint64_t (*random64)(void *user); /* NULL: a built-in generator seeded per process */
    void *random_user;
    /* 'now' as SQLite's VFS reports it (xCurrentTimeInt64): julian day * 86400000, i.e. unix ms
     * + 210866760000000; <= 0 = unavailable. NULL: the system clock. Tests pin it (spec §26.2). */
    int64_t (*now)(void *user);
    void *now_user;
    /* 'now' of the running statement, read once (spec v2 §22.7); 0 = not read yet. Whoever runs
     * a statement sets it to 0 when the statement starts (SQLite: each sqlite3_step from reset). */
    int64_t now_jdms;
    /* localtime_r for the 'localtime' / 'utc' modifiers; non-zero return = "local time
     * unavailable". NULL: the C library's localtime_r after tzset() (the TZ variable). */
    int (*localtime)(void *user, const time_t *t, struct tm *out);
    void *localtime_user;
    /* SQLITE_LIMIT_LENGTH for the strings printf(), format() and strftime() build; 0 = the
     * compiled maximum (IDB_SQL_MAX_LENGTH). */
    int64_t max_length;
    void *json_cache;                 /* the statement's JSON parse cache (json_cache.c): freed by
                                         idb_sql_json_cache_reset when the statement ends */
} idb_sql_env;

struct idb_sql_func_ctx {
    const idb_sql_func_def *def;
    idb_sql_value *result;           /* starts NULL; a function that sets nothing returns NULL */
    const idb_sql_collation *coll;   /* NEEDCOLL functions: the collation to compare with */
    idb_sql_env *env;
    void *agg;                       /* aggregate state (idb_sql_func_agg_context) */
    int rc;                          /* IDB_SQL_OK, or the error code */
    const char *errmsg;              /* text with rc: static, or errfree */
    char *errfree;                   /* malloc'ed errmsg (idb_sql_func_error_text); the caller frees */
};

/**
 * The best registry entry for name with nargs arguments (an exact arity beats a range), or NULL.
 * *name_known (if not NULL) is set to 1 when some entry has the name (so NULL means "wrong
 * number of arguments" rather than "no such function").
 */
const idb_sql_func_def *idb_sql_func_lookup(const char *name, int nargs, int *name_known);

/** Raise an error from a function (msg static). */
void idb_sql_func_error(idb_sql_func_ctx *c, int rc, const char *msg);

/** Raise an error whose text is built at run time (msg is copied; out of memory: NOMEM). */
void idb_sql_func_error_text(idb_sql_func_ctx *c, int rc, const char *msg);

/** argv's text form (idb_sql_value_text); NULL for NULL, or NULL with an out-of-memory error. */
const char *idb_sql_func_arg_text(idb_sql_func_ctx *c, idb_sql_value *v);

/** Turn a value-layer code into the function's error (TOOBIG: "string or blob too big"). */
void idb_sql_func_result_rc(idb_sql_func_ctx *c, int rc);

/** n + 1 bytes for a result (contextMalloc): NULL with TOOBIG / NOMEM set on failure. */
char *idb_sql_func_malloc(idb_sql_func_ctx *c, int64_t n);

/** An aggregate's state: n zeroed bytes on the first call with n > 0, then the same block;
 *  NULL when n == 0 and nothing was allocated (no row stepped). NULL + NOMEM error on failure. */
void *idb_sql_func_agg_context(idb_sql_func_ctx *c, size_t n);

/** Run an aggregate's finalizer and free its state (always called once per aggregate). */
void idb_sql_func_agg_finish(idb_sql_func_ctx *c);

/** The built-in pseudo-random source (SQLite's random() has no reproducible sequence). */
uint64_t idb_sql_func_random64(idb_sql_env *env);

/* Registry tables, one per function file (func_core.c, func_text.c, func_agg.c, func_json.c). */
extern const idb_sql_func_def idb_sql_func_core[];
extern const int idb_sql_func_core_count;
extern const idb_sql_func_def idb_sql_func_text[];
extern const int idb_sql_func_text_count;
extern const idb_sql_func_def idb_sql_func_agg[];
extern const int idb_sql_func_agg_count;
extern const idb_sql_func_def idb_sql_func_printf[];
/** sqlite3_vmprintf: the same engine reading C arguments (malloc'ed; NULL on NOMEM / TOOBIG). */
char *idb_sql_printf_c(const char *fmt, va_list ap);
extern const int idb_sql_func_printf_count;
extern const idb_sql_func_def idb_sql_func_date[];
extern const int idb_sql_func_date_count;
extern const idb_sql_func_def idb_sql_func_json[];
extern const int idb_sql_func_json_count;
extern const idb_sql_func_def idb_sql_func_later[];
extern const int idb_sql_func_later_count;

#endif /* IDB_SQL_FUNC_H */
