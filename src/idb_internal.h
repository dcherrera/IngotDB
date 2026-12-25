/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_internal.h
 * @brief The open store (struct idb) and transaction (struct idb_txn), shared by idb_db.c (open,
 *        recovery, close) and idb_txn.c (transactions and row calls).
 *
 * @status One log per store (log/000001.log), named by convention until the manifest exists;
 *         a writable handle holds LOCK for its whole life, so one writer handle per store.
 * @issues None
 * @todo
 *   - [ ] Multi-process: LOCK per write transaction, refresh and catch-up (spec §9.2, §12)
 *   - [ ] Manifest + CURRENT replace the fixed log name (spec §7.3)
 *
 * Locks: wmu/wcv serialize write transactions on the handle (writer_busy). The rwlock guards
 * mem, schema, last_seq and the id counters: readers share it for each lookup, a commit takes
 * it exclusively to apply. Memtable records never move or go away while the store is open, so
 * pointers read under the lock stay valid after it is released.
 */
#ifndef IDB_INTERNAL_H
#define IDB_INTERNAL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "idb_io.h"
#include "idb_log.h"
#include "idb_mem.h"
#include "idb_schema.h"
#include "ingotdb.h"

#define IDB_LOG_NAME "log/000001.log"
#define IDB_DEFAULT_LOCK_MS 5000

typedef struct {
    uint64_t table_id;
    int64_t last; /* last id handed out (or the largest explicit key put) */
} idb_counter;

typedef struct {
    idb_counter *v;
    int n;
    int cap;
} idb_counters;

struct idb {
    const struct idb_io *io;
    char *dir;
    uint32_t flags;
    int sync;
    int lock_timeout_ms;
    uint8_t store_id[IDB_STORE_ID_LEN];
    int log_fd;
    int lock_fd;           /* LOCK, held exclusively by a writable handle (-1 read-only) */
    uint64_t log_end;      /* where the next transaction is written */
    idb_log_header log_hdr;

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

/* idb_txn.c, for tests (and until the merge iterator exists): call cb for every row of table
 * visible to read transaction t, in key order. */
typedef int (*idb_row_cb)(void *arg, const idb_val *row, int ncols);
int idb_txn_rows(idb_txn *t, const char *table, idb_row_cb cb, void *arg);

#endif /* IDB_INTERNAL_H */
