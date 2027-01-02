# The ingotdb tool

`make` builds `build/<config>/ingotdb`; `make cli-sqlite` builds `build/<config>/ingotdb-sqlite`, which also links the
fetched SQLite 3.54.0 (the test oracle, `tests/oracle/fetch_sqlite.sh`) for the SQLite commands. Exit status: 0 ok, 1 the
check or compare failed (or an error), 2 usage.

```
ingotdb check <store> [--deep]
ingotdb dump <store> <table>
ingotdb stats <store>
ingotdb compact <store>
ingotdb snapshot <store> <new dir>
ingotdb sql <store> [--json|--tsv] [--write] ["SQL"]
ingotdb import-sqlite <sqlite db> <store> [table...]
ingotdb import-sqlite --schema <sqlite db> <store>
ingotdb verify-against-sqlite <sqlite db> <store> [table...]
ingotdb verify-against-sqlite --schema <sqlite db> <store>
```

## check

`idb_check`: opens the store read-only (CURRENT, the manifest, every named segment's size and xxh64, its directory, every
dictionary's sha256, every blob shard, the logs) and decodes every row block. `--deep` also reads every row of every table,
checks each index entry both ways, reads every blob extent (frame checksums and the value's xxh64), and recounts each blob
shard's live bytes from the segments. The report ends `result: ok` or `result: <IDB_E name>: <what failed>`. On a
SQL table the index keys are rebuilt with the engine's key encoding (spec v2 §23.5).

## dump

TSV: a header line of column names (key columns first), then one line per row in key order. `\N` is NULL; ints as decimal;
reals as `%.17g`; text with tab, newline, carriage return and backslash escaped (`\t \n \r \\`); blobs as `x'<hex>'`.

## stats

Manifest gen, last seq and logs; per segment its level, bytes, records, blocks, seq range and whether it has a dictionary; blob
shards (bytes, live bytes); dictionaries; per table rows and logical bytes (text and blob lengths, 8 per number); and the
segments' bytes against the tables' logical bytes.

## compact

Seals any frozen logs, then runs one compaction even below the trigger, and prints what it did (segments in and out, versions
kept and dropped, tombstones, dictionaries made, blob shards rewritten and dropped, leftovers deleted).

## snapshot

`idb_snapshot_copy` into a new directory: the store as of its last transaction, consistent while writers go on (see
[concurrency.md](concurrency.md)). The copy opens as a store of its own (same store id).

## sql

Runs SQL on a store through the public API (`include/idb_sql.h`), the `sqlite3` shell's replacement for hand queries
and dev tools (spec v2 §29.3). With SQL on the command line it runs every statement in it; without, it reads a prompt
(`ingotdb> ` on a terminal) and runs each statement once it is complete (`;`). The store opens read-only; `--write`
opens it read-write and creates it if missing. A store named `x.db` is the directory `x.idb` (as `idb_sql_open`).

- **Output**: aligned columns with a header and a dashed rule (NULL empty, a blob `x'<hex>'`, widths in bytes);
  `--tsv` as `dump` (header line, `\N`, escapes, `%.17g` reals); `--json` as `sqlite3 -json` (one object per row,
  numbers as SQL renders them, a blob as a hex string). A statement with no rows prints nothing.
- **Dot commands** at the prompt: `.tables` (table names), `.schema [table]` (CREATE statements, with their indexes),
  `.quit` / `.exit`, `.help`.
- An error prints `ingotdb: sql: <message>` and stops that input; the exit status is 1 if any statement failed.

## import-sqlite

Copies tables (all of them, or those named) into the store, creating it if needed.

- **Types** by SQLite's affinity rules: INT in the declared type → int; CHAR, CLOB, TEXT → text; BLOB or none → blob; REAL,
  FLOA, DOUB → real; anything else (NUMERIC) → int. A stored value of another class is refused with its table, row and column
  (exit 1): IngotDB v1 tables are typed.
- **Keys:** the primary key columns first, in key order. An INTEGER PRIMARY KEY, or a table without a declared key, becomes an
  `IDB_KEY_AUTO` int key (the rowid; named `rowid` when it is not a column).
- **Columns:** NOT NULL carries over (non-key columns); a default that is a plain literal (number, `'text'`, NULL) carries
  over, any other default is dropped with a note.
- **Indexes:** plain and unique indexes are created; partial and expression indexes are skipped with a note.
- Rows go in key order, 1,000 per write transaction.

### import-sqlite --schema

Copies a SQLite database as SQL tables: each object's own CREATE text, every row with its rowid and storage class,
then indexes, views and triggers (creation order), then the AUTOINCREMENT counters from `sqlite_sequence` (only raised).
Every CREATE first runs in a transaction that is rolled back, so a schema the engine refuses (`unsupported: ...`)
leaves the store untouched. Rows go 1,000 per transaction. Not yet: virtual tables (fts5) are refused until the text
index's SQL side lands; a non-zero `user_version` is reported, not copied (PRAGMA comes with spec v2 §24.8).

## verify-against-sqlite

Compares the tables row for row (spec §15.1 step 2): SQLite's rows ordered by the primary key against a scan of the store,
every column's storage class and bytes (reals bit for bit). Prints `verified <table>: N rows match`, or the first difference
(`<table> row N column C differs`, `<table>: SQLite has more rows`, `... the store has more rows`) and exits 1.

### verify-against-sqlite --schema

Compares a SQLite database with a store imported by `--schema`: the same objects with byte-identical CREATE text
(none on one side only), every AUTOINCREMENT counter, every table's rows by rowid (storage class and bytes, reals bit
for bit), then `check --deep` on the store (index entries both ways). Prints `verified <table>: N rows match` or the
difference, then `verify: ok` (exit 0) or `verify: differences found` (exit 1).

## Tests

`test_cli` (in `make test`) runs check, dump, stats, compact and snapshot through `idb_cli_run` in its own process;
`test_cli_sqlite` (`make cli-sqlite-test`, run by `make difftest`) imports a synthetic SQLite database, verifies it, and
proves verify catches a changed value, an extra row on either side and a value of the wrong class.

`test_cli_sql` (in `make test`) runs `sql` in its own process: `--write`, read-only refusal, the three output forms byte
for byte, the prompt and dot commands, errors and usage, and `check --deep` on SQL tables with indexes.
`test_cli_schema` (`make cli-sqlite-test`) imports a synthetic database with `--schema` (AUTOINCREMENT at and above the
largest rowid, every storage class, 2,500 rows across batches, indexes), verifies it, and proves verify catches a
changed value, a missing and an extra row, a moved counter and an index on one side only, that a view comes over and
reads, and that a refused table (WITHOUT ROWID) or a virtual table leaves the store empty. `make cli-import-corpora`
(in `make difftest`) imports and verifies every database the public corpora leave. `make compat-redproof` holds the
mutants of these commands too.
