-- idb_sqlfuzz public schema: text indexes, a plain fts5 table and an external-content one kept
-- in step by triggers (the stores' shape). Synthetic.
CREATE TABLE doc(id INTEGER PRIMARY KEY, title TEXT, body TEXT, lang TEXT);
CREATE VIRTUAL TABLE doc_fts USING fts5(title, body, content='doc', content_rowid='id');
CREATE VIRTUAL TABLE note USING fts5(text, tags, tokenize = 'unicode61 remove_diacritics 2');
CREATE TRIGGER doc_ai AFTER INSERT ON doc BEGIN
  INSERT INTO doc_fts(rowid, title, body) VALUES (new.id, new.title, new.body); END;
CREATE TRIGGER doc_ad AFTER DELETE ON doc BEGIN
  INSERT INTO doc_fts(doc_fts, rowid, title, body) VALUES ('delete', old.id, old.title, old.body); END;
CREATE TRIGGER doc_au AFTER UPDATE ON doc BEGIN
  INSERT INTO doc_fts(doc_fts, rowid, title, body) VALUES ('delete', old.id, old.title, old.body);
  INSERT INTO doc_fts(rowid, title, body) VALUES (new.id, new.title, new.body); END;
