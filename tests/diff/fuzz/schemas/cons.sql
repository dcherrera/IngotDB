-- idb_sqlfuzz public schema: constraints, conflict targets, foreign keys with actions,
-- triggers, AUTOINCREMENT. Synthetic, shaped like the stores' (spec v2 §21.7 counts).
CREATE TABLE parent(id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, n INTEGER CHECK (n IS NULL OR n >= 0));
CREATE TABLE child(id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER REFERENCES parent(id) ON DELETE CASCADE,
  qid INTEGER REFERENCES parent(id) ON DELETE SET NULL ON UPDATE CASCADE, tag TEXT NOT NULL DEFAULT 'none',
  score REAL DEFAULT 0.5, UNIQUE(pid, tag));
CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, what TEXT, ref INTEGER, at INTEGER DEFAULT 7);
CREATE TABLE kv(k TEXT NOT NULL, v, PRIMARY KEY(k));
CREATE INDEX child_q ON child(qid);
CREATE TRIGGER child_ai AFTER INSERT ON child BEGIN INSERT INTO log(what, ref) VALUES ('ins', new.id); END;
CREATE TRIGGER child_au AFTER UPDATE OF tag ON child WHEN new.tag <> old.tag BEGIN
  INSERT INTO log(what, ref) VALUES ('tag ' || old.tag || '>' || new.tag, new.id); END;
CREATE TRIGGER parent_bd BEFORE DELETE ON parent WHEN old.name = 'keep' BEGIN
  SELECT RAISE(ABORT, 'parent keep is kept'); END;
CREATE TRIGGER kv_ad AFTER DELETE ON kv BEGIN INSERT INTO log(what) VALUES ('kv ' || old.k); END;
