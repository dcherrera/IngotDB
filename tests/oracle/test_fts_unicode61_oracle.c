/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_fts_unicode61_oracle.c
 * @brief unicode61 vs the SQLite 3.54.0 oracle: every codepoint through FTS5 + fts5vocab for each
 *        option set the stores use, every codepoint through the tokenizer API for more option sets,
 *        the table functions, the golden cases, random text (offsets included) and random options.
 *
 * @status Active (make fts-oracle)
 * @issues None
 * @todo None
 *
 * Option sets the stores use: the default (remove_diacritics 1) and
 * remove_diacritics 2. For those, each codepoint 0..0x10FFFF but the surrogates is
 * indexed as "a<cp>b" and "<cp>" in an FTS5 table, and the fts5vocab instance rows (term per token
 * position) are compared with IngotDB's tokens. Further option sets and random text go through
 * FTS5's tokenizer API directly (fts5_api xFindTokenizer_v2), which also gives byte offsets.
 * Random input is from a fixed seed, so a failure repeats.
 */
#include "test_harness.h"

#include <limits.h>
#include <stdint.h>

#include "sqlite3.h"

#include "fts/fts_tok.h"
#include "fts_oracle_shim.h"
#include "fts_unicode61_golden.h"

static sqlite3 *db;
static fts5_api *api;
static fts5_tokenizer_v2 *sq_tk;
static void *sq_ud;
static int mismatches; /* printed in detail up to a cap */

static int collect(void *ctx, int tflags, const char *tok, int n, int s, int e)
{
    (void)tflags;
    u61_out_add(ctx, tok, n, s, e);
    return 0;
}

/* Tokenize with both; out strings "<tok>:<s>:<e>;" or "!" when create fails. */
static void tok_sqlite(const char *const *opts, int nopt, const char *text, int n,
                       struct u61_out *o)
{
    Fts5Tokenizer *t = NULL;

    o->len = 0;
    if (sq_tk->xCreate(sq_ud, (const char **)opts, nopt, &t) != SQLITE_OK) {
        memcpy(o->buf, "!", 2);
        o->len = 1;
        return;
    }
    if (sq_tk->xTokenize(t, o, FTS5_TOKENIZE_DOCUMENT, text, n, NULL, 0, collect) != SQLITE_OK)
        o->len += (size_t)snprintf(o->buf + o->len, sizeof o->buf - o->len, "ERR");
    o->buf[o->len] = '\0';
    sq_tk->xDelete(t);
}

static void tok_idb(const char *const *opts, int nopt, const char *text, int n, struct u61_out *o)
{
    idb_tok *t = NULL;

    o->len = 0;
    if (idb_tok_unicode61.create(opts, nopt, &t) != IDB_OK) {
        memcpy(o->buf, "!", 2);
        o->len = 1;
        return;
    }
    if (idb_tok_unicode61.tokenize(t, o, IDB_TOKENIZE_DOCUMENT, text, n, NULL, 0, collect) != IDB_OK)
        o->len += (size_t)snprintf(o->buf + o->len, sizeof o->buf - o->len, "ERR");
    o->buf[o->len] = '\0';
    idb_tok_unicode61.destroy(t);
}

static void hexdump(const char *label, const char *s, int n)
{
    fprintf(stderr, "  %s:", label);
    for (int i = 0; i < n && i < 96; i++)
        fprintf(stderr, " %02x", (unsigned char)s[i]);
    fprintf(stderr, "%s\n", n > 96 ? " ..." : "");
}

/* Compare one input under one option set; returns 1 if equal. */
static int same(const char *what, const char *const *opts, int nopt, const char *text, int n)
{
    static struct u61_out a, b;

    tok_sqlite(opts, nopt, text, n, &a);
    tok_idb(opts, nopt, text, n, &b);
    if (a.len == b.len && memcmp(a.buf, b.buf, a.len) == 0)
        return 1;
    if (mismatches++ < 20) {
        fprintf(stderr, "%s: mismatch (opts:", what);
        for (int i = 0; i < nopt; i++)
            fprintf(stderr, " \"%s\"", opts[i]);
        fprintf(stderr, ")\n");
        hexdump("text  ", text, n);
        hexdump("sqlite", a.buf, (int)a.len);
        hexdump("ingot ", b.buf, (int)b.len);
    }
    return 0;
}

static int utf8(char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* ---- 1. table functions ---- */

static void check_tables(void)
{
    uint64_t h = 0xcbf29ce484222325ull;
    long bad = 0;
    static const int64_t extra[] = {0x110000, 0x1FFFFF, 0x200000, 0x3FFFFFF, 0x7FFFFFFF,
                                    -1,       -2,       -128,     INT_MIN};

    for (int c = 0; c <= 0x10FFFF; c++) {
        int oc = oracle_u61_category((unsigned)c), f0 = oracle_u61_fold(c, 0);
        int f1 = oracle_u61_fold(c, 1), f2 = oracle_u61_fold(c, 2), d = oracle_u61_isdiacritic(c);

        u61_fnv(&h, oc);
        u61_fnv(&h, f0);
        u61_fnv(&h, f1);
        u61_fnv(&h, f2);
        u61_fnv(&h, d != 0);
        if (oc != idb_u61_category((uint32_t)c) || f0 != idb_u61_fold(c, 0) ||
            f1 != idb_u61_fold(c, 1) || f2 != idb_u61_fold(c, 2) ||
            (d != 0) != (idb_u61_isdiacritic(c) != 0)) {
            if (bad++ < 10)
                fprintf(stderr, "tables: U+%04X differs\n", (unsigned)c);
        }
    }
    for (size_t i = 0; i < sizeof extra / sizeof extra[0]; i++) {
        int c = (int)extra[i];

        bad += oracle_u61_category((unsigned)c) != idb_u61_category((uint32_t)c);
        bad += oracle_u61_fold(c, 1) != idb_u61_fold(c, 1);
        bad += (oracle_u61_isdiacritic(c) != 0) != (idb_u61_isdiacritic(c) != 0);
    }
    CHECK_EQ_INT(bad, 0);
    printf("tables: every codepoint, %ld differences\n", bad);
    if (h != U61_TABLE_FINGERPRINT)
        fprintf(stderr, "tables: SQLite's fingerprint is 0x%016llx\n", (unsigned long long)h);
    CHECK(h == U61_TABLE_FINGERPRINT);

    /* Category names: every first/second byte pair (and a trailing byte). */
    bad = 0;
    for (int x = 0; x < 128; x++) {
        for (int y = 0; y < 128; y++) {
            char name[4] = {(char)x, (char)y, 'x', 0};
            unsigned char fa[32] = {0}, fb[32] = {0};
            int ra = oracle_u61_cat_parse(name, fa), rb = idb_u61_cat_parse(name, fb);

            bad += ra != rb || memcmp(fa, fb, sizeof fa) != 0;
        }
    }
    CHECK_EQ_INT(bad, 0);
    printf("tables: fingerprint 0x%016llx, category names %ld differences\n",
           (unsigned long long)h, bad);
}

/* ---- 2. golden cases ---- */

static void check_golden(void)
{
    for (int i = 0; i < U61_GOLDEN_N; i++) {
        const struct u61_golden *g = &u61_golden[i];
        static struct u61_out a;
        int n = g->ntext < 0 ? (int)strlen(g->text) : g->ntext;

        tok_sqlite(g->opts, g->nopt, g->text, n, &a);
        if (strcmp(a.buf, g->want) != 0)
            fprintf(stderr, "golden %d: SQLite gives \"%s\", the case says \"%s\"\n", i, a.buf,
                    g->want);
        CHECK(strcmp(a.buf, g->want) == 0);
    }
    printf("golden: %d cases are what SQLite gives\n", U61_GOLDEN_N);
}

/* ---- 3. every codepoint through FTS5 + fts5vocab ---- */

static int exec(const char *sql)
{
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);

    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite: %s: %s\n", sql, err ? err : "?");
        sqlite3_free(err);
    }
    return rc;
}

static int vocab_cb(void *ctx, int tflags, const char *tok, int n, int s, int e)
{
    struct u61_out *o = ctx;

    (void)tflags;
    (void)s;
    (void)e;
    if (o->len + (size_t)n + 2 < sizeof o->buf) {
        memcpy(o->buf + o->len, tok, (size_t)n);
        o->len += (size_t)n;
        o->buf[o->len++] = ';';
    }
    return 0;
}

/* Doc 2k = "a<cp>b", doc 2k+1 = "<cp>", for cp = base + k. */
static int doc_text(int64_t doc, uint32_t base, char *buf)
{
    uint32_t cp = base + (uint32_t)(doc / 2);
    int n = 0;

    if (doc % 2 == 0)
        buf[n++] = 'a';
    n += utf8(buf + n, cp);
    if (doc % 2 == 0)
        buf[n++] = 'b';
    return n;
}

static void check_vocab(const char *tokenize, const char *const *opts, int nopt)
{
    long docs = 0, tokens = 0, bad = 0;

    for (uint32_t base = 0; base < 0x110000; base += 0x10000) {
        sqlite3_stmt *ins, *sel;
        char sql[256], text[16];
        int64_t ndoc = 2 * 0x10000, doc = 0;
        static struct u61_out want, got;
        int rc;

        snprintf(sql, sizeof sql, "CREATE VIRTUAL TABLE t USING fts5(x, tokenize=\"%s\");"
                                  "CREATE VIRTUAL TABLE v USING fts5vocab(t, instance);", tokenize);
        if (exec(sql) != SQLITE_OK || exec("BEGIN") != SQLITE_OK) {
            CHECK(0);
            return;
        }
        sqlite3_prepare_v2(db, "INSERT INTO t(rowid, x) VALUES(?, ?)", -1, &ins, NULL);
        for (int64_t d = 0; d < ndoc; d++) {
            uint32_t cp = base + (uint32_t)(d / 2);

            if (cp >= 0xD800 && cp <= 0xDFFF)
                continue;
            sqlite3_bind_int64(ins, 1, d);
            sqlite3_bind_text(ins, 2, text, doc_text(d, base, text), SQLITE_STATIC);
            if (sqlite3_step(ins) != SQLITE_DONE)
                bad++;
            sqlite3_reset(ins);
        }
        sqlite3_finalize(ins);
        exec("COMMIT");

        sqlite3_prepare_v2(db, "SELECT doc, offset, term FROM v ORDER BY doc, offset", -1, &sel,
                           NULL);
        rc = sqlite3_step(sel);
        for (doc = 0; doc < ndoc; doc++) {
            uint32_t cp = base + (uint32_t)(doc / 2);
            idb_tok *t = NULL;
            int n, pos = 0;

            if (cp >= 0xD800 && cp <= 0xDFFF)
                continue;
            docs++;
            n = doc_text(doc, base, text);
            want.len = got.len = 0;
            idb_tok_unicode61.create(opts, nopt, &t);
            idb_tok_unicode61.tokenize(t, &want, IDB_TOKENIZE_DOCUMENT, text, n, NULL, 0, vocab_cb);
            idb_tok_unicode61.destroy(t);
            while (rc == SQLITE_ROW && sqlite3_column_int64(sel, 0) == doc) {
                const char *term = (const char *)sqlite3_column_text(sel, 2);
                int tn = sqlite3_column_bytes(sel, 2);

                if (sqlite3_column_int(sel, 1) != pos++)
                    bad++;
                if (got.len + (size_t)tn + 2 < sizeof got.buf) {
                    memcpy(got.buf + got.len, term, (size_t)tn);
                    got.len += (size_t)tn;
                    got.buf[got.len++] = ';';
                }
                tokens++;
                rc = sqlite3_step(sel);
            }
            if (want.len != got.len || memcmp(want.buf, got.buf, want.len) != 0) {
                if (bad++ < 10) {
                    fprintf(stderr, "vocab (%s): doc %lld (U+%04X) differs\n", tokenize,
                            (long long)doc, (unsigned)cp);
                    hexdump("sqlite", got.buf, (int)got.len);
                    hexdump("ingot ", want.buf, (int)want.len);
                }
            }
        }
        if (rc != SQLITE_DONE)
            bad++; /* rows for a doc we did not insert, or out of order */
        sqlite3_finalize(sel);
        exec("DROP TABLE v; DROP TABLE t;");
    }
    CHECK_EQ_INT(bad, 0);
    printf("vocab (%s): %ld docs, %ld tokens, %ld differences\n", tokenize, docs, tokens, bad);
}

/* ---- 4. every codepoint through the tokenizer API, more option sets ---- */

static void check_api_all(const char *name, const char *const *opts, int nopt)
{
    long bad = 0, cps = 0;
    char text[16];

    for (uint32_t cp = 0; cp < 0x110000; cp++) {
        int n;

        if (cp >= 0xD800 && cp <= 0xDFFF)
            continue;
        cps++;
        n = utf8(text + 1, cp);
        text[0] = 'a';
        text[n + 1] = 'b';
        bad += !same(name, opts, nopt, text, n + 2);
        bad += !same(name, opts, nopt, text + 1, n);
    }
    CHECK_EQ_INT(bad, 0);
    printf("api (%s): %ld codepoints x 2, %ld differences\n", name, cps, bad);
}

/* ---- 5. random text and random options ---- */

static uint64_t rng = 0x9E3779B97F4A7C15ull;

static uint32_t rnd(uint32_t n)
{
    uint64_t z = (rng += 0x9E3779B97F4A7C15ull);

    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return n ? (uint32_t)(z % n) : 0;
}

/* One random piece: ASCII, a codepoint from a pool, or malformed bytes. */
static int rand_piece(char *out)
{
    static const uint32_t pools[][2] = {
        {0x20, 0x7F},       {0x80, 0x24F},     {0x300, 0x36F},    {0x370, 0x52F},
        {0x1E00, 0x1FFF},   {0x2000, 0x2BFF},  {0x3000, 0x30FF},  {0x4E00, 0x4E40},
        {0xAC00, 0xAC40},   {0xE000, 0xE010},  {0xFE00, 0xFFFF},  {0x10000, 0x104FF},
        {0x1D400, 0x1D7FF}, {0x1F300, 0x1F6FF}, {0xE0000, 0xE01EF}, {0xFFF00, 0x10FFFF},
    };
    uint32_t k = rnd(100);

    if (k < 35) {
        out[0] = (char)(rnd(3) ? 'a' + rnd(26) : 'A' + rnd(26));
        return 1;
    }
    if (k < 45) {
        static const char sep[] = " ,.-_'\"!?\t\n0123456789";
        out[0] = sep[rnd(sizeof sep - 1)];
        return 1;
    }
    if (k < 90) {
        const uint32_t *p = pools[rnd(sizeof pools / sizeof pools[0])];
        uint32_t cp = p[0] + rnd(p[1] - p[0] + 1);

        if (cp >= 0xD800 && cp <= 0xDFFF)
            cp = 0xFFFD;
        return utf8(out, cp);
    }
    switch (rnd(8)) {
    case 0: /* stray continuation bytes */
        out[0] = (char)(0x80 + rnd(64));
        return 1;
    case 1: /* a lead byte with too few continuations */
        out[0] = (char)(0xC0 + rnd(64));
        out[1] = (char)(0x80 + rnd(64));
        return (int)rnd(2) + 1;
    case 2: /* an encoded surrogate */
        return utf8(out, 0xD800 + rnd(0x800));
    case 3: /* an overlong form */
        out[0] = (char)(0xC0 + rnd(2));
        out[1] = (char)(0x80 + rnd(64));
        return 2;
    case 4: /* above U+10FFFF, or 5/6-byte leads */
        out[0] = (char)(0xF4 + rnd(12));
        for (int i = 1; i < 6; i++)
            out[i] = (char)(0x80 + rnd(64));
        return 2 + (int)rnd(5);
    case 5: /* a long run of continuation bytes after a lead */
        out[0] = (char)0xE0;
        for (int i = 1; i < 12; i++)
            out[i] = (char)(0x80 + rnd(64));
        return 12;
    case 6:
        out[0] = '\0';
        return 1;
    default:
        return utf8(out, 0xFFFE + rnd(2));
    }
}

static int rand_text(char *buf, int cap)
{
    int n = 0, len = rnd(10) == 0 ? (int)rnd((uint32_t)cap - 16) : (int)rnd(64);

    if (rnd(20) == 0) { /* one long token: buffer growth */
        while (n < len && n < cap - 16)
            n += utf8(buf + n, rnd(2) ? 0xC9 : 'Q');
        return n;
    }
    while (n < len && n < cap - 16)
        n += rand_piece(buf + n);
    return n;
}

static void check_random(const char *name, const char *const *opts, int nopt, int count)
{
    static char text[2048];
    long bad = 0;

    for (int i = 0; i < count; i++) {
        int n = rand_text(text, (int)sizeof text);

        bad += !same(name, opts, nopt, text, n);
    }
    CHECK_EQ_INT(bad, 0);
    printf("random (%s): %d texts, %ld differences\n", name, count, bad);
}

static void check_random_options(int count)
{
    static const char *const names[] = {"categories", "tokenchars", "separators",
                                        "remove_diacritics", "CATEGORIES", "TokenChars",
                                        "Separators", "REMOVE_DIACRITICS", "foo", ""};
    static const char *const cats[] = {"L*", "N*", "Co", "M*", "Mn", "P*", "S*", "Z*", "C*",
                                       "Lu", "Ll", "LC", "Nd", "Zs", "Cs", "Cn", "Lx", "L",
                                       "Q*", "*"};
    static const char *const rds[] = {"0", "1", "2", "3", "", "00", "1 ", "-1"};
    static char vals[8][64], text[2048];
    long bad = 0, created = 0;

    for (int i = 0; i < count; i++) {
        const char *opts[8];
        int nopt = 2 * (int)rnd(4) + (rnd(50) == 0);

        for (int k = 0; k < nopt; k += 2) {
            const char *nm = names[rnd(sizeof names / sizeof names[0])];
            char *v = vals[k];
            int vn = 0;

            opts[k] = nm;
            if (k + 1 >= nopt)
                break;
            if (sqlite3_stricmp(nm, "categories") == 0) {
                for (int c = 0, m = (int)rnd(4); c < m; c++)
                    vn += snprintf(v + vn, (size_t)(60 - vn), "%s%s", c ? (rnd(2) ? " " : "\t") : "",
                                   cats[rnd(sizeof cats / sizeof cats[0])]);
            } else if (sqlite3_stricmp(nm, "remove_diacritics") == 0) {
                vn = snprintf(v, 60, "%s", rds[rnd(sizeof rds / sizeof rds[0])]);
            } else {
                while (vn < 40)
                    vn += rand_piece(v + vn);
                v[vn] = '\0';
                vn = (int)strlen(v); /* option values are C strings */
            }
            v[vn] = '\0';
            opts[k + 1] = v;
        }
        {
            static struct u61_out a, b;

            tok_sqlite(opts, nopt, "", 0, &a);
            tok_idb(opts, nopt, "", 0, &b);
            if (strcmp(a.buf, b.buf) != 0) {
                bad++;
                if (mismatches++ < 20) {
                    fprintf(stderr, "options: create differs (sqlite \"%s\", ingot \"%s\"):", a.buf,
                            b.buf);
                    for (int k = 0; k < nopt; k++)
                        fprintf(stderr, " \"%s\"", opts[k]);
                    fprintf(stderr, "\n");
                }
                continue;
            }
            if (a.buf[0] == '!')
                continue;
        }
        created++;
        for (int r = 0; r < 20; r++) {
            int n = rand_text(text, (int)sizeof text);

            bad += !same("options", opts, nopt, text, n);
        }
    }
    CHECK_EQ_INT(bad, 0);
    printf("random options: %d sets (%ld accepted), %ld differences\n", count, created, bad);
}

IDB_TEST_MAIN("test_fts_unicode61_oracle")
{
    sqlite3_stmt *st;
    static const char *const rd0[] = {"remove_diacritics", "0"};
    static const char *const rd2[] = {"remove_diacritics", "2"};
    static const char *const marks[] = {"categories", "L* N* Co Mn", "remove_diacritics", "1"};
    static const char *const exc[] = {"tokenchars", "-_.\xc3\xa9\xcc\x81\xe2\x80\x94\xe4\xb8\xad",
                                      "separators", "ax\xc3\xa0\xe2\x80\x94\xf0\x9f\x98\x80"};
    static const char *const sym[] = {"categories", "P* S* Zs", "remove_diacritics", "2"};

    if (sqlite3_open(":memory:", &db) != SQLITE_OK)
        return 1;
    if (strcmp(sqlite3_libversion(), "3.54.0") != 0) {
        fprintf(stderr, "oracle is SQLite %s, not 3.54.0\n", sqlite3_libversion());
        return 1;
    }
    sqlite3_prepare_v2(db, "SELECT fts5(?1)", -1, &st, NULL);
    sqlite3_bind_pointer(st, 1, (void *)&api, "fts5_api_ptr", NULL);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (!api || api->xFindTokenizer_v2(api, "unicode61", &sq_ud, &sq_tk) != SQLITE_OK) {
        fprintf(stderr, "oracle has no FTS5 unicode61\n");
        return 1;
    }

    check_tables();
    check_golden();
    check_vocab("unicode61", NULL, 0);
    check_vocab("unicode61 remove_diacritics 2", rd2, 2);
    check_api_all("remove_diacritics 0", rd0, 2);
    check_api_all("categories L* N* Co Mn", marks, 4);
    check_api_all("tokenchars/separators", exc, 4);
    check_api_all("categories P* S* Zs", sym, 4);
    check_random("default", NULL, 0, 200000);
    check_random("remove_diacritics 0", rd0, 2, 100000);
    check_random("remove_diacritics 2", rd2, 2, 200000);
    check_random("tokenchars/separators", exc, 4, 100000);
    check_random_options(20000);
    sqlite3_close(db);
    return 0;
}
