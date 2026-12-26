/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_agg.c
 * @brief Running a binder's aggregates over a group of rows (expr.h): per row, each aggregate's
 *        arguments are evaluated and stepped in slot order (SQLite's updateAccumulator), DISTINCT
 *        aggregates skip values already stepped; then every finalizer runs once.
 *
 * @status Complete for one group (no GROUP BY: Phase 15 groups rows and runs one of these each).
 * @issues DISTINCT keeps a sorted array (binary search, memmove insert): fine for test and store
 *         sizes; Phase 15's sorter / ephemeral index replaces it for large groups.
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/compare.h"
#include "sql/expr_int.h"

int idb_sql_agg_begin(idb_sql_agg_run *run, const idb_sql_binder *b, idb_sql_env *env)
{
    int n = b->naggs;

    memset(run, 0, sizeof *run);
    run->n = n;
    if (n == 0)
        return IDB_SQL_OK;
    run->ctx = calloc((size_t)n, sizeof *run->ctx);
    run->results = calloc((size_t)n, sizeof *run->results);
    run->seen = calloc((size_t)n, sizeof *run->seen);
    run->nseen = calloc((size_t)n, sizeof *run->nseen);
    run->capseen = calloc((size_t)n, sizeof *run->capseen);
    if (!run->ctx || !run->results || !run->seen || !run->nseen || !run->capseen) {
        idb_sql_agg_free(run);
        return IDB_SQL_NOMEM;
    }
    for (int i = 0; i < n; i++) {
        run->ctx[i].def = b->aggs[i]->func;
        run->ctx[i].coll = b->aggs[i]->coll;
        run->ctx[i].env = env;
        idb_sql_value_init(&run->results[i]);
    }
    return IDB_SQL_OK;
}

/* DISTINCT: 1 if v was stepped before, else remember it and return 0 (-1: out of memory). */
static int seen_before(idb_sql_agg_run *run, int slot, const idb_sql_value *v)
{
    idb_sql_value *a = run->seen[slot];
    int lo = 0, hi = run->nseen[slot];

    while (lo < hi) {
        int mid = (lo + hi) / 2, c = idb_sql_value_compare(&a[mid], v, &idb_sql_coll_binary);
        if (c == 0)
            return 1;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (run->nseen[slot] == run->capseen[slot]) {
        int cap = run->capseen[slot] ? run->capseen[slot] * 2 : 16;
        a = realloc(a, sizeof *a * (size_t)cap);
        if (!a)
            return -1;
        run->seen[slot] = a;
        run->capseen[slot] = cap;
    }
    memmove(&a[lo + 1], &a[lo], sizeof *a * (size_t)(run->nseen[slot] - lo));
    idb_sql_value_init(&a[lo]);
    run->nseen[slot]++;
    return idb_sql_value_copy(&a[lo], v) ? -1 : 0;
}

static int step_one(idb_sql_agg_run *run, int slot, const idb_sql_bx *x, idb_sql_eval *ev)
{
    idb_sql_value vals[8], *argv[8];
    int n = x->nargs, i, skip = 0;

    if (n > 8)
        return ev->rc = IDB_SQL_ERROR, ev->errmsg = "too many aggregate arguments", ev->rc;
    for (i = 0; i < n; i++) {
        argv[i] = &vals[i];
        idb_sql_value_init(&vals[i]);
        if (idb_sql_eval_expr(ev, x->args[i], &vals[i])) {
            i++;
            break;
        }
    }
    if (!ev->rc && x->distinct && n == 1) {
        skip = seen_before(run, slot, &vals[0]);
        if (skip < 0) {
            ev->rc = IDB_SQL_NOMEM;
            ev->errmsg = "out of memory";
        }
    }
    if (!ev->rc && !skip) {
        idb_sql_func_ctx *c = &run->ctx[slot];
        x->func->fn(c, n, argv);
        if (c->rc) {
            ev->rc = c->rc;
            ev->errmsg = c->errmsg;
        }
    }
    while (i-- > 0)
        idb_sql_value_clear(&vals[i]);
    return ev->rc;
}

int idb_sql_agg_step(idb_sql_agg_run *run, const idb_sql_binder *b, idb_sql_eval *ev)
{
    for (int i = 0; i < run->n && !ev->rc; i++)
        step_one(run, i, b->aggs[i], ev);
    return ev->rc;
}

int idb_sql_agg_finish(idb_sql_agg_run *run, idb_sql_eval *ev)
{
    for (int i = 0; i < run->n; i++) {
        idb_sql_func_ctx *c = &run->ctx[i];
        if (!c->def)
            continue;
        c->result = &run->results[i];
        c->rc = 0;
        idb_sql_func_agg_finish(c);
        c->def = NULL;
        if (c->rc && !ev->rc) {
            ev->rc = c->rc;
            ev->errmsg = c->errmsg;
        }
    }
    ev->agg = run->results;
    return ev->rc;
}

void idb_sql_agg_free(idb_sql_agg_run *run)
{
    for (int i = 0; i < run->n; i++) {
        if (run->ctx && run->ctx[i].def) {
            idb_sql_value scratch;
            idb_sql_value_init(&scratch);
            run->ctx[i].result = &scratch;
            idb_sql_func_agg_finish(&run->ctx[i]); /* releases the state */
            idb_sql_value_clear(&scratch);
        }
        if (run->results)
            idb_sql_value_clear(&run->results[i]);
        for (int j = 0; run->seen && run->nseen && j < run->nseen[i]; j++)
            idb_sql_value_clear(&run->seen[i][j]);
        if (run->seen)
            free(run->seen[i]);
        if (run->ctx)
            free(run->ctx[i].errfree);
    }
    free(run->ctx);
    free(run->results);
    free(run->seen);
    free(run->nseen);
    free(run->capseen);
    memset(run, 0, sizeof *run);
}
