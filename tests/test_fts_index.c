/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_fts_index.c
 * @brief The text index core without the oracle (make test): fts5(...) options and their
 *        messages, internal content records, totals / sizes / postings through inserts, deletes
 *        and 'delete-all', and query errors. Messages were taken from SQLite 3.54.0's FTS5;
 *        make fts-query-oracle compares everything else against it.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>

#include "fts/fts.h"
#include "idb_internal.h"

typedef struct {
    const char *args[4];
    int nargs;
    const char *msg; /* NULL = accepted */
} cfg_case;

static const cfg_case cfg_cases[] = {
    {{"a", "bogus=1"}, 2, "unrecognized option: \"bogus\""},
    {{"a", "rank"}, 2, "reserved fts5 column name: rank"},
    {{"rowid"}, 1, "reserved fts5 column name: rowid"},
    {{"a b c"}, 1, "parse error in \"a b c\""},
    {{"\"a\"=1"}, 1, "parse error in \"\"a\"=1\""},
    {{"a", "tokenize='porter2'"}, 2, "no such tokenizer: porter2"},
    {{"a", "tokenize='unicode61 remove_diacritics 3'"}, 2, "error in tokenizer constructor"},
    {{"a", "content=x", "content=y"}, 3, "multiple content=... directives"},
    {{"a", "prefix=0"}, 2, "prefix length out of range (max 999)"},
    {{"a", "detail=x"}, 2, "malformed detail=... directive"},
    {{"a", "columnsize=2"}, 2, "malformed columnsize=... directive"},
    {{"a", "contentless_delete=1"}, 2, "contentless_delete=1 requires a contentless table"},
    {{"a", "tokenize = 'unicode61 \"tokenchars\" ''x'''"}, 2, "parse error in tokenize directive"},
    {{"a", "prefix=2"}, 2, "unsupported: fts5 prefix="},
    {{"a", "content=''"}, 2, "unsupported: contentless fts5 tables"},
    {{"a", "tokenize=porter"}, 2, "unsupported: the fts5 ascii / porter / trigram tokenizers"},
    {{"a UNINDEXED"}, 1, "unsupported: fts5 UNINDEXED columns"},
    /* option names are prefixes: c = content, tok = tokenize */
    {{"text", "c=points", "content_rowid=id", "tok='unicode61 remove_diacritics 2'"}, 4, NULL},
};

static void test_config(void)
{
    for (size_t i = 0; i < sizeof cfg_cases / sizeof cfg_cases[0]; i++) {
        const cfg_case *k = &cfg_cases[i];
        idb_fts_config c;
        char msg[200];
        int rc = idb_fts_config_parse("f", k->nargs, k->args, &c, msg, sizeof msg);
        if (k->msg) {
            CHECK(rc == IDB_EARG);
            CHECK(strcmp(msg, k->msg) == 0);
            if (rc != IDB_EARG || strcmp(msg, k->msg) != 0)
                fprintf(stderr, "case %zu: rc %d [%s], want [%s]\n", i, rc, msg, k->msg);
        } else {
            CHECK(rc == 0);
            CHECK(c.ncol == 1 && strcmp(c.cols[0], "text") == 0);
            CHECK(c.external && strcmp(c.content, "points") == 0 && strcmp(c.content_rowid, "id") == 0);
            CHECK(c.ntok == 3 && strcmp(c.tok[0], "unicode61") == 0 && strcmp(c.tok[2], "2") == 0);
            CHECK(idb_fts_config_column(&c, "TEXT") == 0 && idb_fts_config_column(&c, "x") == -1);
            idb_fts_config_free(&c);
        }
    }
    idb_fts_config c;
    const char *reserved[] = {"a"};
    char msg[200];
    CHECK(idb_fts_config_parse("Rank", 1, reserved, &c, msg, sizeof msg) == IDB_EARG);
    CHECK(strcmp(msg, "reserved fts5 table name: Rank") == 0);
}

static int count_post(void *ctx, const char *term, int nterm, int64_t rowid, const int64_t *pos, int npos)
{
    (void)term;
    (void)nterm;
    (void)rowid;
    (void)pos;
    *(int *)ctx += npos;
    return 0;
}

static void test_index(const char *dir)
{
    const char *args[] = {"a", "b"};
    idb_fts_config cfg;
    idb_opts o = {0};
    idb *db;
    idb_txn *t;
    idb_fts *f;
    int64_t nrow, tot[2];
    int sz[2], npos;

    CHECK(idb_fts_config_parse("f", 2, args, &cfg, NULL, 0) == 0);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    CHECK(idb_open(dir, &o, &db, NULL, 0) == 0);
    CHECK(idb_begin(db, IDB_WRITE, &t) == 0);
    CHECK(idb_fts_create_tables(t, &cfg) == 0);
    CHECK(idb_fts_open(t, &cfg, &f) == 0);

    /* internal content: every storage class, NUL bytes kept */
    idb_val in[2], out[2];
    void *buf;
    int64_t max;
    in[0] = (idb_val){.type = IDB_TEXT, .p = "Café x", .len = 7};
    in[1] = (idb_val){.type = IDB_BLOB, .p = "a\0b", .len = 3};
    CHECK(idb_fts_content_put(f, 7, in) == 0);
    in[0] = (idb_val){.type = IDB_INT, .i = -1234567890123ll};
    in[1] = (idb_val){.type = IDB_REAL, .r = -2.5e-300};
    CHECK(idb_fts_content_put(f, 3, in) == 0);
    in[0] = (idb_val){.type = IDB_NULL};
    CHECK(idb_fts_content_put(f, 9, in) == 0);
    CHECK(idb_fts_content_get(f, 7, out, &buf) == 0);
    CHECK(out[0].type == IDB_TEXT && out[0].len == 7 && memcmp(out[0].p, "Café x", 7) == 0);
    CHECK(out[1].type == IDB_BLOB && out[1].len == 3 && memcmp(out[1].p, "a\0b", 3) == 0);
    free(buf);
    CHECK(idb_fts_content_get(f, 3, out, &buf) == 0);
    CHECK(out[0].type == IDB_INT && out[0].i == -1234567890123ll);
    CHECK(out[1].type == IDB_REAL && out[1].r == -2.5e-300);
    free(buf);
    CHECK(idb_fts_content_get(f, 9, out, &buf) == 0);
    CHECK(out[0].type == IDB_NULL && out[1].type == IDB_REAL);
    free(buf);
    CHECK(idb_fts_content_get(f, 4, out, &buf) == IDB_ENOTFOUND);
    CHECK(idb_fts_content_max(f, &max) == 0 && max == 9);
    CHECK(idb_fts_content_delete(f, 9) == 0);
    CHECK(idb_fts_content_max(f, &max) == 0 && max == 7);

    /* totals and sizes: "Alpha beta, alpha" = 3 tokens, "gamma" = 1 */
    idb_fts_text r1[2] = {{"Alpha beta, alpha", 17}, {"gamma", 5}};
    idb_fts_text r2[2] = {{"beta", 4}, {NULL, 0}};
    CHECK(idb_fts_totals(f, &nrow, tot) == 0 && nrow == 0 && tot[0] == 0 && tot[1] == 0);
    CHECK(idb_fts_insert(f, 1, r1) == 0);
    CHECK(idb_fts_insert(f, 2, r2) == 0);
    CHECK(idb_fts_totals(f, &nrow, tot) == 0 && nrow == 2 && tot[0] == 4 && tot[1] == 1);
    CHECK(idb_fts_docsize(f, 1, sz) == 0 && sz[0] == 3 && sz[1] == 1);
    CHECK(idb_fts_docsize(f, 5, sz) == IDB_ECORRUPT);
    npos = 0;
    CHECK(idb_fts_postings(f, count_post, &npos) == 0 && npos == 5);
    /* a 'delete' that would take a total below zero fails (SQLITE_CORRUPT_VTAB) */
    idb_fts_text big[2] = {{"a b c d e f", 11}, {NULL, 0}};
    CHECK(idb_fts_delete(f, 2, big) == IDB_ECORRUPT);
    CHECK(idb_fts_delete(f, 1, r1) == 0);
    CHECK(idb_fts_totals(f, &nrow, tot) == 0 && nrow == 1 && tot[0] == 1 && tot[1] == 0);
    CHECK(idb_fts_docsize(f, 1, sz) == IDB_ECORRUPT);
    npos = 0;
    CHECK(idb_fts_postings(f, count_post, &npos) == 0 && npos == 1);
    CHECK(idb_fts_delete_all(f) == 0);
    CHECK(idb_fts_totals(f, &nrow, tot) == 0 && nrow == 0 && tot[0] == 0);
    npos = 0;
    CHECK(idb_fts_postings(f, count_post, &npos) == 0 && npos == 0);
    CHECK(idb_fts_content_max(f, &max) == 0 && max == 7); /* content stays (FTS5) */

    /* query errors (SQLite 3.54.0's messages) */
    static const char *const bad[][2] = {
        {"", "fts5: syntax error near \"\""},
        {"a AND", "fts5: syntax error near \"\""},
        {"\"x", "unterminated string"},
        {"c9:x", "no such column: c9"},
        {"NEAR(a b, x)", "expected integer, got \"x\""},
        {"foo(a)", "fts5: syntax error near \"foo\""},
        {"(((a", "fts5: syntax error near \"\""},
        {"*x", "unknown special query: x"},
        {"a $", "fts5: syntax error near \"$\""},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        idb_fts_expr *e = NULL;
        char msg[200];
        CHECK(idb_fts_expr_parse(f, bad[i][0], 2, &e, msg, sizeof msg) == IDB_EARG && e == NULL);
        CHECK(strcmp(msg, bad[i][1]) == 0);
    }
    /* a match: rows 1 and 3 have "alpha" in a */
    idb_fts_text r3[2] = {{"alpha", 5}, {"x", 1}};
    idb_fts_expr *e = NULL;
    CHECK(idb_fts_insert(f, 1, r1) == 0 && idb_fts_insert(f, 2, r2) == 0 && idb_fts_insert(f, 3, r3) == 0);
    CHECK(idb_fts_expr_parse(f, "a:alpha NOT gamma", 2, &e, NULL, 0) == 0);
    CHECK(idb_fts_expr_nphrase(e) == 2);
    CHECK(idb_fts_expr_first(e, f, 0, INT64_MIN, INT64_MAX) == 0);
    CHECK(!idb_fts_expr_eof(e) && idb_fts_expr_rowid(e) == 3);
    CHECK(idb_fts_expr_next(e) == 0 && idb_fts_expr_eof(e));
    idb_fts_expr_free(e);

    idb_fts_close(f);
    idb_rollback(t);
    idb_close(db);
    idb_fts_config_free(&cfg);
}

IDB_TEST_MAIN("test_fts_index")
{
    test_config();
    test_index(idb_test_dir("test_fts_index"));
    return 0;
}
