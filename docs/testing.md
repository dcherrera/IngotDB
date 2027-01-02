# IngotDB testing

The crash and fault suites of spec §14.2, and how each one fails on purpose. A suite that cannot fail proves nothing, so
every one has mutants in `make redproof` (`tests/idb_redproof.sh`): each breaks one line of the library in a copy of the
tree and the named test must fail.

| Suite | Test | Runs in |
|---|---|---|
| 1. Reference model, differential | `test_idb_diff` | `make test` |
| 2. kill -9 | `test_idb_kill` | `make test` (1,000 kills), `make crash` (10,000) |
| 3. Power loss, I/O faults | `test_idb_powerloss` | `make test` |
| 4. Corrupt files, fuzzers | `test_idb_corrupt`; `tests/fuzz/fuzz_idb_{manifest,log,seg}.c` | `make test`; `make fuzz-idb`, CI 20 s each |
| 5. Multi-process | `test_idb_multiproc` | `make test` |
| 6. Mutants | `make redproof`; `tests/idb_mutants.sh` (the gate's ten) | by hand, gate G-H |

## Process rules (spec §14.1)

Every test that spawns processes runs under `tests/run_capped.sh` (a per-user process limit of the processes running now
+ 200). A test spawns at most `IDB_TEST_MAX_CHILDREN` (4) children at once, keeps their pids in a table and signals only a
pid > 0 from that table (`tests/test_spawn.h`). A child is the test binary itself with `argv[1] = --idb-child` and
`IDB_TEST_CHILD` = the parent's pid; it checks both first and exits on anything else (`tests/test_harness.h`). The library
never execs; the kill points live in the test's I/O backend, not in the library.

## Suite 2: kill -9 (`tests/test_idb_kill.c`)

One child at a time runs a seeded workload on one store; the parent SIGKILLs it, checks the store, and starts the next
child on what is left.

- **Workload** (`tests/test_kill_work.h`): transaction n's operations are a function of (seed, n): puts, updates, appends
  to a text column, deletes and `idb_next_id` on table `r` (values over 2 KiB go to blob extents), then `m[0] = n`. Some
  transactions are preceded by a junk one that rolls back. Logs freeze every 8 KiB and seal in the background; the child
  compacts every 6 commits (level-0 trigger 2, small dictionaries).
- **Acks:** after each `idb_commit` returns (`IDB_SYNC_DATA`) the child writes `A n` to a pipe.
- **Kills:** even iterations after a random 0-50 ms. Odd ones at a targeted point (`tests/test_kill_io.h`, an `idb_io`
  backend in the child that stops the thread and tells the parent `K`; the parent kills):

  | Point | Where |
  |---|---|
  | `frame` | a log write: only a random prefix is written (a torn tail) |
  | `blob_log` | after a blob shard fsync, before the commit's log write |
  | `seg_install` | after a segment fsync, before the manifest naming it is written |
  | `man_rename` | after `MANIFEST-<gen>` or `CURRENT` is renamed, before the dir fsync |
  | `compact` | any write, rename, unlink or dir fsync of a compaction |

  Each fires at the 1st-12th time the point is reached; every point must be reached in a run.
- **Checks after each kill:** `idb_check` (deep) passes on the store as left; the last transaction L is the higher of
  the child's last ack and where it opened, or one more (committed, ack lost); every row equals an in-memory model after
  exactly L transactions; the `ids` table has one row per committed `idb_next_id`, in transaction order; the next child
  opens at L. The last child runs 200 transactions to the end, unkilled.
- **Replay:** a failure prints the iteration and seed; `test_idb_kill --seed N --iterations M` reruns it.

**How it fails on purpose** (`make redproof`, the `*_kill` mutants):

| Mutant | Breaks | Seen as |
|---|---|---|
| `log_keeps_uncommitted_kill` | recovery keeps frames of a transaction with no commit frame | `idb_check` / open: `IDB_ECORRUPT` |
| `next_id_not_logged_kill` | the id counter is not logged | a reused id: `IDB_EEXIST` in the child |
| `compact_unlink_before_install_kill` | compaction unlinks its inputs before the install | kill mid-compaction: `IDB_ECORRUPT` |
| `seal_unlink_log_before_install_kill` | a seal unlinks the log before the install | kill in the seal: `IDB_ECORRUPT` |

Not caught by this suite, by design: the torn-tail truncate and the frame hash (a commit `pwrite`s at the valid end, so a
torn tail is overwritten, and a cut frame fails on its length; `test_idb_recover`, `test_idb_log` and `test_idb_refresh`
catch those mutants), and every fsync (a killed process keeps the page cache; that is suite 3).

## Suite 3: power loss and I/O faults (`tests/test_idb_powerloss.c`)

The suite 2 workload, in one process, sealing and compacting by hand (so the file calls are the same every run). Logs
freeze every 4 KiB; a commit skips its sync (`IDB_SYNC_NONE`) when n % 4 == 2 or the log is within 1 KiB of its freeze,
so the last commit of a log often relies on the freeze's own fsync.

- **Recording** (`tests/idb_io_record.c`): an `idb_io` backend that passes every call to POSIX and records every create,
  write (with its bytes), truncate, fsync, rename, unlink, mkdir and dir fsync, plus a mark per acked commit.
- **Cuts:** for every k from 0 to the trace's length, the image a power cut after call k leaves, in 6 variants:

  | Variant | Bytes | Names |
  |---|---|---|
  | durable | up to each file's last fsync | as of each directory's last fsync |
  | all | and every write since | the same |
  | random (2) | and a random prefix of the writes since, the last torn at a random byte, the rest of its 512-byte sector garbage | the same |
  | names (2) | all | and a random subset, in order, of the creates, renames, unlinks and mkdirs no dir fsync covered yet (a later rename can become durable before an earlier one) |

  A directory is a name like a file's: `blob/` and `dict/` (made on first use) and the files in them exist only once the
  parent's fsync covers the mkdir. Each image must pass `idb_check` (deep), hold exactly the transactions up to L with the
  last synced acked commit <= L <= the last acked + 1, every row equal to the model at L, and take one more commit.
- **Faults** (`tests/test_fault_io.h`): a clean run counts the calls; then one run per fsync (`-EIO`), per write
  (`-ENOSPC`; every 4th in `make test`, `--write-step 1` for all) and per rename (`-EIO`). The transaction that meets the
  fault fails with `IDB_EIO` / `IDB_ENOSPC`; the handle then refuses writes (`IDB_EFAILED`) or goes on, and the same
  transaction must then commit. Afterwards the store reopens with every acked commit, passes `idb_check` and takes a commit.
  One more run makes every write short (a random prefix written): every commit must succeed.
- **Size (seed 20270102, 24 transactions):** 179 recorded calls, 1,080 images, 72 fault runs, about 2 s.

**How it fails on purpose** (`make redproof`, the `*_powerloss` mutants): each skipped fsync or dir fsync (the log's at
commit, the old log's at freeze, the new log's dir, a segment's dir after a seal or a compaction, a shard file's, the
`blob/` dir's, a dictionary's and its dir's, the manifest file's, the dir after the manifest rename, the dir after the
`CURRENT` rename) makes some image lose an acked commit or name a file that is not there. `pwrite_short_is_done` (a
short count taken as done) fails the short-write run; `commit_write_error_ignored` (a failed log write taken as a commit)
fails a fault run. Not covered: IngotTS's data-only shard sync, which IngotDB never uses (shards are sealed with a full
fsync).

## Suite 4: corrupt files and fuzzers

**Exhaustive** (`tests/test_idb_corrupt.c`): a small store (seed 2: transactions 1-4 sealed into a segment, 5-7 in a
frozen log, 8-10 in the active log, one blob shard, all of it live; `STORE`, `CURRENT`, four manifests). Every
single-bit flip and every truncation of every file (97,317 mutations), each followed by a read-only open, a read of
every row of every table (hashed), `idb_check` (deep; every 4th mutation in `make test`, `--check-every 1` for all), and
the file put back. Each must fail the open or a read, or read the original data exactly (a flip in bytes nothing reads:
an old manifest, a dead blob extent). Never a crash, never different data.

One exception, by design (spec §11, recovery replays each log's valid prefix): a flip or a cut in the **active** log reads
as a torn tail, so the store may read as it was after an earlier transaction of that log (12,416 of the active log's
14,400 mutations do). A frozen log gets no such leeway.

**Fuzzers** (`tests/fuzz/fuzz_idb_*.c`, libFuzzer + ASan + UBSan; `make fuzz-idb FUZZ_SECONDS=N`, or
`make fuzz-idb-driver` on gcc boxes): each puts the hashes in front of its parser right first, so the fuzzer reaches
the checks behind them.

| Target | Parser | Invariants |
|---|---|---|
| `manifest` | `idb_manifest_decode` | a decoded manifest keeps the log rules (re-checked here); re-encodes stably |
| `log` | `idb_log_header_decode`, `idb_log_scan`, `idb_log_scan_tail` (every frame hash fixed) | valid end inside the input; txns in seq order; frames inside the input |
| `seg` | `idb_seg_parse_dir`, `idb_seg_check_block` on decoded bytes | an accepted directory is filled in; no read outside the input |

Seeds: `test_idb_corrupt --seeds DIR` (the store's manifests and logs, and its segment's decoded directory + row block).

**How it fails on purpose:**
- `log_no_hash_check_corrupt` (`make redproof`): a flipped frame reads as different data. The store's other checks each
  have a second layer behind them, so a single skip does not show here: the segment file hash, a row block's checks and
  a blob extent's hash sit behind IngotTS's frame checksums; the manifest hash behind the manifest's rules and the
  segment expectations; `CURRENT`'s strict parse behind the manifest it names; the frozen-log torn check behind the
  log-gap check and more (even with both off, no mutation read different data).
- Fuzzers (by hand, recorded in the spec): dropping `end > n` in `idb_seg_check_block` is a heap overflow `fuzz_idb_seg`
  finds; dropping the commit payload length check in the log scanner is one `fuzz_idb_log` finds; skipping
  `check_rules` in the manifest decoder trips `fuzz_idb_manifest`'s log-rule invariant. Each within 4 minutes.

## Suite 6 and gate G-H

`tests/idb_mutants.sh` runs, through `tests/idb_redproof.sh`, the `make redproof` mutants that break each of spec §14.2
suite 6's ten safety steps, and prints a table (for `results/crash_gate.md` in the project notes). It exits 0 only when
every one fails a test:

| Safety step broken | Mutants |
|---|---|
| the log fsync | `log_no_sync`, `log_no_sync_powerloss` |
| the dir fsync after a manifest rename | `manifest_no_dir_fsync`, `current_no_dir_fsync`, and their `_powerloss` twins |
| the segment fsync before the manifest names it | `shard_no_fsync_powerloss`, `seal_no_seg_dir_sync`, `seal_no_seg_dir_sync_powerloss` |
| the dictionary written before the install | `compact_dict_not_written`, `dict_no_fsync_powerloss` |
| the frame hash check | `log_no_hash_check`, `log_no_hash_check_corrupt` |
| the torn-tail truncate | `log_no_torn_truncate`, `_txn`, `_refresh` |
| LOCK in the write transaction | `no_lock_in_write_txn`, `no_lock_in_write_txn_lock` |
| a fresh manifest in catch-up | `stale_manifest` |
| tombstones kept until every older version is an input | `compact_tombs_too_early`, `compact_tombs_too_early_diff` |
| next_id never reused after a crash | `next_id_not_logged`, `next_id_not_logged_kill`, `seal_reuses_next_id` |

`make crash` is the long run: 10,000 kills, power cuts of a 60-transaction workload with every write failed once,
every flip and cut with `idb_check` on each, and the three fuzz drivers for `CRASH_FUZZ_SECONDS` (600) each. It runs as
a scheduled job from a copy of the tree: `sh tests/crash_job.sh [CC]` builds, runs it, and leaves `crash.log` and
`crash-summary.txt`. Gate G-H passes when `make test`, `make crash` and `tests/idb_mutants.sh` all pass.

## SQL: grammar fuzzer, engine mutants, gate G-Q (spec v2 §26.4-§26.6)

`make difftest` replays the corpora (docs/difftest.md) and runs the statement oracles. Three more
pieces guard the SQL engine.

**`idb_sqlfuzz`** (`tests/diff/fuzz/`, `make sqlfuzz`): random statements over one schema, run on
the SQLite oracle and on IngotDB and compared by spec §26.3.

- **Schemas:** the public synthetic ones in `tests/diff/fuzz/schemas/` (mixed affinities and
  indexes, constraints with foreign keys and triggers, text indexes with external content), or a
  store's, written from its private corpora: `idb_sqlfuzz --corpora NAME CORPUS... --write-schema
  store.sql` (its CREATE statements only). Schema statements the engine refuses are left out and
  listed (Superconnector's partial indexes today).
- **A case:** the schema, random rows (edge values: i64 min/max, +-0.0, 1e308, subnormals, empty
  text, text with NUL, invalid UTF-8, long text, every class in any column), then `--stmts` (40)
  random statements: SELECT (joins of up to 4 items, LEFT, subqueries to depth 2, GROUP BY /
  HAVING, DISTINCT, compounds, CTEs, ORDER BY / LIMIT / OFFSET), INSERT (VALUES, SELECT, OR ...,
  UPSERT), UPDATE, DELETE, transactions and savepoints, MATCH queries; expressions to depth 4 with
  the catalogued functions. Case k of seed s comes from (s, k) alone.
- **Per statement:** prepare outcome and message, rows, step code, extended code and message,
  `changes()` after DML, `last_insert_rowid()`, autocommit; every table after every write; every
  read again on a planner-off connection. On IngotDB alone: TLP (Q = Q WHERE p + Q WHERE NOT p +
  Q WHERE p IS NULL) and NoREC for each plain SELECT; a broken rule is turned into a differential
  repro (the part that differs from SQLite).
- **Not differences** (counted in the last line): **ties** (DISTINCT / GROUP BY / min / max / a
  compound keeping one of two equal numbers, 1 or 1.0); **plan-dependent** (SQLite with every
  optimization off gives the engine's answer, for a write replayed from the case's start on a new
  SQLite; a value error, malformed JSON, integer overflow or
  an fts5 query that does not parse, that one side's evaluation order reaches and the other's does
  not; a rowid at i64 max, where SQLite picks a random one; a REAL `sum()` / `avg()` / `total()`
  within 4 ulps, rounded in a join's loop order); **refused** (`unsupported: ...`).
  `last_insert_rowid()` after a failed statement is not compared, nor after it until a statement
  that succeeds leaves both sides alike (SQLite's plan decides whether a row went in first).
- **A difference** ends the case: it is written to `OUT/<schema>-s<seed>-c<case>.sql` and
  minimized (`fz_min.c`: drop statements, then shrink the last one) to `...-min.sql`. A fixed one
  goes to `tests/diff/fuzz/regress/` with a comment saying what was wrong.

```
make sqlfuzz-regress                      # replay tests/diff/fuzz/regress/ (in make difftest)
make sqlfuzz-smoke                        # 40 cases per public schema (in make difftest)
make difffuzz [DIFFFUZZ_SECONDS=1800] [FUZZ_SEED=1] [FUZZ_SCHEMAS="store.sql ..."]
idb_sqlfuzz --schema S.sql --seed N --cases K | --seconds T [--work DIR] [--out DIR]
idb_sqlfuzz --schema S.sql --prepare T.txt # every template (one per line) prepares alike on both sides
idb_sqlfuzz --replay CASE.sql...          # every statement must match
idb_sqlfuzz --minimize CASE.sql OUT.sql
IDB_SQLFUZZ_TRACE=1 idb_sqlfuzz ...       # print each statement first (a crash names its statement)
```

The 30-minute runs go through the scheduler, synthetic data only (the store schemas in a workset):
`argus schedule submit --label cpu --ops --cpu 1 --ram R --workset W --collect fuzz-TAG.log --collect
fuzz-TAG.txt --collect 'fuzz-out-TAG/*' -- sh tests/diff/fuzz_job.sh gcc 1800 SEED TAG.sql` (one job per schema).

**`tests/diff/mutants.sh`**: spec §26.5.2's engine mutants, each a one-line break of the engine in a
copy of the tree (`build/mutants/<name>/`, with the built objects, so only the broken file
rebuilds). The fast suite must fail (`sqlfuzz-regress`, `sqlfuzz-smoke`, `difftest`, the fts
oracles, `expr-diff`, `json-diff`, in that order); the script prints the step that caught each and
a table for `results/diff_gate_<store>.md`. SQLite 3.54.0 renders REAL with 17 digits, so the
rendering mutant is 15.

**Gate G-Q** per store (`results/diff_gate_<store>.md` in the project notes): every template of the
store prepares and matches on its corpora (`ingotdb`, `ingotdb-planoff`) and every catalogued template prepares
alike (`--prepare`, the ones the corpora never run included), no unresolved
order-dependent template (`-b pert-reorder --orderdep-log` lists the candidates; each caller is
checked), 30 minutes of `idb_sqlfuzz` on the store's schema with no difference, every mutant
caught, and the crash suites with a SQL workload green.
