/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_gen.c
 * @brief The generator's values, expressions, FROM items and subqueries (fz_gen.h).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * Values come from a small domain, so joins and comparisons meet, plus the spec v2 §26.4 edge
 * values: i64 min/max, +-0.0, 1e308, subnormals, empty text, text with NUL, invalid UTF-8, long
 * text, and every class in any column. Functions are the catalogued set (spec v2 §21.4) plus
 * typeof / hex / quote, which show a value's class and its real rendering.
 */
#include <stdlib.h>
#include <string.h>

#include "fz_gen.h"

static const char *const INTS[] = {"0", "1", "2", "3", "5", "-1", "10", "100", "-9223372036854775808",
                                   "9223372036854775807", "9007199254740993", "4294967296"};
static const char *const REALS[] = {"0.0", "-0.0", "1.5", "-2.5", "0.1", "1e308", "-1e308", "4.9e-324",
                                    "2.2250738585072014e-308", "2.5e-320", "3.0", "1e-05", "123456789.125"};
static const char *const TEXTS[] = {"''", "'a'", "'A'", "'abc'", "'b'", "'1'", "' 2'", "'1.5'", "'x%y'", "'a_c'",
                                    "'caf\xc3\xa9'", "'CAF\xc3\x89'", "'\xc3\x9f'", "'2026-12-25 10:30:00'",
                                    "'2026-12-25'", "'{\"a\":1,\"b\":[1,2]}'", "'[1,2,3]'", "'-0'", "' '",
                                    "CAST(X'610062' AS TEXT)", "CAST(X'C328FF61' AS TEXT)", "'1e3'", "'0x10'"};
static const char *const BLOBS[] = {"X''", "X'00'", "X'6162'", "X'FF'", "X'31'"};
static const char *const WORDS[] = {"alpha", "Alpha", "beta", "gamma", "caf\xc3\xa9", "cafe", "r\xc3\xa9sum\xc3\xa9",
                                    "uber", "\303\274ber", "k80", "the", "and", "or", "x", "\xe4\xb8\xad\xe6\x96\x87",
                                    "123", "alphabet", "delta"};

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

void fz_qname(dbuf *b, const char *name)
{
    dbuf_puts(b, "\"");
    for (const char *p = name; *p; p++) {
        if (*p == '"')
            dbuf_puts(b, "\"");
        dbuf_put(b, p, 1);
    }
    dbuf_puts(b, "\"");
}

void fz_text_words(fz_gen *g, dbuf *b)
{
    int n = 1 + fz_below(&g->r, 6);

    dbuf_puts(b, "'");
    for (int i = 0; i < n; i++)
        dbuf_printf(b, "%s%s", i ? (fz_chance(&g->r, 80) ? " " : ", ") : "", WORDS[fz_below(&g->r, N(WORDS))]);
    dbuf_puts(b, "'");
}

void fz_lit(fz_gen *g, dbuf *b)
{
    int k = fz_below(&g->r, 100);

    if (k < 8)
        dbuf_puts(b, "NULL");
    else if (k < 45)
        dbuf_puts(b, INTS[fz_below(&g->r, k < 35 ? 7 : N(INTS))]);
    else if (k < 58)
        dbuf_puts(b, REALS[fz_below(&g->r, N(REALS))]);
    else if (k < 90)
        dbuf_puts(b, TEXTS[fz_below(&g->r, k < 80 ? 10 : N(TEXTS))]);
    else if (k < 95)
        dbuf_puts(b, BLOBS[fz_below(&g->r, N(BLOBS))]);
    else if (k < 98)
        fz_text_words(g, b);
    else
        dbuf_printf(b, "'%0*d'", 300 + fz_below(&g->r, 400), 7); /* long text */
}

/* A value for column c: its affinity's class most of the time, any class sometimes. */
void fz_lit_for(fz_gen *g, dbuf *b, const fz_col *c)
{
    int k = fz_below(&g->r, 100);

    if (c->pk && k >= 10) { /* a key: small values (a rowid at i64 max makes SQLite pick a random next one) */
        if (k < 80 || c->aff == FZ_AFF_INTEGER)
            dbuf_puts(b, INTS[fz_below(&g->r, 7)]);
        else
            dbuf_puts(b, TEXTS[fz_below(&g->r, 10)]);
        return;
    }
    if (c->notnull ? k < 2 : k < 10)
        dbuf_puts(b, "NULL");
    else if (k < 35)
        fz_lit(g, b);
    else if (c->aff == FZ_AFF_INTEGER || c->aff == FZ_AFF_NUMERIC) /* a rowid at i64 max: SQLite picks a random next one */
        dbuf_puts(b, INTS[fz_below(&g->r, k < 90 || c->pk ? 6 : N(INTS))]);
    else if (c->aff == FZ_AFF_REAL)
        dbuf_puts(b, REALS[fz_below(&g->r, N(REALS))]);
    else if (c->aff == FZ_AFF_TEXT && k < 60)
        fz_text_words(g, b);
    else
        dbuf_puts(b, TEXTS[fz_below(&g->r, N(TEXTS))]);
}

const char *fz_item_col(const fz_item *it, int j)
{
    return it->t ? it->t->cols[j].name : it->dcol[j];
}

static void col_of(fz_gen *g, dbuf *b, const fz_item *it)
{
    int n = it->ncol + (it->rowid ? 1 : 0);
    int j = fz_below(&g->r, n);

    dbuf_puts(b, it->alias);
    dbuf_puts(b, ".");
    if (j >= it->ncol)
        dbuf_puts(b, "rowid");
    else
        fz_qname(b, fz_item_col(it, j));
}

void fz_colref(fz_gen *g, dbuf *b, const fz_scope *sc)
{
    if (sc->outer && fz_chance(&g->r, 25))
        sc = sc->outer; /* correlated */
    if (!sc->n) {
        fz_lit(g, b);
        return;
    }
    col_of(g, b, &sc->it[fz_below(&g->r, sc->n)]);
}

static void leaf(fz_gen *g, dbuf *b, const fz_scope *sc)
{
    if (sc && sc->n && fz_chance(&g->r, 55))
        fz_colref(g, b, sc);
    else
        fz_lit(g, b);
}

static const char *const DATEFMT[] = {"'%Y-%m-%d'", "'%H:%M:%S'", "'%s'", "'%j'", "'%w'", "'%Y-%m-%dT%H:%M'",
                                      "'%d/%m %%'"};
static const char *const MODS[] = {"'+1 day'", "'-2 hours'", "'start of month'", "'start of day'", "'unixepoch'",
                                   "'+30 minutes'", "'weekday 0'", "'-1 year'"};
static const char *const PFMT[] = {"'%d'", "'%s'", "'%.2f'", "'%5.1f'", "'%x'", "'%05d'", "'%-3s|'", "'%c'",
                                   "'%d-%s'", "'%%'", "'%.0f'"};
static const char *const JPATH[] = {"'$'", "'$.a'", "'$.b[1]'", "'$[0]'", "'$.c'", "'$.b'"};
static const char *const JDOC[] = {"'{\"a\":1,\"b\":[1,2]}'", "'[1,2,3]'", "'{}'", "'[]'", "'\"s\"'", "'12'"};
static const char *const CASTS[] = {"INTEGER", "TEXT", "REAL", "NUMERIC", "BLOB"};

/* A function call: a format of e = expression, 1 = small int, f = printf format, d = date
 * format, m = date modifier, p = JSON path. */
static const char *const FUNCS[] = {
    "coalesce(e,e)", "coalesce(e,e,e)", "nullif(e,e)", "ifnull(e,e)", "substr(e,e)", "substr(e,e,e)",
    "replace(e,e,e)", "lower(e)", "upper(e)", "length(e)", "char(1)", "char(1,1)", "zeroblob(1)", "trim(e)",
    "trim(e,e)", "ltrim(e)", "round(e)", "round(e,1)", "printf(f,e)", "printf(f,e,e)", "instr(e,e)",
    "strftime(d,e)", "datetime(e)", "date(e)", "datetime(e,m)", "date(e,m)", "json_valid(e)",
    /* JSON arguments are JSON: a malformed one raises an error SQLite may never evaluate (its parser folds
     * NULL % x, it skips EXISTS's values), and Phase 13's differential covers malformed JSON */
    "json_extract(json_quote(CAST(e AS TEXT)),p)", "json_array_length(json_quote(CAST(e AS TEXT)))", "json_insert(json_quote(CAST(e AS TEXT)),p,CAST(e AS TEXT))",
    "json_extract(j,p)", "json_array_length(j)", "typeof(e)", "abs(e)", "hex(e)",
    "quote(e)", "max(e,e)", "min(e,e)", "length(CAST(e AS BLOB))",
};

static void call(fz_gen *g, dbuf *b, const fz_scope *sc, int depth)
{
    const char *f = FUNCS[fz_below(&g->r, N(FUNCS))];

    for (const char *p = f; *p; p++) {
        int prev_ok = p == f || p[-1] == '(' || p[-1] == ',' || p[-1] == ' ';
        int next_ok = p[1] == ')' || p[1] == ',' || p[1] == ' ';
        if (!prev_ok || !next_ok) {
            dbuf_put(b, p, 1);
            continue;
        }
        switch (*p) {
        case 'e': fz_expr(g, b, sc, depth - 1); break;
        case '1': dbuf_printf(b, "%d", fz_below(&g->r, 6) - 1); break;
        case 'f': dbuf_puts(b, PFMT[fz_below(&g->r, N(PFMT))]); break;
        case 'd': dbuf_puts(b, DATEFMT[fz_below(&g->r, N(DATEFMT))]); break;
        case 'm': dbuf_puts(b, MODS[fz_below(&g->r, N(MODS))]); break;
        case 'p': dbuf_puts(b, JPATH[fz_below(&g->r, N(JPATH))]); break;
        case 'j': dbuf_puts(b, JDOC[fz_below(&g->r, N(JDOC))]); break;
        default: dbuf_put(b, p, 1);
        }
    }
}

static const char *const LIKEPAT[] = {"'a%'", "'%a%'", "'_'", "'%'", "'A%'", "'%b'", "'caf\xc3\xa9'", "'1%'",
                                      "'x\\%%' ESCAPE '\\'", "'a\\_c' ESCAPE '\\'", "''"};
static const char *const GLOBPAT[] = {"'a*'", "'[a-c]*'", "'*'", "'?'", "'A*'", "'*1*'", "'[^a]*'"};
static const char *const CMP[] = {"=", "==", "<>", "!=", "<", "<=", ">", ">=", "IS", "IS NOT"};
static const char *const ARITH[] = {"+", "-", "*", "/", "%", "||"};

void fz_expr(fz_gen *g, dbuf *b, const fz_scope *sc, int depth)
{
    if (depth <= 0 || fz_chance(&g->r, 30)) {
        leaf(g, b, sc);
        return;
    }
    switch (fz_below(&g->r, 12)) {
    case 0:
    case 1:
        dbuf_puts(b, "(");
        fz_expr(g, b, sc, depth - 1);
        dbuf_printf(b, " %s ", ARITH[fz_below(&g->r, N(ARITH))]);
        fz_expr(g, b, sc, depth - 1);
        dbuf_puts(b, ")");
        break;
    case 2:
    case 3:
        call(g, b, sc, depth);
        break;
    case 4:
        dbuf_printf(b, "CAST(");
        fz_expr(g, b, sc, depth - 1);
        dbuf_printf(b, " AS %s)", CASTS[fz_below(&g->r, N(CASTS))]);
        break;
    case 5:
        dbuf_puts(b, "CASE");
        if (fz_chance(&g->r, 40)) {
            dbuf_puts(b, " ");
            fz_expr(g, b, sc, depth - 1);
            for (int i = 0, n = 1 + fz_below(&g->r, 2); i < n; i++) {
                dbuf_puts(b, " WHEN ");
                leaf(g, b, sc);
                dbuf_puts(b, " THEN ");
                fz_expr(g, b, sc, depth - 1);
            }
        } else {
            for (int i = 0, n = 1 + fz_below(&g->r, 2); i < n; i++) {
                dbuf_puts(b, " WHEN ");
                fz_cond(g, b, sc, depth - 1);
                dbuf_puts(b, " THEN ");
                fz_expr(g, b, sc, depth - 1);
            }
        }
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, " ELSE ");
            fz_expr(g, b, sc, depth - 1);
        }
        dbuf_puts(b, " END");
        break;
    case 6:
        dbuf_puts(b, fz_chance(&g->r, 70) ? "(- " : "(+ ");
        fz_expr(g, b, sc, depth - 1);
        dbuf_puts(b, ")");
        break;
    case 7:
        if (g->sub < FZ_SUB_DEPTH) {
            fz_subquery(g, b, sc, 1);
            break;
        }
        /* fall through */
    case 8:
        dbuf_puts(b, "(");
        fz_cond(g, b, sc, depth - 1); /* a truth value as a number */
        dbuf_puts(b, ")");
        break;
    default:
        leaf(g, b, sc);
    }
}

void fz_cond(fz_gen *g, dbuf *b, const fz_scope *sc, int depth)
{
    int k = depth <= 0 ? fz_below(&g->r, 3) : fz_below(&g->r, 14);

    switch (k) {
    case 0:
    case 1:
    case 2:
        fz_expr(g, b, sc, depth - 1);
        dbuf_printf(b, " %s ", CMP[fz_below(&g->r, N(CMP))]);
        fz_expr(g, b, sc, depth - 1);
        break;
    case 3:
    case 4:
        dbuf_puts(b, "(");
        fz_cond(g, b, sc, depth - 1);
        dbuf_puts(b, fz_chance(&g->r, 50) ? ") AND (" : ") OR (");
        fz_cond(g, b, sc, depth - 1);
        dbuf_puts(b, ")");
        break;
    case 5:
        dbuf_puts(b, "NOT (");
        fz_cond(g, b, sc, depth - 1);
        dbuf_puts(b, ")");
        break;
    case 6:
        fz_expr(g, b, sc, depth - 1);
        dbuf_puts(b, fz_chance(&g->r, 50) ? " IS NULL" : " IS NOT NULL");
        break;
    case 7:
        fz_expr(g, b, sc, depth - 1);
        dbuf_puts(b, fz_chance(&g->r, 20) ? " NOT BETWEEN " : " BETWEEN ");
        fz_expr(g, b, sc, depth - 1);
        dbuf_puts(b, " AND ");
        fz_expr(g, b, sc, depth - 1);
        break;
    case 8:
        fz_expr(g, b, sc, depth - 1);
        dbuf_puts(b, fz_chance(&g->r, 35) ? " NOT IN (" : " IN (");
        for (int i = 0, n = 1 + fz_below(&g->r, 4); i < n; i++) {
            if (i)
                dbuf_puts(b, ", ");
            leaf(g, b, sc);
        }
        dbuf_puts(b, ")");
        break;
    case 9:
        if (g->sub < FZ_SUB_DEPTH) {
            fz_expr(g, b, sc, depth - 1);
            dbuf_puts(b, fz_chance(&g->r, 35) ? " NOT IN " : " IN ");
            fz_subquery(g, b, sc, 0);
            break;
        }
        /* fall through */
    case 10:
        if (g->sub < FZ_SUB_DEPTH) {
            dbuf_puts(b, fz_chance(&g->r, 30) ? "NOT EXISTS " : "EXISTS ");
            fz_subquery(g, b, sc, 0);
            break;
        }
        /* fall through */
    case 11:
        fz_expr(g, b, sc, depth - 1);
        dbuf_printf(b, "%s%s", fz_chance(&g->r, 20) ? " NOT LIKE " : " LIKE ", LIKEPAT[fz_below(&g->r, N(LIKEPAT))]);
        break;
    case 12:
        fz_expr(g, b, sc, depth - 1);
        dbuf_printf(b, " GLOB %s", GLOBPAT[fz_below(&g->r, N(GLOBPAT))]);
        break;
    default:
        fz_expr(g, b, sc, depth - 1); /* any value as a truth value */
    }
}

const fz_tab *fz_pick(fz_gen *g, int kind, int write)
{
    int n = 0, pick;

    for (int i = 0; i < g->s->nt; i++)
        n += (!kind || g->s->t[i].kind == kind) && !(write && g->s->t[i].kind == FZ_VIEW);
    if (!n)
        return NULL;
    pick = fz_below(&g->r, n);
    for (int i = 0; i < g->s->nt; i++) {
        if ((!kind || g->s->t[i].kind == kind) && !(write && g->s->t[i].kind == FZ_VIEW) && pick-- == 0)
            return &g->s->t[i];
    }
    return NULL;
}

/* One FROM item into b and it (a table, view or fts table; a derived subquery sometimes). */
static void from_item(fz_gen *g, dbuf *b, fz_item *it)
{
    memset(it, 0, sizeof *it);
    snprintf(it->alias, sizeof it->alias, "a%d", ++g->seq);
    if (g->sub < FZ_SUB_DEPTH && fz_chance(&g->r, 12)) {
        fz_scope in = {0};
        dbuf sub = {0};
        g->sub++;
        fz_from(g, &sub, &in, 1);
        it->ncol = 1 + fz_below(&g->r, FZ_MAX_DCOLS - 1);
        dbuf_puts(b, "(SELECT ");
        for (int j = 0; j < it->ncol; j++) {
            snprintf(it->dcol[j], sizeof it->dcol[j], "c%d", j);
            if (j)
                dbuf_puts(b, ", ");
            fz_expr(g, b, &in, 2);
            dbuf_printf(b, " AS c%d", j);
        }
        dbuf_printf(b, " FROM %s", sub.p);
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, " WHERE ");
            fz_cond(g, b, &in, 2);
        }
        dbuf_printf(b, ") AS %s", it->alias);
        g->sub--;
        dbuf_free(&sub);
        return;
    }
    const fz_tab *t = fz_pick(g, 0, 0);
    it->t = t;
    it->ncol = t ? t->ncol : 0;
    it->rowid = t ? t->rowid : 0;
    if (t)
        fz_qname(b, t->name);
    else
        dbuf_puts(b, "(SELECT 1)");
    dbuf_printf(b, " AS %s", it->alias);
}

void fz_from(fz_gen *g, dbuf *b, fz_scope *sc, int n)
{
    sc->n = 0;
    for (int i = 0; i < n && i < FZ_MAX_ITEMS; i++) {
        int k = fz_below(&g->r, 100);
        if (i) {
            dbuf_puts(b, k < 30 ? ", " : k < 60 ? " JOIN " : k < 90 ? " LEFT JOIN " : " CROSS JOIN ");
        }
        from_item(g, b, &sc->it[sc->n]);
        sc->n++;
        if (i && k >= 30 && k < 90) { /* ON over the items so far */
            dbuf_puts(b, " ON ");
            fz_cond(g, b, sc, 2);
        }
    }
}

void fz_agg(fz_gen *g, dbuf *b, const fz_scope *sc)
{
    static const char *const AGG[] = {"count(", "count(DISTINCT ", "sum(", "avg(", "min(", "max(", "total("};
    dbuf e = {0};
    int k = fz_below(&g->r, N(AGG) + 1);

    if (k == N(AGG)) {
        dbuf_puts(b, "count(*)");
        return;
    }
    fz_expr(g, &e, sc, 2);
    dbuf_printf(b, "%s%s)", AGG[k], e.p);
    dbuf_free(&e);
}

void fz_subquery(fz_gen *g, dbuf *b, const fz_scope *outer, int scalar)
{
    fz_scope in = {0};
    dbuf from = {0};

    g->sub++;
    in.outer = outer;
    fz_from(g, &from, &in, 1 + (fz_chance(&g->r, 25) ? 1 : 0));
    dbuf_puts(b, "(SELECT ");
    if (scalar && (fz_chance(&g->r, 60) || !(in.n == 1 && in.it[0].rowid))) {
        fz_agg(g, b, &in); /* one row always */
        dbuf_printf(b, " FROM %s", from.p);
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, " WHERE ");
            fz_cond(g, b, &in, 2);
        }
    } else {
        dbuf e = {0};
        fz_expr(g, &e, &in, 2);
        dbuf_printf(b, "%s FROM %s", e.p, from.p);
        if (fz_chance(&g->r, 60)) {
            dbuf_puts(b, " WHERE ");
            fz_cond(g, b, &in, 2);
        }
        if (scalar) /* at most one row, and which one is fixed */
            dbuf_printf(b, " ORDER BY %s, %s.rowid LIMIT 1", e.p, in.it[0].alias);
        dbuf_free(&e);
    }
    dbuf_puts(b, ")");
    g->sub--;
    dbuf_free(&from);
}
