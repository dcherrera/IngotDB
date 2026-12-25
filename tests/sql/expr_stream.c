/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_stream.c
 * @brief The seeded test streams (expr_run.h): random typed tables, the statement fuzz stream
 *        the oracle and the golden test both walk, and random doubles / numeric texts for the
 *        real <-> text tests. Deterministic for a seed on every platform.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/fmt_real.h"
#include "sql/num.h"

#include "sql/expr_run.h"

static const char *const coltypes[] = {
    "INTEGER", "TEXT", "REAL", "BLOB", "NUMERIC", "", "VARCHAR(8)", "FLOAT", "INT", "BOOLEAN",
    "DATETIME", "CLOB",
};

void er_gen_table(er_rng *r, er_table *t, const er_table_sink *sink)
{
    idb_sql_value raw[ER_MAX_COLS];
    int ncols = 1 + er_below(r, 5), nrows = er_below(r, 7);

    er_table_free(t);
    er_table_init(t);
    t->ncols = ncols;
    for (int i = 0; i < ncols; i++) {
        snprintf(t->name[i], sizeof t->name[i], "%c", 'a' + i);
        snprintf(t->type[i], sizeof t->type[i], "%s",
                 coltypes[er_below(r, (int)(sizeof coltypes / sizeof coltypes[0]))]);
        t->aff[i] = idb_sql_column_affinity(t->type[i]);
    }
    if (sink && sink->schema)
        sink->schema(sink->user, t);
    for (int row = 0; row < nrows; row++) {
        for (int i = 0; i < ncols; i++) {
            idb_sql_value_init(&raw[i]);
            er_random_value(r, &raw[i]);
        }
        if (sink && sink->row)
            sink->row(sink->user, t, raw);
        er_table_add_row(t, raw);
        for (int i = 0; i < ncols; i++)
            idb_sql_value_clear(&raw[i]);
    }
    t->env.changes = nrows ? 1 : 0; /* one INSERT per row */
}

void er_fuzz_init(er_fuzz *f)
{
    memset(f, 0, sizeof *f);
    er_table_init(&f->t);
    for (int i = 0; i < 6; i++)
        idb_sql_value_init(&f->params[i]);
}

void er_fuzz_free(er_fuzz *f)
{
    er_table_free(&f->t);
    for (int i = 0; i < 6; i++)
        idb_sql_value_clear(&f->params[i]);
    er_buf_free(&f->sql);
}

void er_fuzz_next(er_fuzz *f, er_rng *r, long i, const er_table_sink *sink)
{
    if (i % 40 == 0)
        er_gen_table(r, &f->t, sink);
    f->nparams = 6;
    for (int k = 0; k < f->nparams; k++)
        er_random_value(r, &f->params[k]);
    int mode = er_below(r, 3);
    f->from_table = mode != 0;
    er_gen_select(r, f->from_table ? &f->t : NULL, f->nparams,
                  mode == 2 ? ER_GEN_AGG : ER_GEN_SCALAR, &f->sql);
}

double er_gen_double(er_rng *r)
{
    double d;
    uint64_t bits, m;

    switch (er_below(r, 6)) {
    case 0: /* any bit pattern */
        bits = er_next(r);
        memcpy(&d, &bits, 8);
        return isnan(d) ? 1.0 : d;
    case 1: /* a short decimal times a power of ten */
        m = 1 + er_next(r) % 100000; /* separate draws: argument order is unspecified */
        d = idb_sql_fp10_to_double(m, er_below(r, 40) - 20);
        break;
    case 2: /* a power of two or ten, nudged by up to 3 ulps */
        d = er_below(r, 2) ? ldexp(1.0, er_below(r, 2098) - 1074)
                           : idb_sql_fp10_to_double(1, er_below(r, 630) - 323);
        memcpy(&bits, &d, 8);
        bits += (uint64_t)(er_below(r, 7) - 3);
        memcpy(&d, &bits, 8);
        return isnan(d) ? 0.0 : (er_below(r, 2) ? d : -d);
    case 3: /* a subnormal */
        bits = er_next(r) & 0x000fffffffffffffu;
        memcpy(&d, &bits, 8);
        break;
    case 4: /* an integer-valued double near the i64 / 2^53 edges */
        m = er_next(r) >> 11;
        d = ldexp((double)m, er_below(r, 20));
        break;
    default: /* a 15-17 digit decimal */
        m = 1 + (er_next(r) >> 10);
        d = idb_sql_fp10_to_double(m, -er_below(r, 30));
        break;
    }
    return er_below(r, 2) ? d : -d;
}

int er_gen_numtext(er_rng *r, double d, char *out, int cap)
{
    char buf[64];
    int n = idb_sql_real_to_text(d, 17, buf), k = 0;

    if (er_below(r, 4) == 0)
        n = snprintf(buf, sizeof buf, "%.*g", 1 + er_below(r, 25), d);
    if (er_below(r, 3) == 0)
        out[k++] = er_below(r, 2) ? ' ' : '\t';
    if (er_below(r, 6) == 0)
        out[k++] = er_below(r, 2) ? '+' : '-';
    for (int i = 0; i < n && k < cap - 8; i++) {
        if (er_below(r, 30) == 0)
            continue; /* drop a character */
        out[k++] = buf[i];
        if (er_below(r, 40) == 0)
            out[k++] = "0123456789.eE+- x"[er_below(r, 17)];
    }
    if (er_below(r, 5) == 0)
        k += snprintf(out + k, (size_t)(cap - k), "%s",
                      er_below(r, 2) ? "e" : er_below(r, 2) ? " " : "0000000000000000000001");
    out[k] = 0;
    return k;
}
