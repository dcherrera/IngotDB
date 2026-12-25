/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_tok.c
 * @brief Tests the SQL tokenizer and keyword table: SQLite 3.54.0's 147 keywords (sorted, every
 *        one found in any case), the 73 fallback keywords, token boundaries and types for every
 *        token class, and the WINDOW / OVER / FILTER context rule.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "sql/tok.h"

static int tok(const char *z, int *type)
{
    return (int)idb_sql_get_token((const unsigned char *)z, type);
}

static void check_token(const char *z, int want_type, int want_len)
{
    int type = -1;
    int len = tok(z, &type);
    if (type != want_type || len != want_len)
        fprintf(stderr, "token %s: got %s/%d, want %s/%d\n", z, idb_sql_token_name(type), len,
                idb_sql_token_name(want_type), want_len);
    CHECK(type == want_type && len == want_len);
}

static void check_keywords(void)
{
    int n = idb_sql_keyword_count(), fallback = 0;

    CHECK_EQ_INT(n, 147);
    for (int i = 0; i < n; i++) {
        const char *k = idb_sql_keyword_name(i);
        char lower[32];
        size_t len = strlen(k);
        if (i)
            CHECK(strcmp(idb_sql_keyword_name(i - 1), k) < 0);
        for (size_t j = 0; j <= len; j++)
            lower[j] = (char)(k[j] >= 'A' && k[j] <= 'Z' ? k[j] + 32 : k[j]);
        int t = idb_sql_keyword_code(k, len);
        CHECK(t != TK_ID);
        CHECK_EQ_INT(idb_sql_keyword_code(lower, len), t);
    }
    for (int t = 0; t < TK_COUNT; t++)
        fallback += idb_sql_token_fallback(t);
    CHECK_EQ_INT(fallback, 73);  /* the 3.54.0 amalgamation's yyFallback entries */
    CHECK(idb_sql_token_fallback(TK_KEY) && idb_sql_token_fallback(TK_REPLACE));
    CHECK(!idb_sql_token_fallback(TK_SELECT) && !idb_sql_token_fallback(TK_NOTHING));
    CHECK_EQ_INT(idb_sql_keyword_code("WITHIN", 6), TK_ID);  /* ordered-set aggregates are off */
    CHECK_EQ_INT(idb_sql_keyword_code("temporary", 9), TK_TEMP);
    CHECK_EQ_INT(idb_sql_keyword_code("Glob", 4), TK_LIKE_KW);
    CHECK_EQ_INT(idb_sql_keyword_code("outer", 5), TK_JOIN_KW);
    CHECK_EQ_INT(idb_sql_keyword_code("current_timestamp", 17), TK_CTIME_KW);
    CHECK_EQ_INT(idb_sql_keyword_code("AUTOINCREMENT", 13), TK_AUTOINCR);
    CHECK_EQ_INT(idb_sql_keyword_code("SELECTX", 7), TK_ID);
}

static void check_tokens(void)
{
    check_token("  \t\n x", TK_SPACE, 5);
    check_token("\v", TK_ILLEGAL, 1);           /* \v ends a space run but cannot start one */
    check_token("-- c\nx", TK_COMMENT, 4);
    check_token("/* c */x", TK_COMMENT, 7);
    check_token("/* open", TK_COMMENT, 7);
    check_token("/", TK_SLASH, 1);
    check_token("->>", TK_PTR, 3);
    check_token("->", TK_PTR, 2);
    check_token("==", TK_EQ, 2);
    check_token("<>", TK_NE, 2);
    check_token("!=", TK_NE, 2);
    check_token("!", TK_ILLEGAL, 1);
    check_token("||", TK_CONCAT, 2);
    check_token("<<", TK_LSHIFT, 2);
    check_token("'it''s' x", TK_STRING, 7);
    check_token("\"a\"\"b\"", TK_ID, 6);
    check_token("`x`", TK_ID, 3);
    check_token("[a b]", TK_ID, 5);
    check_token("'open", TK_ILLEGAL, 5);
    check_token("[open", TK_ILLEGAL, 5);
    check_token("123 ", TK_INTEGER, 3);
    check_token("1.5e-3", TK_FLOAT, 6);
    check_token(".5", TK_FLOAT, 2);
    check_token("1e", TK_ILLEGAL, 2);
    check_token("1_000", TK_QNUMBER, 5);
    check_token("0x1F", TK_INTEGER, 4);
    check_token("0x", TK_ILLEGAL, 2);
    check_token("12ab", TK_ILLEGAL, 4);
    check_token("x'0aFF'", TK_BLOB, 7);
    check_token("x'0a0'", TK_ILLEGAL, 6);
    check_token("xyz", TK_ID, 3);
    check_token("?", TK_VARIABLE, 1);
    check_token("?12a", TK_VARIABLE, 3);
    check_token(":name", TK_VARIABLE, 5);
    check_token("$a::b(c)", TK_VARIABLE, 8);
    check_token("@", TK_ILLEGAL, 1);
    check_token("#1", TK_VARIABLE, 2);
    check_token("select", TK_SELECT, 6);
    check_token("Select_", TK_ID, 7);
    check_token("_x", TK_ID, 2);
    check_token("\xc3\xa9t\xc3\xa9", TK_ID, 5);  /* UTF-8 letters are identifier bytes */
    check_token("\xef\xbb\xbfSELECT", TK_SPACE, 3);
    check_token("", TK_ILLEGAL, 0);
}

static int window_rule(int type, const char *after, int prev)
{
    return idb_sql_window_keyword(type, (const unsigned char *)after, prev);
}

static void check_window_rule(void)
{
    CHECK_EQ_INT(window_rule(TK_WINDOW, " w AS (", TK_ID), TK_WINDOW);
    CHECK_EQ_INT(window_rule(TK_WINDOW, " w ,", TK_ID), TK_ID);
    CHECK_EQ_INT(window_rule(TK_WINDOW, " key /*c*/ AS", TK_ID), TK_WINDOW);
    CHECK_EQ_INT(window_rule(TK_OVER, " (", TK_RP), TK_OVER);
    CHECK_EQ_INT(window_rule(TK_OVER, " w", TK_RP), TK_OVER);
    CHECK_EQ_INT(window_rule(TK_OVER, " (", TK_ID), TK_ID);
    CHECK_EQ_INT(window_rule(TK_OVER, " FROM", TK_RP), TK_ID);
    CHECK_EQ_INT(window_rule(TK_FILTER, " (", TK_RP), TK_FILTER);
    CHECK_EQ_INT(window_rule(TK_FILTER, " w", TK_RP), TK_ID);
}

IDB_TEST_MAIN("test_sql_tok")
{
    check_keywords();
    check_tokens();
    check_window_rule();
    CHECK(strcmp(idb_sql_token_name(TK_LIKE_KW), "LIKE_KW") == 0);
    CHECK(strcmp(idb_sql_token_name(TK_COUNT + 5), "?") == 0);
    return 0;
}
