/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_gen.c
 * @brief Random JSON for the Phase 13 differential (test-only): JSON text with every JSON5
 *        extension SQLite accepts and near-misses it rejects, hand-built JSONB blobs (minimal
 *        and padded headers, some corrupted), paths (good and malformed), and statements calling
 *        every JSON function with them, nested so JSON-subtype values flow between calls.
 *
 * @status Test tool; shared by tests/test_sql_expr.c (digests) and tests/sql/expr_oracle.c.
 * @issues None
 * @todo None
 */
#include <stdio.h>
#include <string.h>

#include "sql/expr_run.h"

typedef struct {
    er_rng *r;
    er_buf *o;
    int json5;
} jg;

static int use_cols; /* the statement reads the json fixture table t(j, b, k, n, p) */

static int pick(jg *g, int n)
{
    return er_below(g->r, n);
}

static void put(jg *g, const char *z)
{
    er_buf_add(g->o, z, strlen(z));
}

static const char *const keys[] = {"a", "b", "c", "a b", "\xc3\xa9", "", "k\\\"q", "0", "$x",
                                   "_y", "a\\u0062", "\\u00e9"};
#define NKEYS ((int)(sizeof keys / sizeof keys[0]))

static void space(jg *g)
{
    static const char *const sp[] = {" ", "\t", "\n", "\r", "  "};
    static const char *const sp5[] = {"/* c */", "// c\n", "\v", "\f", "\xc2\xa0",
                                      "\xe2\x80\xa8", "\xef\xbb\xbf", "/*", "//"};
    if (pick(g, 4))
        return;
    if (g->json5 && pick(g, 3) == 0)
        put(g, sp5[pick(g, 9)]);
    else
        put(g, sp[pick(g, 5)]);
}

static void number(jg *g)
{
    static const char *const nums[] = {
        "0", "-0", "1", "-1", "12", "1.5", "-2.25", "1e3", "1E-2", "2.5e+10", "0.1",
        "9223372036854775807", "9223372036854775808", "-9223372036854775808",
        "-9223372036854775809", "123456789012345678901234567890", "1e308", "1e309", "4.9e-324",
        "0.30000000000000004", "1.0e+100", "100000000000000000000"};
    static const char *const nums5[] = {
        "0x1F", "-0x10", "0XfF", "0xFFFFFFFFFFFFFFFF", "0x8000000000000000",
        "0x10000000000000000", ".5", "5.", "-.5", "+1", "+0.5", "Infinity", "-Infinity", "NaN",
        "inf", "-inf", "+Inf", "QNaN", "SNaN", "infinity", "1.e5", "-5."};
    static const char *const bad[] = {"01", "-", "1e", "--1", "1.2.3", "1e5e5", "0x", "-01", ".",
                                      "+", "1ee", "1e+", "Infinit", "nan1", "0x1g"};
    int k = pick(g, 20);
    if (k < 14)
        put(g, nums[pick(g, (int)(sizeof nums / sizeof nums[0]))]);
    else if (k < 19 && g->json5)
        put(g, nums5[pick(g, (int)(sizeof nums5 / sizeof nums5[0]))]);
    else
        put(g, bad[pick(g, (int)(sizeof bad / sizeof bad[0]))]);
}

static void string(jg *g, int key)
{
    static const char *const parts[] = {
        "a", "b", "xyz", " ", "\xc3\xa9", "\xf0\x9f\x98\x80", "\\\"", "\\\\", "\\/", "\\b",
        "\\f", "\\n", "\\r", "\\t", "\\u0041", "\\u00e9", "\\ud83d\\ude00", "\\ud800", "\\udc00x",
        "@", ",", "[", "{", ":"};
    static const char *const parts5[] = {"\\x41", "\\v", "\\0", "\\'", "\\\n", "\\\r\n",
                                         "\\\xe2\x80\xa8", "\x01", "\t", "\"", "\\01"};
    static const char *const bad[] = {"\\q", "\\u12", "\\x4", "\\", "\\u00g0"};
    char delim = g->json5 && pick(g, 6) == 0 ? '\'' : '"';
    int n = pick(g, 5);

    er_buf_add(g->o, &delim, 1);
    if (key && pick(g, 2)) {
        put(g, keys[pick(g, NKEYS)]);
    } else {
        for (int i = 0; i < n; i++) {
            int k = pick(g, 20);
            if (k < 16)
                put(g, parts[pick(g, (int)(sizeof parts / sizeof parts[0]))]);
            else if (k < 19 && g->json5)
                put(g, parts5[pick(g, (int)(sizeof parts5 / sizeof parts5[0]))]);
            else if (k == 19 && pick(g, 4) == 0)
                put(g, bad[pick(g, (int)(sizeof bad / sizeof bad[0]))]);
        }
    }
    if (delim == '\'' && pick(g, 2))
        put(g, "\"");
    er_buf_add(g->o, &delim, 1);
}

static void value(jg *g, int depth);

static void container(jg *g, int depth, int obj)
{
    int n = pick(g, 4);

    put(g, obj ? "{" : "[");
    for (int i = 0; i < n; i++) {
        if (i)
            put(g, ",");
        space(g);
        if (obj) {
            if (g->json5 && pick(g, 4) == 0) {
                static const char *const ids[] = {"a", "$x", "_b", "\\u0061b", "ab1", "\xc3\xa9"};
                put(g, ids[pick(g, 6)]);
            } else {
                string(g, 1);
            }
            space(g);
            put(g, ":");
            space(g);
        }
        value(g, depth + 1);
        space(g);
    }
    if (g->json5 && n && pick(g, 5) == 0)
        put(g, ",");
    put(g, obj ? "}" : "]");
}

static void value(jg *g, int depth)
{
    int k = pick(g, depth >= 3 ? 7 : 10);

    if (k < 2)
        number(g);
    else if (k < 4)
        string(g, 0);
    else if (k < 7)
        put(g, pick(g, 16) ? (const char *const[]){"true", "false", "null"}[pick(g, 3)]
                          : (const char *const[]){"nul", "True", "nulls", "fals"}[pick(g, 4)]);
    else
        container(g, depth, k >= 9);
}

/* The raw JSON text of a document into t (possibly mutated, or a deep nest). */
static void doc_raw(er_rng *r, er_buf *tp)
{
    er_buf t = *tp;
    jg g = {r, &t, er_below(r, 3) != 0};

    if (er_below(r, 150) == 0) { /* depth near SQLite's 1000 limit */
        int n = 997 + er_below(r, 6), obj = er_below(r, 2);
        for (int i = 0; i < n; i++)
            er_buf_add(&t, obj ? "{\"a\":" : "[", obj ? 5 : 1);
        er_buf_add(&t, "1", 1);
        for (int i = 0; i < n; i++)
            er_buf_add(&t, obj ? "}" : "]", 1);
    } else {
        space(&g);
        value(&g, 0);
        space(&g);
        if (er_below(r, 9) == 0 && t.n > 0) { /* one byte inserted, deleted or replaced */
            static const char ch[] = "[]{}\",:'\\ x0-.e/\x80";
            size_t at = (size_t)er_below(r, (int)t.n);
            int op = er_below(r, 3);
            char c = ch[er_below(r, (int)sizeof ch - 1)];
            if (op == 0) {
                er_buf_add(&t, " ", 1);
                memmove(t.z + at + 1, t.z + at, t.n - at - 1);
                t.z[at] = c;
            } else if (op == 1) {
                memmove(t.z + at, t.z + at + 1, t.n - at - 1);
                t.n--;
            } else {
                t.z[at] = c;
            }
        }
    }
    *tp = t;
}

static void doc_text(er_rng *r, er_buf *o)
{
    er_buf t = {0};

    doc_raw(r, &t);
    er_buf_add(o, "'", 1);
    for (size_t i = 0; i < t.n; i++) {
        if (t.z[i] == '\'')
            er_buf_add(o, "'", 1);
        er_buf_add(o, &t.z[i], 1);
    }
    er_buf_add(o, "'", 1);
    er_buf_free(&t);
}

/* ---- JSONB ---- */

static void jb_header(er_rng *r, er_buf *b, int type, size_t sz)
{
    unsigned char h[9];
    int pad = er_below(r, 6) == 0, n;

    if (sz <= 11 && !pad) {
        h[0] = (unsigned char)(type | (int)(sz << 4));
        n = 1;
    } else if (sz <= 0xff && er_below(r, 3)) {
        h[0] = (unsigned char)(type | 0xc0);
        h[1] = (unsigned char)sz;
        n = 2;
    } else if (sz <= 0xffff && er_below(r, 3)) {
        h[0] = (unsigned char)(type | 0xd0);
        h[1] = (unsigned char)(sz >> 8);
        h[2] = (unsigned char)sz;
        n = 3;
    } else if (er_below(r, 2)) {
        h[0] = (unsigned char)(type | 0xe0);
        for (int i = 0; i < 4; i++)
            h[1 + i] = (unsigned char)(sz >> (24 - 8 * i));
        n = 5;
    } else {
        h[0] = (unsigned char)(type | 0xf0);
        memset(&h[1], 0, 4);
        for (int i = 0; i < 4; i++)
            h[5 + i] = (unsigned char)(sz >> (24 - 8 * i));
        n = 9;
    }
    er_buf_add(b, (const char *)h, (size_t)n);
}

static void jb_value(er_rng *r, er_buf *b, int depth)
{
    static const struct {
        int type;
        const char *pay;
    } atoms[] = {
        {0, ""},       {1, ""},        {2, ""},        {3, "123"},      {3, "-5"},
        {3, "9223372036854775808"},    {4, "0x1f"},    {4, "-0XFF"},    {5, "1.5"},
        {5, "-2e3"},   {5, "9e999"},   {6, ".5"},      {6, "5."},       {7, "abc"},
        {7, ""},       {8, "a\\nb"},   {8, "\\u00e9"}, {9, "\\x41\\v"}, {9, "'q'"},
        {10, "a\"b\\"}, {10, "\x01"},  {3, "1x"},      {5, "1."},       {8, "\\q"},
        {13, "zz"},
    };
    int k = er_below(r, depth >= 3 ? 25 : 32);

    if (k < 25) {
        size_t n = strlen(atoms[k].pay);
        jb_header(r, b, atoms[k].type, n);
        er_buf_add(b, atoms[k].pay, n);
        return;
    }
    int obj = k >= 29, cnt = er_below(r, 4);
    er_buf body = {0};
    for (int i = 0; i < cnt; i++) {
        if (obj) {
            static const char *const labels[] = {"a", "b", "a b", "\\u0061"};
            int li = er_below(r, 4);
            jb_header(r, &body, li == 3 ? 8 : er_below(r, 2) ? 7 : 10, strlen(labels[li]));
            er_buf_add(&body, labels[li], strlen(labels[li]));
        }
        jb_value(r, &body, depth + 1);
    }
    jb_header(r, b, obj ? 12 : 11, body.n);
    er_buf_add(b, body.z, body.n);
    er_buf_free(&body);
}

static void blob_raw(er_rng *r, er_buf *b)
{
    jb_value(r, b, 0);
    if (er_below(r, 8) == 0 && b->n > 0) { /* corrupt one byte, or cut the tail */
        size_t at = (size_t)er_below(r, (int)b->n);
        b->z[at] = (char)er_below(r, 256);
    }
    if (er_below(r, 12) == 0 && b->n > 1)
        b->n--;
}

static void doc_blob(er_rng *r, er_buf *o)
{
    er_buf b = {0};

    blob_raw(r, &b);
    er_buf_add(o, "X'", 2);
    for (size_t i = 0; i < b.n; i++)
        er_buf_printf(o, "%02x", (unsigned char)b.z[i]);
    er_buf_add(o, "'", 1);
    er_buf_free(&b);
}

/* ---- paths and calls ---- */

static void path(er_rng *r, er_buf *o)
{
    static const char *const bad[] = {"'$.'", "'$['", "'$[x]'", "'a'", "'$a'", "'$.\"x'", "''",
                                      "'$[#+1]'", "'$.a['", "'$[1'", "'$ '", "'$.a.'"};
    int steps = er_below(r, 4);

    if (use_cols && er_below(r, 4) == 0) {
        er_buf_add(o, "p", 1);
        return;
    }
    if (er_below(r, 12) == 0) {
        const char *z = bad[er_below(r, 12)];
        er_buf_add(o, z, strlen(z));
        return;
    }
    er_buf_add(o, "'$", 2);
    for (int i = 0; i < steps; i++) {
        int k = er_below(r, 8);
        if (k < 3) {
            static const char *const plain[] = {"a", "b", "c", "0", "$x", "_y", "\xc3\xa9"};
            er_buf_printf(o, ".%s", plain[er_below(r, 7)]);
        } else if (k < 4) {
            static const char *const quoted[] = {"a b", "", "a", "k\\\"q", "a\\u0062", "''"};
            er_buf_printf(o, ".\"%s\"", quoted[er_below(r, 6)]);
        } else if (k < 6) {
            er_buf_printf(o, "[%d]", er_below(r, 4));
        } else if (k < 7) {
            er_buf_add(o, "[#]", 3);
        } else {
            er_buf_printf(o, "[#-%d]", er_below(r, 4));
        }
    }
    er_buf_add(o, "'", 1);
}

static void call(er_rng *r, er_buf *o, int depth);

static void one_of(er_rng *r, er_buf *o, const char *const *list, int n)
{
    const char *z = list[er_below(r, n)];
    er_buf_add(o, z, strlen(z));
}

/* A JSON input: text, JSONB, a nested JSON result, or an odd SQL value. */
static void doc(er_rng *r, er_buf *o, int depth)
{
    int k = er_below(r, 20);

    if (use_cols && er_below(r, 3) == 0) {
        one_of(r, o, (const char *const[]){"j", "j", "b", "n", "k"}, 5);
        return;
    }
    if (k < 12 || depth >= 2)
        doc_text(r, o);
    else if (k < 15)
        doc_blob(r, o);
    else if (k < 18)
        call(r, o, depth + 1);
    else
        one_of(r, o, (const char *const[]){"NULL", "1", "1.5", "X''", "zeroblob(1)"}, 5);
}

/* An SQL value for json_array / json_object / json_set ... */
static void sqlval(er_rng *r, er_buf *o, int depth)
{
    static const char *const lits[] = {"1", "-7", "2.5", "1e999", "-0.0", "'x'", "'[1]'", "NULL",
                                       "'a\"b'", "char(0)", "X'00'", "X'ff'", "9223372036854775807",
                                       "0.1"};
    int k = er_below(r, 10);

    if (use_cols && er_below(r, 4) == 0)
        one_of(r, o, (const char *const[]){"j", "n", "k", "b", "p"}, 5);
    else if (k < 6 || depth >= 2)
        one_of(r, o, lits, 14);
    else if (k < 9)
        call(r, o, depth + 1);
    else
        doc_blob(r, o);
}

static void call(er_rng *r, er_buf *o, int depth)
{
    int k = er_below(r, 17);

    switch (k) {
    case 0:
        er_buf_add(o, "json(", 5);
        doc(r, o, depth);
        er_buf_add(o, ")", 1);
        break;
    case 1:
        er_buf_add(o, "json_valid(", 11);
        doc(r, o, depth);
        if (er_below(r, 2))
            er_buf_printf(o, ", %s", (const char *[]){"1", "2", "3", "4", "5", "6", "8", "9", "10",
                                                      "0", "16", "'2'", "12"}[er_below(r, 13)]);
        er_buf_add(o, ")", 1);
        break;
    case 2:
    case 3:
        er_buf_add(o, k == 2 ? "json_type(" : "json_array_length(", k == 2 ? 10 : 18);
        doc(r, o, depth);
        if (er_below(r, 2)) {
            er_buf_add(o, ", ", 2);
            path(r, o);
        }
        er_buf_add(o, ")", 1);
        break;
    case 4: {
        int n = 1 + (er_below(r, 4) == 0 ? er_below(r, 3) : 0);
        er_buf_add(o, "json_extract(", 13);
        doc(r, o, depth);
        for (int i = 0; i < n; i++) {
            er_buf_add(o, ", ", 2);
            path(r, o);
        }
        er_buf_add(o, ")", 1);
        break;
    }
    case 5:
    case 6:
        er_buf_add(o, "(", 1);
        doc(r, o, depth);
        er_buf_add(o, k == 5 ? " -> " : " ->> ", k == 5 ? 4 : 5);
        if (er_below(r, 3) == 0)
            er_buf_printf(o, "%d", er_below(r, 5) - 2);
        else if (er_below(r, 2))
            one_of(r, o, (const char *const[]){"'a'", "'b'", "'a b'", "'[1]'", "''", "'\xc3\xa9'",
                                               "1.5", "'[#]'"}, 8);
        else
            path(r, o);
        er_buf_add(o, ")", 1);
        break;
    case 7:
    case 8:
    case 9: {
        static const char *const fn[] = {"json_insert(", "json_replace(", "json_set("};
        int pairs = er_below(r, 3), odd = er_below(r, 10) == 0;
        er_buf_add(o, fn[k - 7], strlen(fn[k - 7]));
        doc(r, o, depth);
        for (int i = 0; i < pairs; i++) {
            er_buf_add(o, ", ", 2);
            if (er_below(r, 10) == 0)
                er_buf_add(o, "NULL", 4);
            else
                path(r, o);
            er_buf_add(o, ", ", 2);
            sqlval(r, o, depth);
        }
        if (odd) {
            er_buf_add(o, ", ", 2);
            path(r, o);
        }
        er_buf_add(o, ")", 1);
        break;
    }
    case 10: {
        int n = er_below(r, 3);
        er_buf_add(o, "json_remove(", 12);
        doc(r, o, depth);
        for (int i = 0; i < n; i++) {
            er_buf_add(o, ", ", 2);
            path(r, o);
        }
        er_buf_add(o, ")", 1);
        break;
    }
    case 11:
        er_buf_add(o, "json_patch(", 11);
        doc(r, o, depth);
        er_buf_add(o, ", ", 2);
        doc(r, o, depth);
        er_buf_add(o, ")", 1);
        break;
    case 12:
    case 13: {
        int n = er_below(r, 4);
        er_buf_add(o, "json_array(", 11);
        for (int i = 0; i < n; i++) {
            if (i)
                er_buf_add(o, ", ", 2);
            sqlval(r, o, depth);
        }
        er_buf_add(o, ")", 1);
        break;
    }
    case 14:
    case 15: {
        int n = er_below(r, 3) * 2; /* one draw per expression: argument order is the compiler's */
        n += er_below(r, 12) == 0;
        er_buf_add(o, "json_object(", 12);
        for (int i = 0; i < n; i++) {
            if (i)
                er_buf_add(o, ", ", 2);
            if (i % 2 == 0 && er_below(r, 8))
                one_of(r, o, (const char *const[]){"'a'", "'b'", "'a b'", "'\"'", "''"}, 5);
            else
                sqlval(r, o, depth);
        }
        er_buf_add(o, ")", 1);
        break;
    }
    default:
        er_buf_add(o, "json_quote(", 11);
        sqlval(r, o, depth);
        er_buf_add(o, ")", 1);
        break;
    }
}

void er_gen_json_select(er_rng *r, er_buf *out, int table)
{
    int agg = table && er_below(r, 3) == 0;

    use_cols = table;
    er_buf_reset(out);
    er_buf_add(out, "SELECT ", 7);
    if (agg && er_below(r, 2)) {
        er_buf_add(out, "json_group_array(", 17);
        call(r, out, 1);
        er_buf_add(out, ")", 1);
    } else if (agg) {
        er_buf_add(out, "json_group_object(", 18);
        one_of(r, out, (const char *const[]){"k", "k", "n", "j", "'a'"}, 5);
        er_buf_add(out, ", ", 2);
        call(r, out, 1);
        er_buf_add(out, ")", 1);
    } else {
        call(r, out, 0);
    }
    if (er_below(r, 4) == 0) {
        er_buf_add(out, ", typeof(", 9);
        call(r, out, 1);
        er_buf_add(out, ")", 1);
    }
    if (table)
        er_buf_add(out, " FROM t", 7);
    use_cols = 0;
}

void er_gen_json_doc(er_rng *r, er_buf *out, int *is_blob)
{
    er_buf_reset(out);
    *is_blob = er_below(r, 5) == 0;
    if (*is_blob)
        blob_raw(r, out);
    else
        doc_raw(r, out);
}

void er_gen_json_path(er_rng *r, er_buf *out)
{
    er_buf lit = {0};

    er_buf_reset(out);
    path(r, &lit);
    for (size_t i = 1; i + 1 < lit.n; i++) { /* the literal without its quotes */
        er_buf_add(out, &lit.z[i], 1);
        if (lit.z[i] == '\'')
            i++;
    }
    if (!out->z)
        er_buf_add(out, "", 0);
    er_buf_free(&lit);
}
