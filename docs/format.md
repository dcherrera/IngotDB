# IngotDB on-disk format

Status: keys, rows, the schema record, the logs and the manifest are on disk (below). Segments and blobs are planned; their
sections say so. How processes share these files is in [concurrency.md](concurrency.md).

All fixed-width integers outside sort keys are little-endian. `uvarint` is unsigned LEB128, at most 10 bytes, with no overlong
forms (a reader refuses them). Every checksum is XXH64 with seed 0.

## Store directory

```
mydb.idb/
  STORE            store id, format version, created (written once)
  LOCK             flock: held by the process with a write transaction open
  SEAL COMPACT     flock files: the sealer, the compactor (taken from Phases 4-5 on)
  CURRENT          "MANIFEST-<gen>\n": the live manifest, replaced by temp + fsync + rename + dir fsync
  MANIFEST-<gen>   checkpoint (schema, ids, next seq), logs, segments, blob shards, dictionaries; the last 4 are kept
  log/<n>.log      write-ahead logs: frozen ones, then the active one (n from 000001, 6+ digits)
```

Planned:

```
  seg/s-<n>.its    sealed segment: an IngotTS v2 shard of sorted row blocks + a directory block
  blob/b-<n>.its   blob shard: large values as 1 MiB frames
  dict/<sha256>.dict  raw-content dictionaries
```

A new store is made under `LOCK` in this order: `log/000001.log` (header, first seq 1), `MANIFEST-000001` + `CURRENT`, then
`STORE`. `STORE` present = the store exists. Files in `log/` not named by the manifest are leftovers of a crashed freeze.

Directories 0700, files 0600. Every file but `CURRENT`, the active log and the open blob shard is immutable once named; a file is
named only after its contents and its directory are fsynced.

### STORE

Text, exactly:

```
IngotDB store
format 1
id <32 lowercase hex digits: 16 random bytes>
created <microseconds since the epoch>
```

Anything else (extra spaces, upper-case hex, trailing bytes) is `IDB_ECORRUPT`. Creation order: `mkdir` the store and `log/`,
write the log header to `log/000001.log`, fsync it, fsync `log/` and the store directory, then write `STORE.tmp`, fsync,
rename it to `STORE`, fsync the directory. `STORE` present means the store exists; a crash before that leaves a directory
that the next `IDB_OPEN_CREATE` finishes.

## Keys

One ordered keyspace per store; keys compare with plain `memcmp` (shorter first on a common prefix), and that order is the
typed order of the tuples.

```
key   = id ‖ col*            id = the table id (later: or an index id), ordered varint
col   = 0x00                 NULL (sorts first)
      | 0x01 ‖ value
int   = 8 bytes big-endian with the sign bit flipped
real  = IEEE-754 bits big-endian; sign clear: flip the sign bit; sign set: flip every bit
        (-0.0 is written as +0.0; NaN is refused with IDB_EARG)
text, blob = the bytes with each 0x00 written as 0x00 0xFF, then 0x00 0x00
```

- **Ordered varint** (ids): `v < 0xF8` is the single byte `v`; otherwise the byte `0xF7 + n` (n = 1..8) followed by `v` in `n`
  big-endian bytes, the fewest that hold it (`0xF8 0xF8` is 248, `0xF9 0x01 0x00` is 256). Prefix-free and order-preserving,
  so every key of one table is one contiguous range. Non-canonical forms are refused.
- A column's type is fixed by the schema, so int and real never share a column; text and blob order by bytes, then length.
- Encoded keys are at most 65,536 bytes and 64 columns.
- Example: table 7, int key 1 = `07 01 80 00 00 00 00 00 00 01`.

**Version record** (segment row blocks, planned): `key ‖ seq (8 bytes big-endian, inverted so newer sorts first) ‖ kind ‖
value`. The memtable keeps the same order: key ascending, then seq descending.

## Rows

A row's key columns live in its key; the row value holds the rest.

```
row value = uvarint table_version ‖ (tag ‖ payload) for each non-key column that existed at table_version, in order
tag 0  NULL       (no payload)
tag 1  int        zigzag uvarint
tag 2  real       8 bytes, IEEE-754 bits, little-endian
tag 3  text       uvarint length ‖ bytes
tag 4  blob       uvarint length ‖ bytes
tag 5  extent     reserved (large values in blob shards, planned)
```

- `table_version` is 1 when the table is created and +1 per `idb_column_add`. Columns added after the row's version are absent
  and read as their default. A version above the table's, a tag that does not match its column, or bytes left over is
  `IDB_ECORRUPT`.
- Writes are checked: a value's type must be its column's type or NULL; NULL in a `IDB_COL_NOT_NULL` column is `IDB_ETYPE`.

**Append record** (the value of an append version and of an append frame): `uvarint npieces ‖ (uvarint column ‖ uvarint length ‖
bytes)*`, pieces in write order. Each piece goes on the end of its column (a non-key text or blob column; a NULL value becomes the
bytes). A read applies the append versions above a row's put, oldest first.

## Schema record

The whole schema, written after every change (the `schema` frame's payload; later also inside the manifest):

```
u32 format (1) ‖ uvarint gen ‖ uvarint next_obj_id ‖ uvarint ntables ‖ table*
table  = uvarint id ‖ str name ‖ u32 flags (IDB_KEY_AUTO) ‖ uvarint nkey ‖ uvarint version ‖ uvarint blob_inline_max ‖
         uvarint ncols ‖ column* ‖ uvarint nindexes ‖ index*
column = str name ‖ u8 type ‖ u32 flags (IDB_COL_NOT_NULL) ‖ uvarint added_at_version ‖ default (tag ‖ payload, as in rows)
index  = uvarint id ‖ str name ‖ u8 unique ‖ uvarint ncols ‖ uvarint column*
str    = uvarint length ‖ bytes (names: 1-255 bytes, no NUL)
```

`gen` is +1 per change; table and index ids share one id space from `next_obj_id` (id 0 is never used). Key columns come first and
are added at version 1; `added_at_version` never decreases along the columns. A replayed schema record must have `gen` one above
the current one. No index is created yet; the field is carried so the format does not change when indexes land.

## Log

```
header (48 bytes) = "IDBLOG01" ‖ u32 version (1) ‖ u32 flags (0) ‖ u64 first_seq ‖ store_id[16] ‖ u64 xxh64(previous 40 bytes)
frame             = u32 payload_len ‖ u16 type ‖ u16 flags (0) ‖ u64 seq ‖ payload ‖ u64 xxh64(header ‖ payload)
```

| type | name | payload |
|---|---|---|
| 1 | put | uvarint keylen ‖ key ‖ row value |
| 2 | delete | uvarint keylen ‖ key |
| 3 | append | uvarint keylen ‖ key ‖ append record |
| 4 | range_delete | reserved (table drop) |
| 5 | schema | schema record |
| 6 | next_id | uvarint table_id ‖ u64 last id handed out (or the largest explicit key put) |
| 7 | commit | u64 wall clock (µs since the epoch) ‖ store_id[16] of the writer ‖ u32 nframes |

- **A write transaction** is one frame per changed key (its final state in the transaction), then `next_id` frames, then the
  commit; a schema change is one `schema` frame and a commit. Every frame of the transaction carries its `seq` (previous + 1).
  All of it goes to the end of the log in one write call, then the sync level: `IDB_SYNC_NONE` nothing, `IDB_SYNC_DATA`
  fdatasync, `IDB_SYNC_FULL` `F_FULLFSYNC` on macOS (fsync elsewhere). An empty transaction writes nothing.
- **The commit frame** carries the wall clock and the writer's store id (from `STORE`) so a later replica can tell where a commit
  came from and when; `nframes` must equal the frames since the previous commit.
- **Recovery** reads from the header and keeps whole transactions only. The log ends at the first frame that is short, runs past
  the end of the file, fails its hash, or has a seq below the expected one (stale bytes of a transaction that never committed).
  Frames after the last commit are not a transaction. A hash-valid frame with an unknown type, non-zero flags or a seq above the
  expected one, a commit with the wrong frame count, or a header that fails its checks is `IDB_ECORRUPT`: the store does not
  open. Replay applies the frames through the same code a commit uses.
- **Torn tail:** only the `LOCK` holder cuts the active log back to the end of the last whole transaction (ftruncate + fsync):
  a write transaction's catch-up, or a writable open that gets `LOCK` without waiting. Readers and read-only opens leave the
  file alone. A failed write or sync marks the handle failed (`IDB_EFAILED` for every later write transaction); earlier commits
  stay, and the next writer cuts the partial transaction.
- **Several logs:** a log's header `first_seq` equals its manifest entry's, and each log starts right after the previous one's
  last commit. A frozen log is synced before the manifest that freezes it, so bytes after its last transaction are
  `IDB_ECORRUPT`.

## Manifest

```
"IDBMAN01" ‖ u32 version (1) ‖ u32 flags (0) ‖ u64 gen ‖ u64 next_seq ‖ replica ‖
u32 nids ‖ (u64 table_id ‖ u64 last id)* ‖
u32 schema_len ‖ schema record ‖
u32 nlogs ‖ (u64 number ‖ u64 first_seq ‖ u8 state: 1 active, 2 frozen)* ‖
u32 nsegs ‖ (u64 number ‖ u32 level ‖ u64 seq_lo ‖ u64 seq_hi ‖ u32 n ‖ key_lo ‖ u32 n ‖ key_hi ‖ u64 bytes ‖ u64 xxh64)* ‖
u32 nblobs ‖ (u64 number ‖ u64 bytes ‖ u64 live_bytes)* ‖
u32 ndicts ‖ (sha256[32] ‖ u64 bytes)* ‖
u64 xxh64 of everything before it
replica = origin store_id[16] ‖ u64 epoch      all zero until replication exists
```

- **Checkpoint:** the schema, ids and `next_seq` are the state after commit `next_seq - 1` as segments hold it; the logs carry
  every commit from `next_seq` on and are replayed over it. Until sealing (Phase 4) the checkpoint is the empty store
  (`next_seq` 1, the empty schema record), every log is kept, and a manifest changes only when a log is frozen.
- **Rules (else `IDB_ECORRUPT`):** the hash, version and flags; no bytes left over; `gen` ≥ 1; at least one log, exactly one
  active and it is the last; log numbers increase, `first_seq` never goes back, the first log starts at `next_seq`; table ids
  increase. A manifest naming segments, blob shards or dictionaries is `IDB_ENOTIMPL` until Phases 4-5 read them.
- **CURRENT** is exactly `MANIFEST-` + the gen as at least 6 digits (`%06llu`) + `\n`. A missing or bad CURRENT, a missing
  manifest, or one whose `gen` is not its name's is `IDB_ECORRUPT`; there is no silent fallback to an older manifest.
- **Install** (holding `LOCK`): `MANIFEST-<gen>.tmp` → fsync → rename → fsync dir → `CURRENT.tmp` → fsync → rename → fsync dir →
  unlink `MANIFEST-<gen-4>`. `F_FULLFSYNC` replaces fsync on `IDB_SYNC_FULL` stores. A reader that finds the named manifest
  already deleted (four installs raced past it) reads CURRENT again.

`replica` is reserved now so read replicas (a primary shipping log frames) need no format change: a replica records the store it
follows and an epoch that changes when it is re-seeded.

## Segments and blobs

To come.

## I/O seam

Every file, directory, lock and map call IngotDB makes goes through `struct idb_io` (`src/idb_io.h`), so tests can swap in
recording and fault-injecting backends. IngotTS's shard calls (`its_shard_*`) open, write, sync and map their files themselves,
so segment and blob shard I/O is outside this seam until IngotDB writes those files through it.
