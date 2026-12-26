# IngotDB compaction

Compaction (spec §10) merges sealed segments, drops versions nothing can read, rewrites blob shards that are mostly dead, and
gives big tables a dictionary. Formats are in [format.md](format.md); locks and views in [concurrency.md](concurrency.md).

## Levels

- **Level 0:** one segment per sealed log (16 KiB blocks, level 1). Their key ranges overlap; their seq ranges do not.
- **Level 1:** compaction output (64 KiB blocks, IngotTS level 2, a table dictionary when the table has one). Key ranges do not
  overlap. Every level-1 version is older than every level-0 one.
- **Reads** take level 0 newest first, then the one level-1 segment whose key range holds the key, so the first version met is
  the newest. Two levels are enough for Argus stores (≤ 15 MB of rows); a third level would be a config change.

## When

A seal that leaves level 0 with ≥ 4 segments or ≥ 32 MiB wakes the handle's compaction thread (one per writable handle,
started on demand, `QOS_CLASS_UTILITY` on macOS, nice 19 on Linux). `ingotdb compact <store>` (or `idb_compact_step(db, 1)`)
runs one by hand, even below the trigger.

## One compaction

Under `COMPACT` (a non-blocking try: one compactor per store; a mutex keeps out the handle's other threads):

1. **Inputs:** every level-0 segment, and every level-1 segment whose key range meets theirs. All of level 1 when a blob shard
   needs a rewrite, or when forced with no level 0. Then every older version of any input key is an input too, and the outputs
   cannot overlap the level-1 segments left out.
2. **Pass 1** over the merge: per table (or index) its record bytes and its newest records by seq, up to 1 MiB, cut at
   records (spec D-M6).
3. **Dictionaries:** a table with ≥ 8 MiB of records gets one built from that sample. If its level-1 input already had one, the
   new one is used only if it encodes the sample at least 5% smaller (a level-1 trial in 64 KiB blocks); else the old one
   stays. A table under 8 MiB gets none (its old dictionary leaves with its segments). A new dictionary file is written and
   synced before any output names it.
4. **Pass 2** writes the outputs: per key only the newest version. Every snapshot of a view sees all of that view's segments
   (a transaction pins its view; older views keep their own files), so nothing below the newest version is ever read. A
   tombstone goes too: every older version of its key was an input. Outputs are cut at 64 MiB of record bytes and wherever the
   next table's dictionary differs.
5. **Blob shards:** the extents of dropped versions come off their shards' live bytes, unless the kept version names the same
   extent (an update keeps a ref). A shard more than half dead is rewritten when every segment is an input: each live extent's
   frames are copied, as they are, into `blob/c-<g>-0`, and the kept rows point there.
6. **Install** (writer slot + `LOCK`, after a refresh): every input must still be named, and, when a shard is rewritten, no
   version newer than the inputs (the logs, or a level-0 segment sealed meanwhile) may name it. Either failing abandons the
   compaction: outputs are unlinked and nothing changes (a refused rewrite is left out of the next attempt). Then the manifest
   goes in: inputs out, outputs in, the dictionaries the segments use, blob live bytes updated, shards at 0 live dropped. After
   it: the inputs, dead shards and unused dictionaries are unlinked, then the leftovers.

Order on disk: outputs written and sealed (fsync) → `seg/` fsync → manifest install → unlinks. Encoding holds no `LOCK`;
writers and readers go on meanwhile.

## Leftovers

After each compaction the compactor deletes the files nothing names or can name again (`L0` = the manifest's oldest log):

| file | deleted when |
|---|---|
| `seg/s-<n>`, `blob/s-<n>` | n < L0 and not named (a seal of log L0 may be writing them) |
| `seg/c-*`, `blob/c-*`, `dict/*` | not named (only the compactor writes them) |
| `blob/b-<n>` | n < the checkpoint's next seq and not named (a writer's pending shard is at or above it) |
| `log/<n>` | n < L0 |

## Readers during a compaction

A transaction keeps the view it began with, and a view maps every segment, blob shard and dictionary it may read, so unlinking
a file changes nothing for it. A handle that read `CURRENT` just before an install may then find a named file gone when it
opens it: the refresh sees `CURRENT` moved since and loads the newer manifest (up to 8 times; a store whose `CURRENT` does not
move keeps the error).

## Settings

`idb_compact_cfg` (spec values; tests make them small): `l0_trigger` 4, `l0_bytes` 32 MiB, `l1_seg_bytes` 64 MiB, `block`
64 KiB, `level` 2, `dict_min` 8 MiB, `dict_bytes` 1 MiB, `blob_dead_pct` 50.

## Tests

- `test_idb_compact`: shadowed versions and tombstones go; a held snapshot reads its old view after the inputs are unlinked; a
  partial merge (many level-1 segments, a narrow update) drops a tombstone safely; blob dead bytes, a dead shard dropped, a
  rewrite abandoned while the log names the shard and then done; dictionaries made, kept, dropped; leftovers; an input that
  left the manifest abandons the install; a reader whose named segment vanished reloads; snapshots; `idb_check` finds wrong
  live bytes.
- `test_idb_diff`: every seed compacts (by hand at random points, or the background thread), with most values in blob
  extents; `idb_check --deep` at the end. The background seeds write with no wait, beside a second handle whose seal and
  compaction threads are kicked after every commit: no write may fail on an install (concurrency.md).
- `test_idb_multiproc` (suite 5): 4 processes write, read, seal and compact one store, with 70 KiB blob rows replaced as they
  go; `idb_check --deep` at the end.
- `make redproof`: the mutants of compaction, blobs, cleanup, check and snapshot (tests/idb_redproof.sh).
