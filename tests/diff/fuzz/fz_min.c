/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_min.c
 * @brief The minimizer (spec v2 §26.4): a delta debugger over a failing case. It drops the
 *        statements before the failing one that the failure does not need (ddmin), then shrinks
 *        the failing statement itself: a parenthesized part replaced by NULL, 0 or 1, a WHERE,
 *        ORDER BY, LIMIT or select-list item dropped. A step is kept only when the case still
 *        fails at its last statement the same way (the difference's first words).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "fz.h"

typedef struct {
    const char *work;
    char sig[64];
    int left; /* case runs still allowed */
} mctx;

/* The difference's kind: its first words, up to the second space after the side's name. */
static void signature(const char *why, char *out, size_t cap)
{
    size_t n = 0;
    int spaces = 0;

    while (why[n] && n + 1 < cap && spaces < 3) {
        if (why[n] == ' ')
            spaces++;
        n++;
    }
    snprintf(out, cap, "%.*s", (int)n, why);
}

static int fails(mctx *m, const fz_case *c)
{
    fz_stats st = {0};
    dbuf why = {0};
    char sig[64];
    int at;

    if (m->left <= 0 || c->n == 0)
        return 0;
    m->left--;
    at = fz_run_case(m->work, c, &st, &why);
    signature(why.p ? why.p : "", sig, sizeof sig);
    dbuf_free(&why);
    return at == c->n - 1 && strcmp(sig, m->sig) == 0;
}

/* c without entries [from, to) of the statements before the last. */
static void without(const fz_case *c, int from, int to, fz_case *out)
{
    out->n = 0;
    for (int i = 0; i < c->n; i++) {
        if (i < from || i >= to || i == c->n - 1)
            fz_case_add(out, c->sql[i]);
    }
}

static void replace_case(fz_case *c, fz_case *by)
{
    fz_case_free(c);
    *c = *by;
    memset(by, 0, sizeof *by);
}

static void ddmin(mctx *m, fz_case *c)
{
    for (int chunk = (c->n - 1) / 2; chunk >= 1; chunk /= 2) {
        int progress = 1;
        while (progress && m->left > 0) {
            progress = 0;
            for (int from = 0; from < c->n - 1 && m->left > 0; from += chunk) {
                fz_case t = {0};
                without(c, from, from + chunk, &t);
                if (fails(m, &t)) {
                    replace_case(c, &t);
                    progress = 1;
                    break;
                }
                fz_case_free(&t);
            }
        }
    }
}

/* Where sql[at] is outside a string literal or quoted name. */
static void outside_quotes(const char *sql, unsigned char *out)
{
    char q = 0;

    for (size_t i = 0; sql[i]; i++) {
        out[i] = q == 0;
        if (q) {
            if (sql[i] == q)
                q = 0;
        } else if (sql[i] == '\'' || sql[i] == '"') {
            q = sql[i];
            out[i] = 0;
        }
    }
}

static int try_text(mctx *m, fz_case *c, const char *text)
{
    fz_case t = {0};

    for (int i = 0; i < c->n - 1; i++)
        fz_case_add(&t, c->sql[i]);
    fz_case_add(&t, text);
    if (fails(m, &t)) {
        replace_case(c, &t);
        return 1;
    }
    fz_case_free(&t);
    return 0;
}

/* The top-level keyword kw (" WHERE " ...) at depth 0 outside quotes: its offset or -1. */
static long find_kw(const char *sql, const unsigned char *out, const char *kw)
{
    int depth = 0;
    size_t n = strlen(kw);

    for (size_t i = 0; sql[i]; i++) {
        if (!out[i])
            continue;
        if (sql[i] == '(')
            depth++;
        else if (sql[i] == ')')
            depth--;
        else if (depth == 0 && strncasecmp(sql + i, kw, n) == 0)
            return (long)i;
    }
    return -1;
}

/* One shrinking step on the last statement; 1 when one was kept. */
static int shrink_once(mctx *m, fz_case *c)
{
    const char *sql = c->sql[c->n - 1];
    size_t len = strlen(sql);
    unsigned char *out = malloc(len + 1);
    dbuf t = {0};
    int kept = 0;

    if (!out)
        exit(2);
    outside_quotes(sql, out);
    /* drop a trailing clause: LIMIT, ORDER BY, HAVING, WHERE (up to the next clause) */
    static const char *const CL[] = {" LIMIT ", " ORDER BY ", " HAVING ", " WHERE ", " GROUP BY "};
    for (size_t k = 0; !kept && k < sizeof CL / sizeof CL[0]; k++) {
        long at = find_kw(sql, out, CL[k]);
        if (at < 0)
            continue;
        long end = (long)len;
        for (size_t j = 0; j < sizeof CL / sizeof CL[0]; j++) {
            long e = find_kw(sql + at + 1, out + at + 1, CL[j]);
            if (e >= 0 && at + 1 + e < end)
                end = at + 1 + e;
        }
        t.n = 0;
        dbuf_printf(&t, "%.*s%s", (int)at, sql, sql + end);
        kept = try_text(m, c, t.p);
    }
    /* replace a parenthesized part by NULL, 0 or 1 (innermost last: outer parts first) */
    for (size_t i = 0; !kept && i < len && m->left > 0; i++) {
        if (!out[i] || sql[i] != '(')
            continue;
        int depth = 0;
        size_t j = i;
        for (; j < len; j++) {
            if (!out[j])
                continue;
            depth += sql[j] == '(' ? 1 : sql[j] == ')' ? -1 : 0;
            if (depth == 0)
                break;
        }
        if (j >= len || (i > 0 && (sql[i - 1] == '_' || ((sql[i - 1] | 32) >= 'a' && (sql[i - 1] | 32) <= 'z'))))
            continue; /* a call's argument list: its arguments are parts of their own */
        static const char *const BY[] = {"NULL", "0", "1"};
        for (int b = 0; !kept && b < 3; b++) {
            t.n = 0;
            dbuf_printf(&t, "%.*s%s%s", (int)i, sql, BY[b], sql + j + 1);
            kept = try_text(m, c, t.p);
        }
    }
    /* drop a select-list item (sql is freed once a step is kept: stop there) */
    long from = kept ? -1 : find_kw(sql, out, " FROM ");
    if (!kept && from > 0 && strncasecmp(sql, "SELECT ", 7) == 0) {
        long s = 7;
        int depth = 0;
        for (long i = 7; i <= from && !kept; i++) {
            if (i < from && !out[i])
                continue;
            if (i < from && sql[i] == '(')
                depth++;
            else if (i < from && sql[i] == ')')
                depth--;
            else if (i == from || (depth == 0 && sql[i] == ',')) {
                if (s == 7 && i == from)
                    break; /* the only item */
                t.n = 0;
                if (s == 7) /* the first item: drop it and the comma after it */
                    dbuf_printf(&t, "SELECT %s", sql + i + 1 + (sql[i + 1] == ' '));
                else
                    dbuf_printf(&t, "%.*s%s", (int)(s - 1), sql, sql + i);
                kept = try_text(m, c, t.p);
                s = i + 1;
            }
        }
    }
    free(out);
    dbuf_free(&t);
    return kept;
}

void fz_minimize(const char *work, fz_case *c, int attempts)
{
    mctx m = {.work = work, .left = attempts};
    fz_stats st = {0};
    dbuf why = {0};

    if (c->n == 0)
        return;
    if (fz_run_case(work, c, &st, &why) != c->n - 1) { /* cut the case after its first difference */
        dbuf_free(&why);
        return;
    }
    signature(why.p ? why.p : "", m.sig, sizeof m.sig);
    dbuf_free(&why);
    ddmin(&m, c);
    while (m.left > 0 && shrink_once(&m, c))
        ;
    ddmin(&m, c); /* a smaller statement may need fewer of the others */
}
