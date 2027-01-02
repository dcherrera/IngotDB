-- idb_sqlfuzz regression: SQLite's parser makes x AND 0 the integer 0 (sqlite3ExprAnd: either side the literal 0,
-- no function call outside a subquery), so x is never resolved; as an ORDER BY term it is a column number.
CREATE TABLE t(a INTEGER, b TEXT);
INSERT INTO t VALUES (1, 'x'), (2, 'y');
SELECT a FROM t WHERE nosuch AND 0;
SELECT a FROM t WHERE 0 AND (SELECT z FROM nosuchtable);
SELECT a FROM t WHERE (a = 1) AND 00;
SELECT a FROM t WHERE (5 IS NULL) AND nosuch;
SELECT a FROM t WHERE abs(nosuch) AND 0;
SELECT a FROM t WHERE nosuch LIKE 'a' AND 0;
SELECT a FROM t WHERE nosuch AND 0x0;
SELECT a FROM t WHERE nosuch AND -0;
SELECT a, b FROM t ORDER BY (b AND 0);
SELECT a, b FROM t ORDER BY a AND 1;
SELECT a, count(*) FROM t GROUP BY a AND 0;
SELECT a FROM t UNION SELECT a FROM t ORDER BY a AND 0;
