/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb.h
 * @brief IngotDB public C API (v1): open a store, define tables and indexes, run read and write
 *        transactions, scan key ranges, copy and check a store.
 *
 * @status Built: every call below. Open/close, idb_table_create, idb_column_add,
 *         idb_index_create, transactions, the row calls (get, put, put_new, update, append,
 *         delete, next_id), scans and idb_count, over the logs, the memtable and the segments
 *         (levels 0 and 1); text/blob values over the table's blob_inline_max in blob extents;
 *         many processes per store (LOCK per write transaction, refresh at every idb_begin,
 *         background sealing and compaction, docs/concurrency.md, docs/compaction.md);
 *         savepoints and atomic row calls (undo log); idb_snapshot_copy and idb_check.
 * @issues None
 * @todo None
 *
 * Conventions
 * - Every int-returning call returns 0 (or a documented non-negative count) on success and a
 *   negative error code on failure: an IDB_E* below, or an IngotTS ITS_E* / ITS_ZSTD_E* code passed
 *   through unchanged (the two ranges never overlap). Nothing is ever printed.
 * - Values handed back (idb_val text/blob pointers, iterator rows) point into a buffer owned by the
 *   transaction or iterator. They stay valid until the next call on that transaction or iterator.
 * - Every struct passed in is read during the call only; the library keeps its own copy.
 * - Option and definition structs are zero-initialised by the caller ({0}); zero is the default for
 *   every field, so fields added later keep old callers' behaviour.
 */
#ifndef INGOTDB_H
#define INGOTDB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IDB_VERSION_MAJOR 0
#define IDB_VERSION_MINOR 1

/* ---- error codes (negative; ITS_E* is -1 .. -18 and -100 .. -117, so IDB_E* starts at -200) ---- */
enum {
    IDB_OK = 0,
    IDB_EBUSY = -200,     /* LOCK not taken within lock_timeout_ms */
    IDB_ENOTFOUND = -201, /* key, table, column or index not present */
    IDB_EEXIST = -202,    /* key already present (put_new) or a unique index conflict */
    IDB_ETYPE = -203,     /* a value's type does not match its column */
    IDB_ECORRUPT = -204,  /* a checksum, frame, manifest or directory check failed */
    IDB_EIO = -205,       /* an I/O call failed; the handle refuses further writes */
    IDB_ENOSPC = -206,    /* the file system is full; the handle refuses further writes */
    IDB_ENOMEM = -207,
    IDB_EARG = -208,      /* NULL or out-of-range argument, or a call on the wrong txn mode */
    IDB_ESCHEMA = -209,   /* bad table/column/index definition, or a change the schema refuses */
    IDB_EREADONLY = -210, /* a write on a read-only handle or a read transaction */
    IDB_EREMOTEFS = -211, /* the directory is on a network file system (flock/mmap unsafe) */
    IDB_EFAILED = -212,   /* the handle failed an earlier write (EIO/ENOSPC) and accepts no more */
    IDB_ENOTIMPL = -213,  /* the call exists but is not built yet */
    IDB_EFULL = -214,     /* no rowid left: a SQL table's rowid reached INT64_MAX (spec v2 §22.6) */
    IDB_ERROR_MIN = -214  /* lowest IDB_E* code (for tables and tests) */
};

/* ---- value types ---- */
enum { IDB_NULL = 0, IDB_INT = 1, IDB_REAL = 2, IDB_TEXT = 3, IDB_BLOB = 4 };

/** One column value. text/blob: p + len (text is UTF-8, no NUL needed). int: i. real: r. */
typedef struct {
    int type;
    int64_t i;
    double r;
    const void *p;
    size_t len;
} idb_val;

/* ---- handles (opaque) ---- */
typedef struct idb idb;
typedef struct idb_txn idb_txn;
typedef struct idb_iter idb_iter;

/** The I/O backend (src/idb_io.h). NULL in idb_opts = the POSIX backend. Tests supply recorders. */
struct idb_io;

/* ---- opening ---- */
enum {
    IDB_OPEN_CREATE = 1u << 0,   /* create the directory and an empty store if missing */
    IDB_OPEN_READONLY = 1u << 1  /* never take LOCK; every write is IDB_EREADONLY */
};

/* Durability of a commit (spec §8.1 step 5). 0 = the default (DATA). */
enum { IDB_SYNC_DEFAULT = 0, IDB_SYNC_NONE = 1, IDB_SYNC_DATA = 2, IDB_SYNC_FULL = 3 };

typedef struct {
    uint32_t flags;               /* IDB_OPEN_* */
    int sync;                     /* IDB_SYNC_*; 0 = IDB_SYNC_DATA */
    int lock_timeout_ms;          /* wait for LOCK; 0 = 5000; < 0 = fail at once */
    size_t cache_bytes;           /* decoded-block cache; 0 = 8 MiB */
    const struct idb_io *io;      /* NULL = POSIX */
    void *reserved[8];            /* zero; room for later options (e.g. a key callback) */
} idb_opts;

/**
 * Open (or with IDB_OPEN_CREATE create) the store in directory dir.
 * @param o       options; NULL = all defaults (no create)
 * @param out     the handle on success
 * @param err     optional message buffer (NUL-terminated, truncated to errcap); may be NULL
 * @return 0, or IDB_EARG / ENOTFOUND / ECORRUPT / EIO / EREMOTEFS / ENOMEM
 * Thread-safe: the handle may be shared by threads (reads concurrent, writes serialized)
 */
int idb_open(const char *dir, const idb_opts *o, idb **out, char *err, size_t errcap);

/** Close the handle. Open transactions and iterators must be finished first. NULL is a no-op. */
void idb_close(idb *db);

/* ---- schema (spec §5) ---- */
enum {
    IDB_COL_NOT_NULL = 1u << 0, /* a NULL in this column is IDB_ETYPE */
    IDB_COL_SHUFFLE2 = 1u << 1, /* text/blob: values in blob extents are byte-shuffled in 2-byte
                                   elements (f16 / bf16 data; spec D-M4) */
    IDB_COL_SHUFFLE4 = 1u << 2  /* ... in 4-byte elements (f32 data) */
};

typedef struct {
    const char *name;
    int type;                  /* IDB_INT / REAL / TEXT / BLOB */
    uint32_t flags;            /* IDB_COL_* */
    idb_val dflt;              /* read by rows written before the column existed; type NULL = none */
} idb_col_def;

enum {
    IDB_KEY_AUTO = 1u << 0,    /* single int key from idb_next_id (AUTOINCREMENT) */
    IDB_TABLE_SQL = 1u << 1    /* reserved for the SQL layer (spec §23.5): rowid key, dynamic types */
};

typedef struct {
    const char *name;
    const idb_col_def *cols;   /* key columns first */
    int ncols;
    int nkey;                  /* leading columns that form the primary key (>= 1) */
    uint32_t flags;            /* IDB_KEY_AUTO / IDB_TABLE_SQL */
    size_t blob_inline_max;    /* text/blob values above this go to blob extents; 0 = 64 KiB */
    void *reserved[4];         /* zero */
} idb_table_def;

/** Create a table. @return 0, or IDB_EEXIST / ESCHEMA / EARG / EREADONLY / EBUSY / EIO */
int idb_table_create(idb *db, const idb_table_def *def);

/** Add a column with a default; existing rows are not rewritten. */
int idb_column_add(idb *db, const char *table, const idb_col_def *col);

/** Create a secondary index over the named columns (built from a scan in one write transaction).
 *  unique: a second row with the same non-NULL values is IDB_EEXIST (NULLs never conflict).
 *  Index names are unique in the store. @return 0, IDB_EEXIST (name, or duplicates under
 *  unique: no index is made), IDB_ENOTFOUND, IDB_ESCHEMA, IDB_EARG or IDB_EBUSY */
int idb_index_create(idb *db, const char *table, const char *name, const char *const *cols,
                     int ncols, int unique);

/* ---- transactions (spec §8, §9) ---- */
enum { IDB_READ = 1, IDB_WRITE = 2 };

/** IDB_READ: a snapshot at the latest seq. IDB_WRITE: takes LOCK (lock_timeout_ms), catches up. */
int idb_begin(idb *db, int mode, idb_txn **out);

/** Write: one log write + the sync level, *seq = the commit seq (may be NULL). Read: release. */
int idb_commit(idb_txn *t, uint64_t *seq);

/** Discard the transaction (nothing written). NULL is a no-op. */
void idb_rollback(idb_txn *t);

/* ---- savepoints (spec v2 §23.6): marks in a write transaction's undo log ----
 * A row call that fails (any < 0 return) changes nothing: it takes back its own writes, index
 * entries and ids. Savepoints nest; an iterator open across a rollback may see either state. */
/** Open a savepoint; *sp = its depth (1 = the outermost open one). @return 0, IDB_EARG,
 *  IDB_EREADONLY (a read transaction) or IDB_ENOMEM */
int idb_savepoint(idb_txn *t, int *sp);
/** Take back every change since savepoint sp opened (rows, index entries, ids, schema). sp
 *  stays open; the savepoints opened after it are closed. @return 0 or IDB_EARG */
int idb_savepoint_rollback(idb_txn *t, int sp);
/** Close savepoint sp and every one opened after it, keeping their changes. @return 0 or
 *  IDB_EARG */
int idb_savepoint_release(idb_txn *t, int sp);

/* ---- rows ---- */
/** Read the row with primary key key (nkey values) into row[0..ncols) (ncols <= the table's
 *  columns; key columns first). A write transaction sees its own writes. @return 0 or
 *  IDB_ENOTFOUND */
int idb_get(idb_txn *t, const char *table, const idb_val *key, idb_val *row, int ncols);
/** Insert or replace the row: row[0..ncols), key columns first, ncols >= nkey; columns past
 *  ncols take their defaults. On an IDB_KEY_AUTO table a key above the id counter moves it. */
int idb_put(idb_txn *t, const char *table, const idb_val *row, int ncols);
/** Insert the row; IDB_EEXIST if the key is present. */
int idb_put_new(idb_txn *t, const char *table, const idb_val *row, int ncols);
/** Set n non-key columns (indexes cols[]) of the row with key key. @return 0 or IDB_ENOTFOUND */
int idb_update(idb_txn *t, const char *table, const idb_val *key, const int *cols,
               const idb_val *vals, int n);
/** Append bytes to a non-key text/blob column (streaming text, spec §8.3); a NULL value becomes
 *  the bytes. @return 0, IDB_ENOTFOUND or IDB_ETYPE */
int idb_append(idb_txn *t, const char *table, const idb_val *key, int col, const void *p,
               size_t len);
/** Delete the row. @return 1 deleted, 0 none, or < 0 */
int idb_delete(idb_txn *t, const char *table, const idb_val *key);
/** Next id of an IDB_KEY_AUTO table: strictly increasing, never reused once committed (a rolled
 *  back id may come again, as with SQLite's AUTOINCREMENT). */
int idb_next_id(idb_txn *t, const char *table, int64_t *id);

/* ---- scans ---- */
enum {
    IDB_RANGE_REVERSE = 1u << 0,  /* highest key first */
    IDB_RANGE_PREFIX = 1u << 1    /* lo is a key prefix (nlo leading columns); hi unused */
};

typedef struct {
    const char *table;            /* table name */
    const char *index;            /* NULL = the primary key; else a secondary index of table */
    const idb_val *lo;            /* NULL = unbounded; nlo leading key columns, inclusive */
    int nlo;
    const idb_val *hi;            /* NULL = unbounded; nhi leading key columns, exclusive */
    int nhi;
    uint32_t flags;               /* IDB_RANGE_* */
    uint64_t limit;               /* 0 = no limit */
    void *reserved[2];            /* zero */
} idb_range;

/** Scan a table (primary key order) or one of its indexes (index columns, then the primary key;
 *  each entry yields its base row). The iterator reads t's snapshot (a write transaction: with
 *  its own writes) and must be freed before t ends. @return 0, IDB_EARG, IDB_ENOTFOUND (table
 *  or index), IDB_ETYPE (a bound of the wrong type) or IDB_ENOMEM */
int idb_scan(idb_txn *t, const idb_range *r, idb_iter **out);
/** Next row into row[0..ncols). @return 1 row, 0 end, < 0 error */
int idb_iter_next(idb_iter *it, idb_val *row, int ncols);
/** Free the iterator. NULL is a no-op. */
void idb_iter_free(idb_iter *it);
/** Count the rows of a range. */
int idb_count(idb_txn *t, const idb_range *r, uint64_t *n);

/* ---- whole store ---- */
/** Consistent copy of the store into dst_dir (which must not exist): the store as of the last
 *  transaction this handle has read, while writers go on. No transaction of db may be open.
 *  @return 0, IDB_EEXIST (dst_dir exists), IDB_EBUSY, IDB_EARG or IDB_EIO / ENOSPC */
int idb_snapshot_copy(idb *db, const char *dst_dir);

enum { IDB_CHECK_DEEP = 1u << 0 }; /* decode every block (default: hashes and structure) */

/** Check the store in dir (opened read-only): the manifest, every named file's hash, every row
 *  block; IDB_CHECK_DEEP also every row, index entry and blob extent and the blob live bytes.
 *  report (may be NULL) gets lines ending "result: ok" or "result: <IDB_E name>: <what>".
 *  @return 0, or the first failure's code (IDB_ECORRUPT, IDB_ENOTFOUND, IDB_EARG, ...) */
int idb_check(const char *dir, int flags, char *report, size_t cap);

/** "IDB_OK", an IDB_E* name ("IDB_EBUSY"), IngotTS's text for an ITS code, or "IDB_UNKNOWN".
 *  Never NULL. */
const char *idb_error_name(int code);

#ifdef __cplusplus
}
#endif

#endif /* INGOTDB_H */
