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
 * transactions on the handle; LOCK (a flock) serializes them across handles and processes (a
 * seal or compaction install takes MAINT before it, so writers wait for it, idb_lock.h); rmu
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
#include "idb_blob.h"
#include "idb_buf.h"
#include "idb_cache.h"
#include "idb_dict.h"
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
struct idb_blob_src;

typedef struct idb_view {
    atomic_int refs;
    idb_mem *mem;          /* versions with seq >= base_seq (the logs) */
    idb_seg **segs;        /* versions below base_seq: level 0 newest first, then level 1 */
    int nsegs;
    int nl0;               /* segs[0..nl0) are level 0 */
    uint64_t base_seq;     /* the manifest checkpoint's next_seq */
    idb_blobshard **blobs; /* every blob shard a version in this view may name, by number;
                              the store's current view gains commit shards (under rw) */
    int nblobs, capblobs;
    idb_dict **dicts;      /* the manifest's dictionaries */
    int ndicts;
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

/* Compaction settings (spec §10, D-M2, D-M6); idb_compact_cfg_default() gives the spec's. */
typedef struct {
    int l0_trigger;            /* compact when level 0 has this many segments ... */
    uint64_t l0_bytes;         /* ... or this many bytes */
    uint64_t l1_seg_bytes;     /* cut level-1 outputs at this many row bytes */
    uint32_t block;            /* level-1 block target */
    int level;                 /* level-1 encode level */
    uint64_t dict_min;         /* a table gets a dictionary from this many row bytes */
    size_t dict_bytes;         /* dictionary size */
    int blob_dead_pct;         /* rewrite blob shards over this share dead */
} idb_compact_cfg;

/* What one compaction did (tests, ingotdb compact). */
typedef struct {
    int inputs, outputs;       /* segments */
    uint64_t kept, dropped;    /* versions written / dropped (shadowed) */
    uint64_t tombs;            /* tombstones dropped (every older version was an input) */
    int dicts_new;             /* dictionaries made */
    int blobs_rewritten, blobs_dropped;
    int full;                  /* every segment was an input */
    uint64_t leftovers;        /* unnamed files deleted */
} idb_compact_stats;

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
    int lock_fd[IDB_LOCK_COUNT]; /* LOCK, SEAL, COMPACT, MAINT (writable handles; else -1) */
    int have_lock;         /* LOCK is held (a write transaction is open) */
    int have_maint;        /* ... as a maintenance hold (MAINT held too) */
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
    int slot_maint;        /* the slot's holder is a seal or compaction install */
    int prio_waiting;      /* seal and compaction installs waiting for the slot */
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

    /* compaction (idb_compact.c): one background thread per writable handle, on demand */
    pthread_mutex_t cmu;   /* guards the thread fields below */
    pthread_cond_t ccv;
    pthread_mutex_t compactmu; /* held by the one thread of this handle compacting */
    pthread_t compact_thread;
    int compact_started, compact_stop, compact_pending;
    int compact_auto;      /* 1 = an installed seal wakes the thread when the trigger is met */
    int compact_error;     /* the last background compaction's error, or 0 */
    uint64_t compactions;  /* compactions this handle installed */
    idb_compact_cfg ccfg;  /* trigger and output sizes (tests make them small) */
    int compact_no_rewrite; /* the last blob rewrite was abandoned: merge without one next */
    idb_compact_stats clast; /* what the last installed compaction did */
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
    idb_blob_writer *blobw;      /* this transaction's blob shard (blob/b-<snap + 1>), or NULL */
};

/* idb_db.c */
int64_t *idb_counter_find(idb_counters *c, uint64_t table_id);
int idb_counter_set(idb_counters *c, uint64_t table_id, int64_t last);
/** Wall clock in microseconds since the epoch. */
uint64_t idb_wall_us(void);
/** Take / release the handle's writer slot (waits up to lock_timeout_ms; IDB_EBUSY). prio =
 *  a seal or compaction install: it goes ahead of writers waiting for the slot, and writers
 *  wait for it (up to IDB_MAINT_GRACE_MS) whatever lock_timeout_ms is. */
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
/** Put t's id counter of table_id back as it was (existed = 0: t had not changed it; the
 *  committed one stands). Undo-logged like idb_txn_counter_set. @return 0 or IDB_ENOMEM */
int idb_txn_counter_restore(idb_txn *t, uint64_t table_id, int existed, int64_t last);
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
/** Decode key + base + appends (oldest first) into row[0..tab->ncols), bytes in a. Columns in
 *  blob extents stay refs (IDB_VAL_EXTENT) unless appends extend them: those are loaded
 *  through bs (NULL: IDB_ECORRUPT). */
int idb_read_row(const idb_stable *tab, const uint8_t *key, size_t klen, const idb_resolved *r,
                 idb_val *row, idb_arena *a, const struct idb_blob_src *bs);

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

/* idb_extent.c: blob extents in the store (spec §7.6) */
/** Where a read finds blob shards: the view's, and a write transaction's own unsealed one. */
typedef struct idb_blob_src {
    idb *db;
    const idb_view *view;
    idb_blob_writer *pending;  /* may be NULL */
} idb_blob_src;

static inline idb_blob_src idb_txn_blob_src(idb_txn *t)
{
    idb_blob_src s = {t->db, t->view, t->blobw};

    return s;
}

/** The shard numbered n in view v, or NULL. Caller holds db->rw (the store's current view gains
 *  shards) or v is no longer current. */
idb_blobshard *idb_view_blob(const idb_view *v, uint64_t n);
/** Add shard s to v (a reference is taken), keeping the order. Caller holds rw exclusively. */
int idb_view_add_blob(idb_view *v, idb_blobshard *s);
/** Load v (IDB_VAL_EXTENT) into a plain value with its bytes in a. Plain values pass. */
int idb_blob_load(const idb_blob_src *bs, idb_val *v, idb_arena *a);
/** idb_blob_load on row[0..n). */
int idb_blob_load_row(const idb_blob_src *bs, idb_val *row, int n, idb_arena *a);
/** Move text/blob values of row (tab->ncols values) over tab's inline limit into blob extents
 *  written by *w (created as shard `number` on first need); their refs (bytes in a) replace
 *  them. Extent refs already in row stay. @return 0 or IDB_E* */
int idb_blob_externalize(idb *db, idb_blob_writer **w, uint64_t number, const idb_stable *tab,
                         idb_val *row, idb_arena *a);
/** Open every blob shard the frames of txn name that db's current view lacks (before the
 *  transaction is applied). Caller holds rw exclusively. @return 0 or IDB_ECORRUPT / EIO /
 *  ENOMEM */
int idb_apply_open_blobs(idb *db, const idb_log_txn *txn);
/** The blobs and dictionaries of the view of manifest m (reusing old's open ones). */
int idb_view_build_blobs(idb *db, const idb_manifest *m, const idb_view *old, idb_view *v);

/** A blob shard joining the manifest: its frames' bytes (live comes from the deltas). */
typedef struct {
    uint64_t shard;
    uint64_t bytes;
} idb_bnew;
/** Apply live-byte changes d to m's blob shards and add adds[]: an entry whose live reaches 0
 *  leaves (its number goes to *drop, unlinked once m is installed); live below 0 or above bytes
 *  is IDB_ECORRUPT. Entries stay in number order. */
int idb_manifest_blobs(idb_manifest *m, const idb_bdeltas *d, const idb_bnew *adds, int nadds,
                       uint64_t **drop, int *ndrop);
/** Unlink blob shards numbers[0..n) (after the manifest that dropped them is installed). */
void idb_unlink_blobs(const idb *db, const uint64_t *numbers, int n);

/* idb_compact.c (spec §10) */
idb_compact_cfg idb_compact_cfg_default(void);
/** compact_auto of every handle opened from now on (tests that compact by hand set 0). */
extern int idb_compact_default;
/** Tests only: called after the outputs are written, before the install (NULL in production). */
extern void (*idb_compact_test_hook)(idb *db);
/** 1 when manifest m meets the trigger of cfg. */
int idb_compact_due(const idb_manifest *m, const idb_compact_cfg *cfg);
/** One compaction if COMPACT is free and the trigger is met (force: run even below it).
 *  @return 1 installed one, 0 nothing to do, < 0 an error */
int idb_compact_step(idb *db, int force);
/** Delete the files of seg/, blob/, dict/ and log/ that no manifest names and nothing can name
 *  again (spec §11 recovery step 4): leftovers of crashed seals, commits and compactions.
 *  Caller holds COMPACT. @return the number deleted */
uint64_t idb_cleanup_leftovers(idb *db);
/** Wake (starting it if needed) the handle's background compaction thread. */
void idb_compact_kick(idb *db);
/** Stop and join the compaction thread (idb_close). */
void idb_compact_stop(idb *db);

#endif /* IDB_INTERNAL_H */
