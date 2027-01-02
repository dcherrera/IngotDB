-- idb_sqlfuzz regression: an operator with a subquery on one side evaluates the other side first and skips the
-- subquery when that side decides (SQLite's exprEvalRhsFirst, exprCodeTargetAndOr, exprComputeOperands): AND / OR
-- on a false / true side, a comparison or arithmetic on a NULL side. The engine evaluated left to right, so an
-- uncorrelated subquery ran on an earlier row of an UPDATE (it sees the rows as of its first run) and an error
-- SQLite never reaches was raised. From fuzz job j-20270102-12329 (context.sql, seed 101, case 3126).
CREATE TABLE m(id INTEGER PRIMARY KEY, role TEXT, model TEXT);
INSERT INTO m VALUES (2, 1, NULL), (3, 'a_c', 1e308);
UPDATE m AS u SET model = ((NOT EXISTS (SELECT NULL FROM m AS a1 WHERE a1.model LIKE '_')) AND (u.role GLOB '[a-c]*'));
CREATE TABLE t(a INTEGER);
INSERT INTO t VALUES (NULL), (0);
SELECT quote((SELECT hex(zeroblob(2000000000))) AND a) FROM t WHERE a IS NOT NULL;
SELECT quote(a = (SELECT hex(zeroblob(2000000000)))) FROM t WHERE a IS NULL;
SELECT quote((SELECT hex(zeroblob(2000000000))) + a) FROM t WHERE a IS NULL;
SELECT quote(a || (SELECT hex(zeroblob(2000000000)))) FROM t WHERE a IS NULL;
SELECT count(*) FROM t WHERE a IS NULL AND NOT (a < (SELECT hex(zeroblob(2000000000))));
SELECT count(*) FROM t WHERE a IS NULL AND ((SELECT hex(zeroblob(2000000000))) OR a IS NULL);
