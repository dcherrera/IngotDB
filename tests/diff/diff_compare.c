/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_compare.c
 * @brief Spec §26.3 comparison rules over replayed results (see diff_compare.h).
 *
 * @status Active
 * @issues See diff_compare.h (ORDER BY keys from a text scan, not a parse).
 * @todo None
 */
#include "diff_compare.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- statement text scan --------------------------------------------------------------- */

enum { TK_WORD = 1, TK_COMMA, TK_SEMI };

typedef struct {
    int kind;
    size_t at, len;
} top_tok;

/* Skip a string, quoted identifier or comment starting at sql[i]; returns the index after it
 * (or i when sql[i] starts none). */
static size_t skip_quoted(const char *sql, size_t i)
{
    char q = sql[i];
    if (q == '\'' || q == '"' || q == '`' || q == '[') {
        char end = q == '[' ? ']' : q;
        for (i++; sql[i]; i++) {
            if (sql[i] == end) {
                if (end != ']' && sql[i + 1] == end) {
                    i++;
                    continue;
                }
                return i + 1;
            }
        }
        return i;
    }
    if (q == '-' && sql[i + 1] == '-') {
        while (sql[i] && sql[i] != '\n')
            i++;
        return i;
    }
    if (q == '/' && sql[i + 1] == '*') {
        for (i += 2; sql[i] && !(sql[i] == '*' && sql[i + 1] == '/'); i++)
            ;
        return sql[i] ? i + 2 : i;
    }
    return i;
}

/* Depth-0 words, commas and semicolons of sql, at most max of them. */
static int scan_top(const char *sql, top_tok *t, int max)
{
    int n = 0, depth = 0;

    for (size_t i = 0; sql[i] && n < max;) {
        size_t j = skip_quoted(sql, i);
        if (j != i) {
            i = j;
            continue;
        }
        char c = sql[i];
        if (c == '(') {
            depth++;
            i++;
        } else if (c == ')') {
            depth--;
            i++;
        } else if (isalnum((unsigned char)c) || c == '_') {
            size_t s = i;
            while (isalnum((unsigned char)sql[i]) || sql[i] == '_' || sql[i] == '$')
                i++;
            if (depth == 0)
                t[n++] = (top_tok){TK_WORD, s, i - s};
        } else {
            if (depth == 0 && (c == ',' || c == ';'))
                t[n++] = (top_tok){c == ',' ? TK_COMMA : TK_SEMI, i, 1};
            i++;
        }
    }
    return n;
}

static int tok_is(const char *sql, const top_tok *t, const char *w)
{
    return t->kind == TK_WORD && t->len == strlen(w) && strncasecmp(sql + t->at, w, t->len) == 0;
}

#define MAX_TOP 4096

/* Index of the token after the last top-level ORDER BY, or -1. */
static int order_by_at(const char *sql, top_tok *t, int n)
{
    int at = -1;
    for (int i = 0; i + 1 < n; i++)
        if (tok_is(sql, &t[i], "ORDER") && tok_is(sql, &t[i + 1], "BY"))
            at = i + 2;
    return at;
}

int diff_sql_has_order_by(const char *sql)
{
    static top_tok t[MAX_TOP];
    return order_by_at(sql, t, scan_top(sql, t, MAX_TOP)) >= 0;
}

int diff_sql_has_limit(const char *sql)
{
    static top_tok t[MAX_TOP];
    int n = scan_top(sql, t, MAX_TOP);
    for (int i = 0; i < n; i++)
        if (tok_is(sql, &t[i], "LIMIT"))
            return 1;
    return 0;
}

int diff_sql_mentions(const char *sql, const char *word)
{
    size_t n = strlen(word);
    for (; *sql; sql++)
        if (strncasecmp(sql, word, n) == 0)
            return 1;
    return 0;
}

/* Lower-case, whitespace dropped, one level of identifier quotes removed. */
static void normalize(const char *p, size_t n, char *out, size_t cap)
{
    size_t o = 0;

    if (n >= 2 && ((p[0] == '"' && p[n - 1] == '"') || (p[0] == '`' && p[n - 1] == '`') ||
                   (p[0] == '[' && p[n - 1] == ']'))) {
        p++;
        n -= 2;
    }
    for (size_t i = 0; i < n && o + 1 < cap; i++)
        if (!isspace((unsigned char)p[i]))
            out[o++] = (char)tolower((unsigned char)p[i]);
    out[o] = '\0';
}

/* Column index for one ORDER BY term sql[s..e), or -1. */
static int resolve_term(const char *sql, size_t s, size_t e, const char *const *names, int ncol)
{
    char term[512], name[512];

    while (s < e && isspace((unsigned char)sql[s]))
        s++;
    while (e > s && isspace((unsigned char)sql[e - 1]))
        e--;
    if (s == e || e - s >= sizeof term)
        return -1;
    int digits = 1;
    for (size_t i = s; i < e; i++)
        digits &= isdigit((unsigned char)sql[i]) != 0;
    if (digits) {
        int k = atoi(sql + s);
        return k >= 1 && k <= ncol ? k - 1 : -1;
    }
    normalize(sql + s, e - s, term, sizeof term);
    for (int pass = 0; pass < 2; pass++) {
        for (int c = 0; c < ncol; c++) {
            if (!names[c])
                continue;
            normalize(names[c], strlen(names[c]), name, sizeof name);
            if (strcmp(term, name) == 0)
                return c;
        }
        /* second pass: a qualified name t.c matches result column c */
        char *dot = strrchr(term, '.');
        if (pass == 1 || !dot || strchr(term, '('))
            break;
        memmove(term, dot + 1, strlen(dot + 1) + 1);
    }
    return -1;
}

/* Drop trailing ASC/DESC, NULLS FIRST/LAST and COLLATE x from the term ending before token k. */
static size_t term_end(const char *sql, top_tok *t, int first, int k, size_t e)
{
    int i = k - 1;
    if (i - 1 >= first && tok_is(sql, &t[i - 1], "NULLS") &&
        (tok_is(sql, &t[i], "FIRST") || tok_is(sql, &t[i], "LAST"))) {
        e = t[i - 1].at;
        i -= 2;
    }
    if (i >= first && (tok_is(sql, &t[i], "ASC") || tok_is(sql, &t[i], "DESC"))) {
        e = t[i].at;
        i--;
    }
    if (i - 1 >= first && tok_is(sql, &t[i - 1], "COLLATE"))
        e = t[i - 1].at;
    return e;
}

int diff_sql_order_keys(const char *sql, const char *const *colnames, int ncol, int *keys,
                        int maxkeys)
{
    static top_tok t[MAX_TOP];
    int n = scan_top(sql, t, MAX_TOP);
    int at = order_by_at(sql, t, n);
    int nk = 0;

    if (at < 0)
        return -1;
    int stop = at;
    while (stop < n && t[stop].kind != TK_SEMI && !tok_is(sql, &t[stop], "LIMIT") &&
           !tok_is(sql, &t[stop], "OFFSET"))
        stop++;
    size_t clause_end = stop < n ? t[stop].at : strlen(sql);
    size_t s = t[at - 1].at + t[at - 1].len;
    int first = at;
    for (int k = at; k <= stop; k++) {
        if (k < stop && t[k].kind != TK_COMMA)
            continue;
        size_t e = k < stop ? t[k].at : clause_end;
        e = term_end(sql, t, first, k, e);
        int c = resolve_term(sql, s, e, colnames, ncol);
        if (c < 0 || nk >= maxkeys)
            return -1;
        keys[nk++] = c;
        if (k < stop) {
            s = t[k].at + 1;
            first = k + 1;
        }
    }
    return nk > 0 ? nk : -1;
}

/* ---- rows ------------------------------------------------------------------------------ */

void diff_rows_add(diff_rows *r, diff_backend *be, diff_stmt *s)
{
    int ncol = be->col_count(s);

    if (r->nrows == 0)
        r->ncol = ncol;
    if (ncol != r->ncol)
        ncol = r->ncol; /* a column-count change mid-result is caught by the count compare */
    if (r->nrows == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 16;
        diff_value **v = realloc(r->v, r->cap * (size_t)(r->ncol ? r->ncol : 1) * sizeof *v);
        if (!v)
            exit(2);
        r->v = v;
    }
    for (int c = 0; c < r->ncol; c++) {
        diff_value v;
        be->col(s, c, &v);
        r->v[r->nrows * (size_t)r->ncol + (size_t)c] = diff_value_dup(&v);
    }
    r->nrows++;
}

void diff_rows_free(diff_rows *r)
{
    for (size_t i = 0; i < r->nrows * (size_t)r->ncol; i++)
        free(r->v[i]);
    free(r->v);
    memset(r, 0, sizeof *r);
}

static const diff_value *cell(const diff_rows *r, size_t row, int c)
{
    return r->v[row * (size_t)r->ncol + (size_t)c];
}

static int row_eq(const diff_rows *a, size_t i, const diff_rows *b, size_t j, const diff_cmp_opts *o)
{
    for (int c = 0; c < a->ncol; c++) {
        const diff_value *x = cell(a, i, c), *y = cell(b, j, c);
        if (o->types_only ? x->cls != y->cls : !diff_value_eq(x, y, o->max_ulps))
            return 0;
    }
    return 1;
}

static const diff_rows *sort_rows;
static int sort_types_only;

static int row_cmp(const void *pa, const void *pb)
{
    size_t i = *(const size_t *)pa, j = *(const size_t *)pb;
    for (int c = 0; c < sort_rows->ncol; c++) {
        const diff_value *x = cell(sort_rows, i, c), *y = cell(sort_rows, j, c);
        int d = sort_types_only ? (x->cls > y->cls) - (x->cls < y->cls) : diff_value_cmp(x, y);
        if (d)
            return d;
    }
    return 0;
}

static size_t *sorted_index(const diff_rows *r, size_t from, size_t to, int types_only)
{
    size_t *ix = malloc((to - from + 1) * sizeof *ix);
    if (!ix)
        exit(2);
    for (size_t i = from; i < to; i++)
        ix[i - from] = i;
    sort_rows = r;
    sort_types_only = types_only;
    qsort(ix, to - from, sizeof *ix, row_cmp);
    return ix;
}

/* Rows [from, to) of a and b equal as multisets. */
static int multiset_eq(const diff_rows *a, const diff_rows *b, size_t from, size_t to,
                       const diff_cmp_opts *o)
{
    size_t *ia = sorted_index(a, from, to, o->types_only);
    size_t *ib = sorted_index(b, from, to, o->types_only);
    int eq = 1;
    for (size_t k = 0; eq && k < to - from; k++)
        eq = row_eq(a, ia[k], b, ib[k], o);
    free(ia);
    free(ib);
    return eq;
}

static void describe(dbuf *why, const diff_rows *a, const diff_rows *b, size_t row)
{
    dbuf_printf(why, "row %zu: a=", row + 1);
    for (int c = 0; row < a->nrows && c < a->ncol; c++) {
        dbuf_puts(why, c ? "," : "");
        diff_value_put(why, cell(a, row, c));
    }
    dbuf_puts(why, " b=");
    for (int c = 0; row < b->nrows && c < b->ncol; c++) {
        dbuf_puts(why, c ? "," : "");
        diff_value_put(why, cell(b, row, c));
    }
}

/* Two ORDER BY key values tie the way SQLite sorts them: equal, or numbers of equal value (1 and
 * 1.0, 0 and -0.0), whose rows SQLite may give in either order. */
static int key_tie(const diff_value *x, const diff_value *y, int max_ulps)
{
    if (diff_value_eq(x, y, max_ulps) || (x->cls == DV_REAL && y->cls == DV_REAL && x->r == y->r))
        return 1;
    if ((x->cls != DV_INT && x->cls != DV_REAL) || (y->cls != DV_INT && y->cls != DV_REAL) || x->cls == y->cls)
        return 0;
    const diff_value *i = x->cls == DV_INT ? x : y, *r = x->cls == DV_INT ? y : x;
    return r->r == (double)i->i && r->r >= -9223372036854775808.0 && r->r < 9223372036854775808.0 &&
           (int64_t)r->r == i->i;
}

static int keys_eq(const diff_rows *a, size_t i, const diff_rows *b, size_t j, const int *keys, int nk,
                   const diff_cmp_opts *o)
{
    for (int k = 0; k < nk; k++)
        if (!key_tie(cell(a, i, keys[k]), cell(b, j, keys[k]), o->max_ulps))
            return 0;
    return 1;
}

/* With ORDER BY: keys in order; rows that tie on every key compare as a multiset. */
static int compare_ordered(const diff_rows *a, const diff_rows *b, const diff_cmp_opts *o, dbuf *why)
{
    int keys[64];
    int nk = diff_sql_order_keys(o->sql, o->colnames, a->ncol, keys, 64);

    for (size_t i = 0; i < a->nrows; i++) {
        int same = nk > 0 ? keys_eq(a, i, b, i, keys, nk, o) : row_eq(a, i, b, i, o);
        if (!same) {
            dbuf_puts(why, nk > 0 ? "ORDER BY keys differ at " : "ordered rows differ at ");
            describe(why, a, b, i);
            return DIFF_MISMATCH;
        }
    }
    if (nk <= 0)
        return DIFF_SAME;
    for (size_t s = 0; s < a->nrows;) {
        size_t e = s + 1;
        while (e < a->nrows && keys_eq(a, s, a, e, keys, nk, o))
            e++;
        int last_cut = !o->complete && e == a->nrows;
        if (!last_cut && !multiset_eq(a, b, s, e, o)) {
            dbuf_puts(why, "rows tied on the ORDER BY keys differ near ");
            describe(why, a, b, s);
            return DIFF_MISMATCH;
        }
        s = e;
    }
    return DIFF_SAME;
}

int diff_rows_compare(const diff_rows *a, const diff_rows *b, const diff_cmp_opts *o, dbuf *why)
{
    if (a->nrows != b->nrows) {
        dbuf_printf(why, "row count %zu vs %zu", a->nrows, b->nrows);
        return DIFF_MISMATCH;
    }
    if (a->nrows && a->ncol != b->ncol) {
        dbuf_printf(why, "column count %d vs %d", a->ncol, b->ncol);
        return DIFF_MISMATCH;
    }
    if (diff_sql_has_order_by(o->sql))
        return compare_ordered(a, b, o, why);
    size_t i = 0;
    while (i < a->nrows && row_eq(a, i, b, i, o))
        i++;
    if (i == a->nrows)
        return DIFF_SAME;
    if (multiset_eq(a, b, 0, a->nrows, o) || !o->complete || diff_sql_has_limit(o->sql)) {
        dbuf_puts(why, "order differs without ORDER BY at ");
        describe(why, a, b, i);
        return DIFF_ORDERDEP;
    }
    dbuf_puts(why, "rows differ at ");
    describe(why, a, b, i);
    return DIFF_MISMATCH;
}
