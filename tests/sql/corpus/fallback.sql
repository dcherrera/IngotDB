-- Keywords SQLite lets be identifiers where the keyword cannot parse (%fallback ID).
SELECT key, replace, "order", offset, end, current, first, last, do, nothing FROM kw
SELECT kw.key, kw.end FROM kw WHERE key = 1 AND end = 2
SELECT a key FROM t
SELECT a end FROM t
SELECT a offset FROM t
SELECT a asc, b desc FROM t
SELECT a window FROM t
SELECT a over FROM t
SELECT a filter FROM t
SELECT a nulls FROM t
SELECT * FROM t key
SELECT * FROM t AS end
SELECT replace('a', 'b', 'c'), like('a', 'b'), match('a', 'b'), key(1) -- semantic
SELECT if(1, 2, 3)
SELECT current_date
SELECT raise(ignore) -- semantic
CREATE TABLE n6(key TEXT PRIMARY KEY, replace INT, abort, action, after, analyze, asc, attach, before, by, cascade, cast, conflict, database, desc, detach, each, fail, for, ignore, immediate, initially, instead, no, of, pragma, raise, recursive, restrict, row, rows, trigger, vacuum, view, virtual, with, without, nulls, first, last, current, following, partition, preceding, range, unbounded, exclude, groups, others, ties, generated, always, materialized, reindex, rename, if, temp, begin, deferred, exclusive, rollback, savepoint, release, explain, query, plan, column)
CREATE TABLE n6(a INT KEY, b INT GENERATED ALWAYS AS (1), c GENERATED ALWAYS AS (2), d TEXT ASC)
CREATE TABLE n6(a INT AS (1) VIRTUAL, b INT AS (1) STORED)
CREATE TABLE if(a)
CREATE TABLE IF NOT EXISTS if(a)
CREATE TABLE n6(a) strict
CREATE TRIGGER before AFTER INSERT ON t BEGIN SELECT 1; END
WITH recursive AS (SELECT 1) SELECT * FROM recursive
SELECT * FROM t WINDOW window AS (ORDER BY a)
SELECT count(*) over FROM t
SELECT 1 FROM t WHERE a IN key
PRAGMA key = value
PRAGMA end
ROLLBACK TO savepoint
SAVEPOINT savepoint
RELEASE release
BEGIN TRANSACTION deferred
VACUUM key
