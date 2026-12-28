-- Binder and runtime errors: text, offset and which one wins (spec v2 §23.2; SQLite's resolver walk).
SELECT nosuch(1), abs()
SELECT abs(), nosuch(1)
SELECT nosuch(abs())
SELECT abs(nosuch())
SELECT nosuch(nosuch2())
SELECT nosuch(1 IN (2, nosuch2()))
SELECT nosuch(1 LIKE nosuch2())
SELECT upper(1, nosuch()) + round(1, 2, 3)
SELECT round(1, 2, 3) + upper(1, nosuch())
SELECT x + nosuch(), nosuch() + x, abs() + x, abs(x) + nosuch()
SELECT CASE abs(1, 2) WHEN (nosuch(1) ISNULL) THEN 1 END
SELECT (1 IN (abs(1, 2), 3)) + (nosuch(1) ISNULL)
SELECT (1 IN (abs(1, 2))) + (nosuch(1) ISNULL)
SELECT (nosuch() NOT LIKE 1) + 1, abs(1, 2) + (1 NOT LIKE nosuch())
SELECT avg(CASE WHEN nosuch(1) THEN 1 WHEN (1 IS FALSE) THEN nosuch2(1) END)
SELECT max(count(*)) + abs()
SELECT count(*) + nosuch()
SELECT likelihood(1, 2) + abs()
SELECT 0xFFFFFFFFFFFFFFFFF, nosuch()
SELECT 0xFFFFFFFFFFFFFFFFF + 0x10000000000000000
SELECT x IN (), nosuch() IN (), (nosuch() IN ()) IS NOT 1
SELECT 1 IS likely(TRUE), 1 IS NOT unlikely(FALSE), 2 IS TRUE
SELECT 'a' || zeroblob(1000000000) || 'b'
SELECT hex(zeroblob(600000000))
SELECT zeroblob(1000000001)
SELECT randomblob(2000000000)
SELECT 'a' LIKE 'b' ESCAPE 'xy', 'a' LIKE 'b' ESCAPE ''
SELECT 'abc' GLOB 'a*' ESCAPE 'x'
SELECT 1 + abs(-9223372036854775808), 2
SELECT 1, abs(-9223372036854775808)
SELECT 1 IN (1, 2, abs(-9223372036854775808)), 1 IN (1, abs(-9223372036854775808))
SELECT :named, @at, $dollar, ?, ?2
SELECT (coalesce(nosuch(1)) IN (iif(-0.0, lower('a')))) - nosuch2()
SELECT nosuch(1) + (1 IS NOT NULL) + nosuch2()
SELECT nosuch(1) + (1 IS TRUE) + nosuch2()
SELECT nosuch(1) + (x IS TRUE)
SELECT 'a' MATCH 'b'
SELECT bm25(1)
SELECT match('a', 'b')
