/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file test_sql_ddl_oracle.c
 * @brief Phase 17 against SQLite 3.54.0 (make difftest): DROP, ALTER TABLE ADD COLUMN,
 *        sqlite_schema, table_info, re-prepare, BEGIN DEFERRED / IMMEDIATE / EXCLUSIVE with
 *        BUSY and BUSY_SNAPSHOT across two connections, COMMIT / ROLLBACK / savepoints, the
 *        pragmas, and the stores' migrations (history's ten ADD COLUMNs at every open, context's
 *        table_info check, mail- and SC-shaped user_version migrations from every old version).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * Both sides run every statement on the same connection (0 or 1) and are compared on rows,
 * result code, extended code, message, changes(), last_insert_rowid() and autocommit; after
 * every write the committed state (sqlite_schema, user_version, every table's rows) is read
 * on connection 2 and compared. Options: --seed N, --rounds N, --stmts N, --trace 1.
 */
#include "test_harness.h"

#include <stdio.h>

#include "ddl_oracle.h"
#include "ddl_cases.h"

static void pair_start(pair *p, const char *base, const char *name)
{
    memset(p, 0, sizeof *p);
    snprintf(p->dir, sizeof p->dir, "%s/%s.idb", base, name);
    snprintf(p->path, sizeof p->path, "%s/%s.db", base, name);
    idb_vt_rmtree(p->dir);
    remove(p->path);
    EXPECT(pair_open(p) == 0, "open %s", name);
}

static void pair_stop(pair *p)
{
    char wal[800];

    pair_close(p);
    idb_vt_rmtree(p->dir);
    remove(p->path);
    snprintf(wal, sizeof wal, "%s-wal", p->path);
    remove(wal);
    snprintf(wal, sizeof wal, "%s-shm", p->path);
    remove(wal);
}

static void pair_reopen(pair *p)
{
    pair_close(p);
    EXPECT(pair_open(p) == 0, "reopen %s", p->dir);
}

/* ---- scripted cases ---- */

static void run_line(pair *p, const char *line, const char *where)
{
    int k = line[0] - '0';
    const char *sql = line + 2;

    if (TRACE && sql[0] == '!')
        fprintf(stderr, "[%s] %s\n", where, sql);
    if (strcmp(sql, "!reopen") == 0)
        pair_reopen(p);
    else if (strncmp(sql, "!hold ", 6) == 0)
        pair_hold(p, sql + 6);
    else if (strcmp(sql, "!step") == 0)
        pair_step_held(p, where);
    else
        pair_run_check(p, k, sql, where);
}

static void cases(const char *base, long *n)
{
    pair p;
    char where[32];

    pair_start(&p, base, "cases");
    for (size_t i = 0; i < sizeof CASES / sizeof *CASES && BAD < 12; i++) {
        snprintf(where, sizeof where, "case %zu", i);
        run_line(&p, CASES[i], where);
    }
    *n += p.stmts;
    pair_stop(&p);
}

/* ---- the stores' migrations ---- */

static void history_open(pair *p, const char *where)
{
    for (size_t i = 0; i < sizeof HISTORY_SCHEMA / sizeof *HISTORY_SCHEMA; i++)
        pair_run_check(p, 0, HISTORY_SCHEMA[i], where);
    for (size_t i = 0; i < sizeof HISTORY_ADDS / sizeof *HISTORY_ADDS; i++)
        pair_run_check(p, 0, HISTORY_ADDS[i], where); /* the second open: "duplicate column name: x" */
}

static void context_open(pair *p, const char *where)
{
    for (size_t i = 0; i < sizeof CONTEXT_SCHEMA / sizeof *CONTEXT_SCHEMA; i++)
        pair_run_check(p, 0, CONTEXT_SCHEMA[i], where);
    pair_run(p, 0, "BEGIN IMMEDIATE", where);
    pair_run(p, 0, "SELECT count(*) FROM pragma_table_info('points') WHERE name='scope'", where);
    {
        sqlite3_stmt *st = NULL;
        int has = 0;
        if (sqlite3_prepare_v2(p->sq[0], "SELECT count(*) FROM pragma_table_info('points') WHERE name='scope'", -1, &st,
                               NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            has = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        if (!has)
            pair_run(p, 0, "ALTER TABLE points ADD COLUMN scope TEXT", where);
    }
    pair_run(p, 0, "CREATE INDEX IF NOT EXISTS idx_points_scope ON points(scope)", where);
    pair_run_check(p, 0, "COMMIT", where);
    pair_run_check(p, 0, "INSERT INTO points(text) VALUES ('p')", where);
}

/* mail_db_migrate / schema_migrations_apply: from user_version to n, one transaction a step. */
static void migrate(pair *p, const char *const *steps, int n, int to, const char *where)
{
    sqlite3_stmt *st = NULL;
    int from = 0;

    if (sqlite3_prepare_v2(p->sq[0], "PRAGMA user_version", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        from = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    pair_run(p, 0, "PRAGMA user_version", where);
    for (int v = from + 1; v <= to && v <= n && BAD < 12; v++) {
        char pragma[48], step[96];
        const char *s = steps[v - 1];
        int ok = 1;

        snprintf(step, sizeof step, "%s v%d", where, v);
        pair_run(p, 0, "BEGIN IMMEDIATE", step);
        while (*s && ok) { /* the step, one statement at a time (sqlite3_exec) */
            const char *e = strchr(s, ';');
            char one[1200];
            size_t len = e ? (size_t)(e - s) : strlen(s);
            snprintf(one, sizeof one, "%.*s", (int)len, s);
            pair_run(p, 0, one, step);
            ok = sqlite3_errcode(p->sq[0]) == SQLITE_OK || sqlite3_errcode(p->sq[0]) == SQLITE_DONE;
            s = e ? e + 1 : s + len;
        }
        snprintf(pragma, sizeof pragma, "PRAGMA user_version = %d", v);
        if (ok)
            pair_run(p, 0, pragma, step);
        pair_run_check(p, 0, ok ? "COMMIT" : "ROLLBACK", step);
        if (!ok)
            break;
    }
}

static void migrations(const char *base, long *n)
{
    pair p;
    char where[64];

    pair_start(&p, base, "history"); /* three opens of the same store */
    for (int open = 0; open < 3; open++) {
        snprintf(where, sizeof where, "history open %d", open);
        history_open(&p, where);
        pair_run_check(&p, 0, "INSERT INTO sessions(session_key) VALUES ('s' || (SELECT count(*) FROM sessions))", where);
        pair_reopen(&p);
    }
    *n += p.stmts;
    pair_stop(&p);
    pair_start(&p, base, "context"); /* an old store without points.scope, then a current one */
    pair_run_check(&p, 0, CONTEXT_SCHEMA[0], "context old");
    pair_run_check(&p, 0, "INSERT INTO points(text) VALUES ('old')", "context old");
    for (int open = 0; open < 2; open++) {
        pair_reopen(&p);
        context_open(&p, open ? "context current" : "context migrate");
    }
    *n += p.stmts;
    pair_stop(&p);
    for (int store = 0; store < 2; store++) {
        const char *const *steps = store ? SC_STEPS : MAIL_STEPS;
        int nsteps = store ? (int)(sizeof SC_STEPS / sizeof *SC_STEPS) : (int)(sizeof MAIL_STEPS / sizeof *MAIL_STEPS);

        for (int old = 0; old <= nsteps && BAD < 12; old++) { /* a store left at every old version */
            snprintf(where, sizeof where, "%s from v%d", store ? "sc" : "mail", old);
            pair_start(&p, base, store ? "sc" : "mail");
            pair_run(&p, 0, "PRAGMA foreign_keys=ON", where);
            migrate(&p, steps, nsteps, old, where);
            pair_reopen(&p);
            pair_run(&p, 0, "PRAGMA foreign_keys=ON", where);
            migrate(&p, steps, nsteps, nsteps, where);
            pair_reopen(&p);
            migrate(&p, steps, nsteps, nsteps, where); /* current: nothing to do */
            *n += p.stmts;
            pair_stop(&p);
        }
    }
}

/* ---- the known differences (docs/sql.md): each one happens, exactly as documented ---- */

static void both_is(pair *p, int k, const char *sql, const char *want_sq, const char *want_idb)
{
    result ra = {0}, rb = {0};

    run_sq(p->sq[k], sql, 0, 1, &ra);
    run_idb(p->c[k], sql, 0, 1, &rb);
    tb_printf(&ra.rows, "%s", ra.tail.z);
    tb_printf(&rb.rows, "%s", rb.tail.z);
    EXPECT(strcmp(ra.rows.z, want_sq) == 0 && strcmp(rb.rows.z, want_idb) == 0,
           "known difference: %s\n  sqlite %s (want %s)\n  idb    %s (want %s)", sql, ra.rows.z, want_sq, rb.rows.z,
           want_idb);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

static void known_differences(const char *base)
{
    pair p;
    sqlite3_stmt *st = NULL;
    idb_sql_prep *ip = NULL;

    pair_start(&p, base, "known");
    pair_run(&p, 0, "CREATE TABLE q(id INTEGER PRIMARY KEY AUTOINCREMENT, v)", "known");
    pair_run(&p, 0, "INSERT INTO q(v) VALUES (1), (2)", "known");
    /* SQLite's own sqlite_sequence row; rootpage */
    both_is(&p, 0, "SELECT name FROM sqlite_schema WHERE name LIKE 'sqlite%'", "t:73716c6974655f73657175656e6365\nR101/0:",
            "R101/0:");
    both_is(&p, 0, "SELECT rootpage > 0 FROM sqlite_schema WHERE name = 'q'", "i:1\nR101/0:", "i:0\nR101/0:");
    { /* one journal mode (SQLite leaves WAL only with no other connection open) */
        sqlite3 *alone = NULL;
        char path[800];
        result ra = {0}, rb = {0};
        snprintf(path, sizeof path, "%s/alone.db", base);
        remove(path);
        EXPECT(sqlite3_open(path, &alone) == SQLITE_OK, "open %s", path);
        sqlite3_exec(alone, "PRAGMA journal_mode = WAL", NULL, NULL, NULL);
        run_sq(alone, "PRAGMA journal_mode = DELETE", 0, 1, &ra);
        run_idb(p.c[1], "PRAGMA journal_mode = DELETE", 0, 1, &rb);
        EXPECT(strcmp(ra.rows.z, "t:64656c657465\n") == 0 && strcmp(rb.rows.z, "t:77616c\n") == 0,
               "journal_mode = DELETE: sqlite %s idb %s", ra.rows.z, rb.rows.z);
        sqlite3_close(alone);
        remove(path);
        free(ra.rows.z);
        free(ra.tail.z);
        free(rb.rows.z);
        free(rb.tail.z);
    }
    /* a transaction every write of which ROLLBACK TO took back: SQLite commits its pages back */
    pair_run(&p, 0, "BEGIN", "known");
    pair_run(&p, 0, "SELECT count(*) FROM q", "known");
    pair_run(&p, 1, "BEGIN", "known");
    pair_run(&p, 1, "SAVEPOINT a", "known");
    pair_run(&p, 1, "INSERT INTO q(v) VALUES (3)", "known");
    pair_run(&p, 1, "ROLLBACK TO a", "known");
    pair_run(&p, 1, "COMMIT", "known");
    both_is(&p, 0, "INSERT INTO q(v) VALUES (4)", "R5/517:database is locked", "R101/0:");
    sqlite3_exec(p.sq[0], "ROLLBACK", NULL, NULL, NULL);
    idb_sql_conn_exec(p.c[0], "ROLLBACK");
    /* COMMIT while a read statement of the connection still runs */
    sqlite3_exec(p.sq[0], "BEGIN; INSERT INTO q(v) VALUES (5)", NULL, NULL, NULL);
    idb_sql_conn_exec(p.c[0], "BEGIN; INSERT INTO q(v) VALUES (5)");
    EXPECT(sqlite3_prepare_v2(p.sq[0], "SELECT v FROM q", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW,
           "sqlite reader");
    EXPECT(idb_sql_prepare(p.c[0], "SELECT v FROM q", -1, &ip, NULL) == IDB_VM_OK && idb_sql_prep_step(ip) == IDB_VM_ROW,
           "idb reader");
    both_is(&p, 0, "COMMIT", "R101/0:", "R5/5:cannot commit transaction - SQL statements in progress");
    sqlite3_finalize(st);
    idb_sql_prep_finalize(ip);
    EXPECT(idb_sql_conn_exec(p.c[0], "COMMIT") == IDB_VM_OK, "idb COMMIT once the reader is done");
    pair_run_check(&p, 0, "SELECT v FROM q", "known");
    pair_stop(&p);
}

/* ---- random rounds ---- */

typedef struct {
    int exists[4];
    int ncols[4];   /* the next column number (names c0 ..) */
    int nsp;
} gen_t;

static const char *const TYPES[] = {"", "INTEGER", "TEXT", "REAL", "BLOB", "NUMERIC", "INT"};
static const char *const ADDS[] = {
    "", "", "NOT NULL DEFAULT 0", "DEFAULT 'x'", "DEFAULT -1", "DEFAULT 2.5", "NOT NULL", "UNIQUE", "PRIMARY KEY",
    "CHECK (%s > 0)", "DEFAULT 5 CHECK (%s > 0)", "DEFAULT 0 CHECK (%s > 0)", "DEFAULT (1 + 1)", "REFERENCES t0",
    "DEFAULT 1 REFERENCES t0", "DEFAULT x'01'", "NOT NULL DEFAULT ''", "DEFAULT NULL"};

static void value(tbuf *b)
{
    static const char *const v[] = {"NULL", "1", "2", "-5", "'a'", "'b'", "2.5", "x'00'", "0", "'10'"};
    tb_printf(b, "%s", v[below(10)]);
}

static void statement(gen_t *g, tbuf *b)
{
    int t = below(4), k = below(40);
    char col[16];

    snprintf(col, sizeof col, "c%d", g->ncols[t]);
    if (!g->exists[t] && k < 30)
        k = 0;
    if (k < 2) { /* CREATE TABLE */
        int n = 1 + below(3);
        tb_printf(b, "CREATE TABLE %st%d(c0 %s%s", below(3) ? "" : "IF NOT EXISTS ", t,
                  t == 0 ? "INTEGER PRIMARY KEY" : TYPES[below(7)], t && !below(4) ? " UNIQUE" : "");
        for (int j = 1; j < n; j++)
            tb_printf(b, ", c%d %s%s", j, TYPES[below(7)], below(4) ? "" : " NOT NULL DEFAULT 1");
        tb_printf(b, ")");
        if (!g->exists[t])
            g->ncols[t] = n;
        g->exists[t] = 1;
    } else if (k < 4) {
        tb_printf(b, "DROP %s %st%d", below(8) ? "TABLE" : "VIEW", below(2) ? "IF EXISTS " : "", t);
        if (strstr(b->z, "TABLE"))
            g->exists[t] = 0, g->ncols[t] = 0;
    } else if (k < 5) {
        tb_printf(b, "CREATE %sINDEX %si%d ON t%d(c0)", below(3) ? "" : "UNIQUE ", below(2) ? "IF NOT EXISTS " : "", t, t);
    } else if (k < 6) {
        tb_printf(b, "DROP INDEX %si%d", below(2) ? "IF EXISTS " : "", t);
    } else if (k < 10) { /* ADD COLUMN */
        tbuf c = {0};
        tb_fill(&c, ADDS[below((int)(sizeof ADDS / sizeof *ADDS))], col);
        tb_printf(b, "ALTER TABLE t%d ADD %s%s %s %s", t, below(2) ? "COLUMN " : "", below(8) ? col : "c0",
                  TYPES[below(7)], c.z ? c.z : "");
        free(c.z);
        g->ncols[t]++;
    } else if (k < 15) {
        tb_printf(b, "INSERT INTO t%d(c0) VALUES (", t);
        value(b);
        tb_printf(b, ")");
    } else if (k < 17) {
        tb_printf(b, "INSERT INTO t%d(rowid) VALUES (NULL)", t); /* every column its DEFAULT */
    } else if (k < 19) {
        tb_printf(b, "UPDATE t%d SET c%d = ", t, below(g->ncols[t] + 1));
        value(b);
        tb_printf(b, " WHERE rowid %% 2 = %d", below(2));
    } else if (k < 20) {
        tb_printf(b, "DELETE FROM t%d WHERE rowid = %d", t, 1 + below(4));
    } else if (k < 22) {
        tb_printf(b, "SELECT * FROM t%d ORDER BY rowid", t);
    } else if (k < 23) {
        tb_printf(b, below(2) ? "PRAGMA table_info(t%d)" : "SELECT * FROM pragma_table_info('t%d')", t);
    } else if (k < 24) {
        tb_printf(b, "SELECT type, name, tbl_name, sql FROM sqlite_schema");
    } else if (k < 30) {
        static const char *const tx[] = {"BEGIN", "BEGIN DEFERRED", "BEGIN IMMEDIATE", "BEGIN EXCLUSIVE", "COMMIT",
                                         "END", "ROLLBACK", "COMMIT"};
        tb_printf(b, "%s", tx[below(8)]);
    } else if (k < 33) {
        int s = below(3);
        tb_printf(b, below(3) == 0 ? "SAVEPOINT s%d" : below(2) ? "RELEASE s%d" : "ROLLBACK TO s%d", s);
    } else if (k < 35) {
        if (below(2))
            tb_printf(b, "PRAGMA user_version = %d", below(5));
        else
            tb_printf(b, "PRAGMA user_version");
    } else if (k < 36) {
        tb_printf(b, "PRAGMA foreign_keys = %s", below(2) ? "ON" : "OFF");
    } else if (k < 37) {
        if (below(2))
            tb_printf(b, "PRAGMA synchronous");
        else
            tb_printf(b, "PRAGMA synchronous = %d", below(4));
    } else if (k < 38) {
        tb_printf(b, "!hold SELECT * FROM t%d ORDER BY rowid", t);
    } else if (k < 39) {
        tb_printf(b, "!step");
    } else {
        tb_printf(b, "!reopen");
    }
}

static long STALE;

static void random_round(const char *base, int round, long nstmts, long *n, long *busy, long *snap, long *held)
{
    pair p;
    gen_t g = {{0}, {0}, 0};
    tbuf sql = {0};
    char where[48], name[32];

    snprintf(name, sizeof name, "r%d", round);
    pair_start(&p, base, name);
    for (long i = 0; i < nstmts && BAD < 12; i++) {
        int k = below(2);
        tb_reset(&sql);
        statement(&g, &sql);
        snprintf(where, sizeof where, "round %d stmt %ld", round, i);
        if (sql.z[0] == '!') {
            char line[400];
            snprintf(line, sizeof line, "0 %s", sql.z);
            run_line(&p, line, where);
        } else {
            pair_run_check(&p, k, sql.z, where);
        }
    }
    *n += p.stmts;
    *busy += p.busy;
    *snap += p.snapshot;
    *held += p.reprepares;
    STALE += p.stale + p.empty_commits;
    pair_stop(&p);
    free(sql.z);
}

IDB_TEST_MAIN("test_sql_ddl_oracle")
{
    const char *dir = idb_test_dir("test_sql_ddl_oracle");
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 40), nstmts = (long)idb_test_arg_u64("--stmts", 150);
    long n = 0, busy = 0, snap = 0, held = 0, ncase = 0, nmig = 0;

    TRACE = (int)idb_test_arg_u64("--trace", 0);
    cases(dir, &ncase);
    migrations(dir, &nmig);
    known_differences(dir);
    for (long r = (long)idb_test_arg_u64("--first", 0); r < rounds && BAD < 12; r++) {
        RNG = seed * 1000003u + (uint64_t)r;
        random_round(dir, (int)r, nstmts, &n, &busy, &snap, &held);
    }
    CHECK_EQ_INT(BAD, 0);
    printf("ddl oracle: %ld case statements, %ld migration statements; seed %llu, %ld rounds, %ld statements (%ld "
           "BUSY, %ld BUSY_SNAPSHOT, %ld held re-runs, %ld SQLite old-cache / emptied-commit results), %ld mismatches\n",
           ncase, nmig, (unsigned long long)seed, rounds, n, busy, snap, held, STALE, BAD);
    return 0;
}
