-- The typed table the expression cases read (spec v2 §22.2 affinities, §26.4 edge values).
CREATE TABLE t(i INTEGER, s TEXT, r REAL, b BLOB, n NUMERIC, x, v VARCHAR(10), f FLOAT);
INSERT INTO t VALUES
  (1, '1', 1, X'31', '1', '1', 1, '1.5'),
  (-9223372036854775808, 9223372036854775807, 9223372036854775807, NULL, '9223372036854775808', 1e308, -0.0, 'abc'),
  ('12', 12, '12', '12', '12.0', 12.0, '12abc', ' 12 '),
  (NULL, NULL, NULL, X'', '', '', NULL, NULL),
  (2.5, 2.5, 2.5, 2.5, '0x10', ' 1e3', '1e3', '1e3'),
  ('abc', 'Ä', 'Inf', X'00FF', '-0', 'aBc', 'a%b', '5e-324');
