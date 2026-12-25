-- Affinity on store and on compare over the fixture's typed table (spec v2 §22.2, §22.3).
SELECT i, s, r, b, n, x, v, f FROM t
SELECT typeof(i), typeof(s), typeof(r), typeof(b), typeof(n), typeof(x), typeof(v), typeof(f) FROM t
SELECT i = 1, i = '1', s = 1, s = '1', r = 1, r = '1', x = 1, x = '1', n = 1, n = '1' FROM t
SELECT +s = 1, +i = '1', CAST(s AS INTEGER) = 1, CAST(x AS TEXT) = 1, likely(s) = 1, coalesce(s, 0) = 1, (s) = 1 FROM t
SELECT i < '2', s < 2, r > '1', x < 'a', n >= '12', v <= 1, f > 1 FROM t
SELECT s IN (1, 2), s IN (1, 2, 3, 12), 1 IN (s), 1 IN (s, 9), i IN ('1', '12'), i IN ('1', '12', '3'), x IN (1, '1'), r IN (12, 1, '2.5') FROM t
SELECT s NOT IN (1, NULL), i IN (NULL, 1, 2), n IN ('12', 12.0, 13) FROM t
SELECT s BETWEEN 1 AND 13, i BETWEEN '0' AND '9', r BETWEEN s AND i, x BETWEEN 0 AND 'z' FROM t
SELECT CASE s WHEN 1 THEN 'one' WHEN 12 THEN 'twelve' ELSE 'other' END, CASE i WHEN '1' THEN 'one' END, CASE 1 WHEN s THEN 'yes' END FROM t
SELECT s = i, s = r, i = r, x = s, x = i, n = s, b = s, b = x FROM t
SELECT s IS i, s IS NOT x, i IS r, s IS TRUE, x IS FALSE, r IS NOT TRUE FROM t
SELECT i + s, s || i, r * 2, x + 0, n - 1, v || '', f / 2 FROM t
SELECT t.i, main.t.s, T.R FROM t
SELECT nosuchcol FROM t
SELECT t.nosuch FROM t
SELECT "s", "nosuch", "true" FROM t
SELECT true, false, TRUE + 1, "true" FROM t
