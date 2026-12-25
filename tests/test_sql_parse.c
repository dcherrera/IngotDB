/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_parse.c
 * @brief Tests idb_sql_parse's contract: statement-by-statement tails over a script (as
 *        sqlite3_exec), empty input, nbytes and embedded NULs, parameters and their numbers,
 *        the length / nesting / depth / variable / compound / argument limits with SQLite's
 *        messages (nesting depths measured on 3.54.0), the error-ordering rule, spans, and
 *        print / dump buffer handling.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "sql/parse.h"

static char *repeat(const char *head, const char *unit, int n, const char *mid, const char *tail,
                    int ntail)
{
    size_t len = strlen(head) + strlen(unit) * (size_t)n + strlen(mid) +
                 strlen(tail) * (size_t)ntail + 1;
    char *s = malloc(len);
    if (!s)
        exit(2);
    strcpy(s, head);
    for (int i = 0; i < n; i++)
        strcat(s, unit);
    strcat(s, mid);
    for (int i = 0; i < ntail; i++)
        strcat(s, tail);
    return s;
}

/* rc and message of parsing sql (message copied before the parse is freed) */
static int parse_msg(const char *sql, char *msg, size_t cap)
{
    idb_sql_parsed ps;
    idb_sql_error err;
    int rc = idb_sql_parse(sql, -1, NULL, &ps, &err);
    snprintf(msg, cap, "%s", rc ? err.msg : "");
    idb_sql_parsed_free(&ps);
    return rc;
}

static void check_script(void)
{
    const char *script = ";; SELECT 1; SELECT 2 ;\n-- c\nCREATE TABLE x(a); ; ";
    const char *z = script;
    int kinds[8], n = 0;

    for (;;) {
        idb_sql_parsed ps;
        idb_sql_error err;
        CHECK_EQ_INT(idb_sql_parse(z, -1, NULL, &ps, &err), IDB_SQL_OK);
        if (!ps.stmt) {
            CHECK_EQ_INT(ps.tail, strlen(z));
            idb_sql_parsed_free(&ps);
            break;
        }
        if (n < 8)
            kinds[n++] = ps.stmt->kind;
        z += ps.tail;
        idb_sql_parsed_free(&ps);
    }
    CHECK_EQ_INT(n, 3);
    CHECK_EQ_INT(kinds[0], IDB_SQL_STMT_SELECT);
    CHECK_EQ_INT(kinds[2], IDB_SQL_STMT_CREATE_TABLE);

    /* the tail starts after the ';', and what follows is not read (SQLite stops there too) */
    idb_sql_parsed ps;
    idb_sql_error err;
    CHECK_EQ_INT(idb_sql_parse("SELECT 1; !!", -1, NULL, &ps, &err), IDB_SQL_OK);
    CHECK_EQ_INT(ps.tail, 9);
    CHECK(ps.stmt && ps.stmt->text.len == 8);
    idb_sql_parsed_free(&ps);
    /* nbytes stops the input, and so does an embedded NUL */
    CHECK_EQ_INT(idb_sql_parse("SELECT 12345", 8, NULL, &ps, &err), IDB_SQL_OK);
    CHECK(ps.stmt && strcmp(ps.stmt->u.select->result->items[0].expr->text, "1") == 0);
    idb_sql_parsed_free(&ps);
    CHECK_EQ_INT(idb_sql_parse("SELECT 7\0 garbage", 18, NULL, &ps, &err), IDB_SQL_OK);
    CHECK_EQ_INT(ps.tail, 8);
    idb_sql_parsed_free(&ps);
    CHECK_EQ_INT(idb_sql_parse("   ", -1, NULL, &ps, &err), IDB_SQL_OK);
    CHECK(ps.stmt == NULL);
    idb_sql_parsed_free(&ps);
    CHECK_EQ_INT(idb_sql_parse(NULL, -1, NULL, &ps, &err), IDB_SQL_ERROR);
    idb_sql_parsed_free(&ps);
}

static void check_params(void)
{
    idb_sql_parsed ps;
    idb_sql_error err;

    CHECK_EQ_INT(idb_sql_parse("SELECT ?, :a, ?5, ?, :a, @b, ?2", -1, NULL, &ps, &err), 0);
    CHECK_EQ_INT(ps.nvar, 7);
    const idb_sql_list *r = ps.stmt->u.select->result;
    int want[] = {1, 2, 5, 6, 2, 7, 2};
    for (int i = 0; i < 7; i++)
        CHECK_EQ_INT(r->items[i].expr->var_index, want[i]);
    CHECK_EQ_INT(ps.nparams, 3);  /* :a, ?5, @b; ?2 shares :a's number, so no new name (SQLite) */
    CHECK(strcmp(ps.params[0].name, ":a") == 0 && ps.params[0].index == 2);
    idb_sql_parsed_free(&ps);
}

static void check_limit(const char *sql, const char *want)
{
    char msg[256];
    int rc = parse_msg(sql, msg, sizeof msg);
    if (want ? (rc == 0 || strcmp(msg, want) != 0) : rc != 0)
        fprintf(stderr, "limit case (%.60s...): got rc=%d '%s', want '%s'\n", sql, rc, msg,
                want ? want : "ok");
    CHECK(want ? rc != 0 && strcmp(msg, want) == 0 : rc == 0);
}

/* "Recursion limit" thresholds measured on SQLite 3.54.0 (first failing nesting n). */
static void check_nesting(void)
{
    static const struct { const char *head, *unit, *mid, *tail; int first_bad; } cases[] = {
        {"SELECT ", "(", "1", ")", 2494},
        {"SELECT ", "1 + (", "1", ")", 832},
        {"SELECT ", "f(1, ", "1", ")", 499},
        {"SELECT ", "CASE WHEN 1 THEN ", "1", " END", 499},
        {"SELECT ", "(SELECT ", "1", ")", 499},
        {"SELECT ", "1 IN (", "1", ")", 832},
        {"SELECT * FROM ", "(SELECT * FROM ", "t", ")", 416},
        {"SELECT 1 FROM t WHERE ", "(", "1", ")", 2493},
        {"SELECT ", "NOT (", "1", ")", 1247},
        {"SELECT ", "EXISTS (SELECT ", "1", ")", 416},
        {"SELECT ", "(1, ", "1", ")", 832},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int n = cases[i].first_bad;
        char *ok = repeat(cases[i].head, cases[i].unit, n - 1, cases[i].mid, cases[i].tail, n - 1);
        char *bad = repeat(cases[i].head, cases[i].unit, n, cases[i].mid, cases[i].tail, n);
        char msg[256];
        CHECK(parse_msg(ok, msg, sizeof msg) == 0 || strcmp(msg, "Recursion limit") != 0);
        CHECK(parse_msg(bad, msg, sizeof msg) != 0 && strcmp(msg, "Recursion limit") == 0);
        free(ok);
        free(bad);
    }
}

static void check_limits(void)
{
    const char *deep = "Expression tree is too large (maximum depth 1000)";
    char *s = repeat("SELECT 1", " + 1", 999, "", "", 0);
    check_limit(s, NULL);
    free(s);
    s = repeat("SELECT 1", " + 1", 1000, "", "", 0);
    check_limit(s, deep);
    free(s);
    s = repeat("SELECT ", "NOT ", 1000, "1", "", 0);
    check_limit(s, deep);
    free(s);
    s = repeat("SELECT 1", " UNION SELECT 1", 499, "", "", 0);
    check_limit(s, NULL);
    free(s);
    s = repeat("SELECT 1", " UNION SELECT 1", 500, "", "", 0);
    check_limit(s, "too many terms in compound SELECT");
    free(s);
    s = repeat("SELECT f(1", ", 1", 1000, ")", "", 0);
    check_limit(s, "too many arguments on function f");
    free(s);
    check_limit("SELECT ?32766", NULL);
    check_limit("SELECT ?32767", "variable number must be between ?1 and ?32766");

    idb_sql_parse_opts o = {0};
    idb_sql_parsed ps;
    idb_sql_error err;
    o.max_sql_length = 5;
    CHECK_EQ_INT(idb_sql_parse("SELECT 1", -1, &o, &ps, &err), IDB_SQL_TOOBIG);
    idb_sql_parsed_free(&ps);
    o.max_sql_length = 0;
    o.max_variable_number = 3;
    CHECK_EQ_INT(idb_sql_parse("SELECT ?4", -1, &o, &ps, &err), IDB_SQL_ERROR);
    CHECK(strcmp(err.msg, "variable number must be between ?1 and ?3") == 0);
    idb_sql_parsed_free(&ps);
}

/* An action error is replaced by a syntax error on the same token, and final on the next. */
static void check_error_order(void)
{
    check_limit("SELECT ?0", "variable number must be between ?1 and ?32766");
    check_limit("SELECT ?0 1", "near \"1\": syntax error");
    check_limit("SELECT ?0, 1 2", "variable number must be between ?1 and ?32766");
    check_limit("SELECT * FROM t ON 1 2", "near \"2\": syntax error");
    check_limit("SELECT * FROM t ON 1", "a JOIN clause is required before ON");
    check_limit("SELECT ?0 !", "unrecognized token: \"!\"");
    check_limit("SELECT 1; !", NULL);
}

static void check_spans_and_buffers(void)
{
    idb_sql_parsed ps;
    idb_sql_error err;
    const char *sql = "SELECT a  +  1 , b AS x FROM t";

    CHECK_EQ_INT(idb_sql_parse(sql, -1, NULL, &ps, &err), 0);
    const idb_sql_item *it = &ps.stmt->u.select->result->items[0];
    CHECK_EQ_INT(it->span.off, 7);
    CHECK(strncmp(ps.sql + it->span.off, "a  +  1 ", it->span.len) == 0 && it->span.len == 8);
    char small[8];
    size_t need = idb_sql_print(ps.stmt, small, sizeof small);
    CHECK(need > sizeof small && strlen(small) == sizeof small - 1);
    CHECK_EQ_INT(idb_sql_print(ps.stmt, NULL, 0), need);
    char *full = malloc(need + 1);
    CHECK_EQ_INT(idb_sql_print(ps.stmt, full, need + 1), need);
    CHECK(full && strcmp(full, "SELECT (a + 1), b AS x FROM t") == 0);
    free(full);
    CHECK(idb_sql_dump(NULL, NULL, 0, small, sizeof small) == 5 && strcmp(small, "empty") == 0);
    idb_sql_parsed_free(&ps);
    idb_sql_parsed_free(NULL);
}

IDB_TEST_MAIN("test_sql_parse")
{
    check_script();
    check_params();
    check_nesting();
    check_limits();
    check_error_order();
    check_spans_and_buffers();
    return 0;
}
