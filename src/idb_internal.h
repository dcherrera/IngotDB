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

#include <stdatomic.h>

#include "idb_arena.h"
#include "idb_buf.h"
#include "idb_cache.h"
#include "idb_io.h"
#include "idb_lock.h"
#include "idb_log.h"
#include "idb_manifest.h"
#include "idb_mem.h"
#include "idb_schema.h"
#include "idb_seg.h"
#include "ingotdb.h"

#define IDB_LOG_NAME "log/000001.log"      /* the first log of every store */
#define IDB_DEFAULT_LOCK_MS 5000
#define IDB_LOG_FREEZE_BYTES (4u << 20)     /* the active log is frozen past this (spec §7.4) */
#define IDB_LOG_FREEZE_AGE_US (3600ull * 1000000ull) /* ... or once its first commit is 1 h old */

/*
 * What a transaction reads (spec §9.1): a memtable plus the segments, pinned together. A new
 * view replaces the store's when a manifest changes the segments or the checkpoint; the old one
 * lives on while transactions use it. Only the store's current view gets new commits.
 * Segments are newest first: their seq ranges never overlap, so the first version of a key
 * found in this order is the newest.
 */
typedef struct idb_view {
    atomic_int refs;
    idb_mem *mem;          /* versions with seq >= base_seq (the logs) */
    idb_seg **segs;        /* versions below base_seq, newest first */
    int nsegs;
    uint64_t base_seq;     /* the manifest checkpoint's next_seq */
} idb_view;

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
    uint64_t first_us; /* wall clock of its first commit (0 = none yet): the 1 h freeze */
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
    uint64_t log_age_us;   /* ... or once its first commit is this old (0 = never) */
    idb_cache *cache;      /* decoded blocks, shared by every view and thread */

    pthread_mutex_t rmu;   /* guards the fields down to rw */
    idb_manifest man;      /* the live manifest as last loaded */
    int cur_fd;            /* CURRENT, kept open to pin its inode (idb_manifest_load) */
    idb_io_stat_t cur_st;
    idb_log_slot *logs;
    int nlogs;
    int log_fd;            /* the active log */
    uint64_t log_end;      /* where the next transaction is written (= its slot's end) */

    pthread_rwlock_t rw;   /* guards view (and its mem), schema, last_seq, counters */
    idb_view *view;        /* the current view (one reference held by the store) */
    idb_schema *schema;    /* current; older versions chained behind it */
    uint64_t last_seq;     /* seq of the newest commit, 0 = none */
    idb_counters counters;

    pthread_mutex_t wmu;
    pthread_cond_t wcv;
    int writer_busy;
    int prio_waiting;      /* seal installs waiting for the slot */
    int failed;            /* the error that failed the handle for writes, or 0 */

    /* sealing (idb_seal.c): one background thread per writable handle, started on demand */
    pthread_mutex_t smu;   /* guards the thread fields below */
    pthread_cond_t scv;
    pthread_mutex_t sealmu; /* held by the one thread of this handle running idb_seal_step */
    pthread_t seal_thread;
    int seal_started, seal_stop, seal_pending;
    int seal_auto;         /* 1 = a freeze wakes the thread (default); 0 = tests call
                              idb_seal_step themselves */
    int seal_error;        /* the last background seal's error, or 0 */
    uint64_t seals;        /* logs sealed by this handle */
};

/* A write transaction's undo log (idb_undo.c, spec v2 §23.6). */
typedef struct idb_undo_ent idb_undo_ent;
typedef struct {
    idb_undo_ent *v;
    size_t n, cap;
    size_t *marks;               /* savepoints: the log's length when each was opened */
    int nmarks, capmarks;
    int calls;                   /* row calls in progress (each holds an implicit mark) */
    idb_schema **schemas;        /* every schema the transaction installed (freed at its end) */
    int nschemas, capschemas;
} idb_undo;

#define IDB_OVERLAY_CAP ((size_t)256 << 20) /* spec §23.6: past this a write is IDB_ENOMEM */

struct idb_txn {
    idb *db;
    int mode;
    uint64_t snap;               /* the snapshot seq */
    idb_view *view;              /* pinned for the transaction's life */
    const idb_schema *schema;    /* the schema the transaction sees (snapshot, or its own edit) */
    const idb_schema *snap_schema; /* the schema at the snapshot */
    idb_arena scratch;           /* values handed back by idb_get; reset per get */
    idb_arena work;              /* temporaries of the write calls; reset per call */
    /* write transactions */
    idb_mem *overlay;            /* pending versions, all with seq snap + 1 */
    idb_counters counters;       /* ids changed by this transaction */
    idb_schema *new_schema;      /* its schema change (owned by undo.schemas), or NULL */
    idb_undo undo;
    idb_buf kbuf, vbuf;          /* encoding temporaries */
    const idb_mem_rec **apps;    /* append versions found by a lookup */
    int napps, capapps;
};

/* idb_db.c */
int64_t *idb_counter_find(idb_counters *c, uint64_t table_id);
int idb_counter_set(idb_counters *c, uint64_t table_id, int64_t last);
/** Wall clock in microseconds since the epoch. */
uint64_t idb_wall_us(void);
/** Take / release the handle's writer slot (waits up to lock_timeout_ms; IDB_EBUSY). prio =
 *  a seal install: it goes ahead of writers waiting for the slot. */
int idb_writer_acquire(idb *db, int prio);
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

/* idb_txn.c */
/** Writer slot, then LOCK, then catch-up (spec §8.1 steps 1-2). prio: as idb_writer_acquire.
 *  @return 0 or IDB_E* */
int idb_write_begin(idb *db, int prio);
/** Release LOCK, then the writer slot. */
void idb_write_end(idb *db);

/* idb_undo.c: every change a write transaction makes to its overlay, ids and schema goes
 * through these, so savepoints and failed calls can take it back. */
/** The overlay cap (IDB_OVERLAY_CAP; tests lower it). */
extern size_t idb_overlay_cap;
/** Add (or replace) the overlay version of key (seq snap + 1). @return 0 or IDB_ENOMEM (also
 *  past idb_overlay_cap) */
int idb_overlay_add(idb_txn *t, const uint8_t *key, size_t klen, int kind, const void *val,
                    size_t vlen);
/** Set t's id counter of table_id. @return 0 or IDB_ENOMEM */
int idb_txn_counter_set(idb_txn *t, uint64_t table_id, int64_t last);
/** A private copy of the schema t sees, for the caller to change and then install with
 *  idb_txn_schema_set (or idb_schema_free on failure). @return 0 or IDB_ENOMEM */
int idb_txn_schema_edit(idb_txn *t, idb_schema **edit);
/** Install edit (from idb_txn_schema_edit, owned from here on) as the schema t sees and
 *  commits (gen = the snapshot's + 1). @return 0 or IDB_ENOMEM (edit is freed) */
int idb_txn_schema_set(idb_txn *t, idb_schema *edit);
/** A row call's implicit savepoint: begin returns the mark, end takes everything after it back
 *  when rc < 0 and returns rc. */
size_t idb_undo_call_begin(idb_txn *t);
int idb_undo_call_end(idb_txn *t, size_t mark, int rc);
/** Free the log and every schema the transaction installed (txn_free). */
void idb_undo_free(idb_txn *t);

/* idb_view.c */
idb_view *idb_view_new(idb_mem *mem, uint64_t base_seq);
void idb_view_ref(idb_view *v);
void idb_view_unref(idb_view *v);
/** The view of manifest m: its segments (reusing old's open ones by number), and old's memtable
 *  records with seq >= m->next_seq copied into a new memtable (old NULL: empty). Caller holds
 *  rmu (no commit is applied meanwhile). @return 0 or IDB_ECORRUPT / EIO / ENOMEM */
int idb_view_build(idb *db, const idb_manifest *m, const idb_view *old, idb_view **out);
/** The view a new transaction reads, referenced. */
idb_view *idb_view_pin(idb *db);

/* idb_read.c: versions of one key, newest first, resolved to the row a snapshot sees */
typedef struct {
    int state;                   /* 0 collecting, 1 found a put (base), 2 deleted */
    const uint8_t *base;         /* the put's row value */
    size_t nbase;
    const uint8_t **apps;        /* append records above the base, newest first */
    size_t *alens;
    int napps, capapps;
    size_t app_bytes;            /* sum of alens */
} idb_resolved;

void idb_res_reset(idb_resolved *r);
/** Add the next older version. @return 1 resolved (a put or a tombstone), 0 keep going, < 0 */
int idb_res_push(idb_resolved *r, int kind, const uint8_t *val, size_t vlen, idb_arena *a);
/** After the last version: @return 1 the row exists, 0 not, IDB_ECORRUPT (appends on nothing) */
int idb_res_end(const idb_resolved *r);
/** Look up an encoded key as t sees it: its overlay, then its view's memtable and segments.
 *  Segment bytes are copied into a. @return 1 found, 0 not, < 0 */
int idb_read_point(idb_txn *t, const uint8_t *key, size_t klen, idb_resolved *r, idb_arena *a);
/** Decode key + base + appends (oldest first) into row[0..tab->ncols), bytes in a. */
int idb_read_row(const idb_stable *tab, const uint8_t *key, size_t klen, const idb_resolved *r,
                 idb_val *row, idb_arena *a);

/* idb_iter.c */
/** Call cb for every row of table visible to t, in key order (tests and dumps). */
typedef int (*idb_row_cb)(void *arg, const idb_val *row, int ncols);
int idb_txn_rows(idb_txn *t, const char *table, idb_row_cb cb, void *arg);
/** 1 when any key in [lo, hi) is visible to t (a unique-index probe), 0 not, < 0 */
int idb_iter_any(idb_txn *t, const uint8_t *lo, size_t nlo, const uint8_t *hi, size_t nhi);
/** The smallest key above every key starting with p[0..n) into out; 0 = none (all 0xFF). */
size_t idb_key_successor(const uint8_t *p, size_t n, uint8_t *out);

/* idb_index.c */
/** Keep t's indexes of tab in step with a row change: old (NULL = no row before) to new (NULL =
 *  deleted), both full rows. Unique conflicts are IDB_EEXIST. */
int idb_index_update(idb_txn *t, const idb_stable *tab, const idb_val *old_row,
                     const idb_val *new_row);
/** Every row of tab gets its entry in its new index ix (unique conflicts: IDB_EEXIST). */
int idb_index_build(idb_txn *t, const idb_stable *tab, const idb_sidx *ix);
/** The value every index entry carries. */
extern const uint8_t idb_index_value[1];

/* idb_seal.c */
/** seal_auto of every handle opened from now on (1; tests that must see logs stay unsealed set
 *  0 before opening). */
extern int idb_seal_default;
/** Seal the oldest frozen log if SEAL is free (spec §9.3 step 2). @return 1 sealed one, 0
 *  nothing to do (no frozen log, SEAL held elsewhere, read-only handle), < 0 an error */
int idb_seal_step(idb *db);
/** Wake (starting it if needed) the handle's background seal thread. Caller may hold rmu. */
void idb_seal_kick(idb *db);
/** Stop and join the seal thread (idb_close). */
void idb_seal_stop(idb *db);

#endif /* IDB_INTERNAL_H */
