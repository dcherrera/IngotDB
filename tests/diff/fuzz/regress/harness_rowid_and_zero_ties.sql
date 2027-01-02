-- idb_sqlfuzz regression (the harness): -0.0 and 0.0 tie under ORDER BY (SQLite's plan and the engine's give
-- them in different orders here), and last_insert_rowid() after a statement that failed part-way stays
-- uncompared until a statement that succeeds leaves both sides alike (SQLite inserted the rows before the error,
-- the engine made the VALUES rows first: docs/sql.md). From fuzz job j-20270102-12327 (history.sql, seed 101,
-- cases 5972 and 10185).
CREATE TABLE s(epoch INTEGER, profile TEXT);
CREATE TABLE b(x);
INSERT INTO s VALUES (2, '-0'), (1, 'abc');
INSERT INTO b VALUES (1);
SELECT abs(a2.profile) AS c1 FROM s AS a1, s AS a2 JOIN b AS a3 ON CASE WHEN a2.profile != 'abc' THEN a2.rowid ELSE a2.epoch END NOT LIKE 'A%' ORDER BY c1 DESC;
CREATE TABLE t(a INTEGER NOT NULL);
CREATE TABLE u(x);
INSERT INTO u VALUES (-9223372036854775808), (-1);
INSERT INTO t VALUES (1), ((SELECT sum(x) FROM u));
UPDATE u SET x = x;
INSERT INTO t VALUES (7);
