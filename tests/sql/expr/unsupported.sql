-- Features of later phases: IngotDB refuses them at bind with "unsupported: <what>" (spec v3 §31.1,
-- fail loud). Golden from IngotDB itself (expr_oracle self), not from SQLite.
SELECT (SELECT 1)
SELECT 1 COLLATE BINARY
SELECT (1, 2)
SELECT jsonb('1')
SELECT 'a' REGEXP 'b'
SELECT 'a' MATCH 'b'
SELECT count(*) FILTER (WHERE 1)
SELECT row_number() OVER ()
SELECT group_concat(1 ORDER BY 1)
SELECT EXISTS (SELECT 1)
SELECT 1 IN (SELECT 1)
SELECT printf('%d', 1)
SELECT date('now')
SELECT CURRENT_DATE
SELECT json_pretty('1')
SELECT sqrt(4)
