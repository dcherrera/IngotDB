/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_gen.c
 * @brief Random SQL expressions for the expression differential (expr_run.h): every 12a
 *        operator and function over edge literals, parameters and table columns, nested to
 *        depth 4, with a few wrong arities, unknown names and odd spellings for the error paths.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * Compound sub-expressions are parenthesised (precedence is the parser's, tested in Phase 11).
 * random() and randomblob() appear only under typeof() / length(); zeroblob() only with a small
 * literal size.
 */
#include <string.h>

#include "sql/expr_run.h"

static const char *const literals[] = {
    "0", "1", "-1", "2", "7", "-7", "10", "255", "2147483647", "2147483648", "-2147483648",
    "9223372036854775807", "-9223372036854775808", "9223372036854775808", "0x0", "0x10",
    "0x7FFFFFFFFFFFFFFF", "0xFFFFFFFFFFFFFFFF", "1_000", "0.0", "-0.0", "0.5", "1.5", "-2.5",
    "3.14159", "1e308", "-1e308", "1e309", "5e-324", "2.2250738585072014e-308", "1e-5", "1e15",
    "1e16", "1e17", "123456789012345678", "4503599627370496.5", "0.1", "1.0", "100.0", "49.47",
    "NULL", "TRUE", "FALSE", "true", "''", "' '", "'0'", "'1'", "'-1'", "'1.0'", "'1e3'",
    "' 12 '", "'12abc'", "'abc'", "'ABC'", "'aBc'", "'0x10'", "'9223372036854775807'",
    "'9223372036854775808'", "'-9223372036854775809'", "'1.7976931348623157e308'",
    "'\xc3\x84'", "'\xc3\xa4'", "'%'", "'_'", "'a%'", "'%b%'", "'a_c'", "'[a-c]*'", "'*'", "'?'",
    "'\\'", "'a''b'", "X''", "X'00'", "X'313233'", "X'FF'", "X'C3A4'", "\"dq\"", "'.5'", "'5.'",
    "'+7'", "' -3.0e2 '",
};
#define N_LITERALS (int)(sizeof literals / sizeof literals[0])

static const char *const binops[] = {
    "+", "-", "*", "/", "%", "||", "&", "|", "<<", ">>", "=", "==", "!=", "<>", "<", "<=", ">",
    ">=", "IS", "IS NOT", "AND", "OR",
};
#define N_BINOPS (int)(sizeof binops / sizeof binops[0])

static const char *const types[] = {
    "INTEGER", "INT", "TEXT", "REAL", "NUMERIC", "BLOB", "", "VARCHAR(10)", "FLOATING POINT",
    "DOUBLE", "BOOLEAN", "CHARINT", "BLOBTEXT", "xyz", "DATE",
};
#define N_TYPES (int)(sizeof types / sizeof types[0])

typedef struct {
    const char *name;
    int min, max;
} fn_shape;

static const fn_shape scalars[] = {
    {"abs", 1, 1}, {"length", 1, 1}, {"octet_length", 1, 1}, {"typeof", 1, 1}, {"lower", 1, 1},
    {"upper", 1, 1}, {"hex", 1, 1}, {"unhex", 1, 2}, {"quote", 1, 1}, {"unicode", 1, 1},
    {"char", 0, 3}, {"instr", 2, 2}, {"substr", 2, 3}, {"substring", 2, 3}, {"replace", 3, 3},
    {"trim", 1, 2}, {"ltrim", 1, 2}, {"rtrim", 1, 2}, {"round", 1, 2}, {"sign", 1, 1},
    {"nullif", 2, 2}, {"coalesce", 2, 4}, {"ifnull", 2, 2}, {"iif", 2, 5}, {"if", 3, 3},
    {"likely", 1, 1}, {"unlikely", 1, 1}, {"max", 2, 3}, {"min", 2, 3}, {"concat", 1, 3},
    {"concat_ws", 2, 4}, {"like", 2, 3}, {"glob", 2, 2},
};
#define N_SCALARS (int)(sizeof scalars / sizeof scalars[0])

static const fn_shape aggs[] = {
    {"count", 1, 1}, {"sum", 1, 1}, {"total", 1, 1}, {"avg", 1, 1}, {"min", 1, 1},
    {"max", 1, 1}, {"group_concat", 1, 2},
};
#define N_AGGS (int)(sizeof aggs / sizeof aggs[0])

typedef struct {
    er_rng *r;
    const er_table *t;
    int nparams;
    er_buf *out;
} gen;

static void put(gen *g, const char *z)
{
    er_buf_add(g->out, z, strlen(z));
}

static void expr(gen *g, int depth);

static void leaf(gen *g)
{
    int k = er_below(g->r, 10);

    if (g->t && g->t->ncols && k < 4) {
        int c = er_below(g->r, g->t->ncols);
        if (er_below(g->r, 8) == 0)
            er_buf_printf(g->out, "t.%s", g->t->name[c]);
        else
            put(g, g->t->name[c]);
    } else if (g->nparams && k < 6) {
        er_buf_printf(g->out, "?%d", 1 + er_below(g->r, g->nparams));
    } else {
        put(g, literals[er_below(g->r, N_LITERALS)]);
    }
}

static void args(gen *g, int n, int depth)
{
    put(g, "(");
    for (int i = 0; i < n; i++) {
        if (i)
            put(g, ", ");
        expr(g, depth);
    }
    put(g, ")");
}

static void call(gen *g, const fn_shape *f, int depth)
{
    int n = f->min + er_below(g->r, f->max - f->min + 1);

    if (er_below(g->r, 60) == 0)
        n = f->max + 1; /* wrong arity */
    if (strcmp(f->name, "likely") == 0 && er_below(g->r, 3) == 0) {
        put(g, "likelihood(");
        expr(g, depth);
        put(g, er_below(g->r, 4) ? ", 0.5)" : ", 1)");
        return;
    }
    put(g, f->name);
    args(g, n, depth);
}

static void special(gen *g, int depth)
{
    switch (er_below(g->r, 9)) {
    case 0:
        put(g, er_below(g->r, 2) ? "typeof(random())" : "length(randomblob(");
        if (g->out->z[g->out->n - 1] == '(') {
            expr(g, 0);
            put(g, "))");
        }
        break;
    case 1:
        er_buf_printf(g->out, "zeroblob(%d)", er_below(g->r, 5));
        break;
    case 2:
        put(g, er_below(g->r, 3) ? "last_insert_rowid()" : er_below(g->r, 2) ? "changes()" : "total_changes()");
        break;
    case 3:
        put(g, er_below(g->r, 2) ? "nosuch(" : "Abs(");
        expr(g, depth);
        put(g, ")");
        break;
    case 4:
        put(g, "(");
        expr(g, depth);
        put(g, er_below(g->r, 2) ? " IS TRUE)" : er_below(g->r, 2) ? " IS NOT FALSE)" : " IS FALSE)");
        break;
    case 5:
        put(g, "(");
        expr(g, depth);
        put(g, er_below(g->r, 3) ? " ISNULL)" : er_below(g->r, 2) ? " NOTNULL)" : " IS NOT NULL)");
        break;
    case 6: {
        int cp = er_below(g->r, 0x110000); /* separate draws: argument order is unspecified */
        int ascii = 32 + er_below(g->r, 95);
        er_buf_printf(g->out, "char(%d, %d)", cp, ascii);
        break;
    }
    case 7:
        put(g, "(");
        expr(g, depth);
        put(g, " IN ())");
        break;
    default:
        put(g, "(- ");
        expr(g, depth);
        put(g, ")");
        break;
    }
}

static void compound(gen *g, int depth)
{
    int k = er_below(g->r, 20);

    if (k < 6) {
        put(g, "(");
        expr(g, depth);
        er_buf_printf(g->out, " %s ", binops[er_below(g->r, N_BINOPS)]);
        expr(g, depth);
        put(g, ")");
    } else if (k < 8) {
        static const char *const un[] = {"-", "+", "~", "NOT "};
        er_buf_printf(g->out, "(%s", un[er_below(g->r, 4)]);
        expr(g, depth);
        put(g, ")");
    } else if (k < 12) {
        call(g, &scalars[er_below(g->r, N_SCALARS)], depth);
    } else if (k == 12) {
        put(g, "CAST(");
        expr(g, depth);
        er_buf_printf(g->out, " AS %s)", types[er_below(g->r, N_TYPES)]);
    } else if (k == 13) {
        put(g, "(");
        expr(g, depth);
        put(g, er_below(g->r, 3) ? " LIKE " : er_below(g->r, 2) ? " NOT LIKE " : " GLOB ");
        expr(g, depth);
        if (er_below(g->r, 4) == 0) {
            put(g, " ESCAPE ");
            expr(g, depth);
        }
        put(g, ")");
    } else if (k == 14) {
        put(g, "(");
        expr(g, depth);
        put(g, er_below(g->r, 3) ? " BETWEEN " : " NOT BETWEEN ");
        expr(g, depth);
        put(g, " AND ");
        expr(g, depth);
        put(g, ")");
    } else if (k == 15) {
        put(g, "(");
        expr(g, depth);
        put(g, er_below(g->r, 3) ? " IN " : " NOT IN ");
        args(g, 1 + er_below(g->r, 4), depth);
        put(g, ")");
    } else if (k == 16) {
        int n = 1 + er_below(g->r, 3), base = er_below(g->r, 2);
        put(g, "CASE ");
        if (base) {
            expr(g, depth);
            put(g, " ");
        }
        for (int i = 0; i < n; i++) {
            put(g, "WHEN ");
            expr(g, depth);
            put(g, " THEN ");
            expr(g, depth);
            put(g, " ");
        }
        if (er_below(g->r, 2)) {
            put(g, "ELSE ");
            expr(g, depth);
            put(g, " ");
        }
        put(g, "END");
    } else {
        special(g, depth);
    }
}

static void expr(gen *g, int depth)
{
    if (depth <= 0 || er_below(g->r, 3) == 0)
        leaf(g);
    else
        compound(g, depth - 1);
}

static void agg_expr(gen *g)
{
    int k = er_below(g->r, 10);

    if (k == 0) {
        put(g, "count(*)");
    } else if (k < 8) {
        const fn_shape *f = &aggs[er_below(g->r, N_AGGS)];
        int n = f->min + er_below(g->r, f->max - f->min + 1);
        er_buf_printf(g->out, "%s(%s", f->name, er_below(g->r, 5) == 0 ? "DISTINCT " : "");
        for (int i = 0; i < n; i++) {
            if (i)
                put(g, ", ");
            expr(g, 2);
        }
        put(g, ")");
    } else {
        put(g, "(");
        agg_expr(g);
        er_buf_printf(g->out, " %s ", binops[er_below(g->r, N_BINOPS)]);
        if (er_below(g->r, 2))
            agg_expr(g);
        else
            put(g, literals[er_below(g->r, N_LITERALS)]);
        put(g, ")");
    }
}

void er_gen_select(er_rng *r, const er_table *t, int nparams, int mode, er_buf *out)
{
    gen g = {r, t, nparams, out};
    int ncols = 1 + er_below(r, 2);

    er_buf_reset(out);
    put(&g, "SELECT ");
    for (int i = 0; i < ncols; i++) {
        if (i)
            put(&g, ", ");
        if (mode == ER_GEN_AGG)
            agg_expr(&g);
        else
            expr(&g, 4);
    }
    if (t)
        put(&g, " FROM t");
}
