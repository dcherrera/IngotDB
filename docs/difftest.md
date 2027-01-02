# Differential testing (`make difftest`)

IngotDB's SQL engine must give the same answers as SQLite 3.54.0 on every statement the stores
run. The harness replays a recorded **corpus** of SQLite API calls on two backends at once and
compares them call by call. Until the engine exists, the oracle is compa             [--strict-fidelity] [--errmsg-all] [--max-report N] [--orderdep-log FILE]
             [--expect any|green|red|orderdep] corpus... with itself and with
deliberately broken copies of itself, which proves the harness can fail.

```
make difftest     # oracle vs oracle on tests/diff/corpus/ (green), then every red proof
```

## Pieces

| Path | What |
|---|---|
| `tests/oracle/fetch_sqlite.sh` | fetches the 3.54.0 amalgamation (sha256-pinned) into `build/oracle/sqlite-amalgamation-3540000/`; never committed, never linked into `libingotdb` |
| `tests/diff/idb_difftest.c` | the runner (CLI below) |
| `tests/diff/diff_backend.h` | the backend vtable: one call per SQLite API call a store makes |
| `tests/diff/diff_be_sqlite.c` | the oracle backend, its pinned clock and its dump |
| `tests/diff/diff_be_perturb.c` | the red-proof backends |
| `tests/diff/diff_compare.c` | the comparison rules |
| `tests/diff/diff_replay.c` | the replay |
| `tests/diff/corpus/*.sqlrec` | public synthetic corpora (no store schemas) |
| `tests/diff/redproof.sh` | runs every perturbation and expects it caught |

The oracle is built with every optional feature the amalgamation has (`ORACLE_FLAGS` in the
Makefile, FTS5 included).

## Runner

```
idb_difftest [-a BACKEND] [-b BACKEND] [--work DIR] [--dump none|end|txn] [--no-clock-pin]
             [--strict-fidelity] [--errmsg-all] [--max-report N] [--orderdep-log FILE]
             [--expect any|green|red|orderdep] corpus...
idb_difftest --list
```

- `-a`/`-b`: backends (default `sqlite` for both). `--list` prints them. `ingotdb` runs the SQL
  engine (below); `ingotdb-planoff` the same with every table a full scan.
- Each backend gets its own copy of every database, under `<work>/<corpus>/<a|b>/`.
- A corpus `-` is read from stdin (`gzip -dc x.sqlrec.gz | idb_difftest -`).
- `--dump`: when to compare full dumps (default `txn`: after every write transaction; `end`: at
  close only).
- `--expect`: exit 0 when the verdict matches: `any` (no mismatch; order-dependent allowed),
  `green` (no mismatch, nothing order-dependent), `red` (a mismatch), `orderdep` (order-dependent,
  no mismatch). Exit 2 is a usage or I/O error.
- `--orderdep-log FILE`: append each order-dependent template once per corpus (corpus, the
  prepare call's `file:line` in the recorded program, SQL). `-b pert-reorder` lists every
  multi-row template without `ORDER BY` that way: the candidates whose callers gate G-Q checks.

One line per corpus: events, executions, dumps, mismatches, order-dependent executions, and
fidelity drift (how often backend `a` did not reproduce a recorded result; `--strict-fidelity`
counts drift as a mismatch).

## Corpus format (`sqlrec 1`)

Text, one event per line, fields separated by one TAB. `#` lines and blank lines are ignored.
The first line is `sqlrec<TAB>1`. A recorder writes one line per SQLite call, after it returns;
`-` (or a missing trailing field) means "not recorded".

**Escapes** (text fields): `\\`, `\t`, `\n`, `\r`, `\xHH` for other control bytes. Other bytes,
including invalid UTF-8, are written as is.

**Values:** `n` NULL, `i<int>`, `r<16 hex digits>` (a REAL's exact bits), `f<decimal>` (a REAL,
for hand-written corpora), `t<text>`, `b<hex>` BLOB, `z<len>` zero-filled BLOB.

**Ids** are opaque strings. Connection and statement ids are unique in a corpus (a recorder that
spans processes puts the pid in them). File ids name one database file: the same id on two
connections is the same file; `:memory:` and `temp` are SQLite's in-memory and temporary
databases.

| Event | Fields after the keyword | Call |
|---|---|---|
| `meta` | key, value | `store`, `source`, `platform` (`darwin`/`linux`), `sqlite` (library version), `now` (unix ms) |
| `open` | conn, file, flags, rc[, `new`] | `sqlite3_open_v2` (`sqlite3_open` = flags 6); `new`: the file was absent or empty (a program may delete a database between opens), so the replay starts it empty when no replay connection holds it |
| `close` | conn, rc[, `v2`] | `sqlite3_close`, or `sqlite3_close_v2` when marked `v2` (its close completes after the last finalize; a plain close with live statements fails BUSY and the connection stays open) |
| `prep` | conn, stmt, site, rc, sql | `sqlite3_prepare_v2`; `site` is `file:line` of the call; `sql` is the text the statement consumed |
| `bind` | stmt, index, value, rc | `sqlite3_bind_*` |
| `pidx` | stmt, name, result | `sqlite3_bind_parameter_index` |
| `step` | stmt, rc, value... | `sqlite3_step`; the values are the row when rc is 100 |
| `reset` / `clear` / `final` | stmt, rc | `sqlite3_reset` / `clear_bindings` / `finalize` |
| `exec` | conn, site, rc, sql | `sqlite3_exec` (no row callback) |
| `changes` / `lastid` | conn, value | `sqlite3_changes` / `last_insert_rowid` as the program read them |
| `err` | conn, extended code, message | after any call that failed: what the program could read |
| `seed` | file, sql | the content a database had when the recording opened it (schema + rows as SQL), written before that `open`. At the next `open` of the file with no replay connection holding it, the file is rebuilt from the seed; while one holds it, the seed is ignored (it is that connection's own content) |
| `run` | conn, sql | hand-written shorthand: every statement of sql prepared, stepped to the end, finalized |
| `note` | text | ignored (calls the format does not replay, such as the backup API) |

## Comparison rules (spec §26.3)

- Every call's result code must match; for an error also the extended code, and the message for
  a constraint error (`--errmsg-all`: every error).
- Rows are compared per execution (from the first step after a reset to DONE, an error, a reset or
  finalize): same count, columns, storage classes and values; REAL bit-equal, except 4 ulps in a
  statement that calls `bm25(`; only storage classes in a statement that calls `random`.
- With a top-level `ORDER BY`: the ORDER BY keys must be in the same order and rows that tie on
  every key compare as a multiset. Keys tie as SQLite sorts them: numbers of equal value tie, in
  one class or across classes (`1` and `1.0`, `0.0` and `-0.0`), so their rows may come in either
  order. Keys are resolved to result columns (ordinal, alias, column name or the expression's own
  text); a term that resolves to no result column makes the compare
  strict order (it can over-report, never miss).
- Without `ORDER BY`: a multiset compare. A result that differs only in order (or in which rows a
  `LIMIT` or an early reset kept) is **order-dependent**: reported once per template, not a
  failure. A store migrates only with its order-dependent templates resolved (spec §22.7).
- After every write: `changes()` and `last_insert_rowid()`. When the connection is back in
  autocommit after writing: a full dump of the database (schema, `user_version`, every table's
  rows by rowid, every index's key columns read through the index, every fts5 table's postings
  via `fts5vocab`).

**Clock:** `'now'` is the corpus's `meta now` on both sides (the oracle's VFS clock is replaced;
`--no-clock-pin` turns that off). **Platform:** a corpus recorded on macOS gets macOS's
`synchronous=NORMAL` after a switch to WAL unless it set `synchronous` itself (the system SQLite's
`DEFAULT_WAL_SYNCHRONOUS=1`).

## Red proof

`tests/diff/redproof.sh` runs the oracle against each perturbation and expects it caught:

| Backend | What it breaks |
|---|---|
| `pert-like` | `LIKE` case-sensitive (an application `like()` function) |
| `pert-lower` | `lower()` returns its argument |
| `pert-coalesce` | `coalesce()` returns its first argument |
| `pert-droplast` | drops the last row of a read |
| `pert-swap` | swaps two different rows under `ORDER BY` |
| `pert-null-empty` | a NULL comes back as `''` |
| `pert-changes` | `changes()` + 1 |
| `pert-extcode` | another extended error code |
| `pert-realbit` | flips the last bit of every REAL |
| `pert-reorder` | reverses unordered results: must be reported order-dependent and **not** fail |

Plus: `dumponly.sqlrec` shows a stored difference caught only by the dump (and not with
`--dump none`), and `clock.sqlrec` reproduces its recorded `'now'` rows only with the clock
pinned.

## Adding a store

A store's corpus is recorded in the store's own repository, from its test suites on synthetic
data, by a recorder that writes this format (one forced-include header wrapping the `sqlite3_*`
calls). Its corpora stay there; that repository links this runner and the oracle as test tools
and runs it on `tests/sqlcorpus/<store>/`. Public corpora here use only public synthetic schemas.

## The ingotdb backends

`tests/diff/diff_be_ingotdb.c` answers every statement the SQL engine runs from IngotDB, and every
statement it refuses (`unsupported: ...`; `BEGIN` / `COMMIT` / `ROLLBACK` and `PRAGMA` until Phase
17; virtual and TEMP tables) from a private SQLite copy of the database, the shadow. The
shadow runs every write too (an engine write runs there first, which also gives SQLite's locking:
a BUSY there is returned as is), so it always holds SQLite's state. After a shadowed write, or an
engine write whose outcome differed, the store is made the shadow's again: the rows of each table
that differs are rewritten through the engine's own INSERT inside the connection's transaction, or
the store is rebuilt from the shadow when the schema moved (`ALTER TABLE` before Phase 17). The
transaction statements are mirrored on the engine connection. So every engine statement starts
from SQLite's state and the runner compares what the engine answers. The dump is the shadow's,
plus an `ingotdb-state` line naming the first table or index whose committed IngotDB content
differs (so the dump comparison fails there). Counts of engine and shadowed executions, resyncs
and rebuilds go to stderr at the end.

The store corpora live in the store repos (private): extract them to a scratch directory and run
`idb_difftest -a sqlite -b ingotdb --work DIR corpus...`; nothing from them is committed here.
`IDB_DIFF_SPILL=N` gives every engine connection an N-byte temporary budget (`1` spills every sorter, set and
ephemeral table; stderr counts the statements that spilled); `make difftest` runs the public corpora that way too.
`tests/diff/corpora_job.sh CORPORA [CC]` is the scheduled replay: `CORPORA/<store>/*.sqlrec` beside a copy of the
tree, each store on `ingotdb`, `ingotdb-planoff` and forced spill, a summary line per run.
