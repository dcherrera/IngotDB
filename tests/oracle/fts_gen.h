/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_gen.h
 * @brief Random rows and random MATCH queries for the text index oracles
 *        (test_fts_index_oracle.c, test_fts_sql_oracle.c): a fixed vocabulary with case,
 *        diacritic and script variants, and every FTS5 query form, valid and damaged.
 *
 * @status Test helper.
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_FTS_GEN_H
#define IDB_TEST_FTS_GEN_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t s;
} rng;

static uint64_t rnext(rng *r)
{
    r->s ^= r->s << 13;
    r->s ^= r->s >> 7;
    r->s ^= r->s << 17;
    return r->s;
}

static int rint_(rng *r, int n)
{
    return (int)(rnext(r) % (uint64_t)n);
}

static const char *const vocab[] = {
    "alpha", "Alpha", "ALPHA", "beta", "gamma", "delta", "café", "cafe", "CAFÉ", "résumé", "resume", "naïve",
    "über", "uber", "x", "k80", "gpu", "ternary", "model", "the", "a", "of", "and", "or", "not", "near",
    "中文", "123", "4x", "ǖber", "Ελλάδα", "ελλαδα", "alphabet", "alp", "be", "gam",
};
#define NVOCAB ((int)(sizeof vocab / sizeof vocab[0]))
static const char *const seps[] = {" ", " ", " ", ", ", ". ", "-", "'", " (", ") ", "\t"};
#define NSEPS ((int)(sizeof seps / sizeof seps[0]))

static void gen_text(rng *r, char *out, size_t cap)
{
    size_t n = 0;
    int words = rint_(r, 4) == 0 ? rint_(r, 28) : rint_(r, 9);

    out[0] = 0;
    for (int i = 0; i < words && n + 40 < cap; i++)
        n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? seps[rint_(r, NSEPS)] : "", vocab[rint_(r, NVOCAB)]);
}

static inline char *sdup(const char *z)
{
    size_t n = strlen(z) + 1;
    char *d = malloc(n);

    if (d)
        memcpy(d, z, n);
    return d;
}

static inline int64_t ulps(double a, double b)
{
    int64_t x, y;

    if (a == b || (isnan(a) && isnan(b)))
        return 0;
    memcpy(&x, &a, 8);
    memcpy(&y, &b, 8);
    if ((x < 0) != (y < 0))
        return INT64_MAX;
    return x > y ? x - y : y - x;
}

/* ---- the two sides' writes ---- */

static void gen_phrase(rng *r, int ncol, char *out, size_t cap)
{
    size_t n = strlen(out);
    int k = rint_(r, 10);

    (void)ncol;
    if (k < 5) {
        const char *w = vocab[rint_(r, NVOCAB)];
        if (rint_(r, 6) == 0)
            snprintf(out + n, cap - n, "%.*s*", 1 + rint_(r, 3), w);
        else if (rint_(r, 3) == 0 && w[0] && (w[0] & 0x80) == 0)
            snprintf(out + n, cap - n, "\"%s\"", w);
        else
            snprintf(out + n, cap - n, "%s", w);
    } else if (k < 8) {
        int m = 1 + rint_(r, 3);
        n += (size_t)snprintf(out + n, cap - n, "\"");
        for (int i = 0; i < m && n + 30 < cap; i++)
            n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? " " : "", vocab[rint_(r, NVOCAB)]);
        snprintf(out + n, cap - n, "\"%s", rint_(r, 5) == 0 ? "*" : "");
    } else {
        snprintf(out + n, cap - n, "%s + %s", vocab[rint_(r, NVOCAB)], vocab[rint_(r, NVOCAB)]);
    }
}

static void gen_colset(rng *r, int ncol, char *out, size_t cap)
{
    size_t n = strlen(out);
    int k = rint_(r, 5);

    if (k == 0)
        snprintf(out + n, cap - n, "c%d : ", rint_(r, ncol + 1)); /* c<ncol>: no such column */
    else if (k == 1)
        snprintf(out + n, cap - n, "-c%d:", rint_(r, ncol));
    else if (k == 2)
        snprintf(out + n, cap - n, "{c0 c%d}:", rint_(r, ncol));
    else if (k == 3)
        snprintf(out + n, cap - n, "-{c%d}: ", rint_(r, ncol));
    else
        snprintf(out + n, cap - n, "{c%d}:", rint_(r, ncol));
}

static void gen_expr(rng *r, int ncol, int depth, char *out, size_t cap)
{
    size_t n = strlen(out);
    int k = depth > 3 ? 0 : rint_(r, 12);

    if (n + 200 > cap)
        k = 0;
    switch (k) {
    case 0: case 1: case 2:
        gen_phrase(r, ncol, out, cap);
        return;
    case 3:
        snprintf(out + n, cap - n, "^");
        gen_phrase(r, ncol, out, cap);
        return;
    case 4: {
        int m = 1 + rint_(r, 3);
        strcat(out, "NEAR(");
        for (int i = 0; i < m; i++) {
            if (i)
                strcat(out, " ");
            gen_phrase(r, ncol, out, cap);
        }
        n = strlen(out);
        if (rint_(r, 2))
            snprintf(out + n, cap - n, ", %d)", rint_(r, 4) ? rint_(r, 6) : 8 + rint_(r, 6));
        else
            snprintf(out + n, cap - n, ")");
        return;
    }
    case 5:
        gen_colset(r, ncol, out, cap);
        gen_phrase(r, ncol, out, cap);
        return;
    case 6:
        gen_colset(r, ncol, out, cap);
        strcat(out, "(");
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, ")");
        return;
    case 7:
        strcat(out, "(");
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, ")");
        return;
    case 8:
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, " ");
        gen_expr(r, ncol, depth + 1, out, cap);
        return;
    default: {
        static const char *const ops[] = {" AND ", " OR ", " NOT "};
        gen_expr(r, ncol, depth + 1, out, cap);
        strcat(out, ops[rint_(r, 3)]);
        gen_expr(r, ncol, depth + 1, out, cap);
        return;
    }
    }
}

static void gen_query(rng *r, int ncol, char *out, size_t cap)
{
    static const char junk[] = "\"(){}:,+*-^ abNEAROR\x01.";

    out[0] = 0;
    switch (rint_(r, 20)) {
    case 0: /* garbage */
        for (int i = 0, m = rint_(r, 12); i < m; i++)
            out[i] = junk[rint_(r, (int)sizeof junk - 1)], out[i + 1] = 0;
        return;
    case 1:
        snprintf(out, cap, "%s", rint_(r, 2) ? "" : "\"\"");
        return;
    case 3: /* nested column filters intersect */
    case 4:
        gen_colset(r, ncol, out, cap);
        strcat(out, "(");
        gen_colset(r, ncol, out, cap);
        gen_phrase(r, ncol, out, cap);
        strcat(out, rint_(r, 2) ? " OR " : " ");
        gen_colset(r, ncol, out, cap);
        gen_phrase(r, ncol, out, cap);
        strcat(out, ")");
        return;
    case 2: /* one random byte damaged */
        gen_expr(r, ncol, 0, out, cap);
        if (out[0])
            out[rint_(r, (int)strlen(out))] = junk[rint_(r, (int)sizeof junk - 1)];
        return;
    default:
        gen_expr(r, ncol, 0, out, cap);
        return;
    }
}

#endif /* IDB_TEST_FTS_GEN_H */
