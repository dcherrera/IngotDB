-- idb_sqlfuzz regression (the harness): a write whose outcome is a read's plan inside it. SQLite reads t1's c
-- through the covering index t1_bc (b, c order), so avg() overflows to -Inf there and the row is deleted; the
-- engine scans t1 in rowid order (finite). SQLite with every optimization off, replayed from the case's start,
-- agrees with the engine: plan-dependent. From fuzz job j-20270102-12682 (mixed.sql, seed 103, case 4310).
CREATE TABLE t1(a INTEGER, b TEXT, c REAL, d BLOB, e NUMERIC, f);
CREATE TABLE t2(id INTEGER PRIMARY KEY, a TEXT NOT NULL DEFAULT 'x', b INTEGER, c ANY);
CREATE INDEX t1_bc ON t1(b, c);
INSERT INTO "t1" ("a", "b", "c", "d", "e") VALUES (NULL, NULL, 0.1, 3, 3);
INSERT INTO "t1" ("a", "b", "c", "d", "e", "f") VALUES (5, 'CAFÉ', -1e308, '1', 10, '2026-12-25');
INSERT INTO "t1" ("b", "c", "f") VALUES ('café', 1e308, 'CAFÉ');
INSERT INTO "t1" ("a", "b", "c", "d", "e", "f") VALUES (100, 1, 0.1, NULL, 3, NULL);
INSERT INTO "t1" ("a", "b", "c", "e") VALUES (NULL, 'b', -1e308, 1);
INSERT INTO "t1" ("a", "b", "c", "d", "e", "f") VALUES (10, '2026-12-25', 3.0, X'31', 1, '1.5');
INSERT INTO "t2" ("id", "a", "b", "c") VALUES (10, 2.2250738585072014e-308, 0, 0);
DELETE FROM "t2" AS d WHERE substr((SELECT avg(a30."c") FROM "t1" AS a30),(- d."id"),1) LIKE '';
