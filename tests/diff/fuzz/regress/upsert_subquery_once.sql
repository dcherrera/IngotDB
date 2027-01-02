-- idb_sqlfuzz regression: a multi-row VALUES with an UPSERT compiled its DO UPDATE once per row, so an
-- uncorrelated subquery there ran once per row (seeing the earlier rows' updates); SQLite runs it once.
CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, what TEXT, ref INTEGER, at INTEGER DEFAULT 7);
INSERT INTO log(id, what, ref) VALUES (10, 'a', 2);
INSERT INTO log(id, what, ref, at) VALUES (2, 'b', 10, 5);
INSERT INTO log(id, what, ref) VALUES (10, 'c', 1), (10, 'd', 0) ON CONFLICT(id) DO UPDATE SET ref = (SELECT avg(ref) FROM log) + 1;
SELECT * FROM log;
INSERT INTO log(id, what) VALUES (2, 'e'), (2, 'f') ON CONFLICT(id) DO UPDATE SET what = (SELECT group_concat(what, '') FROM log) WHERE excluded.what <> 'x';
SELECT * FROM log;
