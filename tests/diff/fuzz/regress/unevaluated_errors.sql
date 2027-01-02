-- idb_sqlfuzz regression: expressions SQLite never evaluates raise no error. An EXISTS subquery's values
-- (selectInnerLoop's SRT_Exists), and a FROM subquery or CTE the loops never reach (SQLite makes it the first
-- time its loop is entered): the engine evaluated both up front.
CREATE TABLE t(a, b);
CREATE TABLE e(x);
INSERT INTO t VALUES (1, 2), (3, 4);
SELECT a FROM t WHERE EXISTS (SELECT zeroblob(2000000000) FROM t);
SELECT a FROM t WHERE NOT EXISTS (SELECT zeroblob(2000000000), a FROM t AS u WHERE u.b = t.a);
SELECT x, z FROM e LEFT JOIN (SELECT zeroblob(2000000000) AS z FROM t) AS d ON 1;
WITH w AS (SELECT zeroblob(2000000000) AS z FROM t) SELECT 1 FROM w WHERE 0;
SELECT count(*) FROM t WHERE a > 5 AND EXISTS (SELECT 1 FROM (SELECT zeroblob(2000000000) FROM t) AS d);
SELECT zeroblob(2000000000) FROM t LIMIT 0;
