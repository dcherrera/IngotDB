/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_cli_sql.c
 * @brief ingotdb sql (docs/cli.md) in this process: --write creates and writes, the default is
 *        read-only, the three output forms byte for byte (columns, --tsv, --json), every storage
 *        class, the prompt with .tables / .schema / .quit and a statement over two lines,
 *        errors (exit 1) and usage (exit 2); and check --deep on a store whose SQL tables have
 *        indexes (the check builds SQL index keys as the engine writes them).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "../tools/ingotdb_cli.h"

static char STORE[600], OUT[64 * 1024];

static int run_in(const char *input, int argc, const char **argv)
{
    FILE *f = tmpfile(), *in = NULL;
    size_t n;
    int st;

    OUT[0] = 0;
    if (!f)
        return -1;
    if (input) {
        in = tmpfile();
        fputs(input, in);
        rewind(in);
    }
    idb_cli_set_input(in);
    st = idb_cli_run(argc, (char **)argv, f, f);
    idb_cli_set_input(NULL);
    if (in)
        fclose(in);
    rewind(f);
    n = fread(OUT, 1, sizeof OUT - 1, f);
    OUT[n] = 0;
    fclose(f);
    return st;
}

static int sql(const char *mode, const char *q)
{
    const char *a[] = {"ingotdb", "sql", STORE, mode, q};
    if (!mode)
        return run_in(NULL, 4, (const char *[]){"ingotdb", "sql", STORE, q});
    return run_in(NULL, 5, a);
}

#define EXPECT_OUT(want)                                                            \
    do {                                                                            \
        CHECK(strcmp(OUT, want) == 0);                                              \
        if (strcmp(OUT, want) != 0)                                                 \
            fprintf(stderr, "--- want\n%s--- got\n%s---\n", want, OUT);             \
    } while (0)

static void test_write_and_read(void)
{
    CHECK_EQ_INT(sql("--write",
                     "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT UNIQUE, score REAL, data BLOB);"
                     "CREATE INDEX t_score ON t(score, name);"
                     "INSERT INTO t VALUES (1, 'alpha', 1.5, x'00ff'), (2, 'tab\there', NULL, NULL),"
                     " (3, 'quote\"q', -0.25, x'')"),
                 0);
    EXPECT_OUT("");
    CHECK_EQ_INT(sql(NULL, "SELECT id, name, score, data FROM t ORDER BY id"), 0);
    EXPECT_OUT("id  name      score  data   \n" /* widths in bytes: the tab counts one */
               "--  --------  -----  -------\n"
               "1   alpha     1.5    x'00ff'\n"
               "2   tab\there                \n"
               "3   quote\"q   -0.25  x''    \n");
    CHECK_EQ_INT(sql("--tsv", "SELECT id, name, score, data FROM t ORDER BY id"), 0);
    EXPECT_OUT("id\tname\tscore\tdata\n"
               "1\talpha\t1.5\tx'00ff'\n"
               "2\ttab\\there\t\\N\t\\N\n"
               "3\tquote\"q\t-0.25\tx''\n");
    CHECK_EQ_INT(sql("--json", "SELECT id, name, score, data FROM t ORDER BY id"), 0);
    EXPECT_OUT("[{\"id\":1,\"name\":\"alpha\",\"score\":1.5,\"data\":\"00ff\"},\n"
               "{\"id\":2,\"name\":\"tab\\there\",\"score\":null,\"data\":null},\n"
               "{\"id\":3,\"name\":\"quote\\\"q\",\"score\":-0.25,\"data\":\"\"}]\n");
    CHECK_EQ_INT(sql("--json", "SELECT id FROM t WHERE id > 99"), 0); /* no rows: nothing */
    EXPECT_OUT("");
}

static void test_readonly_and_errors(void)
{
    CHECK_EQ_INT(sql(NULL, "INSERT INTO t(name) VALUES ('nope')"), 1);
    CHECK(strstr(OUT, "attempt to write a readonly database") != NULL);
    CHECK_EQ_INT(sql(NULL, "SELECT nosuch FROM t"), 1);
    CHECK(strstr(OUT, "no such column: nosuch") != NULL);
    CHECK_EQ_INT(sql("--write", "INSERT INTO t(name) VALUES ('alpha')"), 1);
    CHECK(strstr(OUT, "UNIQUE constraint failed: t.name") != NULL);
    CHECK_EQ_INT(run_in(NULL, 2, (const char *[]){"ingotdb", "sql"}), 2);
    CHECK_EQ_INT(run_in(NULL, 6, (const char *[]){"ingotdb", "sql", STORE, "a", "b", "c"}), 2);
    CHECK_EQ_INT(run_in(NULL, 4, (const char *[]){"ingotdb", "sql", "no/such/store.idb", "SELECT 1"}), 1);
}

static void test_prompt(void)
{
    const char *argv[] = {"ingotdb", "sql", STORE, "--tsv"};

    CHECK_EQ_INT(run_in(".tables\n.schema t\nSELECT count(*)\n  FROM t;\n.bogus\nSELECT 7\n", 4, argv), 1);
    EXPECT_OUT("t\n"
               "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT UNIQUE, score REAL, data BLOB);\n"
               "CREATE INDEX t_score ON t(score, name);\n"
               "count(*)\n3\n"
               "ingotdb: sql: unknown command .bogus (.help)\n"
               "7\n7\n");
    CHECK_EQ_INT(run_in("SELECT 1;\n.quit\nSELECT 2;\n", 4, argv), 0);
    EXPECT_OUT("1\n1\n");
}

static void test_check_deep(void)
{
    const char *argv[] = {"ingotdb", "check", STORE, "--deep"};

    CHECK_EQ_INT(sql("--write", "CREATE TABLE m(a, b TEXT); CREATE INDEX m_a ON m(a); "
                                "CREATE UNIQUE INDEX m_ab ON m(b, a); INSERT INTO m VALUES (1, 'x'), "
                                "(1.0, 'y'), ('one', NULL), (x'01', 'z'), (NULL, 'n'), (9007199254740993, 'big')"),
                 0);
    CHECK_EQ_INT(run_in(NULL, 4, argv), 0);
    CHECK(strstr(OUT, "result: ok") != NULL);
    if (!strstr(OUT, "result: ok"))
        fprintf(stderr, "%s", OUT);
}

IDB_TEST_MAIN("test_cli_sql")
{
    snprintf(STORE, sizeof STORE, "%s/s.idb", idb_test_dir("cli_sql"));
    test_write_and_read();
    test_readonly_and_errors();
    test_prompt();
    test_check_deep();
    return 0;
}
