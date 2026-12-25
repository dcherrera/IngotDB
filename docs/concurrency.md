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
| writer slot | mutex + condvar, per handle | one write transaction per handle (threads wait) |
| `LOCK` | flock, per store | one write transaction per store |
| `rmu` | mutex, per handle | the store view: manifest, CURRENT pin, open logs, log end |
| `rw` | rwlock, per handle | memtable, schema, last seq, id counters |
| `SEAL`, `COMPACT` | flock, per store | the one sealer / compactor (Phases 4-5; non-blocking tries) |

A flock belongs to an open file description: two handles in one process conflict just as two processes do, and the
kernel drops a dead holder's lock, so a killed writer never leaves a stale lock. `SEAL` and `COMPACT` never block a
writer; their holders take `LOCK` only to install a manifest.

## A write transaction

1. Writer slot, then `LOCK`, both within `lock_timeout_ms` (default 5,000; `< 0` = try once). flock has no timed wait,
   so IngotDB polls with a non-blocking try and a sleep growing from 50 µs to 1 ms. Waits are not FIFO; the timeout
   bounds them and the caller gets `IDB_EBUSY`.
2. **Catch-up:** a refresh (below) as the lock holder, which also cuts a crashed writer's torn tail.
3. Reads and writes go to a private overlay (the transaction reads its own writes).
4. **Commit:** all frames + the commit frame with one write at the log's end, then the sync level (`NONE`, `DATA`,
   `FULL`), then apply them to the handle. If the log passed 4 MiB, freeze it (below). Release `LOCK`, then the slot.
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

## Logs, freezes and the manifest

The manifest names the logs. When a commit leaves the active log over 4 MiB, the committing writer, still holding `LOCK`:

1. creates `log/<n+1>.log` (header, first seq = next seq), syncs it and `log/`;
2. syncs the old log, so a frozen log is always whole on disk;
3. installs a manifest with the old log frozen and the new one active:
   `MANIFEST-<g>.tmp` → sync → rename → sync dir → `CURRENT.tmp` → sync → rename → sync dir → delete `MANIFEST-<g-4>`.

Readers see the new CURRENT at their next `idb_begin`, read the frozen log to its end, then follow the new one. A frozen
log with bytes after its last transaction is `IDB_ECORRUPT`, as is a manifest that goes back a generation, drops a log
the handle read, or starts a log anywhere but right after the previous one's last commit.

A crash at any step leaves either the old manifest (the new log is an unnamed leftover, replaced by the next freeze) or
the new one. Until sealing exists (Phase 4) frozen logs are kept and replayed; the seal turns them into segments, and the
compactor (Phase 5) merges those, each under its own flock and taking `LOCK` only to install.

## Threads and fork

A handle may be shared by threads: reads run concurrently, write transactions queue on the writer slot. `fork()` with an
open handle is not supported; a child process opens its own.

## Tests

| Test | What it proves |
|---|---|
| `test_idb_lock` | `LOCK` held only inside write transactions; readers lock-free; timeout, no-wait and wait-then-take; two writable handles catch up on each other; `SEAL`/`COMPACT` tries; network FS refused |
| `test_idb_manifest` | round trip; every bit flip and truncation refused; structural rules; the exact install order; keep 4; CURRENT parsing |
| `test_idb_refresh` | readers see prior commits and keep snapshots; two-call cost; 300 commits by 2 writers across 20+ freezes; torn tails; freeze sync order; bad manifests refused |
| `test_idb_multiproc` | spec §14.2 suite 5: 4 processes, bank-transfer + counter invariants in every snapshot, no lost increments, freezes during the run |

`test_idb_multiproc` follows spec §14.1: a fixed cap of 4 children, each an exec of the test binary that runs only with
`--idb-child` and `IDB_TEST_CHILD` = its parent's pid, signals only to pids in the test's own table, a bounded wait, and a
process limit (`tests/run_capped.sh`). `make redproof` breaks each of these steps and checks a test fails.
