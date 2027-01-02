-- idb_sqlfuzz regression: a zeroblob written to an fts5 table reached the content store unexpanded (NULL bytes).
CREATE VIRTUAL TABLE note USING fts5(text, tags);
INSERT INTO note(text, tags) VALUES (zeroblob(1), 'x'), (zeroblob(3), zeroblob(0));
SELECT rowid, hex(text), typeof(text), tags FROM note ORDER BY rowid;
SELECT rowid FROM note WHERE note MATCH 'x';
