/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_cli_schema.c
 * @brief import-sqlite --schema and verify-against-sqlite --schema on a synthetic SQLite
 *        database (INTEGER PRIMARY KEY, AUTOINCREMENT with the counter at and above the largest
 *        rowid, a text key, a table without one, every storage class, -0.0, INT64 extremes, a
 *        2,500-row table across import batches, unique and two-column indexes): import, verify
 *        ok, check --deep ok, the rows read back through the engine; then verify catches a
 *        changed value, a missing and an extra row, a moved counter, and an index on one side only;
 *        a schema the engine refuses (a view) or a virtual table leaves the store empty.
 *        Built only with the fetched SQLite (make cli-sqlite-test, run by make difftest).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "../tools/ingotdb_cli.h"
#include "ingotdb.h"
#include "sqlite3.h"

static char BASE[600], DB[700], STORE[700], OUT[256 * 1024];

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

static void exec(const char *path, const char *sql)
{
    sqlite3 *s = NULL;
    char *msg = NULL;

    CHECK_EQ_INT(sqlite3_open(path, &s), SQLITE_OK);
    CHECK_EQ_INT(sqlite3_exec(s, sql, NULL, NULL, &msg), SQLITE_OK);
    if (msg)
        fprintf(stderr, "sqlite: %s\n", msg);
    sqlite3_free(msg);
    sqlite3_close(s);
}

static int import(const char *db, const char *store)
{
    const char *a[] = {"ingotdb", "import-sqlite", "--schema", db, store};
    return run(5, a);
}

static int verify(void)
{
    const char *a[] = {"ingotdb", "verify-against-sqlite", "--schema", DB, STORE};
    return run(5, a);
}

static int sql(const char *q)
{
    const char *a[] = {"ingotdb", "sql", STORE, "--write", "--tsv", q};
    return run(6, a);
}

static void make_db(void)
{
    exec(DB, "CREATE TABLE q(id INTEGER PRIMARY KEY AUTOINCREMENT, who TEXT NOT NULL, n INTEGER);"
             "CREATE TABLE at_max(id INTEGER PRIMARY KEY AUTOINCREMENT, x);"
             "CREATE TABLE kv(k TEXT PRIMARY KEY, v, w REAL);"
             "CREATE TABLE nokey(a, b);"
             "CREATE UNIQUE INDEX q_who ON q(who);"
             "CREATE INDEX kv_vw ON kv(v, w);"
             "WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 2500) "
             "INSERT INTO q(who, n) SELECT 'w' || i, i % 7 FROM c;"
             "DELETE FROM q WHERE id > 2490;" /* counter 2500 above the largest rowid 2490 */
             "INSERT INTO at_max(x) VALUES (1), (2);" /* counter == largest rowid */
             "INSERT INTO kv VALUES ('i', 9223372036854775807, -0.0), ('j', -9223372036854775808, 1e308),"
             " ('t', 'text', NULL), ('b', x'00ff00', 0.1), ('n', NULL, 2.5), ('', '', -1);"
             "INSERT INTO nokey VALUES (1, 'x'), (1, 'x'), (NULL, x'');");
}

static void test_roundtrip(void)
{
    CHECK_EQ_INT(import(DB, STORE), 0);
    CHECK(strstr(OUT, "imported q: 2490 rows") && strstr(OUT, "imported kv: 6 rows") &&
          strstr(OUT, "import done: 6 objects"));
    CHECK_EQ_INT(verify(), 0);
    CHECK(strstr(OUT, "verified q: 2490 rows match") && strstr(OUT, "verify: ok"));
    if (!strstr(OUT, "verify: ok"))
        fprintf(stderr, "%s", OUT);
    CHECK_EQ_INT(run(4, (const char *[]){"ingotdb", "check", STORE, "--deep"}), 0);
    CHECK_EQ_INT(sql("SELECT k, typeof(v), w FROM kv WHERE v IS NOT NULL ORDER BY k"), 0);
    CHECK(strcmp(OUT, "k\ttypeof(v)\tw\n\ttext\t-1\nb\tblob\t0.10000000000000001\ni\tinteger\t0\n"
                      "j\tinteger\t1e+308\nt\ttext\t\\N\n") == 0);
}

/* Each change must make verify fail with its message, then be undone. */
static void expect_caught(const char *change, const char *message, const char *undo)
{
    CHECK_EQ_INT(sql(change), 0);
    CHECK_EQ_INT(verify(), 1);
    CHECK(strstr(OUT, message) != NULL);
    if (!strstr(OUT, message))
        fprintf(stderr, "want [%s] in:\n%s", message, OUT);
    if (undo)
        CHECK_EQ_INT(sql(undo), 0);
}

static void test_caught(void)
{
    expect_caught("UPDATE kv SET w = 1e307 WHERE k = 'j'", "kv row 2 column w differs",
                  "UPDATE kv SET w = 1e308 WHERE k = 'j'");
    expect_caught("UPDATE kv SET v = '9223372036854775807' WHERE k = 'i'", "kv row 1 column v differs",
                  "UPDATE kv SET v = 9223372036854775807 WHERE k = 'i'");
    expect_caught("DELETE FROM nokey WHERE rowid = 3", "nokey: SQLite has more rows",
                  "INSERT INTO nokey(rowid, a, b) VALUES (3, NULL, x'')");
    expect_caught("INSERT INTO nokey VALUES (4, 4)", "nokey: the store has more rows",
                  "DELETE FROM nokey WHERE rowid = 4");
    CHECK_EQ_INT(verify(), 0); /* back to equal */
    /* The counter carried over (the next id is 2501, not 2491); a store ahead of SQLite's is caught. */
    expect_caught("INSERT INTO q(who) VALUES ('next')", "q: AUTOINCREMENT counter 2500, the store has 2501", NULL);
    CHECK_EQ_INT(sql("SELECT id FROM q WHERE who = 'next'"), 0);
    CHECK(strcmp(OUT, "id\n2501\n") == 0);
    /* Schema objects on one side only (no DROP yet, so these come last). */
    expect_caught("CREATE INDEX extra ON kv(w)", "index extra: not in SQLite", NULL);
    exec(DB, "CREATE INDEX only_sqlite ON nokey(a)");
    CHECK_EQ_INT(verify(), 1);
    CHECK(strstr(OUT, "index only_sqlite: missing in the store") != NULL);
}

static void test_refused(void)
{
    char db2[800], st2[800];

    snprintf(db2, sizeof db2, "%s/norowid.db", BASE);
    snprintf(st2, sizeof st2, "%s/norowid.idb", BASE);
    exec(db2, "CREATE TABLE t(a); INSERT INTO t VALUES (1); CREATE TABLE w(a PRIMARY KEY) WITHOUT ROWID;");
    CHECK_EQ_INT(import(db2, st2), 1);
    CHECK(strstr(OUT, "table w: unsupported: WITHOUT ROWID") != NULL);
    CHECK_EQ_INT(run(5, (const char *[]){"ingotdb", "sql", st2, "--tsv", "SELECT count(*) FROM t"}), 1);
    CHECK(strstr(OUT, "no such table: t") != NULL); /* nothing was imported */

    /* A view comes over as its text (a trailing comment kept, as SQLite keeps it) and reads. */
    snprintf(db2, sizeof db2, "%s/view.db", BASE);
    snprintf(st2, sizeof st2, "%s/view.idb", BASE);
    exec(db2, "CREATE TABLE t(a); INSERT INTO t VALUES (1), (2); CREATE VIEW v AS SELECT a * 2 AS d FROM t -- x\n;");
    CHECK_EQ_INT(import(db2, st2), 0);
    CHECK_EQ_INT(run(5, (const char *[]){"ingotdb", "sql", st2, "--tsv", "SELECT * FROM v ORDER BY d"}), 0);
    CHECK(strcmp(OUT, "d\n2\n4\n") == 0);
    CHECK_EQ_INT(run(5, (const char *[]){"ingotdb", "verify-against-sqlite", "--schema", db2, st2}), 0);

    snprintf(db2, sizeof db2, "%s/fts.db", BASE);
    snprintf(st2, sizeof st2, "%s/fts.idb", BASE);
    exec(db2, "CREATE TABLE t(a); CREATE VIRTUAL TABLE f USING fts5(body); INSERT INTO f VALUES ('x');");
    CHECK_EQ_INT(import(db2, st2), 1);
    CHECK(strstr(OUT, "f: virtual tables are not imported yet") != NULL);
    CHECK_EQ_INT(run(4, (const char *[]){"ingotdb", "import-sqlite", "--schema", db2}), 2);
}

IDB_TEST_MAIN("test_cli_schema")
{
    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("cli_schema"));
    snprintf(DB, sizeof DB, "%s/src.db", BASE);
    snprintf(STORE, sizeof STORE, "%s/dst.idb", BASE);
    make_db();
    test_roundtrip();
    test_caught();
    test_refused();
    return 0;
}
