-- idb_sqlfuzz regression: a multi-row VALUES whose subquery reads the target table. SQLite makes every row
-- first (readsTable: a temp table); the engine inserted row by row, so row 2's count saw row 1.
CREATE TABLE t1(a INTEGER, b TEXT, c REAL, d BLOB, e NUMERIC, f);
INSERT INTO "t1" ("b", "c", "f") VALUES (3, 0.0, 'A'), ('1e3', 1, (SELECT count(CAST(0 AS INTEGER)) FROM (SELECT a22."d" AS c0, NULL AS c1 FROM "t1" AS a22 WHERE a22."b" LIKE '_') AS a21 WHERE EXISTS (SELECT NULL FROM "t1" AS a23))), (NULL, -0.0, X'00');
SELECT rowid, * FROM t1 ORDER BY rowid;
-- The same for an fts5 table (its own insert path): row 3's count(*) must not see rows 1-2.
CREATE VIRTUAL TABLE note USING fts5(text, tags);
INSERT INTO note(text, tags) VALUES ('the x', 'a'), ('x cafe', 'b'), ((SELECT count(*) FROM note), 'c');
SELECT rowid, * FROM note ORDER BY rowid;
