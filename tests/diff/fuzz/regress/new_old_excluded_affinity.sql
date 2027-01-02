-- idb_sqlfuzz regression: NEW., OLD. and excluded. columns have no affinity in SQLite (new.k = 0 is false
-- for the text '0' of a TEXT column); the engine gave them the column's affinity. A CHECK's own row keeps it.
CREATE TABLE kv(k TEXT NOT NULL, v, PRIMARY KEY(k));
CREATE TABLE log(x);
CREATE TABLE c(k TEXT CHECK (k = 0), v);
CREATE TRIGGER kv_ai AFTER INSERT ON kv WHEN new.k = 0 BEGIN INSERT INTO log VALUES ('new-eq'); END;
CREATE TRIGGER kv_au AFTER UPDATE ON kv WHEN old.k IN (0, 1) BEGIN INSERT INTO log VALUES ('old-in'); END;
INSERT INTO kv VALUES (0, 'a');
UPDATE kv SET v = 'b';
INSERT INTO kv(k, v) VALUES (0, 'c') ON CONFLICT(k) DO UPDATE SET v = 'upd' WHERE excluded.k = 0;
INSERT INTO kv(k, v) VALUES (0, 'd') ON CONFLICT(k) DO UPDATE SET v = 'in' WHERE excluded.k IN (SELECT 0 FROM kv);
INSERT INTO kv(k, v) VALUES (0, 'e') ON CONFLICT(k) DO UPDATE SET v = 'text' WHERE excluded.k = '0';
INSERT INTO c VALUES (0, 1);
SELECT * FROM kv;
SELECT * FROM log;
SELECT * FROM c;
-- The rowid: INTEGER for NEW / OLD (an INTEGER PRIMARY KEY is the rowid), none for excluded.
CREATE TABLE t(id INTEGER PRIMARY KEY, v);
CREATE TRIGGER t_ai AFTER INSERT ON t WHEN new.id = '5' BEGIN INSERT INTO log VALUES ('ipk-eq'); END;
CREATE TRIGGER t_ai2 AFTER INSERT ON t WHEN new.rowid = '5' BEGIN INSERT INTO log VALUES ('rowid-eq'); END;
INSERT INTO t VALUES (5, 1);
INSERT INTO t VALUES (5, 2) ON CONFLICT(id) DO UPDATE SET v = 'eq' WHERE excluded.id = '5';
SELECT * FROM t;
SELECT * FROM log;
-- No affinity is none, not BLOB: a TEXT side makes them text (CAST(0 AS TEXT) > new.c compares '0' with '2').
-- From fuzz job j-20270102-12622 (context.sql, seed 102, case 6005).
CREATE TABLE n(id INTEGER PRIMARY KEY, c INTEGER NOT NULL);
CREATE TRIGGER n_ai AFTER INSERT ON n WHEN CAST(0 AS TEXT) > new.c BEGIN INSERT INTO log VALUES ('text-new'); END;
CREATE TRIGGER n_au AFTER UPDATE ON n WHEN CAST(0 AS TEXT) > old.id BEGIN INSERT INTO log VALUES ('text-old'); END;
INSERT INTO n VALUES (1, 2);
INSERT INTO n VALUES (1, 3), (7, 4) ON CONFLICT(id) DO UPDATE SET c = 9 WHERE CAST(0 AS TEXT) > excluded.c;
INSERT INTO n VALUES (7, 5) ON CONFLICT(id) DO UPDATE SET c = 8 WHERE CAST(0 AS TEXT) > excluded.id;
UPDATE n SET c = c + 1;
SELECT * FROM n;
SELECT * FROM log;
