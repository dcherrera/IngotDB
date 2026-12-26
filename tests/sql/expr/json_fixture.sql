-- The table the JSON stream (expr_oracle json) reads: documents, JSONB, labels, numbers, paths.
CREATE TABLE t(j TEXT, b BLOB, k TEXT, n, p TEXT);
INSERT INTO t VALUES
  ('{"a":1,"b":[1,2,{"c":"x"}],"d":0x10}', X'2b1331', 'a', 1, '$.a'),
  ('[10,20,{"a":[true,false,null]},"s"]', X'4c17611331', 'b', -2.5, '$[2].a[#-1]'),
  ('{a:1, "b":''x'', c:[.5,5.,+1], /*c*/ "d":"é"}', X'0b', 'c', '9', '$.b'),
  (NULL, NULL, NULL, NULL, NULL),
  ('"just a string"', X'0c', '', 0, '$'),
  ('{"long":"0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789","x":0x7FFFFFFFFFFFFFFF}', X'4c17611331', 'long', 1e3, '$.long'),
  ('{"a":1,"b":[1,2,{"c":"x"}],"d":0x10}', X'2b1331', 'a', 1, '$.a');
