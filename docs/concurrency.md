# IngotDB concurrency

How several threads and processes share one store. Byte formats are in [format.md](format.md).

## The model

- **One writer at a time, across all processes.** A write transaction holds the `LOCK` flock from `idb_begin(IDB_WRITE)` to
  commit or rollback, never between transactions. Every write transaction is serializable.
- **Readers take no locks.** A read transaction is a snapshot (a seq) taken at `idb_begin(IDB_READ)`; it sees every commit
  made before that call and nothing after.
- **Every `idb_begin` refreshes** the handle first, so a long-lived process sees other processes' commits without
  reopening.
- **Local file systems only.** `idb_open` refuses a directory on a network file system with `IDB_EREMOTEFS` (macOS:
  not `MNT_LOCAL`; Linux: NFS, SMB/CIFS, AFS, CODA, 9P, Ceph, GPFS, IBRIX, FUSE), because flock and shared mmap are not
  reliable there.

## Locks

Taken in this order, released in reverse:

| Lock | Kind | Guards |
|---|---|---|
| writer slot | mutex + condvar, per handle | one write transaction per handle (threads wait; a waiting seal or compaction install goes first) |
| `MAINT` | flock, per store | marks a maintenance hold of `LOCK` (an install, the open's catch-up): taken just before `LOCK`, released just after it |
| `LOCK` | flock, per store | one write transaction per store |
| `rmu` | mutex, per handle | the store view: manifest, CURRENT pin, open logs, log end |
| `rw` | rwlock, per handle | the current view (memtable + segments), schema, last seq, id counters |
| `SEAL` | flock, per store, + a mutex per handle | the one sealer (non-blocking tries; the mutex because a flock does not keep out threads sharing its descriptor) |
| `COMPACT` | flock, per store | the one compactor (Phase 5) |
| block cache | mutex, per handle | the decoded-block LRU (held for lookups, never during a decode) |

A flock belongs to an open file description: two handles in one process conflict just as two processes do, and the
kernel drops a dead holder's lock, so a killed writer never leaves a stale lock. `SEAL` and `COMPACT` never block a
writer; their holders take `LOCK` only to install a manifest.

**Maintenance holds never make a writer `IDB_EBUSY`.** An install takes `MAINT`, then `LOCK` (both non-blocking; if `LOCK`
is busy it lets go of `MAINT` before polling again), and releases `LOCK` before `MAINT`. A writer that finds `LOCK` busy
probes `MAINT` with a shared try: held means upkeep has `LOCK` for a moment, and the writer waits up to 5 s
(`IDB_MAINT_GRACE_MS`) whatever its `lock_timeout_ms`; free on two looks in a row means another writer has it, and
`lock_timeout_ms` decides. In one handle the writer slot does the same: a write transaction waits for an install that
holds or is next for the slot, and fails at once (no-wait) only on another write transaction. Installs wait up to the
same 5 s themselves, so no-wait writers never starve a seal.

## A write transaction

1. Writer slot, then `LOCK`, both within `lock_timeout_ms` (default 5,000; `< 0` = try once) when another writer holds
   them; an install's hold is waited for (above). flock has no timed wait, so IngotDB polls with a non-blocking try and
   a sleep growing from 50 µs to 1 ms. Waits are not FIFO; the timeout bounds them and the caller gets `IDB_EBUSY`.
2. **Catch-up:** a refresh (below) as the lock holder, which also cuts a crashed writer's torn tail.
3. Reads and writes go to a private overlay (the transaction reads its own writes).
4. **Commit:** all frames + the commit frame with one write at the log's end, then the sync level (`NONE`, `DATA`,
   `FULL`), then apply them to the handle. If the log passed 4 MiB or its first commit is 1 h old, freeze it (below) and wake
   the handle's seal thread. Release `LOCK`, then the slot.
5. A failed write or sync fails the handle for writes (`IDB_EFAILED`); the next writer's catch-up cuts the partial
   transaction.

## Refresh

Every `idb_begin` does, under `rmu`:

1. `stat(CURRENT)`. If its (dev, ino, size, mtime) differ from the pinned CURRENT, load the manifest it names.
2. `fstat` the active log. If it grew, read only the new bytes and apply each whole committed transaction.

An unchanged store costs exactly those two calls (tested). The handle keeps the CURRENT it read open: that pins the
inode, so a later CURRENT can never reuse its inode number, and the (dev, ino) check sees every change even when file
timestamps are coarser than the time between two installs.

Reading the log needs no lock: a frame is used only when its hash checks and its transaction's commit frame is there, so
a half-written transaction is skipped and read again next time. Only the `LOCK` holder truncates a torn tail; readers and
read-only handles leave the file alone. A writable `idb_open` cuts it at once if `LOCK` is free, else the next write
transaction's catch-up does.

A commit and a reader thread's refresh in the same process never apply one transaction twice: both run under `rmu`, and a
transaction is applied only when its seq is the next one.

## Views

A transaction reads a **view**: one memtable (the logs' versions, seq ≥ the checkpoint) plus the open segments (everything
below it), reference counted and pinned at `idb_begin`. A manifest that adds segments or moves the checkpoint builds a new
view: the segments it names (already-open ones shared), and a new memtable holding only the old one's versions at or above
the new checkpoint. Transactions that began earlier keep their old view, whose segments stay mapped even after the files are
unlinked, so a seal or a compaction never disturbs a reader. Commits are applied to the current view only. Segment
blocks are decoded once into the handle's block cache (8 MiB default, `cache_bytes`) and pinned while a read uses them.

A view also maps every **blob shard** a version in it may name (the manifest's, and the commit shards its memtable names: a
transaction's frames are scanned and its shards opened before it is applied, so a missing shard changes nothing) and every
**dictionary** its segments use. A compaction that unlinks a rewritten shard therefore never reaches a transaction that could
still read it.

A handle that read `CURRENT` just before a seal or compaction installed can find a file its manifest names already unlinked
(a sealed log, a compacted segment, a dead blob shard), even after checking it is there: a missing file reads as
`IDB_ECORRUPT` at every step, IngotTS's own open included. The refresh then sees `CURRENT` moved since it was read and loads
the newer manifest, up to 8 times; with `CURRENT` unchanged the `IDB_ECORRUPT` stands.

## Logs, freezes and the manifest

The manifest names the logs. When a commit leaves the active log over 4 MiB (or 1 h after its first commit), the committing
writer, still holding `LOCK`:

1. creates `log/<n+1>.log` (header, first seq = next seq), syncs it and `log/`;
2. syncs the old log, so a frozen log is always whole on disk;
3. installs a manifest with the old log frozen and the new one active:
   `MANIFEST-<g>.tmp` → sync → rename → sync dir → `CURRENT.tmp` → sync → rename → sync dir → delete `MANIFEST-<g-4>`.

Readers see the new CURRENT at their next `idb_begin`, read the frozen log to its end, then follow the new one. A frozen
log with bytes after its last transaction is `IDB_ECORRUPT`, as is a manifest that goes back a generation, drops a log
the handle read, or starts a log anywhere but right after the previous one's last commit.

A crash at any step leaves either the old manifest (the new log is an unnamed leftover, replaced by the next freeze) or
the new one.

## Sealing

Each writable handle has a background seal thread, started at the first freeze (or at open when frozen logs are waiting).
It takes `SEAL` with a non-blocking try, so one process seals and the others skip, and seals the oldest frozen log:

1. read the log file whole and fold it: row frames into a scratch memtable; schema and next_id frames onto the manifest's
   checkpoint;
2. write `seg/s-<log number>.its`: per key the newest version as of the log's last seq, appends resolved over the put below
   them (from the log or an older segment); IngotTS seals it (fsync); fsync `seg/`;
3. take the writer slot and `LOCK`, refresh, install a manifest with the segment named, the log dropped and the folded
   checkpoint (`next_seq` = the log's last seq + 1); adopt it; release;
4. unlink the log.

A value that appends grew past the table's inline limit goes to the seal's blob shard (`blob/s-<log number>`, sealed and
synced before step 3). Step 3 also names the blob shards the log's commits wrote, with the live bytes the segment keeps; a shard
none of whose extents survive is unlinked after it. No `LOCK` is held while encoding. A crash before step 3 leaves the frozen
log named (still read) and an unnamed segment file
(replaced by the next seal of that log); after it, the segment. A handle that had not finished reading the sealed log adopts
the checkpoint instead; a manifest that drops a log whose rows the handle read without naming a new segment for them is
`IDB_ECORRUPT`. A seal that fails (an I/O error, a corrupt frozen log) changes nothing and is tried again at the next commit.

## Compaction

Each writable handle has a background compaction thread too, woken when a seal leaves level 0 over its trigger. It takes
`COMPACT` with a non-blocking try (one compactor per store), merges without `LOCK`, and takes the writer slot and `LOCK` only
to check its inputs and install. The details are in [compaction.md](compaction.md).

## Snapshots

`idb_snapshot_copy` holds `SEAL` and `COMPACT` (and the handle's own sealer and compactor mutexes) for the copy, so no named
file is unlinked or replaced meanwhile, while writers keep appending to the active log. It copies the manifest this handle
loaded, every file it names, the frozen logs, the active log up to the end of the last transaction the handle read, and the
commit blob shards those logs name; `CURRENT` last. The copy is the store as of that transaction. No transaction of the
calling handle may be open (a compaction would wait for its writer slot).

## Threads and fork

A handle may be shared by threads: reads run concurrently, write transactions queue on the writer slot. `fork()` with an
open handle is not supported; a child process opens its own.

## Tests

| Test | What it proves |
|---|---|
| `test_idb_lock` | `LOCK` held only inside write transactions; readers lock-free; timeout, no-wait and wait-then-take; two writable handles catch up on each other; `SEAL`/`COMPACT` tries; maintenance holds (a no-wait write waits for an install's `MAINT`+`LOCK` or slot, fails at once on a writer's; installs never sit on `MAINT`, and wait for a writer); network FS refused |
| `test_idb_manifest` | round trip; every bit flip and truncation refused; structural rules; the exact install order; keep 4; CURRENT parsing |
| `test_idb_refresh` | readers see prior commits and keep snapshots; two-call cost; 300 commits by 2 writers across 20+ freezes; torn tails; freeze sync order; bad manifests refused |
| `test_idb_multiproc` | spec §14.2 suite 5: 4 processes, bank-transfer + counter invariants in every snapshot, no lost increments, freezes and seals during the run; then an upkeep phase: one no-wait writer, three processes sealing and compacting, 0 `IDB_EBUSY` |
| `test_idb_seal` | sealing: logs leave the manifest and the disk; appends over sealed rows; schema and ids folded (reopen, next_id); held snapshots across seals; a handle behind the checkpoint; leftovers; empty logs; the 1 h trigger; the install order; corrupt frozen logs; the background thread |
| `test_idb_threads` | 3 reader threads across view swaps while the handle's seal thread seals under them |
| `test_idb_compact` | compaction, blob shard rewrites, dictionaries, leftovers, install checks, the reader that reloads, snapshots (see compaction.md) |

Suite 5 (`test_idb_multiproc`) also compacts during the run (each child's compaction thread) and replaces 70 KiB blob rows,
which readers check whole, then runs `idb_check --deep` on the result. `test_idb_multiproc` follows spec §14.1: a fixed cap of 4 children, each an exec of the test binary that runs only with
`--idb-child` and `IDB_TEST_CHILD` = its parent's pid, signals only to pids in the test's own table, a bounded wait, and a
process limit (`tests/run_capped.sh`). `make redproof` breaks each of these steps and checks a test fails.
