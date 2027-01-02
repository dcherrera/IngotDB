/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_trigger.c
 * @brief Phase 16's fixed cases (make test; the random ones are tests/oracle/
 *        test_sql_cons_oracle.c): CREATE / DROP TRIGGER's checks and messages, the stored text
 *        and sqlite_schema order, triggers surviving a reopen (schema record format 2, back to 1
 *        without them) and the record's corruption checks, PRAGMA foreign_keys, the CREATE TABLE
 *        errors for foreign keys and CHECK, prepare errors for a missing or mismatched parent,
 *        RAISE outside a trigger, and idb_sql_conn_set_triggers. Every expected text was read
 *        from SQLite 3.54.0.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "idb_schema.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"
#include "sql/table.h"

static char DIR[600];
static char OUT[4096];

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    return db;
}

/* Run one statement: its rows "a,b;" then "ok", or "error <extended code>: <message>". */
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

typedef struct {
    char buf[2048];
    size_t n;
} rows_t;

static int add_row(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    rows_t *r = arg;

    (void)sql;
    r->n += (size_t)snprintf(r->buf + r->n, sizeof r->buf - r->n, "%s %s %s|", type, name, tbl);
    return 0;
}

static void schema_is(idb *db, const char *want)
{
    idb_txn *t = NULL;
    rows_t r = {.n = 0};

    r.buf[0] = 0;
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_sql_schema_rows(t, add_row, &r), 0);
    idb_rollback(t);
    CHECK(strcmp(r.buf, want) == 0);
    if (strcmp(r.buf, want) != 0)
        fprintf(stderr, "  schema: got %s\n          want %s\n", r.buf, want);
}

/* The schema record's format word as a commit would write it. */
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

static void trigger_ddl(idb_sql_conn *c)
{
    IS(c, "CREATE TRIGGER t1 AFTER INSERT ON nosuch BEGIN SELECT 1; END", "error 1: no such table: main.nosuch");
    IS(c, "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT NOT NULL, c CHECK(c > 0), d UNIQUE)", "ok");
    IS(c, "CREATE TRIGGER IF NOT EXISTS main.Tr1 AFTER INSERT ON T BEGIN SELECT 1; END", "ok");
    IS(c, "CREATE TRIGGER IF NOT EXISTS tr1 AFTER INSERT ON t BEGIN SELECT 2; END", "ok");
    IS(c, "CREATE TRIGGER tr1 AFTER INSERT ON t BEGIN SELECT 1; END", "error 1: trigger tr1 already exists");
    IS(c, "CREATE TRIGGER sqlite_x AFTER INSERT ON t BEGIN SELECT 1; END",
       "error 1: object name reserved for internal use: sqlite_x");
    IS(c, "CREATE TRIGGER tx2 AFTER INSERT ON sqlite_master BEGIN SELECT 1; END",
       "error 1: cannot create trigger on system table");
    IS(c, "CREATE TRIGGER tx INSTEAD OF INSERT ON t BEGIN SELECT 1; END", "error 1: cannot create INSTEAD OF trigger on table: t");
    IS(c, "CREATE TRIGGER tx INSTEAD OF INSERT ON nov BEGIN SELECT 1; END", "error 1: no such table: main.nov");
    IS(c, "CREATE TABLE t2(x)", "ok"); /* a table and a trigger may share a name */
    IS(c, "CREATE TRIGGER t2 AFTER INSERT ON t BEGIN SELECT 1; END", "ok");
    IS(c, "CREATE INDEX ti ON t(b)", "ok");
    IS(c, "DROP TRIGGER nosuch", "error 1: no such trigger: nosuch");
    IS(c, "DROP TRIGGER IF EXISTS nosuch", "ok");
    IS(c, "SELECT RAISE(ABORT, 'x')", "error 1: RAISE() may only be used within a trigger-program");
}

static void trigger_persistence(void)
{
    idb *db = open_db();
    idb_sql_conn *c = NULL;

    CHECK_EQ_INT(idb_sql_conn_open(db, &c), IDB_VM_OK);
    trigger_ddl(c);
    schema_is(db, "table t t|index sqlite_autoindex_t_1 t|trigger Tr1 T|table t2 t2|trigger t2 t|index ti t|");
    CHECK_EQ_INT(record_format(db), 2);
    IS(c, "CREATE TABLE log(x)", "ok");
    IS(c, "CREATE TRIGGER t_ai AFTER INSERT ON t BEGIN INSERT INTO log VALUES (new.b); END", "ok");
    idb_sql_conn_close(c);
    idb_close(db);
    db = open_db(); /* the triggers come back from the record (format 2) */
    CHECK_EQ_INT(idb_sql_conn_open(db, &c), IDB_VM_OK);
    schema_is(db, "table t t|index sqlite_autoindex_t_1 t|trigger Tr1 T|table t2 t2|trigger t2 t|index ti t|"
                  "table log log|trigger t_ai t|");
    IS(c, "INSERT INTO t(b, c) VALUES ('fired', 1)", "ok");
    IS(c, "SELECT x FROM log", "fired;ok");
    idb_sql_conn_set_triggers(c, 0); /* SQLITE_DBCONFIG_ENABLE_TRIGGER off */
    IS(c, "INSERT INTO t(b, c) VALUES ('quiet', 1)", "ok");
    idb_sql_conn_set_triggers(c, 1);
    IS(c, "SELECT count(*) FROM log", "1;ok");
    IS(c, "DROP TRIGGER TR1", "ok");
    IS(c, "DROP TRIGGER t2", "ok");
    IS(c, "DROP TRIGGER t_ai", "ok");
    CHECK_EQ_INT(record_format(db), 1); /* no objects: the v1 record again */
    idb_sql_conn_close(c);
    idb_close(db);
    db = open_db();
    schema_is(db, "table t t|index sqlite_autoindex_t_1 t|table t2 t2|index ti t|table log log|");
    idb_close(db);
}

static void record_checks(void)
{
    idb_schema *s = idb_schema_new(), *d = NULL;
    idb_buf b = {0};

    CHECK(s != NULL);
    CHECK_EQ_INT(idb_schema_add_obj(s, IDB_SOBJ_TRIGGER, "a", "t", "CREATE TRIGGER a AFTER INSERT ON t BEGIN SELECT 1; END"),
                 0);
    CHECK_EQ_INT(idb_schema_add_obj(s, IDB_SOBJ_TRIGGER, "a", "t", "x"), IDB_EEXIST);
    CHECK_EQ_INT(idb_schema_add_obj(s, 9, "b", "t", "x"), IDB_EARG);
    idb_schema_encode(s, &b);
    CHECK_EQ_INT(idb_schema_decode(b.p, b.len, &d), 0);
    CHECK(d && d->nobjs == 1 && strcmp(d->objs[0].name, "a") == 0 && d->objs[0].id == 1);
    idb_schema_free(d);
    d = NULL;
    CHECK_EQ_INT(idb_schema_decode(b.p, b.len - 1, &d), IDB_ECORRUPT); /* short */
    {
        /* the object's type byte: after format, gen, next id, ntables (0), nobjs and its id */
        uint8_t *p = b.p;
        p[4 + 1 + 1 + 1 + 1 + 1] = 7; /* type 7 */
        CHECK_EQ_INT(idb_schema_decode(b.p, b.len, &d), IDB_ECORRUPT);
        p[4 + 1 + 1 + 1 + 1 + 1] = IDB_SOBJ_TRIGGER;
        p[4 + 1 + 1 + 1 + 1] = 5; /* id 5 >= next_obj_id 2 */
        CHECK_EQ_INT(idb_schema_decode(b.p, b.len, &d), IDB_ECORRUPT);
        p[4 + 1 + 1 + 1 + 1] = 1;
        p[4 + 1 + 1 + 1] = 0; /* format 2 with no objects */
        CHECK_EQ_INT(idb_schema_decode(b.p, b.len, &d), IDB_ECORRUPT);
        p[4 + 1 + 1 + 1] = 1;
        CHECK_EQ_INT(idb_schema_decode(b.p, b.len, &d), 0);
        idb_schema_free(d);
    }
    idb_buf_free(&b);
    idb_schema_free(s);
}

static void pragma_fk(void)
{
    idb *db = open_db();
    idb_sql_conn *c = NULL;

    CHECK_EQ_INT(idb_sql_conn_open(db, &c), IDB_VM_OK);
    IS(c, "PRAGMA foreign_keys", "0;ok");
    IS(c, "PRAGMA foreign_keys = yes", "ok");
    IS(c, "PRAGMA main.foreign_keys", "1;ok");
    IS(c, "SAVEPOINT a", "ok");
    IS(c, "PRAGMA foreign_keys = OFF", "ok"); /* inside a transaction: nothing */
    IS(c, "PRAGMA foreign_keys", "1;ok");
    IS(c, "RELEASE a", "ok");
    IS(c, "PRAGMA foreign_keys = maybe", "ok");
    IS(c, "PRAGMA foreign_keys", "0;ok");
    IS(c, "PRAGMA foreign_keys = 2", "ok");
    IS(c, "PRAGMA foreign_keys", "1;ok");
    IS(c, "PRAGMA journal_mode", "wal;ok"); /* Phase 17 */
    IS(c, "PRAGMA integrity_check", "error 1: unsupported: PRAGMA integrity_check");
    /* CREATE TABLE refusals SQLite makes while it parses */
    IS(c, "CREATE TABLE w1(x CHECK(y > 0))", "error 1: no such column: y");
    IS(c, "CREATE TABLE w2(x CHECK(max(x) > 0))", "error 1: misuse of aggregate function max()");
    IS(c, "CREATE TABLE w3(x REFERENCES p(a, b))", "error 1: foreign key on x should reference only one column of table p");
    IS(c, "CREATE TABLE w4(x, FOREIGN KEY(x, y) REFERENCES p(a))",
       "error 1: number of columns in foreign key does not match the number of columns in the referenced table");
    IS(c, "CREATE TABLE w5(x, FOREIGN KEY(x, y) REFERENCES p(a, b))", "error 1: unknown column \"y\" in foreign key definition");
    IS(c, "CREATE TABLE w6(x CHECK(w6.x > 0), y CHECK(main.w6.y > 0), z CHECK(other.z > 0))",
       "error 1: no such column: other.z");
    IS(c, "CREATE TABLE w7(x CHECK(x > (SELECT 1)))", "error 1: subqueries prohibited in CHECK constraints");
    IS(c, "CREATE TABLE w8(x CHECK(x > ?))", "error 1: parameters prohibited in CHECK constraints");
    /* the parent of a foreign key, checked when a write needs it */
    IS(c, "CREATE TABLE w10(a, b, c, FOREIGN KEY(a) REFERENCES nonexist)", "ok");
    IS(c, "INSERT INTO w10 VALUES(1, 2, 3)", "error 1: no such table: main.nonexist");
    IS(c, "CREATE TABLE p1(id INTEGER PRIMARY KEY, u UNIQUE, v)", "ok");
    IS(c, "CREATE TABLE c1(x REFERENCES p1, y REFERENCES p1(u), z REFERENCES p1(v))", "ok");
    IS(c, "INSERT INTO c1 VALUES(NULL, NULL, NULL)", "error 1: foreign key mismatch - \"c1\" referencing \"p1\"");
    IS(c, "INSERT INTO p1 VALUES(1, 'a', 'b')", "ok");
    IS(c, "DELETE FROM p1", "error 1: foreign key mismatch - \"c1\" referencing \"p1\"");
    IS(c, "PRAGMA foreign_keys = 0", "ok");
    IS(c, "INSERT INTO c1 VALUES(9, 9, 9)", "ok"); /* off: no parent needed */
    /* RAISE with a NULL message, and the trigger constraint code */
    IS(c, "CREATE TABLE r(a)", "ok");
    IS(c, "CREATE TRIGGER rr BEFORE INSERT ON r BEGIN SELECT RAISE(ABORT, NULL); END", "ok");
    IS(c, "INSERT INTO r VALUES(1)", "error 1811: ");
    /* OR ROLLBACK ends the transaction, not only the statement */
    IS(c, "CREATE TABLE u(a UNIQUE)", "ok");
    IS(c, "SAVEPOINT a", "ok");
    IS(c, "INSERT INTO u VALUES (1)", "ok");
    IS(c, "INSERT OR ROLLBACK INTO u VALUES (2), (1)", "error 2067: UNIQUE constraint failed: u.a");
    IS(c, "SELECT count(*) FROM u", "0;ok");
    IS(c, "RELEASE a", "error 1: no such savepoint: a");
    /* the counter must end at 0: a new parent for two older orphans (-2) while orphaning one (+1) fails */
    IS(c, "CREATE TABLE p(id INTEGER PRIMARY KEY)", "ok");
    IS(c, "CREATE TABLE c(x REFERENCES p)", "ok");
    IS(c, "INSERT INTO p VALUES (3)", "ok");
    IS(c, "INSERT INTO c VALUES (3), (6), (6)", "ok");
    IS(c, "PRAGMA foreign_keys = ON", "ok");
    IS(c, "UPDATE p SET id = 6 WHERE id = 3", "error 787: FOREIGN KEY constraint failed");
    IS(c, "SELECT id FROM p", "3;ok");
    /* changes() in a trigger step is the previous step's count (ResetCount) */
    IS(c, "CREATE TABLE s(a, b)", "ok");
    IS(c, "CREATE TABLE sl(x)", "ok");
    IS(c, "CREATE TRIGGER s2 AFTER INSERT ON s BEGIN UPDATE s SET b = 1; INSERT INTO sl VALUES (changes()); END", "ok");
    IS(c, "INSERT INTO s VALUES (1, 0)", "ok");
    IS(c, "INSERT INTO s VALUES (2, 0)", "ok");
    IS(c, "SELECT x FROM sl", "1;2;ok");
    /* excluded.x of a REAL column is REAL */
    IS(c, "CREATE TABLE e(id INTEGER PRIMARY KEY, name UNIQUE, r REAL)", "ok");
    IS(c, "INSERT INTO e VALUES (1, 'a', 1.5)", "ok");
    IS(c, "INSERT INTO e VALUES (2, 'a', 5) ON CONFLICT(name) DO UPDATE SET name = json_array(excluded.r, typeof(excluded.r))", "ok");
    IS(c, "SELECT name FROM e", "[5.0,\"real\"];ok");
    /* an UPSERT's target index is checked before the newer ones */
    IS(c, "CREATE TABLE q(id INTEGER PRIMARY KEY, a UNIQUE, b UNIQUE)", "ok");
    IS(c, "INSERT INTO q VALUES (1, 'x', 'y')", "ok");
    IS(c, "INSERT INTO q VALUES (2, 'x', 'y') ON CONFLICT(a) DO UPDATE SET b = 'z'", "ok");
    IS(c, "SELECT id, a, b FROM q", "1,x,z;ok");
    idb_sql_conn_close(c);
    idb_close(db);
}

IDB_TEST_MAIN("test_sql_trigger")
{
    char base[512];

    snprintf(base, sizeof base, "%s", idb_test_dir("test_sql_trigger"));
    snprintf(DIR, sizeof DIR, "%s/t1", base);
    trigger_persistence();
    record_checks();
    snprintf(DIR, sizeof DIR, "%s/t2", base);
    pragma_fk();
    return 0;
}
