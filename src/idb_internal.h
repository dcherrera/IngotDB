/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_internal.h
 * @brief The open store (struct idb) and transaction (struct idb_txn), shared by idb_db.c (open,
 *        recovery, close) and idb_txn.c (transactions and row calls).
 *
 * @status Multi-process: LOCK per write transaction, refresh and catch-up at every idb_begin,
 *         the manifest names the logs (spec §7.3, §9.2, §12).
 * @issues None
 * @todo None
 *
 * Locks, in the order they are taken: the writer slot (wmu/wcv, writer_busy) serializes write
 * transactions on the handle; LOCK (a flock) serializes them across handles and processes; rmu
 * guards the store view (manifest, CURRENT pin, log slots, log_fd/log_end) and is held while a
 * refresh reads new frames or a commit applies its own; rw guards mem, schema, last_seq and the
 * id counters (readers share it per lookup, applying takes it exclusively). Memtable records
 * never move or go away while the store is open, so pointers read under rw stay valid after it
 * is released.
 */
#ifndef IDB_INTERNAL_H
#define IDB_INTERNAL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "idb_io.h"
#include "idb_lock.h"
#include "idb_log.h"
#include "idb_manifest.h"
#include "idb_mem.h"
#include "idb_schema.h"
#include "ingotdb.h"

#define IDB_LOG_NAME "log/000001.log"      /* the first log of every store */
#define IDB_DEFAULT_LOCK_MS 5000
#define IDB_LOG_FREEZE_BYTES (4u << 20)     /* the active log is frozen past this (spec §7.4) */

typedef struct {
    uint64_t table_id;
    int64_t last; /* last id handed out (or the largest explicit key put) */
} idb_counter;

typedef struct {
    idb_counter *v;
    int n;
    int cap;
} idb_counters;

/* One log the manifest names, as this handle has read it. */
typedef struct {
    uint64_t number;
    uint64_t first_seq;
    int frozen;
    int fd;           /* -1 until opened; closed once a frozen log is read to its end */
    uint64_t end;     /* bytes read: just past the last whole transaction (0 = not opened) */
    int done;         /* frozen and read to its end */
} idb_log_slot;

struct idb {
    const struct idb_io *io;
    char *dir;
    uint32_t flags;
    int sync;
    int lock_timeout_ms;
    uint8_t store_id[IDB_STORE_ID_LEN];
    int lock_fd[IDB_LOCK_COUNT]; /* LOCK, SEAL, COMPACT (writable handles; else -1) */
    int have_lock;         /* LOCK is held (a write transaction is open) */
    uint64_t log_limit;    /* freeze the active log past this many bytes */

    pthread_mutex_t rmu;   /* guards the fields down to rw */
    idb_manifest man;      /* the live manifest as last loaded */
    int cur_fd;            /* CURRENT, kept open to pin its inode (idb_manifest_load) */
    idb_io_stat_t cur_st;
    idb_log_slot *logs;
    int nlogs;
    int log_fd;            /* the active log */
    uint64_t log_end;      /* where the next transaction is written (= its slot's end) */

    pthread_rwlock_t rw;   /* guards mem, schema, last_seq, counters */
    idb_mem *mem;
    idb_schema *schema;    /* current; older versions chained behind it */
    uint64_t last_seq;     /* seq of the newest commit, 0 = none */
    idb_counters counters;

    pthread_mutex_t wmu;
    pthread_cond_t wcv;
    int writer_busy;
    int failed;            /* the error that failed the handle for writes, or 0 */
};

struct idb_txn {
    idb *db;
    int mode;
    uint64_t snap;               /* the snapshot seq */
    const idb_schema *schema;    /* the schema at the snapshot */
    idb_arena scratch;           /* values handed back by idb_get; reset per get */
    idb_arena work;              /* temporaries of the write calls; reset per call */
    /* write transactions */
    idb_mem *overlay;            /* pending versions, all with seq snap + 1 */
    uint64_t nwrites;
    idb_counters counters;       /* ids changed by this transaction */
    idb_schema *new_schema;      /* a schema change (idb_table_create, idb_column_add) */
    idb_buf kbuf, vbuf;          /* encoding temporaries */
    const idb_mem_rec **apps;    /* append versions found by a lookup */
    int napps, capapps;
};

/* idb_db.c */
int64_t *idb_counter_find(idb_counters *c, uint64_t table_id);
int idb_counter_set(idb_counters *c, uint64_t table_id, int64_t last);
/** Wall clock in microseconds since the epoch. */
uint64_t idb_wall_us(void);
/** Take / release the handle's writer slot (waits up to lock_timeout_ms; IDB_EBUSY). */
int idb_writer_acquire(idb *db);
void idb_writer_release(idb *db);
/** Apply one committed transaction's frames to the store's state (replay and commit). The
 *  caller holds rw exclusively. */
int idb_apply_txn(idb *db, const idb_log_txn *txn);

/* idb_db.c */
/** "<dir>/log/<number, 6+ digits>.log" into out. @return 0 or IDB_EARG */
int idb_log_path(char *out, size_t cap, const char *dir, uint64_t number);

/* idb_refresh.c */
/** Bring the handle up to the store's latest commit (spec §9.2): reload the manifest when
 *  CURRENT changed, read the frames the logs gained. writer = the caller holds LOCK, so a torn
 *  tail of the active log is cut. Takes rmu. @return 0 or IDB_E* */
int idb_refresh(idb *db, int writer);
/** After a commit's frames are durable at [off, off + len) of the active log: apply them unless
 *  a refresh already did, then freeze the log if it passed log_limit. The caller holds LOCK. A
 *  failed freeze fails the handle for writes but not the commit. @return 0 or the apply error */
int idb_refresh_committed(idb *db, const idb_log_txn *txn, uint64_t off, uint64_t len);
/** Close every log slot and the CURRENT pin (idb_close). */
void idb_refresh_close(idb *db);

/* idb_txn.c, for tests (and until the merge iterator exists): call cb for every row of table
 * visible to read transaction t, in key order. */
typedef int (*idb_row_cb)(void *arg, const idb_val *row, int ncols);
int idb_txn_rows(idb_txn *t, const char *table, idb_row_cb cb, void *arg);

#endif /* IDB_INTERNAL_H */
