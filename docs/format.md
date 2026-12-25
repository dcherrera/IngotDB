# IngotDB on-disk format

Status: stub. Each part is written down here when its code lands; until then nothing below is on disk.

## Store directory (planned)

```
mydb.idb/
  STORE            store id, format version, created (written once)
  LOCK SEAL COMPACT   flock files: writer, sealer, compactor
  CURRENT          name of the live manifest, replaced by temp + fsync + rename + dir fsync
  MANIFEST-<gen>   tables, logs, segments, blob shards, dictionaries, next seq and ids
  log/<n>.log      write-ahead log frames
  seg/s-<n>.its    sealed segment: an IngotTS v2 shard of sorted row blocks + a directory block
  blob/b-<n>.its   blob shard: large values as 1 MiB frames
  dict/<sha256>.dict  raw-content dictionaries
```

Directories 0700, files 0600. Every file but `CURRENT`, the active log and the open blob shard is immutable once named; a file is
named only after its contents and its directory are fsynced.

## Keys and rows

To come (order-preserving key encoding, row values, version records).

## Log

To come (frame layout, commit frames, recovery).

## Manifest

To come.

## Segments and blobs

To come.

## I/O seam

Every file, directory, lock and map call IngotDB makes goes through `struct idb_io` (`src/idb_io.h`), so tests can swap in
recording and fault-injecting backends. IngotTS's shard calls (`its_shard_*`) open, write, sync and map their files themselves,
so segment and blob shard I/O is outside this seam until IngotDB writes those files through it.
