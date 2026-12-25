/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_agg.c
 * @brief The aggregate functions (spec v3 §32.4, 12a set): count(*), count, sum, total, avg,
 *        min, max, group_concat; SQLite 3.54.0's step and finalize logic, including sum's
 *        integer-overflow error and its Kahan-Babuska-Neumaier compensated REAL sum.
 *
 * @status Complete (no inverse steps: window frames are Phase 32).
 * @issues None
 * @todo None
 *
 * DISTINCT is applied by the caller (the evaluator skips values it has already stepped).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sql/func.h"
#include "sql/num.h"
#include "sql/parse.h"

typedef struct {
    double sum;   /* running REAL sum */
    double err;   /* compensation term */
    int64_t isum; /* running INTEGER sum */
    int64_t cnt;
    int approx;   /* a non-integer was summed: REAL result */
    int ovrfl;    /* integer overflow seen */
} sum_state;

static void kbn_step(volatile sum_state *p, volatile double r)
{
    volatile double s = p->sum;
    volatile double t = s + r;

    if (fabs(s) > fabs(r))
        p->err += (s - t) + r;
    else
        p->err += (r - t) + s;
    p->sum = t;
}

static void kbn_step_i64(volatile sum_state *p, int64_t v)
{
    if (v <= -4503599627370496LL || v >= 4503599627370496LL) {
        int64_t sm = v % 16384, big = v - sm;
        kbn_step(p, (double)big);
        kbn_step(p, (double)sm);
    } else {
        kbn_step(p, (double)v);
    }
}

static void kbn_init(volatile sum_state *p, int64_t v)
{
    if (v <= -4503599627370496LL || v >= 4503599627370496LL) {
        int64_t sm = v % 16384;
        p->sum = (double)(v - sm);
        p->err = (double)sm;
    } else {
        p->sum = (double)v;
        p->err = 0.0;
    }
}

static void sum_step(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    sum_state *p = idb_sql_func_agg_context(c, sizeof *p);
    int type = idb_sql_value_numeric_type(argv[0]);

    if (!p || type == IDB_SQL_NULL)
        return;
    p->cnt++;
    if (!p->approx) {
        if (type != IDB_SQL_INTEGER) {
            kbn_init(p, p->isum);
            p->approx = 1;
            kbn_step(p, idb_sql_value_double(argv[0]));
        } else {
            int64_t x = p->isum;
            if (!idb_sql_add_i64(&x, argv[0]->i)) {
                p->isum = x;
            } else {
                p->ovrfl = 1;
                kbn_init(p, p->isum);
                p->approx = 1;
                kbn_step_i64(p, argv[0]->i);
            }
        }
    } else if (type == IDB_SQL_INTEGER) {
        kbn_step_i64(p, argv[0]->i);
    } else {
        p->ovrfl = 0;
        kbn_step(p, idb_sql_value_double(argv[0]));
    }
}

static double sum_total(const sum_state *p)
{
    if (!p->approx)
        return (double)p->isum;
    return idb_sql_is_overflow(p->err) ? p->sum : p->sum + p->err;
}

static void sum_final(idb_sql_func_ctx *c)
{
    sum_state *p = c->agg;

    if (!p || p->cnt == 0)
        return;
    if (!p->approx)
        idb_sql_value_set_int(c->result, p->isum);
    else if (p->ovrfl)
        idb_sql_func_error(c, IDB_SQL_ERROR, "integer overflow");
    else
        idb_sql_value_set_real(c->result, sum_total(p));
}

static void avg_final(idb_sql_func_ctx *c)
{
    sum_state *p = c->agg;

    if (p && p->cnt > 0)
        idb_sql_value_set_real(c->result, sum_total(p) / (double)p->cnt);
}

static void total_final(idb_sql_func_ctx *c)
{
    sum_state *p = c->agg;

    idb_sql_value_set_real(c->result, p ? sum_total(p) : 0.0);
}

static void count_step(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int64_t *n = idb_sql_func_agg_context(c, sizeof *n);

    if (n && (argc == 0 || argv[0]->type != IDB_SQL_NULL))
        (*n)++;
}

static void count_final(idb_sql_func_ctx *c)
{
    int64_t *n = c->agg;

    idb_sql_value_set_int(c->result, n ? *n : 0);
}

typedef struct {
    int set;
    idb_sql_value best;
} minmax_state;

/* min (user 0) / max (user 1): the first of equal values is kept. */
static void minmax_step(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    minmax_state *p = idb_sql_func_agg_context(c, sizeof *p);

    if (!p || argv[0]->type == IDB_SQL_NULL)
        return;
    if (p->set) {
        int cmp = idb_sql_value_compare(&p->best, argv[0], c->coll);
        if ((c->def->user && cmp < 0) || (!c->def->user && cmp > 0))
            idb_sql_func_result_rc(c, idb_sql_value_copy(&p->best, argv[0]));
    } else {
        idb_sql_value_init(&p->best);
        p->set = 1;
        idb_sql_func_result_rc(c, idb_sql_value_copy(&p->best, argv[0]));
    }
}

static void minmax_final(idb_sql_func_ctx *c)
{
    minmax_state *p = c->agg;

    if (p && p->set) {
        idb_sql_value_move(c->result, &p->best);
        idb_sql_value_clear(&p->best);
    }
}

typedef struct {
    char *buf;
    int64_t n, cap;
    int started;
    int toobig;
} concat_state;

static void concat_append(idb_sql_func_ctx *c, concat_state *p, const char *z, int64_t n)
{
    if (p->toobig || n == 0)
        return;
    if (p->n + n > IDB_SQL_MAX_LENGTH) {
        p->toobig = 1;
        return;
    }
    if (p->n + n + 1 > p->cap) {
        int64_t cap = (p->n + n + 1) * 2;
        char *b = realloc(p->buf, (size_t)cap);
        if (!b) {
            idb_sql_func_result_rc(c, IDB_SQL_NOMEM);
            return;
        }
        p->buf = b;
        p->cap = cap;
    }
    memcpy(p->buf + p->n, z, (size_t)n);
    p->n += n;
}

static void group_concat_step(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    if (argv[0]->type == IDB_SQL_NULL)
        return;
    concat_state *p = idb_sql_func_agg_context(c, sizeof *p);
    if (!p)
        return;
    int first = !p->started;
    p->started = 1;
    if (argc == 1) {
        if (!first)
            concat_append(c, p, ",", 1);
    } else if (!first) {
        const char *sep = idb_sql_func_arg_text(c, argv[1]);
        if (sep)
            concat_append(c, p, sep, idb_sql_value_bytes(argv[1]));
    }
    const char *z = idb_sql_func_arg_text(c, argv[0]);
    if (z)
        concat_append(c, p, z, idb_sql_value_bytes(argv[0]));
}

static void group_concat_final(idb_sql_func_ctx *c)
{
    concat_state *p = c->agg;

    if (!p)
        return;
    if (p->toobig) {
        idb_sql_func_result_rc(c, IDB_SQL_TOOBIG);
    } else if (p->n == 0) {
        idb_sql_value_set_static(c->result, IDB_SQL_TEXT, "", 0);
    } else {
        idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, p->buf, p->n));
        p->buf = NULL;
    }
    free(p->buf);
}

#define A IDB_SQL_FUNC_AGG
const idb_sql_func_def idb_sql_func_agg[] = {
    {"count", 0, 0, A | IDB_SQL_FUNC_COUNT_STAR, 0, count_step, count_final},
    {"count", 1, 1, A, 0, count_step, count_final},
    {"sum", 1, 1, A, 0, sum_step, sum_final},
    {"total", 1, 1, A, 0, sum_step, total_final},
    {"avg", 1, 1, A, 0, sum_step, avg_final},
    {"min", 1, 1, A | IDB_SQL_FUNC_NEEDCOLL, 0, minmax_step, minmax_final},
    {"max", 1, 1, A | IDB_SQL_FUNC_NEEDCOLL, 1, minmax_step, minmax_final},
    {"group_concat", 1, 1, A, 0, group_concat_step, group_concat_final},
    {"group_concat", 2, 2, A, 0, group_concat_step, group_concat_final},
};
const int idb_sql_func_agg_count = (int)(sizeof idb_sql_func_agg / sizeof idb_sql_func_agg[0]);
