-- Expressions: every operator, precedence, literals, parameters, CASE, CAST, COLLATE (v2 §21.3, v3 §32.2).
SELECT 1 + 2 * 3 - 4 / 5 % 6
SELECT a || b || c, a -> '$.x', a ->> '$.y' FROM t
SELECT a & b | c << 2 >> 1, ~a FROM t
SELECT -a, +a, - -a, NOT a, NOT NOT a FROM t
SELECT a = 1, a == 1, a != 1, a <> 1, a < 1, a <= 1, a > 1, a >= 1 FROM t
SELECT a IS NULL, a IS NOT NULL, a ISNULL, a NOTNULL, a NOT NULL FROM t
SELECT a IS b, a IS NOT b, a IS DISTINCT FROM b, a IS NOT DISTINCT FROM b FROM t
SELECT a LIKE 'x%', a NOT LIKE 'x%', a LIKE 'x!%' ESCAPE '!', a GLOB '*x', a NOT GLOB 'y', a REGEXP 'z' FROM t
SELECT a BETWEEN 1 AND 10, a NOT BETWEEN b AND c FROM t
SELECT 5 BETWEEN 1 = 1 AND 9
SELECT a BETWEEN 1 AND 2 AND b FROM t
SELECT a IN (1), a IN (b, c), a NOT IN ((SELECT 1)), a IN main.t1 FROM t
SELECT CASE WHEN a > 0 THEN 'pos' WHEN a < 0 THEN 'neg' ELSE 'zero' END FROM t
SELECT CASE a WHEN 1 THEN 'one' END FROM t
SELECT CAST(a AS INTEGER), CAST(b AS TEXT), CAST(c AS REAL), CAST(d AS NUMERIC), CAST(x AS BLOB), CAST(y AS VARCHAR(10)), CAST(z AS) FROM t
SELECT a COLLATE NOCASE, b COLLATE "binary", c COLLATE rtrim FROM t
SELECT a COLLATE nocase = b, a = b COLLATE nocase FROM t
SELECT ?, ?1, ?2, ?, :a, @b, $c, :a FROM t
SELECT ?32766
SELECT CURRENT_DATE, CURRENT_TIME, CURRENT_TIMESTAMP
SELECT TRUE, FALSE, true AND false
SELECT 'it''s', "a", [b], `c` FROM t
SELECT X'', x'AbCd'
SELECT 9223372036854775807, -9223372036854775808, 1e308, 0x7FFFFFFFFFFFFFFF
SELECT (1, 2) = (1, 2), (a, b) < (1, 2) FROM t
SELECT abs(-1), coalesce(a, b, 0), ifnull(a, 0), nullif(a, b), iif(a, 1, 2), if(a, 1) FROM t
SELECT printf('%d', a), format('%s', b), substr(a, 1, 2), replace(a, 'x', 'y'), like('a%', a), glob('*', a) FROM t
SELECT json_extract(a, '$.x'), json_object('k', a), json_array(1, 2), json_group_array(a) FROM t
SELECT a FROM t WHERE a = 1 OR b = 2 AND c = 3
SELECT a FROM t WHERE NOT a = 1 AND b
SELECT a FROM t WHERE a + 1 * 2 < b - 3 || 'x'
SELECT 1 NOT NULL + 1
SELECT a FROM t WHERE a LIKE b LIKE c ESCAPE d
SELECT a FROM t WHERE ~a COLLATE nocase IS NOT NULL
SELECT a FROM t WHERE a IS NULL = b ISNULL
SELECT EXISTS (SELECT 1), NOT EXISTS (SELECT 1 WHERE 0)
SELECT (SELECT 1) + (SELECT 2)
SELECT ((((((1))))))
SELECT a FROM t WHERE a MATCH 'x'
SELECT random(), changes(), last_insert_rowid(), total_changes()
SELECT count(*), count(), count(ALL a), sum(DISTINCT a) FROM t
SELECT 1 -- trailing comment
SELECT /* inline */ 1
