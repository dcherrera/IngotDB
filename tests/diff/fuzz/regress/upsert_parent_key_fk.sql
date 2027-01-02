-- idb_sqlfuzz regression: an UPSERT's DO UPDATE that changes a parent key skipped the parent-side foreign key
-- check (a single-row INSERT is not a multi-write; SQLite's DO UPDATE with foreign keys makes it one).
CREATE TABLE parent(id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, n INTEGER CHECK (n IS NULL OR n >= 0));
CREATE TABLE child(id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER REFERENCES parent(id) ON DELETE CASCADE,
  qid INTEGER REFERENCES parent(id) ON DELETE SET NULL ON UPDATE CASCADE, tag TEXT NOT NULL DEFAULT 'none',
  score REAL DEFAULT 0.5, UNIQUE(pid, tag));
PRAGMA foreign_keys = ON;
INSERT INTO "parent" ("name", "n") VALUES ('中文', 2);
INSERT INTO "parent" ("id", "name") VALUES (-1, 'uber beta über 123 uber');
INSERT INTO "child" ("id", "pid", "qid", "tag", "score") VALUES (-1, 1, -1, 0.1, '1.5');
INSERT INTO "parent" ("id", "name") VALUES (1, ' 2') ON CONFLICT ("id") DO UPDATE SET "id" = excluded."name";
