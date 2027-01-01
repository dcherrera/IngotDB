# IngotDB crash testing

The crash and fault suites of spec §14.2, and how each one fails on purpose. A suite that cannot fail proves nothing, so
every one has mutants in `make redproof` (`tests/idb_redproof.sh`): each breaks one line of the library in a copy of the
tree and the named test must fail.

| Suite | Test | Runs in |
|---|---|---|
| 1. Reference model, differential | `test_idb_diff` | `make test` |
| 2. kill -9 | `test_idb_kill` | `make test` (1,000 kills), `make crash` (10,000) |
| 3. Power loss, I/O faults | planned (Phase 6b) | |
| 4. Corrupt files, fuzzers | planned (Phase 6c) | |
| 5. Multi-process | `test_idb_multiproc` | `make test` |
| 6. Mutants | `make redproof` | by hand, gate G-H (Phase 6d) |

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
