-- Schema the SQLite oracle prepares every corpus case against (tests/sql/sql_oracle.c), so that
-- name resolution succeeds and SQLite reports the parser's verdict, not "no such table".
-- Synthetic names only.
CREATE TABLE t(a, b, c, d, x, y, z, id INTEGER PRIMARY KEY, name TEXT, value, created_at, rowid_alias);
CREATE TABLE t1(a, b, c, d, x, y, z, id INTEGER PRIMARY KEY, name TEXT, value);
CREATE TABLE t2(a, b, c, d, x, y, z, id INTEGER PRIMARY KEY, name TEXT, value);
CREATE TABLE t3(a, b, c, d, x, y, z, id INTEGER PRIMARY KEY, name TEXT, value);
CREATE TABLE p(id INTEGER PRIMARY KEY, a, b, c);
CREATE TABLE entries(session_key TEXT, epoch INTEGER, seq INTEGER, kind TEXT, text TEXT,
  created_at INTEGER, PRIMARY KEY(session_key, epoch, seq));
CREATE TABLE sessions(session_key TEXT PRIMARY KEY, epoch INTEGER, title TEXT, updated_at INTEGER);
CREATE TABLE entry_views(session_key TEXT, epoch INTEGER, seq INTEGER, version INTEGER, body TEXT);
CREATE TABLE session_blobs(session_key TEXT, kind TEXT, data BLOB, PRIMARY KEY(session_key, kind));
CREATE TABLE queue(id INTEGER PRIMARY KEY AUTOINCREMENT, recipient TEXT, body TEXT, state TEXT,
  attempts INTEGER DEFAULT 0, next_at INTEGER, created_at INTEGER, delivered_at INTEGER,
  resolved INTEGER);
CREATE TABLE drains(name TEXT PRIMARY KEY, owner TEXT, at INTEGER);
CREATE TABLE points(id INTEGER PRIMARY KEY, text TEXT, strength REAL, recency REAL);
CREATE TABLE scopes(key TEXT PRIMARY KEY, value TEXT);
CREATE TABLE kw("key", "order", "replace", "like", "match", "end", "offset", "window", "filter",
  "over", "current", "first", "last", "if", "rowid", "generated", "always", "do", "nothing");
CREATE INDEX i1 ON t(a);
CREATE INDEX i2 ON t1(b);
CREATE VIEW v AS SELECT a, b FROM t;
CREATE VIRTUAL TABLE points_fts USING fts5(text, content='points', content_rowid='id');
-- Rows for the value check (sql_oracle runs a SELECT and its reprint and compares results).
INSERT INTO t(a, b, c, d, x, y, z, name, value) VALUES (1, 2, 3, NULL, 'x', 'y', 0.5, 'n1', 10),
  (2, 0, -1, 4, 'a', NULL, 2.5, 'n2', 'v'), (NULL, 5, 5, 5, '', 'b', -3, NULL, x'00');
INSERT INTO t1(a, b, c, name) VALUES (1, 1, 1, 'one'), (2, 2, 2, 'two'), (3, NULL, 0, 'three');
INSERT INTO t2(a, b) VALUES (1, 'x'), (2, 'y');
INSERT INTO p(id, a) VALUES (1, 'p1'), (2, 'p2');
