/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_cons_oracle.c
 * @brief Phase 16 against the SQLite 3.54.0 oracle: constraint-heavy random schemas shaped like
 *        Superconnector's (spec v2 §21.1: per table about two CHECKs and one FOREIGN KEY, NOT
 *        NULL with DEFAULTs, UNIQUE pairs, a JSON CHECK, triggers that keep a summary column, log
 *        rows, refuse changes with RAISE, and an fts5 table in sync), then random writes run as
 *        the same SQL text on both:
 *          INSERT with every OR conflict and multi-row VALUES / SELECT, UPSERT (DO NOTHING, DO
 *          UPDATE with excluded.* and WHERE, several clauses, no target), UPDATE (OR conflicts, a
 *          new rowid), DELETE, foreign key actions (CASCADE, SET NULL, SET DEFAULT, RESTRICT,
 *          NO ACTION; composite and self-referencing keys), triggers (BEFORE / AFTER, UPDATE OF,
 *          WHEN, RAISE IGNORE / ABORT / FAIL / ROLLBACK, NEW / OLD, several on one event),
 *          PRAGMA foreign_keys, SAVEPOINT transactions, DROP / CREATE TRIGGER.
 *        Compared per statement: prepare outcome and message, rows, step result, extended code
 *        and message, changes(), total_changes(), last_insert_rowid(); after every write each
 *        table by rowid (the log table shows every trigger run, in order) and the fts5 index.
 *
 * @status Active (make difftest). test_sql_cons_oracle --seed S --rounds R --stmts N
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "oracle_common.h"
#include "sql/table.h"

typedef struct {
    int fts, edge, uniq_name, pair, autoinc, note_idx;
    int act_del, act_upd, edge_act; /* FK actions (indexes into ACTS) */
} shape;

static shape S;

static const char *const ACTS[] = {"", " ON DELETE CASCADE", " ON DELETE SET NULL", " ON DELETE SET DEFAULT",
                                   " ON DELETE RESTRICT", " ON DELETE NO ACTION"};
static const char *const UACTS[] = {"", " ON UPDATE CASCADE", " ON UPDATE SET NULL", " ON UPDATE RESTRICT"};

/* ---- values ---- */

static const char *pick(const char *const *v, int n)
{
    return v[below(n)];
}

#define PICK(a) pick(a, (int)(sizeof a / sizeof a[0]))

static const char *const NAMES[] = {"'ann'", "'bob'", "'cy'", "'dee'", "'bob'", "NULL", "'Ann'", "'eve'"};
static const char *const STATES[] = {"'seen'", "'watching'", "'done'", "'seen'", "'bad'", "NULL"};
static const char *const TAGS[] = {"'[]'", "'[1,2]'", "'{bad'", "NULL", "'[]'"};
static const char *const SCORES[] = {"NULL", "0", "5", "10.5", "'x'", "3.5", "7", "'4'"};
static const char *const NS[] = {"0", "1", "7", "-1", "NULL", "'2'", "3"};
static const char *const IDS[] = {"1", "2", "3", "4", "5", "6", "NULL", "'3'", "2.0", "9", "'x'"};
static const char *const KINDS[] = {"'a'", "'b'", "'c'", "'a'", "'z'", "NULL"};
static const char *const BODIES[] = {"'hi'", "'ann bob'", "'skip'", "'boom'", "''", "'a very long body text here'",
                                     "'bob note'", "NULL", "'hi there'"};
static const char *const KEYS[] = {"'k1'", "'k2'", "'ann'", "'bob'", "'toolongkey'", "''", "NULL", "'cy'"};
static const char *const VALS[] = {"'v'", "'w'", "'p'", "'twelve chars'", "'thirteen char'", "NULL", "'x'"};
static const char *const ORS[] = {"", "", "", " OR IGNORE", " OR REPLACE", " OR ABORT", " OR FAIL", " OR ROLLBACK"};

/* ---- the schema ---- */

static void make_schema(tbuf *b)
{
    memset(&S, 0, sizeof S);
    S.fts = below(2);
    S.edge = below(3) != 0;
    S.uniq_name = below(2);
    S.pair = below(2);
    S.autoinc = below(2);
    S.note_idx = below(2);
    S.act_del = below(6);
    S.act_upd = below(4);
    S.edge_act = below(3);
    if (below(5))
        tb_printf(b, "PRAGMA foreign_keys = ON;");
    tb_printf(b, "CREATE TABLE person(id INTEGER PRIMARY KEY%s, name TEXT NOT NULL%s%s, state TEXT NOT NULL "
                 "DEFAULT 'seen' CHECK (state IN ('seen', 'watching', 'done')), tags TEXT NOT NULL DEFAULT '[]' CHECK "
                 "(json_valid(tags)), score REAL CHECK (score IS NULL OR (score >= 0 AND score <= 10)), follow_at "
                 "INTEGER, n INTEGER NOT NULL DEFAULT 0 CHECK (n >= 0)%s%s);",
              below(4) == 0 ? " ON CONFLICT REPLACE" : "", below(6) == 0 ? " ON CONFLICT REPLACE DEFAULT 'anon'" : "",
              S.uniq_name ? (below(4) == 0 ? " UNIQUE ON CONFLICT IGNORE" : " UNIQUE") : "",
              S.pair ? ", UNIQUE (name, state)" : "", S.edge ? ", UNIQUE (id, name)" : "");
    tb_printf(b, "CREATE TABLE setting(key TEXT PRIMARY KEY CHECK (length(key) BETWEEN 1 AND 8), value TEXT NOT NULL "
                 "CHECK (length(value) <= 12), at INTEGER NOT NULL);");
    tb_printf(b, "CREATE TABLE note(id INTEGER PRIMARY KEY%s, person_id INTEGER%s%s REFERENCES person(id)%s%s, kind "
                 "TEXT NOT NULL CHECK (kind IN ('a', 'b', 'c')), body TEXT NOT NULL CHECK (length(body) BETWEEN 1 AND "
                 "20), ref TEXT REFERENCES setting (key) ON DELETE SET NULL, due INTEGER NOT NULL DEFAULT 0, done "
                 "INTEGER, CHECK (kind <> 'c' OR ref IS NOT NULL)%s);",
              S.autoinc ? " AUTOINCREMENT" : "", below(3) == 0 ? " NOT NULL" : "",
              S.act_del == 3 ? " DEFAULT 1" : "", ACTS[S.act_del], UACTS[S.act_upd],
              below(2) ? ", UNIQUE (person_id, kind)" : "");
    if (S.note_idx)
        tb_printf(b, "CREATE INDEX note_person ON note(person_id);");
    if (S.edge)
        tb_printf(b, "CREATE TABLE edge(id INTEGER PRIMARY KEY, up INTEGER REFERENCES edge%s, pid INTEGER, pname "
                     "TEXT, FOREIGN KEY (pid, pname) REFERENCES person(id, name)%s);",
                  S.edge_act == 1 ? " ON DELETE CASCADE" : S.edge_act == 2 ? " ON DELETE SET NULL" : "",
                  below(2) ? " ON UPDATE CASCADE ON DELETE CASCADE" : "");
    tb_printf(b, "CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, tr TEXT, a, b, c);");
    if (S.fts)
        tb_printf(b, "CREATE VIRTUAL TABLE note_fts USING fts5(body, content='note', content_rowid='id');");
}

/* The trigger templates (Superconnector's shapes and a few more). */
static const char *const TRIGGERS[] = {
    "CREATE TRIGGER follow_ai AFTER INSERT ON note BEGIN UPDATE person SET follow_at = (SELECT min(due) FROM note "
    "WHERE person_id = new.person_id AND done IS NULL) WHERE id = new.person_id; END",
    "CREATE TRIGGER follow_au AFTER UPDATE OF done, due ON note BEGIN UPDATE person SET follow_at = (SELECT min(due) "
    "FROM note WHERE person_id = new.person_id AND done IS NULL) WHERE id = new.person_id; END",
    "CREATE TRIGGER state_once BEFORE UPDATE OF state ON person WHEN old.state = 'done' BEGIN SELECT RAISE(ABORT, "
    "'done is final'); END",
    "CREATE TRIGGER state_log AFTER UPDATE OF state ON person WHEN new.state = 'done' AND old.state IS NOT 'done' "
    "BEGIN INSERT INTO log(tr, a, b) VALUES ('p_done', new.id, CASE new.state WHEN 'done' THEN 'x' ELSE 'y' END); END",
    "CREATE TRIGGER ai1 AFTER INSERT ON person BEGIN INSERT INTO log(tr, a, b) VALUES ('ai1', new.id, new.name); END",
    "CREATE TRIGGER ai2 AFTER INSERT ON person BEGIN INSERT INTO log(tr, a, b) VALUES ('ai2', new.id, new.n); END",
    "CREATE TRIGGER ai3 AFTER INSERT ON person WHEN new.n > 0 BEGIN INSERT INTO log(tr, a) VALUES ('ai3', new.rowid); "
    "END",
    "CREATE TRIGGER bi BEFORE INSERT ON person BEGIN INSERT INTO log(tr, a, b, c) VALUES ('bi', new.id, new.rowid, "
    "changes()); END",
    "CREATE TRIGGER skip BEFORE INSERT ON note WHEN new.body = 'skip' BEGIN SELECT RAISE(IGNORE); END",
    "CREATE TRIGGER nd AFTER DELETE ON note BEGIN INSERT INTO log(tr, a, b) VALUES ('nd', old.id, old.body); END",
    "CREATE TRIGGER keep BEFORE DELETE ON person WHEN old.n > 5 BEGIN SELECT RAISE(FAIL, 'keep ' || old.name); END",
    "CREATE TRIGGER su AFTER UPDATE ON setting BEGIN INSERT INTO log(tr, a, b, c) VALUES ('su', old.value, new.value, "
    "last_insert_rowid()); END",
    "CREATE TRIGGER boom BEFORE UPDATE ON note WHEN new.body = 'boom' BEGIN SELECT RAISE(ROLLBACK, 'rolled'); END",
    "CREATE TRIGGER nested AFTER INSERT ON log WHEN new.tr = 'ai1' BEGIN INSERT INTO log(tr, a) VALUES ('nested', "
    "new.id); END",
    "CREATE TRIGGER pd AFTER DELETE ON person BEGIN DELETE FROM setting WHERE key = old.name; END",
    "CREATE TRIGGER pu BEFORE UPDATE ON person BEGIN UPDATE note SET done = 1 WHERE person_id = old.id AND done IS "
    "NULL; END",
    "CREATE TRIGGER bump AFTER INSERT ON note WHEN new.kind = 'b' BEGIN UPDATE note SET due = due + 1 WHERE id = "
    "new.id; END",
    "CREATE TRIGGER rep AFTER INSERT ON person WHEN new.name IS NOT NULL BEGIN INSERT OR REPLACE INTO setting(key, "
    "value, at) VALUES (new.name, 'p', new.id); END",
    "CREATE TRIGGER ign AFTER UPDATE OF n ON person BEGIN INSERT OR IGNORE INTO setting(key, value, at) VALUES "
    "(new.name, 'n' || new.n, 0); SELECT RAISE(IGNORE) WHERE new.n = 3; INSERT INTO log(tr, a) VALUES ('ign', new.n); "
    "END",
    "CREATE TRIGGER two AFTER UPDATE OF due ON note BEGIN UPDATE log SET c = c WHERE tr = 'nd'; INSERT INTO log(tr, a, "
    "b) VALUES ('two', new.id, changes()); END",
};
#define NTRIG ((int)(sizeof TRIGGERS / sizeof TRIGGERS[0]))

static const char *const FTS_TRIGGERS[] = {
    "CREATE TRIGGER note_fts_ai AFTER INSERT ON note BEGIN INSERT INTO note_fts (rowid, body) VALUES (new.id, "
    "new.body); END",
    "CREATE TRIGGER note_fts_ad AFTER DELETE ON note BEGIN INSERT INTO note_fts (note_fts, rowid, body) VALUES "
    "('delete', old.id, old.body); END",
    "CREATE TRIGGER note_fts_au AFTER UPDATE OF body ON note BEGIN INSERT INTO note_fts (note_fts, rowid, body) VALUES "
    "('delete', old.id, old.body); INSERT INTO note_fts (rowid, body) VALUES (new.id, new.body); END",
};

static int LIVE[NTRIG];

/* Trigger i's text. With an fts5 table changes() is left out of trigger bodies: SQLite's FTS5
 * flushes its pending index data with statements of its own when the next statement starts,
 * which set changes() (docs/sql.md, known differences). */
static void trigger_text(tbuf *b, int i)
{
    const char *at = S.fts ? strstr(TRIGGERS[i], "changes()") : NULL;

    if (at)
        tb_printf(b, "%.*sNULL%s;", (int)(at - TRIGGERS[i]), TRIGGERS[i], at + strlen("changes()"));
    else
        tb_printf(b, "%s;", TRIGGERS[i]);
}

static void make_triggers(tbuf *b)
{
    for (int i = 0; i < NTRIG; i++) {
        LIVE[i] = below(3) != 0;
        if (LIVE[i])
            trigger_text(b, i);
    }
    for (int i = 0; S.fts && i < 3; i++)
        tb_printf(b, "%s;", FTS_TRIGGERS[i]);
}

/* ---- statements ---- */

static void person_values(tbuf *b)
{
    tb_printf(b, "(%s, %s, %s, %s, %s)", PICK(NAMES), PICK(STATES), PICK(TAGS), PICK(SCORES), PICK(NS));
}

static void upsert(tbuf *b)
{
    static const char *const clauses[] = {
        " ON CONFLICT(name) DO UPDATE SET n = n + 1, score = excluded.score WHERE excluded.score IS NOT NULL",
        " ON CONFLICT (name) DO NOTHING",
        " ON CONFLICT DO NOTHING",
        " ON CONFLICT DO UPDATE SET state = excluded.state",
        " ON CONFLICT(id) DO UPDATE SET name = excluded.name, n = excluded.n + n ON CONFLICT(name) DO NOTHING",
        " ON CONFLICT(name, state) DO UPDATE SET tags = excluded.tags ON CONFLICT DO UPDATE SET n = 0",
        " ON CONFLICT(rowid) DO UPDATE SET follow_at = excluded.id",
        " ON CONFLICT(name) DO UPDATE SET tags = json_array(excluded.score, typeof(excluded.score))",
        " ON CONFLICT(state) DO NOTHING", /* matches nothing: a prepare error */
    };
    tb_printf(b, "INSERT INTO person(id, name, state, tags, score, n) VALUES (%s, %s, %s, %s, %s, %s)%s", PICK(IDS),
              PICK(NAMES), PICK(STATES), PICK(TAGS), PICK(SCORES), PICK(NS), PICK(clauses));
}

static void statement(tbuf *b, int *ordered)
{
    int k = below(32);

    *ordered = 1;
    switch (k) {
    case 0: case 1: case 2: {
        int rows = below(3) + 1;
        tb_printf(b, "INSERT%s INTO person(name, state, tags, score, n) VALUES ", PICK(ORS));
        for (int r = 0; r < rows; r++) {
            tb_printf(b, r ? ", " : "");
            person_values(b);
        }
        break;
    }
    case 3:
        tb_printf(b, "INSERT%s INTO person(id, name, state, n) VALUES (%s, %s, %s, %s)", PICK(ORS), PICK(IDS),
                  PICK(NAMES), PICK(STATES), PICK(NS));
        break;
    case 4: case 5:
        upsert(b);
        break;
    case 6:
        tb_printf(b, "INSERT INTO setting(key, value, at) VALUES (%s, %s, %d) ON CONFLICT(key) DO UPDATE SET value = "
                     "excluded.value, at = max(at, excluded.at) WHERE excluded.at > at",
                  PICK(KEYS), PICK(VALS), below(5));
        break;
    case 7:
        tb_printf(b, "INSERT%s INTO setting(key, value, at) VALUES (%s, %s, %d)", PICK(ORS), PICK(KEYS), PICK(VALS),
                  below(5));
        break;
    case 8: case 9: case 10: {
        int rows = below(2) + 1;
        tb_printf(b, "INSERT%s INTO note(person_id, kind, body, ref, due) VALUES ", PICK(ORS));
        for (int r = 0; r < rows; r++)
            tb_printf(b, "%s(%s, %s, %s, %s, %d)", r ? ", " : "", PICK(IDS), PICK(KINDS), PICK(BODIES), PICK(KEYS),
                      below(9));
        break;
    }
    case 11:
        tb_printf(b, "INSERT%s INTO note(person_id, kind, body, due) SELECT id, 'a', coalesce(name, 'x'), n FROM "
                     "person WHERE id %% 2 = %d",
                  PICK(ORS), below(2));
        break;
    case 12: case 13:
        tb_printf(b, "UPDATE%s person SET state = %s, n = n + %s WHERE id = %s", PICK(ORS), PICK(STATES), PICK(NS),
                  PICK(IDS));
        break;
    case 14:
        tb_printf(b, "UPDATE%s person SET name = %s WHERE id = %s", PICK(ORS), PICK(NAMES), PICK(IDS));
        break;
    case 15:
        tb_printf(b, "UPDATE%s person SET id = id + %d WHERE id = %s", PICK(ORS), below(4) + 1, PICK(IDS));
        break;
    case 16:
        tb_printf(b, "UPDATE%s note SET done = %s, due = due + 1 WHERE person_id = %s", PICK(ORS), below(2) ? "1" : "NULL",
                  PICK(IDS));
        break;
    case 17:
        tb_printf(b, "UPDATE%s note SET body = %s, kind = %s WHERE id = %s", PICK(ORS), PICK(BODIES), PICK(KINDS),
                  PICK(IDS));
        break;
    case 18:
        tb_printf(b, "UPDATE%s setting SET value = %s WHERE key = %s", PICK(ORS), PICK(VALS), PICK(KEYS));
        break;
    case 19: case 20:
        tb_printf(b, "DELETE FROM person WHERE id = %s", PICK(IDS));
        break;
    case 21:
        tb_printf(b, "DELETE FROM person WHERE n > %d", below(5));
        break;
    case 22:
        tb_printf(b, "DELETE FROM note WHERE id = %s OR kind = %s", PICK(IDS), PICK(KINDS));
        break;
    case 23:
        tb_printf(b, "DELETE FROM setting WHERE key = %s", PICK(KEYS));
        break;
    case 24:
        if (S.edge) {
            tb_printf(b, "INSERT%s INTO edge(up, pid, pname) VALUES (%s, %s, %s)", PICK(ORS), PICK(IDS), PICK(IDS),
                      PICK(NAMES));
            break;
        }
        /* fall through */
    case 25:
        if (S.edge) {
            tb_printf(b, "DELETE FROM edge WHERE id = %s", PICK(IDS));
            break;
        }
        /* fall through */
    case 26:
        if (S.fts) {
            static const char *const q[] = {"'hi'", "'ann OR bob'", "'note'", "'there'"};
            tb_printf(b, "SELECT rowid FROM note_fts WHERE note_fts MATCH %s ORDER BY rowid", PICK(q));
            break;
        }
        /* fall through */
    case 27:
        tb_printf(b, "PRAGMA foreign_keys%s", below(3) == 0 ? "" : below(2) ? " = ON" : " = off");
        break;
    case 28:
        tb_printf(b, "%s", below(2) ? "SAVEPOINT sp" : below(2) ? "RELEASE sp" : "ROLLBACK TO sp");
        break;
    case 29: {
        int t = below(NTRIG);
        if (LIVE[t]) {
            const char *n = TRIGGERS[t] + strlen("CREATE TRIGGER ");
            tb_printf(b, "DROP TRIGGER %.*s", (int)(strchr(n, ' ') - n), n);
        } else {
            trigger_text(b, t);
            b->z[--b->n] = 0; /* no ";" */
        }
        LIVE[t] = !LIVE[t];
        break;
    }
    default:
        tb_printf(b, S.fts ? "SELECT last_insert_rowid()" : "SELECT changes(), total_changes(), last_insert_rowid()");
        break;
    }
}

/* ---- state ---- */

static int schema_row(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    /* fts5's shadow tables are fts5's; sqlite_sequence is a storage counter in IngotDB */
    if (strncmp(name, "note_fts", 8) != 0 && strcmp(name, "sqlite_sequence") != 0)
        tb_printf(arg, "%s|%s|%s|%s\n", type, name, tbl, sql ? sql : "NULL");
    return 0;
}

/* sqlite_schema: the stored text of every table, index and trigger, in its order. */
static void schema_dump(sqlite3 *sq, idb_sql_conn *c, tbuf *da, tbuf *db)
{
    sqlite3_stmt *st = NULL;
    idb_txn *t = idb_sql_conn_txn(c);
    int own = !t;

    tb_printf(da, "schema\n");
    tb_printf(db, "schema\n");
    if (sqlite3_prepare_v2(sq, "SELECT type, name, tbl_name, sql FROM sqlite_schema", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *s = (const char *)sqlite3_column_text(st, 3);
            schema_row(da, (const char *)sqlite3_column_text(st, 0), (const char *)sqlite3_column_text(st, 1),
                       (const char *)sqlite3_column_text(st, 2), s);
        }
    }
    sqlite3_finalize(st);
    if (own && idb_sql_conn_begin(c, IDB_READ) == IDB_VM_OK)
        t = idb_sql_conn_txn(c);
    if (t)
        idb_sql_schema_rows(t, schema_row, db);
    if (own && t)
        idb_sql_conn_rollback(c);
}

static void dump(sqlite3 *sq, idb_sql_conn *c, tbuf *da, tbuf *db)
{
    static const char *const tabs[] = {"person", "setting", "note", "edge", "log"};
    result ra = {0}, rb = {0};

    tb_reset(da);
    tb_reset(db);
    for (int k = 0; k < 5; k++) {
        char q[160];
        if (k == 3 && !S.edge)
            continue;
        snprintf(q, sizeof q, "SELECT rowid, * FROM %s ORDER BY rowid", tabs[k]);
        run_sq(sq, q, 0, 1, &ra);
        run_idb(c, q, 0, 1, &rb);
        tb_printf(da, "%s\n%s%s\n", tabs[k], ra.rows.z ? ra.rows.z : "", ra.tail.z);
        tb_printf(db, "%s\n%s%s\n", tabs[k], rb.rows.z ? rb.rows.z : "", rb.tail.z);
    }
    schema_dump(sq, c, da, db);
    if (S.fts) {
        const char *q = "SELECT rowid FROM note_fts WHERE note_fts MATCH 'hi OR ann OR bob OR note OR there OR "
                        "body' ORDER BY rowid";
        run_sq(sq, q, 0, 1, &ra);
        run_idb(c, q, 0, 1, &rb);
        tb_printf(da, "fts\n%s%s\n", ra.rows.z ? ra.rows.z : "", ra.tail.z);
        tb_printf(db, "fts\n%s%s\n", rb.rows.z ? rb.rows.z : "", rb.tail.z);
    }
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

typedef struct {
    long stmts, errors, writes, fired;
} counts;

static void exec_both(sides *s, const char *sql, int round, const char *what)
{
    result ra = {0}, rb = {0};

    if (TRACE)
        fprintf(stderr, "[%d] %s;\n", round, sql);
    run_sq(s->sq, sql, 0, 1, &ra);
    run_idb(s->c, sql, 0, 1, &rb);
    EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0, "round %d %s: %s\n  sqlite %s\n  idb    %s", round, what, sql, ra.tail.z,
           rb.tail.z);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

static void split_exec(sides *s, tbuf *b, int round, const char *what)
{
    for (char *p = b->z, *e; p && *p; p = e + 1) { /* one statement at a time (a trigger ends at END) */
        e = strncmp(p, "CREATE TRIGGER", 14) == 0 ? strstr(p, "END;") + 3 : strchr(p, ';');
        *e = 0;
        exec_both(s, p, round, what);
    }
}

static void round_once(const char *base, int round, long nstmts, counts *cn)
{
    sides s = {0};
    tbuf ddl = {0}, sql = {0}, da = {0}, db = {0};
    result ra = {0}, rb = {0};

    snprintf(s.dir, sizeof s.dir, "%s/c%d", base, round);
    EXPECT(sqlite3_open(":memory:", &s.sq) == SQLITE_OK, "sqlite open");
    EXPECT(open_idb(&s) == 0, "idb open %s", s.dir);
    make_schema(&ddl);
    make_triggers(&ddl);
    split_exec(&s, &ddl, round, "schema");
    for (long i = 0; i < nstmts && BAD < 12; i++) {
        int ordered;
        tb_reset(&sql);
        statement(&sql, &ordered);
        if (TRACE)
            fprintf(stderr, "[%d.%ld] %s;\n", round, i, sql.z);
        run_sq(s.sq, sql.z, 0, ordered, &ra);
        run_idb(s.c, sql.z, 0, ordered, &rb);
        cn->stmts++;
        cn->errors += !ra.prepared || strncmp(ra.tail.z, "R101", 4) != 0;
        EXPECT(strcmp(ra.tail.z, rb.tail.z) == 0 && strcmp(ra.rows.z ? ra.rows.z : "", rb.rows.z ? rb.rows.z : "") == 0,
               "round %d stmt %ld: %s\n  sqlite %s%s\n  idb    %s%s", round, i, sql.z, ra.rows.z ? ra.rows.z : "",
               ra.tail.z, rb.rows.z ? rb.rows.z : "", rb.tail.z);
        int dml = strncmp(sql.z, "INSERT", 6) == 0 || strncmp(sql.z, "UPDATE", 6) == 0 || strncmp(sql.z, "DELETE", 6) == 0;
        EXPECT((sqlite3_changes64(s.sq) == idb_sql_conn_changes(s.c) || (S.fts && !(dml && ra.prepared))) && /* FTS5 flushes set it */
                   (S.fts || sqlite3_total_changes64(s.sq) == idb_sql_conn_total_changes(s.c)) && /* FTS5's own writes count there */
                   sqlite3_last_insert_rowid(s.sq) == idb_sql_conn_last_insert_rowid(s.c),
               "round %d stmt %ld: %s\n  changes %lld/%lld total %lld/%lld rowid %lld/%lld", round, i, sql.z,
               (long long)sqlite3_changes64(s.sq), (long long)idb_sql_conn_changes(s.c),
               (long long)sqlite3_total_changes64(s.sq), (long long)idb_sql_conn_total_changes(s.c),
               (long long)sqlite3_last_insert_rowid(s.sq), (long long)idb_sql_conn_last_insert_rowid(s.c));
        if (strncmp(sql.z, "SELECT", 6) != 0 && strncmp(sql.z, "PRAGMA", 6) != 0) {
            cn->writes++;
            dump(s.sq, s.c, &da, &db);
            EXPECT(strcmp(da.z ? da.z : "", db.z ? db.z : "") == 0, "round %d stmt %ld: state after %s\n  sqlite\n%s  idb\n%s",
                   round, i, sql.z, da.z ? da.z : "", db.z ? db.z : "");
        }
    }
    { /* how many trigger runs the round logged (a dull round logs none) */
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(s.sq, "SELECT count(*) FROM log", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            cn->fired += sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    close_idb(&s);
    sqlite3_close(s.sq);
    idb_vt_rmtree(s.dir);
    free(ddl.z);
    free(sql.z);
    free(da.z);
    free(db.z);
    free(ra.rows.z);
    free(ra.tail.z);
    free(rb.rows.z);
    free(rb.tail.z);
}

IDB_TEST_MAIN("test_sql_cons_oracle")
{
    const char *dir = idb_test_dir("test_sql_cons_oracle");
    uint64_t seed = idb_test_arg_u64("--seed", 1);
    long rounds = (long)idb_test_arg_u64("--rounds", 60), nstmts = (long)idb_test_arg_u64("--stmts", 150);
    counts n = {0};

    TRACE = (int)idb_test_arg_u64("--trace", 0);
    for (long r = (long)idb_test_arg_u64("--first", 0); r < rounds && BAD < 12; r++) {
        RNG = seed * 1000003u + (uint64_t)r;
        round_once(dir, (int)r, nstmts, &n);
    }
    CHECK_EQ_INT(BAD, 0);
    printf("constraints oracle: seed %llu, %ld rounds, %ld statements (%ld writes, %ld errors), %ld logged trigger "
           "runs, %ld mismatches\n",
           (unsigned long long)seed, rounds, n.stmts, n.writes, n.errors, n.fired, BAD);
    return 0;
}
