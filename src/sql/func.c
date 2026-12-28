/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func.c
 * @brief The function registry and call context (func.h): lookup by name and arity with
 *        SQLite's match rule, errors, aggregate state, the random source, and the names of the
 *        SQLite built-ins later phases build.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sql/func.h"
#include "sql/parse.h"

static int name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if ((x >= 'A' && x <= 'Z' ? x + 32 : x) != (y >= 'A' && y <= 'Z' ? y + 32 : y))
            return 0;
    }
    return *a == *b;
}

/* SQLite's matchQuality: 0 no match, 4 exact arity, 1 a range. */
static int match_quality(const idb_sql_func_def *d, int nargs)
{
    if (nargs < d->min_args || (d->max_args >= 0 && nargs > d->max_args))
        return 0;
    return d->min_args == d->max_args ? 4 : 1;
}

static void scan(const idb_sql_func_def *t, int n, const char *name, int nargs,
                 const idb_sql_func_def **best, int *score, int *known)
{
    for (int i = 0; i < n; i++) {
        if (!name_eq(t[i].name, name))
            continue;
        *known = 1;
        int q = match_quality(&t[i], nargs);
        if (q > *score) {
            *score = q;
            *best = &t[i];
        }
    }
}

/* MATCH and the fts5 auxiliary functions: the code generator compiles them on an fts5 table
 * (codegen_fts.c); anywhere else they are SQLite's overload placeholders, which fail. */
static void fts_misuse(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    (void)argv;
    idb_sql_func_error(c, IDB_SQL_ERROR, c->def && c->def->user ? "unable to use function bm25 in the requested context"
                                                             : "unable to use function MATCH in the requested context");
}

static const idb_sql_func_def fts_funcs[] = {
    {"match", 2, 2, 0, 0, fts_misuse, NULL},
    {"bm25", 0, -1, 0, 1, fts_misuse, NULL},
};

const idb_sql_func_def *idb_sql_func_lookup(const char *name, int nargs, int *name_known)
{
    const idb_sql_func_def *best = NULL;
    int score = 0, known = 0;

    scan(idb_sql_func_core, idb_sql_func_core_count, name, nargs, &best, &score, &known);
    scan(idb_sql_func_text, idb_sql_func_text_count, name, nargs, &best, &score, &known);
    scan(idb_sql_func_agg, idb_sql_func_agg_count, name, nargs, &best, &score, &known);
    scan(idb_sql_func_printf, idb_sql_func_printf_count, name, nargs, &best, &score, &known);
    scan(idb_sql_func_date, idb_sql_func_date_count, name, nargs, &best, &score, &known);
    scan(idb_sql_func_json, idb_sql_func_json_count, name, nargs, &best, &score, &known);
    scan(fts_funcs, (int)(sizeof fts_funcs / sizeof fts_funcs[0]), name, nargs, &best, &score, &known);
    scan(idb_sql_func_later, idb_sql_func_later_count, name, nargs, &best, &score, &known);
    if (name_known)
        *name_known = known;
    return best;
}

void idb_sql_func_error(idb_sql_func_ctx *c, int rc, const char *msg)
{
    c->rc = rc;
    c->errmsg = msg;
}

void idb_sql_func_error_text(idb_sql_func_ctx *c, int rc, const char *msg)
{
    size_t n = strlen(msg);
    char *z = malloc(n + 1);

    if (!z) {
        idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
        return;
    }
    memcpy(z, msg, n + 1);
    free(c->errfree);
    c->errfree = z;
    idb_sql_func_error(c, rc, z);
}

const char *idb_sql_func_arg_text(idb_sql_func_ctx *c, idb_sql_value *v)
{
    int rc = 0;
    const char *z = idb_sql_value_text(v, &rc);

    if (rc)
        idb_sql_func_error(c, rc, "out of memory");
    return z;
}

void idb_sql_func_result_rc(idb_sql_func_ctx *c, int rc)
{
    if (rc == IDB_SQL_TOOBIG)
        idb_sql_func_error(c, rc, "string or blob too big");
    else if (rc)
        idb_sql_func_error(c, rc, "out of memory");
}

char *idb_sql_func_malloc(idb_sql_func_ctx *c, int64_t n)
{
    char *z;

    if (n >= IDB_SQL_MAX_LENGTH) { /* n + 1 > the limit, without overflowing */
        idb_sql_func_result_rc(c, IDB_SQL_TOOBIG);
        return NULL;
    }
    z = malloc((size_t)n + 1);
    if (!z)
        idb_sql_func_result_rc(c, IDB_SQL_NOMEM);
    return z;
}

void *idb_sql_func_agg_context(idb_sql_func_ctx *c, size_t n)
{
    if (!c->agg && n > 0) {
        c->agg = calloc(1, n);
        if (!c->agg)
            idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
    }
    return c->agg;
}

void idb_sql_func_agg_finish(idb_sql_func_ctx *c)
{
    if (c->def && c->def->final)
        c->def->final(c);
    free(c->agg);
    c->agg = NULL;
}

/* splitmix64 over a per-thread state seeded from the clock and an address. */
uint64_t idb_sql_func_random64(idb_sql_env *env)
{
    static _Thread_local uint64_t state;

    if (env && env->random64)
        return env->random64(env->random_user);
    if (state == 0)
        state = (uint64_t)time(NULL) * 0x9e3779b97f4a7c15u ^ (uint64_t)(uintptr_t)&state;
    uint64_t z = (state += 0x9e3779b97f4a7c15u);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}

/* SQLite 3.54.0 built-ins that later phases build (spec v3 §32.3-§32.4): known names, any arity,
 * no body, so a call is "unsupported: name()" rather than "no such function". */
#define LATER(n) {n, 0, -1, 0, 0, NULL, NULL}
const idb_sql_func_def idb_sql_func_later[] = {
    LATER("json_array_insert"), LATER("json_error_position"), LATER("json_pretty"), /* 33b */
    LATER("json_each"), LATER("json_tree"), /* table-valued: the cursor is Phase 13, FROM is 14b */
    LATER("jsonb"),
    LATER("jsonb_array"), LATER("jsonb_array_insert"), LATER("jsonb_extract"),
    LATER("jsonb_insert"), LATER("jsonb_object"), LATER("jsonb_patch"), LATER("jsonb_remove"),
    LATER("jsonb_replace"), LATER("jsonb_set"), LATER("jsonb_group_array"),
    LATER("jsonb_group_object"), LATER("jsonb_each"), LATER("jsonb_tree"),
    LATER("acos"), LATER("acosh"), LATER("asin"), LATER("asinh"), LATER("atan"),  /* 33a */
    LATER("atan2"), LATER("atanh"), LATER("ceil"), LATER("ceiling"), LATER("cos"),
    LATER("cosh"), LATER("degrees"), LATER("exp"), LATER("floor"), LATER("ln"), LATER("log"),
    LATER("log10"), LATER("log2"), LATER("mod"), LATER("pi"), LATER("pow"), LATER("power"),
    LATER("radians"), LATER("sin"), LATER("sinh"), LATER("sqrt"), LATER("tan"), LATER("tanh"),
    LATER("trunc"), LATER("unistr"), LATER("unistr_quote"), LATER("subtype"),
    LATER("sqlite_log"),
    LATER("string_agg"), LATER("median"), LATER("percentile"), LATER("percentile_cont"), /* 31 */
    LATER("percentile_disc"),
    LATER("row_number"), LATER("rank"), LATER("dense_rank"), LATER("percent_rank"), /* 32 */
    LATER("cume_dist"), LATER("ntile"), LATER("lag"), LATER("lead"), LATER("first_value"),
    LATER("last_value"), LATER("nth_value"),
    LATER("highlight"), LATER("snippet"), LATER("fts5_source_id"), /* 40 */
    LATER("fts5_locale"), LATER("fts5_get_locale"), LATER("fts5_insttoken"),
    LATER("sqlite_version"), LATER("sqlite_source_id"),                  /* 38 */
    LATER("sqlite_compileoption_get"), LATER("sqlite_compileoption_used"),
};
const int idb_sql_func_later_count = (int)(sizeof idb_sql_func_later / sizeof idb_sql_func_later[0]);
