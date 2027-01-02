-- idb_sqlfuzz regression: a CASE whose argument fails to bind (an outer aggregate in a subquery, refused)
-- left NULLs in its argument list; the binder then read them (NULL dereference, expr_bind_call.c).
CREATE TABLE child(id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER, qid INTEGER, tag TEXT);
CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, what TEXT, ref INTEGER, at INTEGER DEFAULT 7);
SELECT (SELECT total(CASE 1 WHEN 2 THEN (SELECT sum(a.c0) FROM child) WHEN 3 THEN 1 END) FROM (SELECT at AS c0 FROM log) AS a) FROM child;
SELECT (SELECT total(1 IN (2, (SELECT sum(a.c0) FROM child), 3)) FROM (SELECT at AS c0 FROM log) AS a) FROM child;
