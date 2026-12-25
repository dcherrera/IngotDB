/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_cli_sqlite.c
 * @brief import-sqlite and verify-against-sqlite (spec §15.1 steps 2-3) on a synthetic SQLite
 *        database: an INTEGER PRIMARY KEY table with an index, NOT NULL and a default, a text
 *        key, a table with no key (rowid), a big blob; verify passes, then catches a changed
 *        value, an extra row and a missing row; a value of the wrong class is refused.
 *        Built only with the fetched SQLite (make cli-sqlite-test, run by make difftest).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>
#include <string.h>

#include "../tools/ingotdb_cli.h"
#include "ingotdb.h"
#include "sqlite3.h"

static char BASE[600], DB[700], STORE[700], OUT[64 * 1024];

static int run(int argc, const char **argv)
{
    FILE *f = tmpfile();
    size_t n;
    int st;

    OUT[0] = 0;
    if (!f)
        return -1;
    st = idb_cli_run(argc, (char **)argv, f, f);
    rewind(f);
    n = fread(OUT, 1, sizeof OUT - 1, f);
    OUT[n] = 0;
    fclose(f);
    return st;
}

static void exec(sqlite3 *s, const char *sql)
{
    char *msg = NULL;

    CHECK_EQ_INT(sqlite3_exec(s, sql, NULL, NULL, &msg), SQLITE_OK);
    if (msg)
        fprintf(stderr, "sqlite: %s\n", msg);
    sqlite3_free(msg);
}

static void make_db(void)
{
    sqlite3 *s = NULL;
    sqlite3_stmt *st = NULL;
    static uint8_t big[200000];

    CHECK_EQ_INT(sqlite3_open(DB, &s), SQLITE_OK);
    exec(s, "CREATE TABLE msgs (id INTEGER PRIMARY KEY, session TEXT NOT NULL, body TEXT, "
            "data BLOB, score REAL DEFAULT 1.5);"
            "CREATE INDEX msgs_session ON msgs(session);"
            "CREATE TABLE kv (k TEXT PRIMARY KEY, v INTEGER);"
            "CREATE TABLE nopk (a TEXT, b INTEGER);"
            "INSERT INTO kv VALUES ('b', 2), ('a', 1), ('', 0), ('zz', NULL);"
            "INSERT INTO nopk VALUES ('x', 1), ('x', 1), (NULL, 3);");
    CHECK_EQ_INT(sqlite3_prepare_v2(s, "INSERT INTO msgs VALUES (?1, ?2, ?3, ?4, ?5)", -1, &st,
                                    NULL),
                 SQLITE_OK);
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 7);
    for (int i = 1; i <= 300; i++) {
        char sess[32], body[64];

        snprintf(sess, sizeof sess, "s%d", i % 7);
        snprintf(body, sizeof body, "message %d\twith a tab", i);
        sqlite3_bind_int(st, 1, i * 3);
        sqlite3_bind_text(st, 2, sess, -1, SQLITE_TRANSIENT);
        if (i % 5)
            sqlite3_bind_text(st, 3, body, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(st, 3);
        if (i == 7)
            sqlite3_bind_blob(st, 4, big, sizeof big, SQLITE_STATIC);
        else
            sqlite3_bind_blob(st, 4, body, 5, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 5, i / 3.0);
        CHECK_EQ_INT(sqlite3_step(st), SQLITE_DONE);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    sqlite3_close(s);
}

static void change(const char *sql)
{
    sqlite3 *s = NULL;

    CHECK_EQ_INT(sqlite3_open(DB, &s), SQLITE_OK);
    exec(s, sql);
    sqlite3_close(s);
}

IDB_TEST_MAIN("test_cli_sqlite")
{
    const char *imp[] = {"ingotdb", "import-sqlite", DB, STORE};
    const char *ver[] = {"ingotdb", "verify-against-sqlite", DB, STORE};

    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_cli_sqlite"));
    snprintf(DB, sizeof DB, "%.500s/src.db", BASE);
    snprintf(STORE, sizeof STORE, "%.500s/store.idb", BASE);
    make_db();
    CHECK_EQ_INT(run(4, imp), 0);
    CHECK(strstr(OUT, "imported msgs: 300 rows") != NULL);
    CHECK(strstr(OUT, "imported index msgs_session") != NULL);
    CHECK(strstr(OUT, "imported nopk: 3 rows") != NULL);
    CHECK_EQ_INT(run(4, ver), 0);
    CHECK(strstr(OUT, "verified msgs: 300 rows match") != NULL);
    CHECK(strstr(OUT, "verified kv: 4 rows match") != NULL);
    {
        const char *chk[] = {"ingotdb", "check", STORE, "--deep"};

        CHECK_EQ_INT(run(4, chk), 0); /* the index, the big blob's extent, every row */
        CHECK(strstr(OUT, "table msgs: 300 rows, 1 indexes") != NULL);
    }
    change("UPDATE msgs SET score = score + 1e-9 WHERE id = 30");
    CHECK_EQ_INT(run(4, ver), 1);
    CHECK(strstr(OUT, "msgs row 10 column score differs") != NULL);
    change("UPDATE msgs SET score = 10.0 WHERE id = 30");
    change("INSERT INTO kv VALUES ('zzz', 9)");
    CHECK_EQ_INT(run(4, ver), 1);
    CHECK(strstr(OUT, "kv: SQLite has more rows") != NULL);
    change("DELETE FROM nopk WHERE b = 3");
    CHECK_EQ_INT(run(4, ver), 1);
    CHECK(strstr(OUT, "nopk: the store has more rows") != NULL);
    {
        char store2[720];
        const char *imp2[] = {"ingotdb", "import-sqlite", DB, store2, "bad"};

        change("CREATE TABLE bad (x INTEGER); INSERT INTO bad VALUES (1), ('two')");
        snprintf(store2, sizeof store2, "%.500s/store2.idb", BASE);
        CHECK_EQ_INT(run(5, imp2), 1);
        CHECK(strstr(OUT, "bad row 2 column x: a text value in a int column") != NULL);
    }
    return 0;
}
