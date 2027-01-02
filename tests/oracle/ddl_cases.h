/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file ddl_cases.h
 * @brief test_sql_ddl_oracle.c's scripted cases and the stores' migration shapes (synthetic:
 *        the statement forms and counts of the Phase 10 catalogue, not the stores' text).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * A case line is "<connection> <statement>"; "0 !reopen" closes and reopens both sides, "0
 * !hold <sql>" prepares a statement on connection 0 and "0 !step" steps it to its end. Every
 * line runs on both sides and everything visible is compared (ddl_oracle.h).
 */
#ifndef IDB_TEST_DDL_CASES_H
#define IDB_TEST_DDL_CASES_H

static const char *const CASES[] = {
    /* DROP TABLE / INDEX / VIEW and their errors */
    "0 CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT UNIQUE, c)",
    "0 CREATE INDEX ti ON t(c)",
    "0 INSERT INTO t VALUES (1, 'x', 10), (2, 'y', 20)",
    "0 DROP INDEX sqlite_autoindex_t_1",
    "0 DROP INDEX nope",
    "0 DROP INDEX IF EXISTS nope",
    "0 DROP INDEX main.nope",
    "0 DROP INDEX TI",
    "0 DROP INDEX ti",
    "0 DROP VIEW t",
    "0 DROP VIEW v",
    "0 DROP VIEW IF EXISTS v",
    "0 DROP TABLE sqlite_schema",
    "0 DROP TABLE sqlite_master",
    "0 DROP TABLE nope",
    "0 DROP TABLE main.nope",
    "0 DROP TABLE IF EXISTS nope",
    "0 DROP TABLE temp.t",
    "0 !hold SELECT * FROM t ORDER BY a",
    "0 DROP TABLE T",
    "0 !step",
    "0 CREATE TABLE t(a, b)",
    "0 !step",
    "0 SELECT * FROM t",
    "0 CREATE TABLE s(k INTEGER PRIMARY KEY AUTOINCREMENT, v)",
    "0 INSERT INTO s(v) VALUES ('a'), ('b')",
    "0 DROP TABLE sqlite_sequence",
    "0 DROP TABLE s",
    "0 CREATE TABLE s(k INTEGER PRIMARY KEY AUTOINCREMENT, v)",
    "0 INSERT INTO s(v) VALUES ('c')",
    "0 SELECT * FROM s",
    "0 CREATE TABLE tr(x)",
    "0 CREATE TRIGGER tr_ai AFTER INSERT ON tr BEGIN INSERT INTO t VALUES (new.x, 1); END",
    "0 DROP TABLE tr",
    "0 SELECT name FROM sqlite_schema WHERE type = 'trigger'",
    "0 !reopen",
    "0 SELECT type, name FROM sqlite_master WHERE name <> 'sqlite_sequence' ORDER BY name",
    /* ALTER TABLE ADD COLUMN: SQLite's checks, the stored text, what old rows read */
    "0 CREATE TABLE a(x INTEGER PRIMARY KEY, y TEXT NOT NULL DEFAULT 'q', CHECK (y <> ''))",
    "0 INSERT INTO a VALUES (1, 'one'), (2, 'two')",
    "0 ALTER TABLE a ADD COLUMN y TEXT",
    "0 ALTER TABLE a ADD COLUMN Y2",
    "0 ALTER TABLE a ADD z INTEGER NOT NULL DEFAULT 7",
    "0 ALTER TABLE a ADD COLUMN r REAL DEFAULT 5",
    "0 ALTER TABLE a ADD COLUMN n NUMERIC DEFAULT '12'",
    "0 ALTER TABLE a ADD COLUMN s TEXT DEFAULT 5",
    "0 ALTER TABLE a ADD COLUMN m DEFAULT -3",
    "0 ALTER TABLE a ADD COLUMN bl BLOB DEFAULT x'00ff'",
    "0 ALTER TABLE a ADD COLUMN tf DEFAULT true",
    "0 ALTER TABLE a ADD COLUMN nm DEFAULT word",
    "0 ALTER TABLE a ADD COLUMN ca DEFAULT (CAST('9' AS INTEGER))",
    "0 ALTER TABLE a ADD COLUMN pk INTEGER PRIMARY KEY",
    "0 ALTER TABLE a ADD COLUMN u UNIQUE",
    "0 ALTER TABLE a ADD COLUMN rowid INTEGER",
    "0 ALTER TABLE a ADD COLUMN nn TEXT NOT NULL",
    "0 ALTER TABLE a ADD COLUMN nc DEFAULT (1 + 1)",
    "0 ALTER TABLE a ADD COLUMN ct DEFAULT CURRENT_TIMESTAMP",
    "0 ALTER TABLE a ADD COLUMN cr DEFAULT (x)",
    "0 ALTER TABLE a ADD COLUMN ai INTEGER PRIMARY KEY AUTOINCREMENT",
    "0 ALTER TABLE a ADD COLUMN ck INTEGER DEFAULT 0 CHECK (ck >= 0)",
    "0 ALTER TABLE a ADD COLUMN cf INTEGER DEFAULT -1 CHECK (cf >= 0)",
    "0 ALTER TABLE a ADD COLUMN fk INTEGER REFERENCES t(a) ON DELETE SET NULL",
    "0 ALTER TABLE a ADD COLUMN trail TEXT  ;  ",
    "0 ALTER TABLE nope ADD COLUMN q",
    "0 ALTER TABLE main.nope ADD COLUMN q",
    "0 ALTER TABLE sqlite_schema ADD COLUMN q",
    "0 SELECT * FROM a ORDER BY x",
    "0 SELECT typeof(r), typeof(n), typeof(s), typeof(m), typeof(tf), typeof(ca) FROM a",
    "0 INSERT INTO a(x, y) VALUES (3, 'three')",
    "0 SELECT * FROM a ORDER BY x",
    "0 !reopen",
    "0 SELECT * FROM a ORDER BY x",
    "0 CREATE TABLE e(p)",
    "0 ALTER TABLE e ADD COLUMN nn TEXT NOT NULL",
    "0 ALTER TABLE e ADD COLUMN nc DEFAULT (1 + 1)",
    "0 PRAGMA foreign_keys = ON",
    "0 ALTER TABLE e ADD COLUMN rf INTEGER DEFAULT 3 REFERENCES t(a)",
    "0 INSERT INTO e VALUES (1, 'n', 2, 3)",
    "0 ALTER TABLE e ADD COLUMN rf2 INTEGER DEFAULT 3 REFERENCES t(a)",
    "0 ALTER TABLE e ADD COLUMN rf3 INTEGER REFERENCES t(a)",
    "0 PRAGMA foreign_keys = OFF",
    "0 CREATE TABLE k(a, b, PRIMARY KEY (a, b), UNIQUE (b)) ",
    "0 ALTER TABLE k ADD COLUMN c",
    "0 ALTER TABLE k ADD d INT /* a comment */",
    "0 CREATE TABLE \"q t\"(\"a b\" INT)",
    "0 ALTER TABLE \"q t\" ADD COLUMN \"c d\" TEXT DEFAULT 'x'",
    /* sqlite_schema, pragma_table_info, PRAGMA table_info */
    "0 SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE name <> 'sqlite_sequence' ORDER BY name",
    "0 SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'a'",
    "0 SELECT count(*) FROM pragma_table_info('a') WHERE name = 'z'",
    "0 SELECT * FROM pragma_table_info('k')",
    "0 SELECT * FROM pragma_table_info('nope')",
    "0 SELECT name, pk FROM pragma_table_info(?1)",
    "0 PRAGMA table_info(a)",
    "0 PRAGMA table_info = 'k'",
    "0 PRAGMA table_info(nope)",
    "0 PRAGMA main.table_info(\"q t\")",
    "0 PRAGMA table_info",
    "0 INSERT INTO sqlite_schema VALUES ('table', 'x', 'x', 0, 'CREATE TABLE x(y)')",
    "0 DELETE FROM sqlite_master",
    /* pragmas */
    "0 PRAGMA journal_mode",
    "0 PRAGMA journal_mode = WAL",
    "0 PRAGMA journal_mode = wal",
    "0 PRAGMA main.journal_mode",
    "0 PRAGMA journal_mode = nosuchmode",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = FULL",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = 3",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = off",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = -1",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = 9",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = bogus",
    "0 PRAGMA synchronous",
    "0 PRAGMA synchronous = NORMAL",
    "0 PRAGMA busy_timeout",
    "0 PRAGMA busy_timeout = 5000",
    "0 PRAGMA busy_timeout",
    "0 PRAGMA busy_timeout = -4",
    "0 PRAGMA busy_timeout = x",
    "0 PRAGMA busy_timeout = 0",
    "0 PRAGMA user_version",
    "0 PRAGMA user_version = 14",
    "0 PRAGMA user_version",
    "0 PRAGMA user_version = -2",
    "0 PRAGMA user_version",
    "0 PRAGMA user_version = '7abc'",
    "0 PRAGMA user_version",
    "0 PRAGMA user_version = 0x10",
    "0 PRAGMA user_version",
    "0 PRAGMA user_version = 99999999999",
    "0 PRAGMA user_version",
    "0 PRAGMA user_version(3)",
    "0 BEGIN",
    "0 PRAGMA user_version = 21",
    "0 PRAGMA user_version",
    "0 PRAGMA synchronous = FULL",
    "0 ROLLBACK",
    "0 PRAGMA user_version",
    "0 !reopen",
    "0 PRAGMA user_version",
    "0 PRAGMA no_such_pragma",
    "0 PRAGMA no_such_pragma = 3",
    "0 PRAGMA foreign_keys",
    /* transactions */
    "0 COMMIT",
    "0 END",
    "0 ROLLBACK",
    "0 BEGIN",
    "0 BEGIN",
    "0 COMMIT",
    "0 BEGIN DEFERRED TRANSACTION",
    "0 END TRANSACTION",
    "0 BEGIN IMMEDIATE",
    "1 BEGIN IMMEDIATE",
    "1 INSERT INTO t VALUES (9, 9)",
    "1 BEGIN EXCLUSIVE",
    "1 BEGIN",
    "1 SELECT count(*) FROM t",
    "1 INSERT INTO t VALUES (10, 10)",
    "0 INSERT INTO t VALUES (11, 11)",
    "0 COMMIT",
    "1 INSERT INTO t VALUES (12, 12)",
    "1 SELECT count(*) FROM t",
    "1 ROLLBACK",
    "1 INSERT INTO t VALUES (12, 12)",
    "0 BEGIN",
    "0 SELECT count(*) FROM t",
    "1 INSERT INTO t VALUES (13, 13)",
    "0 INSERT INTO t VALUES (14, 14)",
    "0 SELECT count(*) FROM t",
    "0 INSERT INTO t VALUES (14, 14)",
    "0 COMMIT",
    "0 BEGIN",
    "1 INSERT INTO t VALUES (15, 15)",
    "0 INSERT INTO t VALUES (16, 16)",
    "0 COMMIT",
    "0 BEGIN",
    "0 SAVEPOINT a",
    "0 SELECT count(*) FROM t",
    "1 INSERT INTO t VALUES (17, 17)",
    "0 INSERT INTO t VALUES (18, 18)",
    "0 ROLLBACK TO a",
    "0 ROLLBACK",
    "0 SAVEPOINT b",
    "0 INSERT INTO t VALUES (19, 19)",
    "1 INSERT INTO t VALUES (20, 20)",
    "0 SAVEPOINT c",
    "0 INSERT INTO t VALUES (21, 21)",
    "0 ROLLBACK TO c",
    "0 RELEASE b",
    "0 SAVEPOINT d",
    "0 SELECT count(*) FROM t",
    "0 RELEASE d",
    "1 SAVEPOINT e",
    "1 SELECT count(*) FROM t",
    "0 INSERT INTO t VALUES (22, 22)",
    "1 INSERT INTO t VALUES (23, 23)",
    "1 RELEASE e",
    "0 BEGIN",
    "0 CREATE TABLE inx(a)",
    "0 ALTER TABLE inx ADD COLUMN b DEFAULT 4",
    "0 INSERT INTO inx(a) VALUES (1)",
    "0 DROP TABLE inx",
    "0 CREATE TABLE inx(c)",
    "0 ROLLBACK",
    "0 SELECT * FROM inx",
    "0 BEGIN",
    "0 CREATE TABLE inx(a)",
    "0 INSERT INTO inx VALUES (5)",
    "0 ALTER TABLE inx ADD COLUMN b DEFAULT 4",
    "0 DROP TABLE inx",
    "0 CREATE TABLE inx(a, b UNIQUE)",
    "0 INSERT INTO inx VALUES (6, 7)",
    "0 COMMIT",
    "0 !reopen",
    "0 SELECT * FROM inx",
    "0 !hold SELECT * FROM inx",
    "1 ALTER TABLE inx ADD COLUMN c DEFAULT 'new'",
    "0 !step",
    "1 DROP TABLE inx",
    "0 !step",
};

/* ---- the stores' migrations (spec v2 §21.1) ---- */

/* history: CREATE ... IF NOT EXISTS, then ten ADD COLUMNs run at every open, errors ignored. */
static const char *const HISTORY_SCHEMA[] = {
    "CREATE TABLE IF NOT EXISTS entries(session_key TEXT NOT NULL, epoch INTEGER NOT NULL, seq INTEGER NOT NULL, "
    "kind TEXT NOT NULL, text TEXT, created_at INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (session_key, epoch, seq))",
    "CREATE TABLE IF NOT EXISTS sessions(session_key TEXT PRIMARY KEY, epoch INTEGER NOT NULL DEFAULT 0, "
    "updated_at INTEGER NOT NULL DEFAULT 0)",
    "CREATE TABLE IF NOT EXISTS session_blobs(session_key TEXT NOT NULL, kind TEXT NOT NULL, data BLOB NOT NULL, "
    "PRIMARY KEY (session_key, kind))",
    "CREATE INDEX IF NOT EXISTS entries_key ON entries(session_key, created_at)",
};
static const char *const HISTORY_ADDS[] = {
    "ALTER TABLE session_blobs ADD COLUMN mode TEXT;",
    "ALTER TABLE sessions ADD COLUMN title TEXT;",
    "ALTER TABLE sessions ADD COLUMN wire_generation INTEGER NOT NULL DEFAULT 0;",
    "ALTER TABLE sessions ADD COLUMN origin_device TEXT;",
    "ALTER TABLE sessions ADD COLUMN owner_box TEXT;",
    "ALTER TABLE sessions ADD COLUMN owner_person TEXT;",
    "ALTER TABLE entries ADD COLUMN wire_fold INTEGER NOT NULL DEFAULT 0;",
    "ALTER TABLE entries ADD COLUMN model_facing INTEGER NOT NULL DEFAULT 0;",
    "ALTER TABLE entries ADD COLUMN evicted INTEGER NOT NULL DEFAULT 0;",
    "ALTER TABLE sessions ADD COLUMN profile TEXT;",
};

/* context: count the column with pragma_table_info, add it only when missing, in BEGIN IMMEDIATE. */
static const char *const CONTEXT_SCHEMA[] = {
    "CREATE TABLE IF NOT EXISTS points(id INTEGER PRIMARY KEY AUTOINCREMENT, text TEXT NOT NULL, status TEXT NOT "
    "NULL DEFAULT 'active', created_at INTEGER NOT NULL DEFAULT 0)",
    "CREATE INDEX IF NOT EXISTS idx_points_status ON points(status)",
};

/* mail-shaped (15 versions) and SC-shaped (13 versions) steps: each runs in BEGIN IMMEDIATE with
 * PRAGMA user_version = v, as mail_db_migrate and schema_migrations_apply do. */
static const char *const MAIL_STEPS[] = {
    "CREATE TABLE account(id INTEGER PRIMARY KEY, email TEXT NOT NULL UNIQUE, host TEXT);"
    "CREATE TABLE folder(id INTEGER PRIMARY KEY, account_id INTEGER NOT NULL, name TEXT NOT NULL, UNIQUE (account_id, name));"
    "CREATE TABLE message(id INTEGER PRIMARY KEY, folder_id INTEGER NOT NULL, subject TEXT, date INTEGER);"
    "CREATE TABLE body(message_id INTEGER PRIMARY KEY, text TEXT);"
    "CREATE TABLE seen_push(id INTEGER PRIMARY KEY, message_id INTEGER);"
    "CREATE INDEX message_folder ON message(folder_id, date);"
    "INSERT INTO account VALUES (1, 'a@x', 'imap.x');"
    "INSERT INTO folder VALUES (1, 1, 'INBOX'), (2, 1, 'Sent');"
    "INSERT INTO message VALUES (1, 1, 'hi', 100), (2, 2, 'yo', 200);"
    "INSERT INTO body VALUES (1, 'hello'), (2, 'bye');"
    "INSERT INTO seen_push VALUES (1, 1)",
    "ALTER TABLE account ADD COLUMN last_sync INTEGER;ALTER TABLE message ADD COLUMN in_reply_to TEXT;"
    "ALTER TABLE message ADD COLUMN references_hdr TEXT;ALTER TABLE message ADD COLUMN subject_norm TEXT;"
    "ALTER TABLE message ADD COLUMN thread_id INTEGER",
    "UPDATE message SET subject_norm = lower(subject), thread_id = id",
    "CREATE TABLE IF NOT EXISTS thread(id INTEGER PRIMARY KEY, last_date INTEGER);"
    "INSERT INTO thread SELECT id, date FROM message",
    "ALTER TABLE message ADD COLUMN list_id TEXT",
    "ALTER TABLE account ADD COLUMN auth TEXT NOT NULL DEFAULT 'password'",
    "ALTER TABLE account ADD COLUMN auth_failed_at INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE account ADD COLUMN auth_card_filed INTEGER NOT NULL DEFAULT 0",
    "CREATE TABLE attachment(id INTEGER PRIMARY KEY, message_id INTEGER NOT NULL, name TEXT);"
    "INSERT INTO attachment VALUES (1, 1, 'a.pdf')",
    "ALTER TABLE attachment ADD COLUMN content_id TEXT;ALTER TABLE attachment ADD COLUMN inline INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE message ADD COLUMN reply_to_json TEXT",
    "DROP TABLE seen_push",
    "ALTER TABLE account ADD COLUMN local_only INTEGER NOT NULL DEFAULT 0",
    "ALTER TABLE account ADD COLUMN archive_folder TEXT NOT NULL DEFAULT '';ALTER TABLE folder ADD COLUMN attrs TEXT;"
    "ALTER TABLE folder ADD COLUMN delim TEXT;ALTER TABLE folder ADD COLUMN keep_synced INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE folder ADD COLUMN listed_at INTEGER NOT NULL DEFAULT 0;ALTER TABLE folder ADD COLUMN total INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE folder ADD COLUMN unseen INTEGER NOT NULL DEFAULT 0;ALTER TABLE message ADD COLUMN moving INTEGER NOT NULL DEFAULT 0",
    "CREATE TABLE IF NOT EXISTS outbox(id INTEGER PRIMARY KEY, raw BLOB);DROP TABLE IF EXISTS move_push",
    "CREATE INDEX IF NOT EXISTS attachment_msg ON attachment(message_id);DELETE FROM thread WHERE id > 1",
    "ALTER TABLE body ADD COLUMN rich TEXT;DELETE FROM body",
};

static const char *const SC_STEPS[] = {
    "CREATE TABLE digest(id INTEGER PRIMARY KEY, day TEXT NOT NULL UNIQUE, state TEXT NOT NULL DEFAULT 'open' "
    "CHECK (state IN ('open', 'done')));"
    "CREATE TABLE x_post(id INTEGER PRIMARY KEY, author TEXT NOT NULL, body TEXT, score REAL);"
    "CREATE TABLE post_queue(id INTEGER PRIMARY KEY, text TEXT NOT NULL);"
    "INSERT INTO digest VALUES (1, '2026-12-01', 'done'), (2, '2026-12-02', 'open');"
    "INSERT INTO x_post VALUES (1, 'ann', 'hello', 0.5), (2, 'bob', 'there', 2)",
    "ALTER TABLE x_post ADD COLUMN digest_id INTEGER REFERENCES digest (id)",
    "ALTER TABLE x_post ADD COLUMN lang TEXT;ALTER TABLE x_post ADD COLUMN likes INTEGER",
    "CREATE TABLE IF NOT EXISTS mark(id INTEGER PRIMARY KEY, post_id INTEGER REFERENCES x_post (id) ON DELETE CASCADE, "
    "kind TEXT NOT NULL CHECK (kind IN ('network', 'comment', 'watch', 'skip')));"
    "INSERT INTO mark VALUES (1, 1, 'watch')",
    "ALTER TABLE mark ADD COLUMN reply_to INTEGER REFERENCES x_post (id) ON DELETE SET NULL",
    "ALTER TABLE digest ADD COLUMN review_state TEXT NOT NULL DEFAULT 'open' CHECK (review_state IN ('open', 'review', "
    "'skipped'))",
    "ALTER TABLE x_post ADD COLUMN sources TEXT NOT NULL DEFAULT '[]' CHECK (json_valid(sources))",
    "ALTER TABLE x_post ADD COLUMN weight REAL;UPDATE x_post SET weight = score * 2",
    "ALTER TABLE mark ADD COLUMN outcome_via TEXT CHECK (outcome_via IS NULL OR outcome_via IN ('session', 'window'))",
    "CREATE TABLE IF NOT EXISTS setting(k TEXT PRIMARY KEY, v TEXT);INSERT OR IGNORE INTO setting VALUES ('a', '1')",
    "DROP TABLE post_queue;CREATE TABLE post_queue(id INTEGER PRIMARY KEY, text TEXT NOT NULL, state TEXT NOT NULL "
    "DEFAULT 'queued')",
    "ALTER TABLE digest ADD COLUMN fail_state TEXT NOT NULL DEFAULT 'bad' CHECK (fail_state IN ('ok'))",
    "ALTER TABLE x_post ADD COLUMN images TEXT NOT NULL DEFAULT '[]' CHECK (json_valid(images))",
};

#endif /* IDB_TEST_DDL_CASES_H */
