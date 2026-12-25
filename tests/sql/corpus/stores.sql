-- Statement shapes the stores run (spec v2 §21.1-§21.2 "seen" column), on the synthetic fixture.
INSERT INTO sessions (session_key, epoch, title, updated_at) SELECT ?1, (SELECT COALESCE(MAX(epoch),0) FROM entries WHERE session_key=?1), ?2, ?3 WHERE NOT EXISTS (SELECT 1 FROM sessions WHERE session_key=?1)
INSERT OR REPLACE INTO session_blobs (session_key, kind, data) VALUES (?1, ?2, ?3)
REPLACE INTO session_blobs VALUES (?, ?, ?)
INSERT OR IGNORE INTO drains VALUES(?1,?2,?3)
INSERT INTO entries (session_key, epoch, seq, kind, text, created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6) ON CONFLICT(session_key,epoch,seq) DO UPDATE SET kind=excluded.kind, text=excluded.text
INSERT INTO entries (session_key, epoch, seq, kind) VALUES (?1, (SELECT COALESCE(MAX(epoch),0) FROM entries WHERE session_key=?1), ?2, ?3) ON CONFLICT DO NOTHING
UPDATE queue SET attempts=attempts+1, next_at=?4+?3 WHERE id=?1
UPDATE points SET recency = recency * 0.9
DELETE FROM sessions WHERE session_key = (SELECT session_key FROM sessions ORDER BY updated_at LIMIT 1)
DELETE FROM queue WHERE resolved = 1 AND id NOT IN (SELECT id FROM queue WHERE resolved = 1 ORDER BY delivered_at DESC LIMIT ?3)
SELECT DISTINCT epoch FROM entries WHERE session_key = ? ORDER BY epoch
SELECT COUNT(*) FROM (SELECT 1 FROM entries GROUP BY session_key)
SELECT *, CASE state WHEN 'pending' THEN 0 ELSE 1 END AS ord FROM queue WHERE recipient LIKE 'main:%' ORDER BY ord, id
SELECT e.seq, v.body FROM entries e LEFT JOIN entry_views v ON v.session_key=? AND v.epoch=e.epoch AND v.seq=e.seq AND v.version=(SELECT MAX(v2.version) FROM entry_views v2 WHERE v2.session_key=e.session_key AND v2.seq=e.seq) WHERE e.session_key=?
SELECT e.session_key, MAX(e.created_at) AS last_activity FROM entries e GROUP BY e.session_key HAVING last_activity < ?1 OR (last_activity = ?1 AND e.session_key > ?2) ORDER BY last_activity DESC LIMIT ?3
SELECT id, text, strength FROM points ORDER BY strength ASC
SELECT rowid, bm25(points_fts) AS b FROM points_fts WHERE points_fts MATCH ? ORDER BY b
SELECT name FROM pragma_table_info('entries')
SELECT coalesce(max(created_at), 0) FROM entries
SELECT id, body FROM queue WHERE state = 'pending' UNION ALL SELECT id, body FROM queue WHERE state = 'retry'
INSERT INTO points_fts(points_fts, rowid, text) VALUES('delete', ?1, ?2)
CREATE TABLE IF NOT EXISTS scopes2(key TEXT PRIMARY KEY, value TEXT NOT NULL DEFAULT '')
CREATE TABLE IF NOT EXISTS queue2(id INTEGER PRIMARY KEY AUTOINCREMENT, recipient TEXT NOT NULL, body TEXT, state TEXT NOT NULL DEFAULT 'pending', attempts INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')))
CREATE TABLE IF NOT EXISTS messages2(id INTEGER PRIMARY KEY, entity_id INTEGER REFERENCES p(id) ON DELETE CASCADE, body TEXT CHECK(length(body) > 0), UNIQUE(entity_id, body), FOREIGN KEY(entity_id) REFERENCES p(id))
CREATE TABLE IF NOT EXISTS agent_runs2(a INT, b TEXT, PRIMARY KEY(a,b)) WITHOUT ROWID
CREATE INDEX IF NOT EXISTS entries_kind ON entries(kind, created_at DESC)
CREATE UNIQUE INDEX IF NOT EXISTS q_state ON queue(state, next_at) WHERE resolved = 0
CREATE VIRTUAL TABLE IF NOT EXISTS points_fts2 USING fts5(text, content='points', content_rowid='id')
CREATE TRIGGER IF NOT EXISTS points_ai AFTER INSERT ON points BEGIN INSERT INTO points_fts(rowid, text) VALUES (new.id, new.text); END
CREATE TRIGGER IF NOT EXISTS points_ad AFTER DELETE ON points BEGIN INSERT INTO points_fts(points_fts, rowid, text) VALUES('delete', old.id, old.text); END
CREATE VIEW IF NOT EXISTS v2 AS SELECT a, count(*) AS n FROM t GROUP BY a
ALTER TABLE entries ADD COLUMN extra TEXT
ALTER TABLE entries ADD COLUMN flags INTEGER NOT NULL DEFAULT 0
BEGIN IMMEDIATE
BEGIN
COMMIT
END
ROLLBACK
PRAGMA journal_mode=WAL
PRAGMA synchronous=NORMAL
PRAGMA foreign_keys=ON
PRAGMA user_version
PRAGMA user_version = 3
PRAGMA busy_timeout = 5000
PRAGMA table_info(entries)
VACUUM
