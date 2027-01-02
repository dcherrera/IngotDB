-- idb_sqlfuzz public schema: mixed affinities, rowid and INTEGER PRIMARY KEY tables, plain,
-- composite and unique indexes, a view. Synthetic: no store's schema.
CREATE TABLE t1(a INTEGER, b TEXT, c REAL, d BLOB, e NUMERIC, f);
CREATE TABLE t2(id INTEGER PRIMARY KEY, a TEXT NOT NULL DEFAULT 'x', b INTEGER, c ANY);
CREATE TABLE t3(k TEXT PRIMARY KEY, v INTEGER, w TEXT, UNIQUE(v, w));
CREATE INDEX t1_a ON t1(a);
CREATE INDEX t1_bc ON t1(b, c);
CREATE INDEX t2_b ON t2(b DESC);
CREATE UNIQUE INDEX t2_a ON t2(a);
CREATE VIEW v1 AS SELECT t1.a AS a, t2.a AS b FROM t1 LEFT JOIN t2 ON t2.b = t1.a;
