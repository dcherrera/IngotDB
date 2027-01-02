/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file test_sql_schema.c
 * @brief Phase 17 on storage (make test; SQLite's answers are test_sql_ddl_oracle's): DROP TABLE
 *        / INDEX through commit, recovery, seal, compaction and check; ADD COLUMN defaults in
 *        sealed and compacted rows; user_version in the schema record (format 3 only while it is
 *        not 0); re-prepare across handles; history's ADD COLUMNs at every open; queue's claim
 *        and drain lock under four processes.
 *
 * @status Test.
 * @issues None
 * @todo None
 */
#include "test_harness.h"
#include "test_spawn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "idb_internal.h"
#include "idb_schema.h"
#include "sql/stmt.h"
#include "sql/table.h"
#include "sql/vdbe.h"

static char DIR[600];
static char OUT[4096];

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    return db;
}

/* One statement: its rows "a,b;" then "ok", or "error <extended code>: <message>". */
static const char *run(idb_sql_conn *c, const char *sql)
{
    idb_sql_prep *s = NULL;
    size_t n = 0;
    int rc = idb_sql_prepare(c, sql, -1, &s, NULL);

    OUT[0] = 0;
    if (rc || !s) {
        snprintf(OUT, sizeof OUT, "error %d: %s", idb_sql_conn_errcode(c), idb_sql_conn_errmsg(c));
        return OUT;
    }
    while ((rc = idb_sql_prep_step(s)) == IDB_VM_ROW) {
        for (int i = 0; i < idb_sql_prep_column_count(s) && n < sizeof OUT - 64; i++) {
            idb_sql_value *v = idb_sql_column_value(s, i);
            if (v->type == IDB_SQL_NULL)
                n += (size_t)snprintf(OUT + n, sizeof OUT - n, "%sNULL", i ? "," : "");
            else if (v->type == IDB_SQL_INTEGER)
                n += (size_t)snprintf(OUT + n, sizeof OUT - n, "%s%lld", i ? "," : "", (long long)v->i);
            else if (v->type == IDB_SQL_FLOAT)
                n += (size_t)snprintf(OUT + n, sizeof OUT - n, "%s%g", i ? "," : "", v->r);
            else
                n += (size_t)snprintf(OUT + n, sizeof OUT - n, "%s%.*s", i ? "," : "", (int)v->n, v->z ? v->z : "");
        }
        n += (size_t)snprintf(OUT + n, sizeof OUT - n, ";");
    }
    if (rc == IDB_VM_DONE)
        snprintf(OUT + n, sizeof OUT - n, "ok");
    else
        snprintf(OUT + n, sizeof OUT - n, "error %d: %s", idb_sql_conn_errcode(c), idb_sql_conn_errmsg(c));
    idb_sql_prep_finalize(s);
    return OUT;
}

#define IS(c, sql, want)                                                                 \
    do {                                                                                 \
        const char *got_ = run(c, sql);                                                  \
        CHECK(strcmp(got_, want) == 0);                                                  \
        if (strcmp(got_, want) != 0)                                                     \
            fprintf(stderr, "  %s\n    got  %s\n    want %s\n", sql, got_, want);        \
    } while (0)

/* Freeze the log (a commit past a tiny limit) and seal every frozen one. */
static void seal_all(idb *db, idb_sql_conn *c)
{
    db->log_limit = 1;
    IS(c, "INSERT INTO pad VALUES (1)", "ok");
    db->log_limit = 64u << 20;
    while (idb_seal_step(db) == 1)
        ;
}

static int check_ok(void)
{
    char report[4096];
    int rc = idb_check(DIR, IDB_CHECK_DEEP, report, sizeof report);

    if (rc)
        fprintf(stderr, "idb_check %s:\n%s", DIR, report);
    return rc == 0;
}

static uint32_t record_format(idb *db)
{
    idb_txn *t = NULL;
    idb_buf b = {0};
    uint32_t f = 0;

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    idb_schema_encode(t->schema, &b);
    if (b.len >= 4)
        f = (uint32_t)b.p[0] | (uint32_t)b.p[1] << 8 | (uint32_t)b.p[2] << 16 | (uint32_t)b.p[3] << 24;
    idb_buf_free(&b);
    idb_rollback(t);
    return f;
}

/* ---- DROP through every storage path ---- */

static void drop_storage(void)
{
    idb *db;
    idb_sql_conn *c;

    idb_vt_rmtree(DIR);
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "CREATE TABLE pad(x)", "ok");
    IS(c, "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v TEXT UNIQUE)", "ok");
    IS(c, "CREATE TABLE b(k, v)", "ok");
    IS(c, "CREATE INDEX bk ON b(k)", "ok");
    IS(c, "INSERT INTO a(v) VALUES ('x'), ('y'), ('z')", "ok");
    IS(c, "INSERT INTO b VALUES (1, 'one'), (2, 'two')", "ok");
    seal_all(db, c); /* a's rows and its counter in a segment and the manifest */
    IS(c, "DROP TABLE a", "ok");
    IS(c, "DROP INDEX bk", "ok");
    IS(c, "BEGIN", "ok"); /* rows written, then their table dropped, in one transaction */
    IS(c, "CREATE TABLE tmp(q INTEGER PRIMARY KEY AUTOINCREMENT, w)", "ok");
    IS(c, "INSERT INTO tmp(w) VALUES (1), (2)", "ok");
    IS(c, "INSERT INTO b VALUES (3, 'three')", "ok");
    IS(c, "DROP TABLE tmp", "ok");
    IS(c, "COMMIT", "ok");
    idb_sql_conn_close(c);
    idb_close(db);
    db = open_db(); /* recovery replays the logs: no frame names a table it cannot find */
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "SELECT type, name FROM sqlite_schema", "table,pad;table,b;ok");
    IS(c, "SELECT * FROM a", "error 1: no such table: a");
    IS(c, "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v TEXT UNIQUE)", "ok");
    IS(c, "INSERT INTO a(v) VALUES ('new')", "ok");
    IS(c, "SELECT * FROM a", "1,new;ok"); /* a new id: the old rows and counter are not its */
    seal_all(db, c); /* the dropped table's counter leaves the manifest */
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    CHECK(db->clast.dropped >= 5); /* a's 3 rows + the old v index entries went */
    idb_sql_conn_close(c);
    idb_close(db);
    CHECK(check_ok());
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "SELECT * FROM a", "1,new;ok");
    IS(c, "SELECT k, v FROM b ORDER BY k", "1,one;2,two;3,three;ok");
    idb_sql_conn_close(c);
    idb_close(db);
}

/* ---- ADD COLUMN: old rows read the default in the memtable, a segment and after compaction ---- */

static void add_column_storage(void)
{
    idb *db;
    idb_sql_conn *c;

    idb_vt_rmtree(DIR);
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "CREATE TABLE pad(x)", "ok");
    IS(c, "CREATE TABLE e(id INTEGER PRIMARY KEY, s TEXT)", "ok");
    IS(c, "INSERT INTO e VALUES (1, 'a'), (2, 'b')", "ok");
    seal_all(db, c);
    IS(c, "ALTER TABLE e ADD COLUMN n INTEGER NOT NULL DEFAULT 7", "ok");
    IS(c, "ALTER TABLE e ADD COLUMN r REAL DEFAULT 2", "ok");
    IS(c, "INSERT INTO e(id, s) VALUES (3, 'c')", "ok");
    IS(c, "SELECT id, n, r FROM e ORDER BY id", "1,7,2;2,7,2;3,7,2;ok");
    IS(c, "SELECT typeof(n), typeof(r) FROM e WHERE id = 1", "integer,real;ok");
    seal_all(db, c);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    idb_sql_conn_close(c);
    idb_close(db);
    CHECK(check_ok());
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "SELECT id, s, n, r FROM e ORDER BY id", "1,a,7,2;2,b,7,2;3,c,7,2;ok");
    IS(c, "SELECT sql FROM sqlite_schema WHERE name = 'e'",
       "CREATE TABLE e(id INTEGER PRIMARY KEY, s TEXT, n INTEGER NOT NULL DEFAULT 7, r REAL DEFAULT 2);ok");
    idb_sql_conn_close(c);
    idb_close(db);
}

/* ---- user_version ---- */

static void user_version(void)
{
    idb *db;
    idb_sql_conn *c;

    idb_vt_rmtree(DIR);
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "CREATE TABLE t(x)", "ok");
    CHECK_EQ_INT(record_format(db), 1); /* no user_version: the record stays format 1 */
    IS(c, "PRAGMA user_version = 12", "ok");
    CHECK_EQ_INT(record_format(db), 3);
    IS(c, "CREATE TABLE t2(y)", "ok"); /* a later schema change keeps it */
    IS(c, "PRAGMA user_version", "12;ok");
    IS(c, "BEGIN", "ok");
    IS(c, "PRAGMA user_version = 13", "ok");
    IS(c, "PRAGMA user_version", "13;ok");
    IS(c, "ROLLBACK", "ok");
    IS(c, "PRAGMA user_version", "12;ok");
    idb_sql_conn_close(c);
    idb_close(db);
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "PRAGMA user_version", "12;ok");
    IS(c, "PRAGMA user_version = 0", "ok");
    CHECK_EQ_INT(record_format(db), 1); /* back to 0: byte for byte the old record */
    IS(c, "CREATE TRIGGER tr AFTER INSERT ON t BEGIN SELECT 1; END", "ok");
    IS(c, "PRAGMA user_version = -3", "ok");
    CHECK_EQ_INT(record_format(db), 3);
    idb_sql_conn_close(c);
    idb_close(db);
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "PRAGMA user_version", "-3;ok");
    IS(c, "SELECT name FROM sqlite_schema WHERE type = 'trigger'", "tr;ok");
    idb_sql_conn_close(c);
    idb_close(db);
}

/* ---- re-prepare across handles, history's ADD COLUMNs at every open ---- */

static void reprepare(void)
{
    idb *a, *b;
    idb_sql_conn *ca, *cb;
    idb_sql_prep *s = NULL;

    idb_vt_rmtree(DIR);
    a = open_db();
    b = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(a, &ca), 0);
    CHECK_EQ_INT(idb_sql_conn_open(b, &cb), 0);
    IS(ca, "CREATE TABLE t(x)", "ok");
    IS(ca, "INSERT INTO t VALUES (1)", "ok");
    CHECK_EQ_INT(idb_sql_prepare(ca, "SELECT * FROM t", -1, &s, NULL), IDB_VM_OK);
    CHECK_EQ_INT(idb_sql_prep_column_count(s), 1);
    IS(cb, "ALTER TABLE t ADD COLUMN y DEFAULT 'y'", "ok");
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_ROW); /* another handle's schema: compiled again */
    CHECK_EQ_INT(idb_sql_prep_column_count(s), 2);
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_DONE);
    idb_sql_prep_reset(s);
    IS(cb, "DROP TABLE t", "ok");
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_ERROR);
    CHECK(strcmp(idb_sql_conn_errmsg(ca), "no such table: t") == 0);
    idb_sql_prep_reset(s);
    IS(cb, "CREATE TABLE t(z)", "ok");
    IS(cb, "BEGIN IMMEDIATE", "ok"); /* a failed re-prepare compiles again before it picks a lock */
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_DONE);
    IS(cb, "COMMIT", "ok");
    idb_sql_prep_finalize(s);
    for (int open = 0; open < 2; open++) { /* history: each ADD COLUMN again at the second open */
        static const char *const adds[] = {"ALTER TABLE sessions ADD COLUMN title TEXT",
                                           "ALTER TABLE sessions ADD COLUMN wire_generation INTEGER NOT NULL DEFAULT 0"};
        IS(ca, "CREATE TABLE IF NOT EXISTS sessions(session_key TEXT PRIMARY KEY)", "ok");
        IS(ca, adds[0], open ? "error 1: duplicate column name: title" : "ok");
        IS(ca, adds[1], open ? "error 1: duplicate column name: wire_generation" : "ok");
    }
    idb_sql_conn_close(cb);
    idb_sql_conn_close(ca);
    idb_close(b);
    idb_close(a);
}

/* ---- connection rules only storage shows ---- */

static void connection_rules(void)
{
    idb *a, *b;
    idb_sql_conn *ca, *cb;
    idb_sql_prep *s = NULL;
    int64_t t0;

    idb_vt_rmtree(DIR);
    a = open_db();
    b = open_db();
    a->lock_timeout_ms = b->lock_timeout_ms = 3000;
    CHECK_EQ_INT(idb_sql_conn_open(a, &ca), 0);
    CHECK_EQ_INT(idb_sql_conn_open(b, &cb), 0);
    IS(ca, "CREATE TABLE t(x)", "ok");
    IS(ca, "INSERT INTO t VALUES (1), (2)", "ok");
    /* a write after reads takes LOCK without waiting (SQLite calls no busy handler then) */
    IS(ca, "BEGIN", "ok");
    IS(ca, "SELECT count(*) FROM t", "2;ok");
    IS(cb, "BEGIN IMMEDIATE", "ok");
    t0 = idb_mono_ns();
    IS(ca, "INSERT INTO t VALUES (3)", "error 5: database is locked");
    CHECK(idb_mono_ns() - t0 < 1000000000LL);
    IS(cb, "COMMIT", "ok");
    IS(ca, "ROLLBACK", "ok");
    /* ROLLBACK ends another statement's run: SQLITE_ABORT_ROLLBACK at its next step */
    IS(ca, "BEGIN", "ok");
    CHECK_EQ_INT(idb_sql_prepare(ca, "SELECT x FROM t", -1, &s, NULL), IDB_VM_OK);
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_ROW);
    IS(ca, "ROLLBACK", "ok");
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_ABORT);
    CHECK_EQ_INT(idb_sql_conn_errcode(ca), 516);
    idb_sql_prep_reset(s);
    /* DROP while another statement of the connection runs: LOCKED */
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_ROW);
    IS(ca, "DROP TABLE t", "error 6: database table is locked");
    idb_sql_prep_finalize(s);
    IS(ca, "SELECT count(*) FROM t", "2;ok");
    /* synchronous: SQLite's level as the handle's sync */
    IS(ca, "PRAGMA synchronous = FULL", "ok");
    CHECK_EQ_INT(a->sync, IDB_SYNC_DATA);
    IS(ca, "PRAGMA synchronous = EXTRA", "ok");
    CHECK_EQ_INT(a->sync, IDB_SYNC_FULL);
    IS(ca, "PRAGMA synchronous = NORMAL", "ok");
    CHECK_EQ_INT(a->sync, IDB_SYNC_NONE);
    IS(ca, "PRAGMA synchronous", "1;ok");
    /* an fts5 table goes with its shadow tables: the name is free for a new one */
    IS(ca, "CREATE VIRTUAL TABLE f USING fts5(body)", "ok");
    IS(ca, "INSERT INTO f VALUES ('hello world')", "ok");
    IS(ca, "DROP TABLE f", "ok");
    IS(ca, "CREATE VIRTUAL TABLE f USING fts5(body, title)", "ok");
    IS(ca, "SELECT count(*) FROM f WHERE f MATCH 'hello'", "0;ok");
    idb_sql_conn_close(cb);
    idb_sql_conn_close(ca);
    idb_close(b);
    idb_close(a);
}

/* ---- queue: claim and drain lock, four processes ---- */

#define JOBS 120

/* argv: --idb-child <dir> <index> */
static int child_main(int argc, char **argv)
{
    idb_opts o = {.lock_timeout_ms = 20000};
    idb *db = NULL;
    idb_sql_conn *c = NULL;
    char sql[200];
    int me, claims = 0;

    if (argc != 4)
        return 2;
    me = atoi(argv[3]);
    if (me < 0 || me >= IDB_TEST_MAX_CHILDREN)
        return 2;
    if (idb_open(argv[2], &o, &db, NULL, 0) != 0 || idb_sql_conn_open(db, &c) != 0)
        return 3;
    if (idb_sql_conn_exec(c, "INSERT INTO ready VALUES (1)") != IDB_VM_OK)
        return 3;
    for (int64_t until = idb_mono_ns() + 30000000000LL;;) { /* start together: claims contend */
        idb_sql_prep *r = NULL;
        int64_t n = 0;
        if (idb_sql_prepare(c, "SELECT count(*) FROM ready", -1, &r, NULL) == IDB_VM_OK && idb_sql_prep_step(r) == IDB_VM_ROW)
            n = idb_sql_column_value(r, 0)->i;
        idb_sql_prep_finalize(r);
        if (n >= IDB_TEST_MAX_CHILDREN)
            break;
        if (idb_mono_ns() > until || getppid() <= 1)
            return 11;
        usleep(1000);
    }
    for (;;) { /* queue's claim: BEGIN IMMEDIATE, the oldest pending job, mark it, COMMIT */
        idb_sql_prep *s = NULL;
        int64_t id = -1;

        if (idb_sql_conn_exec(c, "BEGIN IMMEDIATE") != IDB_VM_OK)
            return 4;
        if (idb_sql_prepare(c, "SELECT id FROM jobs WHERE owner IS NULL ORDER BY id LIMIT 1", -1, &s, NULL) != IDB_VM_OK)
            return 5;
        if (idb_sql_prep_step(s) == IDB_VM_ROW)
            id = idb_sql_column_value(s, 0)->i;
        idb_sql_prep_finalize(s);
        if (id >= 0) {
            snprintf(sql, sizeof sql, "UPDATE jobs SET owner = %d WHERE id = %lld", me, (long long)id);
            if (idb_sql_conn_exec(c, sql) != IDB_VM_OK)
                return 6;
            claims++;
        }
        if (idb_sql_conn_exec(c, "COMMIT") != IDB_VM_OK)
            return 7;
        if (id < 0)
            break;
        /* the drain lock: INSERT OR IGNORE, changes() == 1 = taken; inside, nobody else is */
        snprintf(sql, sizeof sql, "INSERT OR IGNORE INTO drain(name, owner) VALUES ('lock', %d)", me);
        if (idb_sql_conn_exec(c, sql) != IDB_VM_OK)
            return 8;
        if (idb_sql_conn_changes(c) == 1) {
            snprintf(sql, sizeof sql,
                     "BEGIN IMMEDIATE; UPDATE inside SET n = n + 1, bad = bad + (n != 0); UPDATE inside SET n = n - 1; "
                     "DELETE FROM drain WHERE owner = %d; COMMIT",
                     me);
            if (idb_sql_conn_exec(c, sql) != IDB_VM_OK)
                return 9;
        }
    }
    idb_sql_conn_close(c);
    idb_close(db);
    (void)claims;
    return 0;
}

static void queue_processes(void)
{
    idb_test_children kids = {{0}, {0}, 0};
    char idx[IDB_TEST_MAX_CHILDREN][16];
    idb *db;
    idb_sql_conn *c;

    idb_vt_rmtree(DIR);
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "CREATE TABLE jobs(id INTEGER PRIMARY KEY, owner INTEGER)", "ok");
    IS(c, "CREATE TABLE drain(name TEXT PRIMARY KEY, owner INTEGER)", "ok");
    IS(c, "CREATE TABLE inside(n INTEGER, bad INTEGER)", "ok");
    IS(c, "CREATE TABLE ready(x)", "ok");
    IS(c, "INSERT INTO inside VALUES (0, 0)", "ok");
    IS(c, "PRAGMA synchronous = NORMAL", "ok");
    for (int i = 0; i < JOBS; i++)
        IS(c, "INSERT INTO jobs(owner) VALUES (NULL)", "ok");
    idb_sql_conn_close(c);
    idb_close(db);
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN; i++) {
        const char *args[3] = {DIR, idx[i], NULL};
        snprintf(idx[i], sizeof idx[i], "%d", i);
        CHECK_EQ_INT(idb_test_spawn(&kids, idb_test_argv[0], args), i);
    }
    CHECK_EQ_INT(idb_test_wait_all(&kids, 300), 0);
    for (int i = 0; i < kids.n; i++) {
        CHECK(idb_test_child_ok(&kids, i));
        if (!idb_test_child_ok(&kids, i))
            fprintf(stderr, "  queue child %d: status 0x%x\n", i, (unsigned)kids.status[i]);
    }
    db = open_db();
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), 0);
    IS(c, "SELECT count(*), count(owner), count(DISTINCT id) FROM jobs", "120,120,120;ok"); /* each claimed once */
    IS(c, "SELECT count(DISTINCT owner) > 1 FROM jobs", "1;ok");
    IS(c, "SELECT n, bad FROM inside", "0,0;ok"); /* never two holders of the drain lock */
    IS(c, "SELECT count(*) FROM drain", "0;ok");
    idb_sql_conn_close(c);
    idb_close(db);
}

IDB_TEST_MAIN_CHILD("test_sql_schema", child_main)
{
    snprintf(DIR, sizeof DIR, "%s/store.idb", idb_test_dir("test_sql_schema"));
    idb_seal_default = 0; /* seals run when the test says */
    drop_storage();
    add_column_storage();
    user_version();
    reprepare();
    connection_rules();
    queue_processes();
    idb_vt_rmtree(DIR);
    return 0;
}
