# IngotDB on-disk format

Status: keys, rows, the schema record, the logs, the manifest, segments (levels 0 and 1), blob shards and dictionaries are on
disk (below). How processes share these files is in [concurrency.md](concurrency.md); how compaction rewrites them is in
[compaction.md](compaction.md).

All fixed-width integers outside sort keys are little-endian. `uvarint` is unsigned LEB128, at most 10 bytes, with no overlong
forms (a reader refuses them). Every checksum is XXH64 with seed 0.

## Store directory

```
mydb.idb/
  STORE            store id, format version, created (written once)
  LOCK             flock: held by the process with a write transaction open
  SEAL COMPACT     flock files: the sealer, the compactor
  CURRENT          "MANIFEST-<gen>\n": the live manifest, replaced by temp + fsync + rename + dir fsync
  MANIFEST-<gen>   checkpoint (schema, ids, next seq), logs, segments, blob shards, dictionaries; the last 4 are kept
  log/<n>.log      write-ahead logs: frozen ones, then the active one (n from 000001, 6+ digits)
  seg/s-<n>.its    level-0 segment: an IngotTS v2 shard of sorted row blocks + a directory block (n = the log it sealed)
  seg/c-<g>-<i>.its   level-1 segment, output i of a compaction (Files below)
  blob/b-<n>.its   blob shard of the commit with seq n: its big values as 1 MiB frames
  blob/s-<n>.its   blob shard of the seal of log n (values that appends grew past the limit)
  blob/c-<g>-<i>.its  blob shard a compaction rewrote live extents into
  dict/<sha256 hex>.dict  raw-content table dictionaries
```

A new store is made under `LOCK` in this order: `log/000001.log` (header, first seq 1), `MANIFEST-000001` + `CURRENT`, then
`STORE`. `STORE` present = the store exists. Files in `log/`, `seg/`, `blob/` or `dict/` not named by the manifest are leftovers of a
crashed freeze, commit, seal or compaction; the writer of that name replaces them, and the compactor deletes the ones nothing can
name again ([compaction.md](compaction.md), "Leftovers").

Directories 0700, files 0600. Every file but `CURRENT` and the active log is immutable once named (blob shards are sealed before
anything names them); a file is named only after its contents and its directory are fsynced.

### Files

Segment and blob shard numbers are u64s whose top two bits say who made the file, so writers never pick one another's names:

| tag (bits 63-62) | segment | blob shard |
|---|---|---|
| 0 | `seg/s-<n>`: the seal of log n | `blob/b-<n>`: the commit with seq n |
| 1 | — | `blob/s-<n>`: the seal of log n |
| 2 | `seg/c-<g>-<i>`: compaction output i | `blob/c-<g>-<i>` |

`n` prints as at least 6 digits. A compaction's number is `(g << 20) \| i` under tag 2, `g` = the manifest gen when it started
+ 1 and `i` < 2^20: an installed compaction leaves the gen above every `g` it used, and one that never installed left only files
no manifest names (its successor unlinks them before writing).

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
key   = id ‖ col*            id = the table id, ordered varint
ikey  = index id ‖ indexed col* ‖ primary key col*     a secondary index entry; its value is the one byte 0x00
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
tag 5  extent     uvarint length ‖ extent ref (Blobs below): a text or blob value kept in a blob shard
```

- `table_version` is 1 when the table is created and +1 per `idb_column_add`. Columns added after the row's version are absent
  and read as their default. A version above the table's, a tag that does not match its column, or bytes left over is
  `IDB_ECORRUPT`.
- Writes are checked: a value's type must be its column's type or NULL (any type in a type-0 column, "SQL tables" below);
  NULL in a `IDB_COL_NOT_NULL` column is `IDB_ETYPE`.
- A text or blob value longer than the table's `blob_inline_max` (0 = 64 KiB) is written to a blob shard and the row holds its
  extent ref (tag 5, only in declared text and blob columns; a type-0 column keeps its values inline). Reads hand back the
  value; a write that keeps the column (an update of another column) keeps the ref, so a big value is written once.

**Append record** (the value of an append version and of an append frame): `uvarint npieces ‖ (uvarint column ‖ uvarint length ‖
bytes)*`, pieces in write order. Each piece goes on the end of its column (a non-key text or blob column; a NULL value becomes the
bytes). A read applies the append versions above a row's put, oldest first.

## Schema record

The whole schema, written after every change (the `schema` frame's payload; later also inside the manifest):

```
u32 format (1; 2 with objects; 3 with a user_version) ‖ uvarint gen ‖ uvarint next_obj_id ‖ uvarint ntables ‖ table* ‖
[objects] ‖ [u32 user_version]
table  = uvarint id ‖ str name ‖ u32 flags (IDB_KEY_AUTO | IDB_TABLE_SQL) ‖ uvarint nkey ‖ uvarint version ‖
         uvarint blob_inline_max ‖ uvarint ncols ‖ column* ‖ uvarint nindexes ‖ index* ‖ [sql]
column = str name ‖ u8 type ‖ u32 flags (IDB_COL_NOT_NULL, IDB_COL_SHUFFLE2 / IDB_COL_SHUFFLE4: text or blob only, one of
         them) ‖ uvarint added_at_version ‖ default (tag ‖ payload, as in rows; never an extent)
index  = uvarint id ‖ str name ‖ u8 unique ‖ uvarint ncols ‖ uvarint column*
sql    = str table_text ‖ str index_text*     only when flags has IDB_TABLE_SQL; one index_text per index, "" = none
objects = uvarint nobjs ‖ object*             format 2 (nobjs >= 1) and 3 (nobjs may be 0)
user_version = u32 (not 0)                   only in format 3
object = uvarint id ‖ u8 type (1 = trigger, 2 = view) ‖ str name ‖ str table ‖ str sql
str    = uvarint length ‖ bytes (names: 1-255 bytes, no NUL)
```

`gen` is +1 per change; table, index and object ids share one id space from `next_obj_id` (id 0 is never used). Key columns come first and
are added at version 1; `added_at_version` never decreases along the columns. A replayed schema record must have `gen` one above
the current one. A write transaction writes at most one schema record, whatever number of changes it made (its `gen` is the
snapshot's + 1).

Objects (Phase 16) are the schema's non-table entries, kept in creation order: a trigger's `sql` is its CREATE TRIGGER text as
SQLite stores it, `table` the table it is on (its name as written). A view (Phase 15) is type 2: `sql` its CREATE VIEW text as
SQLite stores it, `table` its own name. A record is format 2 only when it has objects, so a store
without triggers writes format 1, byte for byte as before; a reader takes both. Decode fails (`IDB_ECORRUPT`) on an unknown
type, an id of 0, at or above `next_obj_id` or already used, two triggers of one name, format 2 with no objects, or bytes left
over.

`user_version` (Phase 17) is SQLite's `PRAGMA user_version`, a 32-bit cookie: in the schema record, so it commits and rolls
back with the transaction that set it. A record is format 3 only while it is not 0; setting it back to 0 writes format 1
or 2 again, byte for byte. Decode fails on format 3 with a zero user_version.

**Dropped objects** (Phase 17): `DROP TABLE` / `DROP INDEX` remove the object from the record; ids are never reused, so an id
below `next_obj_id` that no table or index owns names a dropped one. Its keys still in the memtable or segments are
garbage: the dropping transaction writes no frames for them, a seal writes them as tombstones and keeps a dropped table's
id counter out of the manifest, compaction drops them. A replayed row frame for an id that no object owns is still
`IDB_ECORRUPT`.

## SQL tables

A SQL table (spec v2 §23.5) is a table with flag `IDB_TABLE_SQL` (2):

- **Columns:** column 0 is the rowid (`int`, `IDB_COL_NOT_NULL`, the one key column, named `rowid`); declared column j is
  column j + 1, with type 0 = any storage class (dynamic typing: each value keeps its row tag). An `INTEGER PRIMARY KEY`
  column aliases the rowid and holds NULL. Column names are not checked for duplicates (the CREATE text is the truth).
  `AUTOINCREMENT` sets `IDB_KEY_AUTO`: its counter (SQLite's `sqlite_sequence`) is the manifest's id of the table.
- **Texts:** the `sql` part of the table record keeps the CREATE TABLE text and each index's CREATE INDEX text as SQLite
  stores them (`CREATE TABLE ` / `CREATE [UNIQUE] INDEX ` + the statement from the object name to its last token); an
  implicit `PRIMARY KEY` / `UNIQUE` index (`sqlite_autoindex_<table>_<n>`) has none.
- **Index entries:** `index id ‖ mixed col* ‖ rowid col`, where the rowid is the v1 int column (`0x01` + 8 bytes) and each
  indexed column uses the mixed-type encoding, whatever its storage class:

```
mixed = 0x05                              NULL (and a NaN REAL)
      | 0x15 ‖ d (8 bytes) ‖ tie (u16 BE)  INTEGER or REAL
      | 0x25 ‖ escaped bytes ‖ 0x00 0x00   TEXT
      | 0x35 ‖ escaped bytes ‖ 0x00 0x00   BLOB
d   = the largest double <= the value, as the v1 real key encoding (an INTEGER is rounded toward -inf; -0.0 as 0.0)
tie = the INTEGER minus (int64)d (< 2^11), 0 for a REAL
```

  memcmp order is SQLite's value order (NULL < numbers < TEXT < BLOB, INTEGER and REAL compared exactly), and 1 and 1.0
  encode the same, so a unique index treats them as one value, as SQLite does. NULLs never conflict. Example: INTEGER 1 and
  REAL 1.0 = `15 BF F0 00 00 00 00 00 00 00 00`.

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
  every commit from `next_seq` on and are replayed over it. A new store's checkpoint is the empty store (`next_seq` 1, the empty
  schema record). A seal drops the oldest frozen log and folds it in: its schema and next_id frames into the checkpoint, its rows
  into a segment, `next_seq` = the log's last seq + 1.
- **Rules (else `IDB_ECORRUPT`):** the hash, version and flags; no bytes left over; `gen` ≥ 1; at least one log, exactly one
  active and it is the last; log numbers increase, `first_seq` never goes back, the first log starts at `next_seq`; table ids
  increase. Segments are listed in install order. On open (the view's rules): every `seq_hi` is below `next_seq`; level-0 seq
  ranges do not overlap; level-1 key ranges do not overlap; every level-1 version is older than every level-0 one; no level
  above 1. Every named segment, blob shard and dictionary must exist and check (a missing one is `IDB_ECORRUPT`).
- **Blob shards:** `bytes` = the stored bytes of every frame the shard holds, `live_bytes` = those of the extents segment
  versions name (distinct: versions of one key may share a ref). 0 < live ≤ bytes; a shard whose live bytes reach 0 leaves the
  manifest and is unlinked. A commit's shard joins at the seal of its log; until then the log names it. `ingotdb check --deep`
  recounts `live_bytes` from the segments.
- **Dictionaries:** exactly those a segment's directory names, with their sizes.
- **CURRENT** is exactly `MANIFEST-` + the gen as at least 6 digits (`%06llu`) + `\n`. A missing or bad CURRENT, a missing
  manifest, or one whose `gen` is not its name's is `IDB_ECORRUPT`; there is no silent fallback to an older manifest.
- **Install** (holding `LOCK`): `MANIFEST-<gen>.tmp` → fsync → rename → fsync dir → `CURRENT.tmp` → fsync → rename → fsync dir →
  unlink `MANIFEST-<gen-4>`. `F_FULLFSYNC` replaces fsync on `IDB_SYNC_FULL` stores. A reader that finds the named manifest
  already deleted (four installs raced past it) reads CURRENT again.

`replica` is reserved now so read replicas (a primary shipping log frames) need no format change: a replica records the store it
follows and an epoch that changes when it is re-seeded.

## Segments

A segment is a sealed IngotTS v2 shard (no separator, at most one raw dictionary; `ingotts`'s own tools verify and decode it):
row blocks 0 .. N−2 and the directory as block N−1. Level-0 segments (seals) use 16 KiB blocks at level 1, no dictionary;
level-1 segments (compaction) use 64 KiB blocks at level 2 and their table's dictionary when it has one (D-M2). A block holds at
least one record and a record never crosses a block, so one record may make a block bigger (a record is at most 15 MiB − 64;
big values are blob extents, so rows stay far below that).

```
record    = uvarint klen ‖ key ‖ u64 BIG-endian ~seq ‖ u8 kind (1 put, 2 tombstone) ‖ uvarint vlen ‖ value
row block = "IDBRB1" ‖ u16 flags (0) ‖ u32 nrec ‖ u32 offset[nrec] ‖ records
directory = "IDBSD1" ‖ u32 version (1) ‖ u64 seq_lo ‖ u64 seq_hi ‖ u64 nrec ‖ uvarint len ‖ last key ‖
            u32 nblocks ‖ (uvarint len ‖ first key ‖ u32 nrec)* ‖
            u32 bloom_bits ‖ u8 k (7) ‖ bloom[bloom_bits / 8] ‖ u32 nstats (0) ‖ u8 dict ‖ sha256[32] ‖
            u64 xxh64 of everything before it
```

- **Records** are in (key ascending, seq descending) order, across blocks too; `~seq` makes newer versions sort first. A
  tombstone has no value. Offsets are from the block start; the first is `12 + 4 × nrec`. A key's versions may span blocks, so
  consecutive blocks may start with the same key.
- **Bloom filter:** 10 bits per distinct key, rounded up to whole bytes, at least 64; `h = xxh64(key, seed 0x1DB5EED)`, bit
  `i` (0..6) = `(low32(h) + i × (high32(h) | 1)) mod bits`, little bit first in each byte.
- **Sealed content:** per key, the newest version as of the log's last seq. A put with appends above it (in the log, or a put
  in an older segment under appends in the log) is written as the resolved row, at the checkpoint's table version.
- **Open (every rule, else `IDB_ECORRUPT`):** the file's size and xxh64 are the manifest's; IngotTS checks its header, index,
  footer and frame headers; the directory's hash, magic, version, `nblocks` = shard blocks − 1, block counts adding up to `nrec`,
  first keys non-decreasing, the last first key ≤ the last key, k = 7, no stats, `dict` 1 with the shard's dictionary's sha256
  (or 0 and zeros for a shard without one; the directory block itself is encoded with the shard's dictionary), no bytes left
  over; the seq range
  and first/last keys equal the manifest's. **Each row block when it is first decoded:** IngotTS's frame checks and content
  checksum, then magic, flags, `nrec` as the directory says, offsets, every record whole, kinds, seqs within the segment's range,
  order inside the block, its first key as the directory says, its last key ≤ the next block's first key (the last block's =
  the segment's last key).

## Blobs

A blob shard is a sealed IngotTS v2 shard (no separator, no dictionary) of 1 MiB frames at level 1. A value over the table's
inline limit takes `ceil(len / 1 MiB)` consecutive frames; the row holds its extent ref:

```
extent ref = uvarint shard ‖ uvarint first block ‖ uvarint nblocks ‖ uvarint len ‖ uvarint stored ‖ u8 transform ‖
             u64 xxh64 of the value
transform  0 none, 2 / 4: byte shuffle of 2- / 4-byte elements (IDB_COL_SHUFFLE2 / 4), inside each frame
```

- **Shuffle:** in each frame of `n` bytes, the first `n / k × k` bytes become k planes (byte j of every element, then j + 1); the
  last `n mod k` bytes stay as they are. Every frame decodes alone.
- **Who writes a shard:** a write transaction that stores a big value writes `blob/b-<its commit seq>` while it holds `LOCK`,
  and seals it (IngotTS fsyncs it, then `blob/` is synced) before the commit frame is written. A seal that resolves appends into
  a value over the limit writes `blob/s-<log>`; a compaction that rewrites a shard writes `blob/c-<g>-0` (frames copied as they
  are). A shard is never appended to after it is sealed, so no process needs another's writer state.
- **Reads** check the frame's IngotTS checksum, every frame's size, undo the transform, then the value's xxh64 (else
  `IDB_ECORRUPT`). An extent of 16 or more frames decodes on up to 4 threads.
- **Dead bytes:** a version that is dropped (by a seal, among a log's versions, or by compaction) takes its extents' stored
  bytes off their shards' `live_bytes`, unless the version that stays names the same extent. A seal adds the live extents of the
  shards its log's commits wrote. Compaction rewrites a shard more than half dead ([compaction.md](compaction.md)).

## Dictionaries

`dict/<sha256 of the content, lowercase hex>.dict` holds a raw-content IngotTS dictionary (spec D-M6): the newest records (key ‖
value) of one table or index, by seq, whole records only, oldest first, up to 1 MiB. It is written as `.tmp` → fsync → rename →
fsync `dict/` before any segment names it, never changed, and checked against its name's sha256 whenever it is loaded.

## I/O seam

Every file, directory, lock and map call IngotDB makes goes through `struct idb_io` (`src/idb_io.h`), so tests can swap in
recording and fault-injecting backends. That includes the calls IngotTS makes inside its shard functions (segments and blob
shards): `src/idb_ingotts.c` passes IngotTS an `its_io` table that maps each call onto the store's `idb_io`:

| IngotTS `its_io` | `idb_io` |
|---|---|
| `open(O_RDONLY)` | `stat`, then `open(IDB_IO_DIR)` for a directory (the parent-directory sync after a create) or `open(IDB_IO_RDONLY)` |
| `open(O_RDWR [\| O_CREAT \| O_EXCL])` | `open(IDB_IO_RDWR [\| IDB_IO_CREATE \| IDB_IO_EXCL], 0600)` (IngotTS asks for 0644); any other flag is `-EINVAL` |
| `fsync`, `fdatasync` | `full_fsync` in an `IDB_SYNC_FULL` store, else `fsync`, `fdatasync` |
| `close`, `pwrite`, `ftruncate`, `mmap_ro`, `munmap`, `unlink` | the same call |
| `fsize` | `fstat` (`size`) |

`tests/test_idb_its_io.c` counts these calls per file kind with a recording backend and injects write, sync and open faults
into shard files. A shard missing at IngotTS's open is `IDB_ECORRUPT` (a refresh retries it, docs/concurrency.md); any other
open error is `IDB_EIO`. IngotDB's own I/O: the segment size and hash check at open, the hash after writing, `mkdir seg/ blob/ dict/`, their
fsyncs, dictionary files, blob read-back of an unsealed shard, snapshot copies and the unlinks.
