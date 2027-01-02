-- idb_sqlfuzz regression (the harness): sum() / avg() / total() round by the order rows come in, the plan's: a
-- join's loop order is not an optimization SQLITE_TESTCTRL_OPTIMIZATIONS turns off, so SQLite with every
-- optimization off still runs m outer here, the engine p outer (1 ulp apart). Within 4 ulps in a statement that
-- sums is plan-dependent. From fuzz job j-20270102-12622 (context.sql, seed 102, case 2558).
CREATE TABLE p(x);
CREATE TABLE m(s, c INTEGER);
CREATE TABLE e(y);
INSERT INTO p VALUES (1), (2), (3);
INSERT INTO m VALUES (1e-05, 1), (-9223372036854775808, 1), (0, 1), (0, 1), (9223372036854775807, 1);
SELECT avg(-(m.s - -1)) FROM p JOIN m ON NOT EXISTS (SELECT 1 FROM e WHERE NULL == (- m.c));
