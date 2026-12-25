-- Aggregates over the fixture and over one implied row (spec v3 §32.4).
SELECT count(*), count(i), count(s), count(b), count(x), count(DISTINCT s), count(DISTINCT x) FROM t
SELECT sum(i), total(i), avg(i), sum(r), total(s), avg(x), sum(n) FROM t
SELECT min(i), max(i), min(s), max(s), min(b), max(b), min(x), max(x), min(r), max(r) FROM t
SELECT group_concat(s), group_concat(i, '-'), group_concat(x, NULL), group_concat(DISTINCT v), group_concat(b) FROM t
SELECT sum(DISTINCT s), avg(DISTINCT i), count(DISTINCT r), total(DISTINCT f), max(DISTINCT x) FROM t
SELECT count(*) + 1, sum(1), max(1), min('a'), avg(2), total(NULL), group_concat(NULL), count(NULL), count()
SELECT sum(9223372036854775807) + 0, sum(-9223372036854775808)
SELECT count(*) * 2 + max(i), max(i) || min(s), coalesce(max(NULL), 'none'), CASE WHEN count(*) > 3 THEN 'many' ELSE 'few' END FROM t
SELECT sum(i) + sum(r) FROM t
SELECT sum(r * 1e308) FROM t
SELECT avg(1e308), total(1e308), sum(1e308) FROM t
SELECT max(count(*))
SELECT count(*), abs(count(*))
SELECT count(DISTINCT 1, 2)
SELECT group_concat(DISTINCT s, ',') FROM t
SELECT count(1, 2) FROM t
SELECT sum(*) FROM t
SELECT min() FROM t
SELECT sum(s) FROM t
SELECT sum(i) + sum(s), sum(DISTINCT s) FROM t
SELECT sum(CASE WHEN i IS NULL THEN NULL ELSE 9223372036854775807 END), count(*) FROM t
