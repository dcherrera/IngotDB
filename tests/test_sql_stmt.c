/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_stmt.c
 * @brief Phase 14b statements without SQLite (spec v2 §23.4, §23.6): the spill path forced
 *        (a 1-byte budget) gives the same results as memory for ORDER BY, top-N, DISTINCT,
 *        DISTINCT aggregates and UPDATE / DELETE rowid lists, and leaves nothing in tmp/;
 *        planner-on == planner-off (IDB_SQL_PLAN_SCAN) over random WHERE clauses; the plans
 *        idb_sql_prep_explain names; statement atomicity, changes() / last_insert_rowid(), reset and
 *        rebind, re-prepare after another connection's schema change, savepoints, explicit
 *        transactions and their isolation, and the "unsupported: ..." refusals.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include <dirent.h>

#include "test_harness.h"

#include "ingotdb.h"
#include "sql/codegen.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

static char DIR_[600];

static idb *open_db(const char *name)
{
    idb_opts o = {0};
    idb *db = NULL;
    char path[700], err[200];

    snprintf(path, sizeof path, "%s/%s", DIR_, name);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    CHECK_EQ_INT(idb_open(path, &o, &db, err, sizeof err), 0);
    return db;
}

/* Every row of sql as text ("v,v|v,v|..."), or "error: <msg>". */
static char *rows(idb_sql_conn *c, const char *sql)
{
    idb_sql_prep *s = NULL;
    size_t n = 0, cap = 256;
    char *out = malloc(cap);
    int rc;

    out[0] = 0;
    if (idb_sql_prepare(c, sql, -1, &s, NULL) != IDB_VM_OK || !s) {
        snprintf(out, cap, "error: %s", idb_sql_conn_errmsg(c));
        return out;
    }
    while ((rc = idb_sql_prep_step(s)) == IDB_VM_ROW) {
        for (int i = 0; i < idb_sql_prep_column_count(s); i++) {
            idb_sql_value *v = idb_sql_column_value(s, i);
            char cell[96];
            int k;
            if (v->type == IDB_SQL_INTEGER)
                k = snprintf(cell, sizeof cell, "%s%lld", i ? "," : "", (long long)v->i);
            else if (v->type == IDB_SQL_FLOAT)
                k = snprintf(cell, sizeof cell, "%s%.17g", i ? "," : "", v->r);
            else if (v->type == IDB_SQL_NULL)
                k = snprintf(cell, sizeof cell, "%sNULL", i ? "," : "");
            else
                k = snprintf(cell, sizeof cell, "%s'%.*s'", i ? "," : "", v->n > 60 ? 60 : v->n, v->z);
            while (n + (size_t)k + 2 > cap)
                out = realloc(out, cap *= 2);
            memcpy(out + n, cell, (size_t)k + 1);
            n += (size_t)k;
        }
        if (n + 2 > cap)
            out = realloc(out, cap *= 2);
        out[n++] = '|';
        out[n] = 0;
    }
    if (rc != IDB_VM_DONE) {
        char e[300];
        snprintf(e, sizeof e, "error: %s", idb_sql_conn_errmsg(c));
        out = realloc(out, n + strlen(e) + 1);
        strcpy(out + n, e);
    }
    idb_sql_prep_finalize(s);
    return out;
}

static void exec_ok(idb_sql_conn *c, const char *sql)
{
    int rc = idb_sql_conn_exec(c, sql);
    if (rc != IDB_VM_OK)
        fprintf(stderr, "exec %s: %s\n", sql, idb_sql_conn_errmsg(c));
    CHECK_EQ_INT(rc, IDB_VM_OK);
}

static void same(idb_sql_conn *a, idb_sql_conn *b, const char *sql)
{
    char *x = rows(a, sql), *y = rows(b, sql);

    if (strcmp(x, y) != 0) {
        CHECK(0);
        fprintf(stderr, "%s\n  a: %.300s\n  b: %.300s\n", sql, x, y);
    }
    free(x);
    free(y);
}

static int count_entries(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    int n = 0;

    while (d && (e = readdir(d)) != NULL)
        n += e->d_name[0] != '.';
    if (d)
        closedir(d);
    return n;
}

/* ---- spill ---- */

static void spill(void)
{
    idb *db = open_db("spill");
    idb_sql_conn *mem = NULL, *sp = NULL;
    char tmp[700], sql[200];

    idb_sql_conn_open(db, &mem);
    idb_sql_conn_open(db, &sp);
    idb_sql_conn_set_spill(sp, 1);
    exec_ok(mem, "CREATE TABLE t(a INTEGER PRIMARY KEY, b, c TEXT)");
    for (int i = 0; i < 3000; i++) {
        snprintf(sql, sizeof sql, "INSERT INTO t(b, c) VALUES(%d, '%c%d')", (i * 7919) % 101, 'a' + i % 26, i % 13);
        exec_ok(mem, sql);
    }
    const char *q[] = {
        "SELECT b, c, a FROM t ORDER BY b DESC, c, a",
        "SELECT a, b FROM t ORDER BY b, a DESC LIMIT 25 OFFSET 7",
        "SELECT DISTINCT b FROM t ORDER BY 1",
        "SELECT DISTINCT c, b % 3 FROM t ORDER BY 2, 1",
        "SELECT count(DISTINCT b), count(DISTINCT c), sum(DISTINCT b) FROM t",
        "SELECT c FROM t ORDER BY c LIMIT 3",
    };
    for (size_t i = 0; i < sizeof q / sizeof q[0]; i++)
        same(mem, sp, q[i]);
    uint64_t before = idb_sql_conn_spills(sp);
    CHECK(before >= sizeof q / sizeof q[0]);
    /* UPDATE / DELETE through a spilled rowid list: the same changes as in memory */
    exec_ok(sp, "UPDATE t SET b = b + 1000 WHERE b % 2 = 0");
    CHECK_EQ_INT(idb_sql_conn_changes(sp), 1515);
    exec_ok(mem, "UPDATE t SET b = b - 1000 WHERE b >= 1000");
    CHECK_EQ_INT(idb_sql_conn_changes(mem), 1515);
    exec_ok(sp, "DELETE FROM t WHERE b % 5 = 1");
    CHECK_EQ_INT(idb_sql_conn_changes(sp), 595); /* SQLite 3.54.0 on the same rows: 1515, 1515, 595 */
    CHECK(idb_sql_conn_spills(sp) > before);
    char *n = rows(mem, "SELECT count(*), sum(b) FROM t");
    CHECK(strcmp(n, "2405,121116|") == 0);
    if (strcmp(n, "2405,121116|") != 0)
        fprintf(stderr, "after spilled writes: %s\n", n);
    free(n);
    snprintf(tmp, sizeof tmp, "%s/spill/tmp", DIR_);
    CHECK_EQ_INT(count_entries(tmp), 0); /* every spill store removed at its statement's end */
    idb_sql_conn_close(sp);
    idb_sql_conn_close(mem);
    idb_close(db);
}

/* ---- planner on == off ---- */

static uint64_t R = 7;

static int rnd(int n)
{
    R = R * 6364136223846793005u + 1442695040888963407u;
    return (int)((R >> 33) % (uint64_t)n);
}

static void planner(void)
{
    idb *db = open_db("plan");
    idb_sql_conn *on = NULL, *off = NULL;
    char sql[300];
    static const char *cols[] = {"a", "b", "c", "rowid", "d"};
    static const char *ops[] = {"=", "<", "<=", ">", ">=", "IS"};
    static const char *vals[] = {"3", "'3'", "2.5", "NULL", "'x'", "-1", "7", "X'01'",
                                 "CAST('3' AS INTEGER)", "CAST(3 AS TEXT)", "CAST('2.5' AS REAL)", "2.0"};
    static const char *flip[] = {"=", ">", ">=", "<", "<=", "IS"}; /* ops[i] with the sides swapped */

    idb_sql_conn_open(db, &on);
    idb_sql_conn_open(db, &off);
    idb_sql_conn_set_plan(off, IDB_SQL_PLAN_SCAN);
    exec_ok(on, "CREATE TABLE t(a INTEGER, b TEXT, c, d REAL, UNIQUE(a, b))");
    exec_ok(on, "CREATE INDEX tc ON t(c); CREATE INDEX tbc ON t(b, c); CREATE INDEX td ON t(d)");
    for (int i = 0; i < 400; i++) {
        snprintf(sql, sizeof sql, "INSERT INTO t VALUES(%d, %s, %s, %d.5)", i % 37, i % 3 ? "'3'" : "'x'",
                 vals[i % 12], i % 9 - 4);
        int rc = idb_sql_conn_exec(on, sql);
        CHECK(rc == IDB_VM_OK || rc == IDB_VM_CONSTRAINT);
    }
    for (int i = 0; i < 400; i++) {
        int o = rnd(6), n;
        if (rnd(2)) /* the value on the left: the planner flips the operator */
            n = snprintf(sql, sizeof sql, "SELECT rowid, * FROM t WHERE %s %s %s", vals[rnd(12)], flip[o], cols[rnd(5)]);
        else
            n = snprintf(sql, sizeof sql, "SELECT rowid, * FROM t WHERE %s %s %s", cols[rnd(5)], ops[o], vals[rnd(12)]);
        if (rnd(2))
            n += snprintf(sql + n, sizeof sql - (size_t)n, " AND %s %s %s", cols[rnd(5)], ops[rnd(6)], vals[rnd(12)]);
        if (rnd(3) == 0)
            n += snprintf(sql + n, sizeof sql - (size_t)n, " AND %s BETWEEN %s AND %s", cols[rnd(5)], vals[rnd(12)], vals[rnd(12)]);
        snprintf(sql + n, sizeof sql - (size_t)n, " ORDER BY rowid");
        same(on, off, sql);
    }
    idb_sql_conn_close(off);
    idb_sql_conn_close(on);
    idb_close(db);
}

/* ---- plans ---- */

static void plan_is(idb_sql_conn *c, const char *sql, const char *want)
{
    idb_sql_prep *s = NULL;

    CHECK_EQ_INT(idb_sql_prepare(c, sql, -1, &s, NULL), IDB_VM_OK);
    if (!s)
        return;
    if (strcmp(idb_sql_plan(s), want) != 0) {
        CHECK(0);
        fprintf(stderr, "%s\n  plan %s  want %s", sql, idb_sql_plan(s), want);
    }
    char buf[8192];
    size_t n = idb_sql_prep_explain(s, buf, sizeof buf);
    CHECK(n > strlen(want) && strstr(buf, "Halt") != NULL);
    idb_sql_prep_finalize(s);
}

static void plans(void)
{
    idb *db = open_db("plans");
    idb_sql_conn *c = NULL;

    idb_sql_conn_open(db, &c);
    exec_ok(c, "CREATE TABLE q(id INTEGER PRIMARY KEY, resolved TEXT, state TEXT, claimed_at INT, k UNIQUE)");
    exec_ok(c, "CREATE INDEX q_rs ON q(resolved, state)");
    plan_is(c, "SELECT * FROM q WHERE id = ?1", "SEARCH q USING INTEGER PRIMARY KEY (rowid=?)\n");
    plan_is(c, "SELECT * FROM q WHERE resolved = ?1 AND state = 'pending'",
            "SEARCH q USING INDEX q_rs (resolved=? AND state=?)\n");
    plan_is(c, "SELECT * FROM q WHERE resolved = ?1 AND state > 'a'",
            "SEARCH q USING INDEX q_rs (resolved=? AND state>?)\n");
    plan_is(c, "SELECT * FROM q WHERE k = 5 AND resolved = 'x'", "SEARCH q USING INDEX sqlite_autoindex_q_1 (k=?)\n");
    plan_is(c, "SELECT * FROM q WHERE id > 3 AND id <= 9", "SEARCH q USING INTEGER PRIMARY KEY (rowid>? AND rowid<?)\n");
    plan_is(c, "SELECT * FROM q WHERE claimed_at > 0 ORDER BY claimed_at",
            "SCAN q\nUSE TEMP B-TREE FOR ORDER BY\n");
    plan_is(c, "SELECT DISTINCT state FROM q", "SCAN q\nUSE TEMP B-TREE FOR DISTINCT\n");
    plan_is(c, "DELETE FROM q WHERE id = ?1", "SEARCH q USING INTEGER PRIMARY KEY (rowid=?)\n");
    plan_is(c, "UPDATE q SET state = 'x' WHERE resolved = ?1", "SEARCH q USING INDEX q_rs (resolved=?)\n");
    idb_sql_conn_set_plan(c, IDB_SQL_PLAN_SCAN);
    plan_is(c, "SELECT * FROM q WHERE id = ?1", "SCAN q\n");
    idb_sql_conn_close(c);
    idb_close(db);
}

/* Phase 15: the plans of the hot store templates' shapes (synthetic tables of the same form),
 * and the multi-table rules the oracle's generator does not write (USING with *, unqualified
 * USING columns, ambiguous names, NOT IN with a NULL). */
static void multi(void)
{
    idb *db = open_db("multi");
    idb_sql_conn *c = NULL;
    char *r;

    idb_sql_conn_open(db, &c);
    exec_ok(c, "CREATE TABLE ent(k TEXT NOT NULL, ep INTEGER NOT NULL, seq INTEGER NOT NULL, kind TEXT, txt TEXT, "
               "upd INTEGER, PRIMARY KEY (k, ep, seq))");
    exec_ok(c, "CREATE TABLE views(k TEXT NOT NULL, ep INTEGER NOT NULL, seq INTEGER NOT NULL, ver INTEGER NOT NULL, "
               "kind TEXT, txt TEXT, PRIMARY KEY (k, ep, seq, ver))");
    exec_ok(c, "CREATE TABLE sess(k TEXT NOT NULL, ep INTEGER NOT NULL, model TEXT, title TEXT, PRIMARY KEY (k, ep))");
    exec_ok(c, "CREATE TABLE q(id INTEGER PRIMARY KEY AUTOINCREMENT, rcpt TEXT, state TEXT, created INTEGER, "
               "delivered INTEGER)");
    exec_ok(c, "CREATE INDEX q_state ON q(state, rcpt)");
    /* a replay read: the newest view of each entry, LEFT JOINed in index order (no sorter) */
    plan_is(c, "SELECT coalesce(v.kind, e.kind), coalesce(v.txt, e.txt) FROM ent e LEFT JOIN views v ON v.k = ?1 AND "
               "v.ep = ?2 AND v.seq = e.seq AND v.ver = (SELECT max(v2.ver) FROM views v2 WHERE v2.k = ?1 AND "
               "v2.ep = ?2 AND v2.seq = e.seq) WHERE e.k = ?1 AND e.ep = ?2 ORDER BY e.seq",
            "  SEARCH views AS v2 USING INDEX sqlite_autoindex_views_1 (k=? AND ep=? AND seq=?)\n"
            "SEARCH ent AS e USING INDEX sqlite_autoindex_ent_1 (k=? AND ep=?)\n"
            "SEARCH views AS v USING INDEX sqlite_autoindex_views_1 (k=? AND ep=? AND seq=? AND ver=?)\n");
    /* a session page: GROUP BY, an alias in HAVING, a correlated newest-first subquery */
    plan_is(c, "SELECT e.k, max(e.upd) AS last, count(*) AS n, (SELECT s.model FROM sess s WHERE s.k = e.k ORDER BY "
               "s.ep DESC LIMIT 1) AS model FROM ent e GROUP BY e.k HAVING last >= ?1 ORDER BY last DESC LIMIT ?2",
            "  SEARCH sess AS s USING INDEX sqlite_autoindex_sess_1 (k=?) REVERSE\n"
            "USE TEMP B-TREE FOR GROUP BY\nSCAN ent AS e\nUSE TEMP B-TREE FOR ORDER BY\n");
    /* a queue prune: keep the newest N delivered */
    plan_is(c, "DELETE FROM q WHERE state = 'delivered' AND id NOT IN (SELECT id FROM q WHERE state = 'delivered' "
               "ORDER BY delivered DESC LIMIT ?1)",
            "  SEARCH q USING INDEX q_state (state=?)\n  USE TEMP B-TREE FOR ORDER BY\n"
            "SEARCH q USING INDEX q_state (state=?)\n");
    /* a join on TEXT columns seeks the inner table (the comparison converts nothing) */
    plan_is(c, "SELECT s.model, e.txt FROM sess s JOIN ent e ON e.k = s.k AND e.ep = s.ep WHERE s.title = ?1",
            "SCAN sess AS s\nSEARCH ent AS e USING INDEX sqlite_autoindex_ent_1 (k=? AND ep=?)\n");
    /* the best path goes outermost: the inner table is found by its key */
    plan_is(c, "SELECT * FROM ent e, sess s WHERE s.k = 'a' AND s.ep = 1 AND e.k = s.k",
            "SEARCH sess AS s USING INDEX sqlite_autoindex_sess_1 (k=? AND ep=?)\n"
            "SEARCH ent AS e USING INDEX sqlite_autoindex_ent_1 (k=?)\n");
    exec_ok(c, "INSERT INTO ent VALUES ('a', 1, 1, 'm', 'x', 10), ('a', 1, 2, 'm', 'y', 30), ('b', 1, 1, 't', 'z', 20)");
    exec_ok(c, "INSERT INTO views VALUES ('a', 1, 2, 1, 'v', 'y1'), ('a', 1, 2, 2, 'v', 'y2')");
    exec_ok(c, "INSERT INTO sess VALUES ('a', 1, 'm1', NULL), ('a', 2, 'm2', 't'), ('b', 1, 'm3', NULL)");
    r = rows(c, "SELECT coalesce(v.kind, e.kind), coalesce(v.txt, e.txt) FROM ent e LEFT JOIN views v ON v.k = 'a' AND "
                "v.ep = 1 AND v.seq = e.seq AND v.ver = (SELECT max(v2.ver) FROM views v2 WHERE v2.k = 'a' AND "
                "v2.ep = 1 AND v2.seq = e.seq) WHERE e.k = 'a' AND e.ep = 1 ORDER BY e.seq");
    CHECK(strcmp(r, "'m','x'|'v','y2'|") == 0);
    free(r);
    r = rows(c, "SELECT e.k, max(e.upd) AS last, count(*) AS n, (SELECT s.model FROM sess s WHERE s.k = e.k ORDER BY "
                "s.ep DESC LIMIT 1) AS model FROM ent e GROUP BY e.k HAVING last >= 15 ORDER BY last DESC");
    CHECK(strcmp(r, "'a',30,2,'m2'|'b',20,1,'m3'|") == 0);
    free(r);
    /* USING: * shows the column once; an unqualified name is the left one */
    exec_ok(c, "CREATE TABLE ua(x, p)");
    exec_ok(c, "CREATE TABLE ub(x, q)");
    exec_ok(c, "INSERT INTO ua VALUES (1, 'p1'), (2, 'p2')");
    exec_ok(c, "INSERT INTO ub VALUES (1, 'q1'), (3, 'q3')");
    r = rows(c, "SELECT * FROM ua JOIN ub USING (x)");
    CHECK(strcmp(r, "1,'p1','q1'|") == 0);
    free(r);
    r = rows(c, "SELECT x, ub.x FROM ua LEFT JOIN ub USING (x) ORDER BY 1");
    CHECK(strcmp(r, "1,1|2,NULL|") == 0);
    free(r);
    r = rows(c, "SELECT x FROM ua, ub");
    CHECK(strcmp(r, "error: ambiguous column name: x") == 0);
    free(r);
    /* NOT IN: a NULL in the set makes "not found" NULL; an empty set is TRUE even for NULL */
    r = rows(c, "SELECT 5 NOT IN (SELECT x FROM ua UNION ALL SELECT NULL), NULL NOT IN (SELECT x FROM ua WHERE 0), "
                "1 IN (SELECT x FROM ua)");
    CHECK(strcmp(r, "NULL,1,1|") == 0);
    free(r);
    r = rows(c, "SELECT (SELECT x, p FROM ua)");
    CHECK(strcmp(r, "error: sub-select returns 2 columns - expected 1") == 0);
    free(r);
    idb_sql_conn_close(c);
    idb_close(db);
}

/* ---- the API ---- */

static void api(void)
{
    idb *db = open_db("api");
    idb_sql_conn *c = NULL, *d = NULL;
    idb_sql_prep *s = NULL;
    idb_sql_value v;
    char *r;

    idb_sql_conn_open(db, &c);
    idb_sql_conn_open(db, &d);
    exec_ok(c, "CREATE TABLE t(id INTEGER PRIMARY KEY, v NOT NULL, u UNIQUE)");
    /* a multi-row INSERT failing at its third row changes nothing; rowid of row 2 stays */
    CHECK_EQ_INT(idb_sql_conn_exec(c, "INSERT INTO t VALUES(NULL, 1, 1), (NULL, 2, 2), (NULL, NULL, 3)"), IDB_VM_CONSTRAINT);
    CHECK_EQ_INT(idb_sql_conn_errcode(c), 1299);
    CHECK(strcmp(idb_sql_conn_errmsg(c), "NOT NULL constraint failed: t.v") == 0);
    CHECK_EQ_INT(idb_sql_conn_changes(c), 0);
    CHECK_EQ_INT(idb_sql_conn_last_insert_rowid(c), 2);
    r = rows(c, "SELECT count(*) FROM t");
    CHECK(strcmp(r, "0|") == 0);
    free(r);
    /* reset and rebind */
    CHECK_EQ_INT(idb_sql_prepare(c, "INSERT INTO t(v, u) VALUES(?1, :u)", -1, &s, NULL), IDB_VM_OK);
    CHECK_EQ_INT(idb_sql_bind_count(s), 2);
    CHECK_EQ_INT(idb_sql_bind_index(s, ":u"), 2);
    for (int i = 0; i < 5; i++) {
        idb_sql_value_init(&v);
        idb_sql_value_set_int(&v, i * 10);
        idb_sql_bind(s, 1, &v);
        idb_sql_bind(s, 2, &v);
        CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_DONE);
        CHECK_EQ_INT(idb_sql_conn_changes(c), 1);
        CHECK_EQ_INT(idb_sql_conn_last_insert_rowid(c), i + 1);
        idb_sql_prep_reset(s);
    }
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_CONSTRAINT); /* u = 40 again */
    CHECK_EQ_INT(idb_sql_conn_errcode(c), 2067);
    CHECK(strcmp(idb_sql_conn_errmsg(c), "UNIQUE constraint failed: t.u") == 0);
    idb_sql_prep_finalize(s);
    CHECK_EQ_INT(idb_sql_conn_total_changes(c), 5);
    /* re-prepare: d's schema change makes c's prepared statement compile again */
    CHECK_EQ_INT(idb_sql_prepare(c, "SELECT v FROM t WHERE u = 20", -1, &s, NULL), IDB_VM_OK);
    CHECK(strcmp(idb_sql_plan(s), "SCAN t\n") != 0); /* the UNIQUE index */
    exec_ok(d, "CREATE TABLE other(x); CREATE INDEX t_v ON t(v)");
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_ROW);
    CHECK(idb_sql_column_value(s, 0) && idb_sql_column_value(s, 0)->i == 20);
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_DONE);
    idb_sql_prep_finalize(s);
    /* SQLite 3.54.0's answers (checked with its shell): changes() is 0 after a failed write; of
     * two UNIQUE indexes a row breaks, the newer one is named; inside a savepoint a failing
     * multi-row INSERT takes back only itself; a REAL rowid key that is an integer finds it */
    exec_ok(c, "CREATE TABLE w(a INTEGER PRIMARY KEY, b UNIQUE, c UNIQUE, d NOT NULL)");
    exec_ok(c, "INSERT INTO w VALUES(1, 1, 1, 1)");
    CHECK_EQ_INT(idb_sql_conn_changes(c), 1);
    CHECK_EQ_INT(idb_sql_conn_exec(c, "INSERT INTO w VALUES(2, 2, 2, NULL)"), IDB_VM_CONSTRAINT);
    CHECK_EQ_INT(idb_sql_conn_changes(c), 0);
    CHECK_EQ_INT(idb_sql_conn_exec(c, "INSERT INTO w VALUES(3, 1, 1, 1)"), IDB_VM_CONSTRAINT);
    CHECK(strcmp(idb_sql_conn_errmsg(c), "UNIQUE constraint failed: w.c") == 0);
    exec_ok(c, "INSERT INTO w VALUES(-9223372036854775808, 9, 9, 9)");
    r = rows(c, "SELECT a FROM w WHERE rowid = -9223372036854775808.0");
    CHECK(strcmp(r, "-9223372036854775808|") == 0);
    free(r);
    r = rows(c, "SELECT b FROM w WHERE 1.0 = rowid");
    CHECK(strcmp(r, "1|") == 0);
    free(r);
    exec_ok(c, "SAVEPOINT s");
    CHECK_EQ_INT(idb_sql_conn_exec(c, "INSERT INTO w VALUES(10, 10, 10, 10), (11, 11, 11, NULL)"), IDB_VM_CONSTRAINT);
    r = rows(c, "SELECT count(*) FROM w");
    CHECK(strcmp(r, "2|") == 0);
    free(r);
    exec_ok(c, "RELEASE s");
    /* a program compiled before another connection's UNIQUE index compiles again: the check
     * (and SQLite's message) is the new index's */
    CHECK_EQ_INT(idb_sql_prepare(c, "INSERT INTO t(v) VALUES(7)", -1, &s, NULL), IDB_VM_OK);
    exec_ok(d, "CREATE UNIQUE INDEX t_v_u ON t(v)");
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_DONE);
    idb_sql_prep_reset(s);
    CHECK_EQ_INT(idb_sql_prep_step(s), IDB_VM_CONSTRAINT);
    CHECK(strcmp(idb_sql_conn_errmsg(c), "UNIQUE constraint failed: t.v") == 0);
    idb_sql_prep_finalize(s);
    exec_ok(c, "DELETE FROM t WHERE v = 7");
    /* CREATE ... IF NOT EXISTS of a name taken compiles to nothing: no write lock, so it runs
     * while another connection holds one (SQLite settles it at prepare) */
    CHECK_EQ_INT(idb_sql_conn_begin(d, IDB_WRITE), IDB_VM_OK);
    exec_ok(c, "CREATE TABLE IF NOT EXISTS t(z); CREATE INDEX IF NOT EXISTS t_v ON t(u)");
    r = rows(c, "CREATE TABLE t(z)");
    CHECK(strcmp(r, "error: table t already exists") == 0);
    free(r);
    idb_sql_conn_rollback(d);
    /* savepoints */
    exec_ok(c, "SAVEPOINT a");
    CHECK_EQ_INT(idb_sql_conn_autocommit(c), 0);
    exec_ok(c, "INSERT INTO t(v) VALUES(100)");
    exec_ok(c, "SAVEPOINT b");
    exec_ok(c, "INSERT INTO t(v) VALUES(200)");
    r = rows(d, "SELECT count(*) FROM t"); /* d does not see c's open transaction */
    CHECK(strcmp(r, "5|") == 0);
    free(r);
    exec_ok(c, "ROLLBACK TO b");
    CHECK_EQ_INT(idb_sql_conn_exec(c, "RELEASE nosuch"), IDB_VM_ERROR);
    CHECK(strcmp(idb_sql_conn_errmsg(c), "no such savepoint: nosuch") == 0);
    exec_ok(c, "RELEASE A"); /* names match case-insensitively; the outermost commits */
    CHECK_EQ_INT(idb_sql_conn_autocommit(c), 1);
    r = rows(d, "SELECT v FROM t WHERE v >= 100");
    CHECK(strcmp(r, "100|") == 0);
    free(r);
    /* an explicit transaction rolled back */
    CHECK_EQ_INT(idb_sql_conn_begin(c, IDB_WRITE), IDB_VM_OK);
    exec_ok(c, "DELETE FROM t");
    CHECK_EQ_INT(idb_sql_conn_changes(c), 6);
    idb_sql_conn_rollback(c);
    r = rows(c, "SELECT count(*) FROM t");
    CHECK(strcmp(r, "6|") == 0);
    free(r);
    /* refusals: fail loud, never a wrong answer */
    r = rows(c, "SELECT * FROM t RIGHT JOIN t AS u ON 1");
    CHECK(strcmp(r, "error: unsupported: RIGHT / FULL JOIN") == 0);
    free(r);
    r = rows(c, "SELECT v FROM t INTERSECT SELECT v FROM t");
    CHECK(strcmp(r, "error: unsupported: INTERSECT") == 0);
    free(r);
    r = rows(c, "INSERT OR IGNORE INTO t(v) VALUES(1)");
    CHECK(strcmp(r, "error: unsupported: OR conflict clause") == 0);
    free(r);
    r = rows(c, "SELECT 1 FROM t ORDER BY 2");
    CHECK(strcmp(r, "error: 1st ORDER BY term out of range - should be between 1 and 1") == 0);
    free(r);
    idb_sql_conn_close(d);
    idb_sql_conn_close(c);
    idb_close(db);
}

IDB_TEST_MAIN("test_sql_stmt")
{
    snprintf(DIR_, sizeof DIR_, "%s", idb_test_dir("test_sql_stmt"));
    spill();
    planner();
    plans();
    multi();
    api();
    printf("test_sql_stmt: spill, planner on/off, plans, API\n");
    return 0;
}
