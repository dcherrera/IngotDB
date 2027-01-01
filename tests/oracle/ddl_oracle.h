/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file ddl_oracle.h
 * @brief The two sides test_sql_ddl_oracle.c compares: SQLite 3.54.0 on a WAL file and IngotDB
 *        on a store directory, each with three connections (0 and 1 run statements, 2 only
 *        dumps what is committed), no busy wait on either side.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_DDL_ORACLE_H
#define IDB_TEST_DDL_ORACLE_H

#include "oracle_common.h"

#include "idb_internal.h"

#define NCONN 3

typedef struct {
    sqlite3 *sq[NCONN];
    idb *db[NCONN];
    idb_sql_conn *c[NCONN];
    sqlite3_stmt *held_sq;   /* a statement prepared on connection 0 and stepped later */
    idb_sql_prep *held_idb;
    char dir[700], path[760];
    long stmts, errors, busy, snapshot, reprepares, stale, empty_commits;
    long long dv;            /* SQLite's PRAGMA data_version on connection 2 */
    uint64_t seq;            /* IngotDB's last commit seq, as handle 2 sees it */
    int empty[NCONN];        /* connection k's snapshot predates a commit only SQLite made */
} pair;

static ORACLE_UNUSED int pair_open(pair *p)
{
    for (int k = 0; k < NCONN; k++) {
        idb_opts o = {0};
        char err[200];

        if (sqlite3_open_v2(p->path, &p->sq[k], SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
            return -1;
        /* the stores' settings: WAL; NORMAL = IngotDB's IDB_SYNC_NONE (no fsync per commit) */
        sqlite3_exec(p->sq[k], "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL", NULL, NULL, NULL);
        o.flags = IDB_OPEN_CREATE;
        o.sync = IDB_SYNC_NONE;
        o.lock_timeout_ms = -1; /* SQLite's default busy timeout: none */
        if (idb_open(p->dir, &o, &p->db[k], err, sizeof err) != 0 || idb_sql_conn_open(p->db[k], &p->c[k]) != 0)
            return -1;
    }
    return 0;
}

static ORACLE_UNUSED void pair_close(pair *p)
{
    sqlite3_finalize(p->held_sq);
    idb_sql_prep_finalize(p->held_idb);
    p->held_sq = NULL;
    p->held_idb = NULL;
    for (int k = 0; k < NCONN; k++) {
        idb_sql_conn_close(p->c[k]);
        idb_close(p->db[k]);
        sqlite3_close(p->sq[k]);
        p->c[k] = NULL;
        p->db[k] = NULL;
        p->sq[k] = NULL;
    }
}

/* Every committed table's rows and the schema, read on connection 2 of each side. */
static ORACLE_UNUSED void pair_dump(pair *p, tbuf *da, tbuf *db)
{
    sqlite3_stmt *st = NULL;
    result ra = {0}, rb = {0};
    /* SQLite's own sqlite_sequence row is not in IngotDB's sqlite_schema (docs/sql.md) */
    const char *q = "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE name <> 'sqlite_sequence'";

    tb_reset(da);
    tb_reset(db);
    run_sq(p->sq[2], q, 0, 1, &ra);
    run_idb(p->c[2], q, 0, 1, &rb);
    tb_printf(da, "schema\n%s%s\n", ra.rows.z ? ra.rows.z : "", ra.tail.z);
    tb_printf(db, "schema\n%s%s\n", rb.rows.z ? rb.rows.z : "", rb.tail.z);
    run_sq(p->sq[2], "PRAGMA user_version", 0, 1, &ra);
    run_idb(p->c[2], "PRAGMA user_version", 0, 1, &rb);
    tb_printf(da, "user_version %s", ra.rows.z ? ra.rows.z : "");
    tb_printf(db, "user_version %s", rb.rows.z ? rb.rows.z : "");
    if (sqlite3_prepare_v2(p->sq[2], "SELECT name FROM sqlite_schema WHERE type = 'table' AND name NOT LIKE 'sqlite%'",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            char sql[300];
            snprintf(sql, sizeof sql, "SELECT rowid, * FROM \"%s\" ORDER BY rowid", (const char *)sqlite3_column_text(st, 0));
            run_sq(p->sq[2], sql, 0, 1, &ra);
            run_idb(p->c[2], sql, 0, 1, &rb);
            tb_printf(da, "%s\n%s%s\n", sql, ra.rows.z ? ra.rows.z : "", ra.tail.z);
            tb_printf(db, "%s\n%s%s\n", sql, rb.rows.z ? rb.rows.z : "", rb.tail.z);
        }
    }
    sqlite3_finalize(st);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

/* 1 when SQLite's connection k is inside BEGIN / SAVEPOINT with nothing read yet: its cached
 * schema cannot be refreshed without starting a snapshot, so it may be older than the store's. */
static ORACLE_UNUSED int sq_window(pair *p, int k)
{
    return !sqlite3_get_autocommit(p->sq[k]) && sqlite3_txn_state(p->sq[k], "main") == SQLITE_TXN_NONE;
}

/* What SQLite does with an old cached schema that IngotDB (current schema) does not. A compile
 * error at step ("R1/1:x" where IngotDB gives "P1:x") only comes from SQLite's re-prepare after it
 * found the schema changed; an error from a table its cache still has, or LOCK asked for (BUSY)
 * before the re-prepare, come from the old cache (docs/sql.md, known differences). */
static ORACLE_UNUSED int stale_shape(const char *sql, const char *sq, const char *idb)
{
    int a = 0, x = 0, b = 0, na = 0, nb = 0;

    if (strcmp(sq, "R5/5:database is locked") == 0 && strcmp(idb, "R101/0:") == 0)
        return strstr(sql, " IF EXISTS ") || strstr(sql, " IF NOT EXISTS ");
    if (sq[0] == 'P' && strncmp(idb, "P1:no such table: ", 18) == 0)
        return 1;
    if ((strcmp(sq, "R5/5:database is locked") == 0 || strcmp(sq, "R5/517:database is locked") == 0) && idb[0] == 'P')
        return 1;
    if (sscanf(sq, "R%d/%d:%n", &a, &x, &na) != 2 || na == 0 || sscanf(idb, "P%d:%n", &b, &nb) != 1 || nb == 0)
        return 0;
    return a == b && x == a && strcmp(sq + na, idb + nb) == 0;
}

/* 1 when SQLite committed since the last look and IngotDB did not: a write transaction whose
 * every write a ROLLBACK TO took back (SQLite writes its pages back; IngotDB writes nothing). */
static ORACLE_UNUSED int sqlite_only_commit(pair *p)
{
    sqlite3_stmt *st = NULL;
    idb_txn *t = NULL;
    long long dv = p->dv;
    uint64_t seq = p->seq;
    int only;

    if (sqlite3_prepare_v2(p->sq[2], "PRAGMA data_version", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        dv = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (idb_begin(p->db[2], IDB_READ, &t) == 0) {
        seq = t->snap;
        idb_rollback(t);
    }
    only = dv != p->dv && seq == p->seq;
    p->dv = dv;
    p->seq = seq;
    return only;
}

/* IngotDB connection k's transaction as sqlite3_txn_state names it. */
static ORACLE_UNUSED int idb_state(pair *p, int k)
{
    idb_txn *t = idb_sql_conn_txn(p->c[k]);

    return !t ? SQLITE_TXN_NONE : t->mode == IDB_WRITE ? SQLITE_TXN_WRITE : SQLITE_TXN_READ;
}

/* Both sides' connection k back to autocommit (its transaction had read and written nothing). */
static ORACLE_UNUSED void resync(pair *p, int k)
{
    idb_sql_conn_exec(p->c[k], "ROLLBACK");
    sqlite3_exec(p->sq[k], "ROLLBACK", NULL, NULL, NULL);
}

/* SQLite prepares against the schema its connection cached; a statement that reads a table checks
 * the schema cookie when it runs and reloads it. Run one before each statement outside a
 * transaction, so SQLite, like IngotDB, prepares against the current schema (not one another
 * connection has changed since: SQLite then reports errors from the old one, docs/sql.md). */
static ORACLE_UNUSED void sq_fresh(sqlite3 *db)
{
    sqlite3_stmt *st = NULL;

    if (!sqlite3_get_autocommit(db))
        return;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM sqlite_schema", -1, &st, NULL) == SQLITE_OK)
        sqlite3_step(st);
    sqlite3_finalize(st);
}

/* Run sql on connection k of both sides and compare everything the caller can see. */
static ORACLE_UNUSED int pair_run(pair *p, int k, const char *sql, const char *where)
{
    result ra = {0}, rb = {0};
    int ok, bad0 = (int)BAD, window = sq_window(p, k), excused = 0;

    if (TRACE)
        fprintf(stderr, "[%s] c%d: %s;\n", where, k, sql);
    sq_fresh(p->sq[k]);
    run_sq(p->sq[k], sql, 0, 1, &ra);
    run_idb(p->c[k], sql, 0, 1, &rb);
    if (TRACE > 1)
        fprintf(stderr, "    -> sqlite %s | idb %s\n", ra.tail.z, rb.tail.z);
    p->stmts++;
    p->errors += !ra.prepared || strncmp(ra.tail.z, "R101", 4) != 0;
    p->busy += strstr(ra.tail.z, "R5/5:") != NULL;
    p->snapshot += strstr(ra.tail.z, "R5/517:") != NULL;
    ok = strcmp(ra.tail.z, rb.tail.z) == 0 && strcmp(ra.rows.z ? ra.rows.z : "", rb.rows.z ? rb.rows.z : "") == 0;
    if (!ok && stale_shape(sql, ra.tail.z, rb.tail.z)) {
        p->stale++;
        ok = excused = 1;
    } else if (!ok && p->empty[k] && strcmp(ra.tail.z, "R5/517:database is locked") == 0) {
        p->empty_commits++;
        ok = excused = 1;
    } else if (ok && window && sqlite3_txn_state(p->sq[k], "main") != idb_state(p, k)) {
        p->stale++; /* the same result, but SQLite's old plan took a snapshot or LOCK ours did not */
        excused = 1;
    }
    if (excused && sqlite3_txn_state(p->sq[k], "main") != idb_state(p, k))
        resync(p, k); /* both back to autocommit: nothing either side has that the other lacks */
    EXPECT(ok, "%s c%d: %s\n  sqlite %s%s\n  idb    %s%s", where, k, sql, ra.rows.z ? ra.rows.z : "", ra.tail.z,
           rb.rows.z ? rb.rows.z : "", rb.tail.z);
    EXPECT(excused || (sqlite3_changes64(p->sq[k]) == idb_sql_conn_changes(p->c[k]) &&
                       sqlite3_last_insert_rowid(p->sq[k]) == idb_sql_conn_last_insert_rowid(p->c[k])),
           "%s c%d: %s\n  changes %lld/%lld rowid %lld/%lld", where, k, sql, (long long)sqlite3_changes64(p->sq[k]),
           (long long)idb_sql_conn_changes(p->c[k]), (long long)sqlite3_last_insert_rowid(p->sq[k]),
           (long long)idb_sql_conn_last_insert_rowid(p->c[k]));
    EXPECT(sqlite3_get_autocommit(p->sq[k]) == idb_sql_conn_autocommit(p->c[k]) &&
               sqlite3_txn_state(p->sq[k], "main") == idb_state(p, k),
           "%s c%d: %s\n  autocommit %d/%d transaction %d/%d", where, k, sql, sqlite3_get_autocommit(p->sq[k]),
           idb_sql_conn_autocommit(p->c[k]), sqlite3_txn_state(p->sq[k], "main"), idb_state(p, k));
    if (sqlite_only_commit(p)) {
        for (int j = 0; j < 2; j++)
            p->empty[j] |= j != k && !sqlite3_get_autocommit(p->sq[j]);
    }
    if (sqlite3_get_autocommit(p->sq[k]))
        p->empty[k] = 0;
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
    return (int)BAD == bad0;
}

/* pair_run, then the committed state of both sides. */
static ORACLE_UNUSED void pair_run_check(pair *p, int k, const char *sql, const char *where)
{
    tbuf da = {0}, db = {0};

    pair_run(p, k, sql, where);
    pair_dump(p, &da, &db);
    EXPECT(strcmp(da.z ? da.z : "", db.z ? db.z : "") == 0, "%s c%d: state after %s\n  sqlite\n%s  idb\n%s", where, k,
           sql, da.z ? da.z : "", db.z ? db.z : "");
    free(da.z);
    free(db.z);
}

/* Prepare sql on connection 0 of both sides and keep it for pair_step_held. */
static ORACLE_UNUSED void pair_hold(pair *p, const char *sql)
{
    sqlite3_finalize(p->held_sq);
    idb_sql_prep_finalize(p->held_idb);
    p->held_sq = NULL;
    p->held_idb = NULL;
    sq_fresh(p->sq[0]);
    if (sqlite3_prepare_v2(p->sq[0], sql, -1, &p->held_sq, NULL) != SQLITE_OK)
        p->held_sq = NULL;
    if (idb_sql_prepare(p->c[0], sql, -1, &p->held_idb, NULL) != IDB_VM_OK)
        p->held_idb = NULL;
    if (p->held_sq && !p->held_idb && sq_window(p, 0)) { /* an old cached schema: SQLite fails at step */
        char want[700], got[700];
        int rc = sqlite3_step(p->held_sq);
        snprintf(want, sizeof want, "R%d/%d:%s", rc, sqlite3_extended_errcode(p->sq[0]), sqlite3_errmsg(p->sq[0]));
        snprintf(got, sizeof got, "P%d:%s", idb_sql_conn_errcode(p->c[0]), idb_sql_conn_errmsg(p->c[0]));
        EXPECT(stale_shape(sql, want, got), "hold %s: sqlite %s idb %s", sql, want, got);
        p->stale++;
        sqlite3_finalize(p->held_sq);
        p->held_sq = NULL;
        resync(p, 0);
    }
    EXPECT(!p->held_sq == !p->held_idb, "hold %s: prepared %d/%d", sql, p->held_sq != NULL, p->held_idb != NULL);
}

/* Step the held statement to its end on both sides (re-prepared if the schema changed). */
static ORACLE_UNUSED void pair_step_held(pair *p, const char *where)
{
    tbuf a = {0}, b = {0};
    int rc;

    if (!p->held_sq || !p->held_idb)
        return;
    while ((rc = sqlite3_step(p->held_sq)) == SQLITE_ROW) {
        for (int c = 0; c < sqlite3_column_count(p->held_sq); c++)
            canon_sq(&a, p->held_sq, c), tb_printf(&a, ",");
        tb_printf(&a, "\n");
    }
    tb_printf(&a, "R%d/%d:%s", rc, rc == SQLITE_DONE ? 0 : sqlite3_extended_errcode(p->sq[0]),
              rc == SQLITE_DONE ? "" : sqlite3_errmsg(p->sq[0]));
    while ((rc = idb_sql_prep_step(p->held_idb)) == IDB_VM_ROW) {
        for (int c = 0; c < idb_sql_prep_column_count(p->held_idb); c++)
            canon_idb(&b, idb_sql_column_value(p->held_idb, c)), tb_printf(&b, ",");
        tb_printf(&b, "\n");
    }
    tb_printf(&b, "R%d/%d:%s", rc, rc == IDB_VM_DONE ? 0 : idb_sql_conn_errcode(p->c[0]),
              rc == IDB_VM_DONE ? "" : idb_sql_conn_errmsg(p->c[0]));
    p->reprepares++;
    EXPECT(strcmp(a.z, b.z) == 0, "%s: held statement\n  sqlite %s\n  idb    %s", where, a.z, b.z);
    sqlite3_reset(p->held_sq);
    idb_sql_prep_reset(p->held_idb);
    free(a.z);
    free(b.z);
}

#endif /* IDB_TEST_DDL_ORACLE_H */
