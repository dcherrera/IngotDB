/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_diff.c
 * @brief Reference-model differential: random operation sequences (put, put_new, update,
 *        append, delete, next_id, get, scan, count, column add, index create, commit,
 *        rollback, savepoints and rollbacks to them, held read snapshots, reopen, seal) run
 *        against a store and against an
 *        in-memory model written independently here. Every call's result code and every read
 *        are compared, and the whole store is dumped and compared after each commit and each
 *        reopen. Logs freeze every few KiB, so reads span the memtable and many segments.
 *
 * @status Active. Seeds 1-2 seal by hand at random points (deterministic); seeds 3-4 leave it
 *         to the background seal thread, with lock_timeout_ms < 0 (no wait, as the SQL
 *         differential runs) and a second writable handle whose own seal and compaction
 *         threads are kicked after every commit: no write may fail on either handle's upkeep
 *         (spec §12, maintenance holds). Replay a failure: test_idb_diff --seed S [--txns N]
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>
#include <stdlib.h>

#include "idb_internal.h"
#include "test_idb_dump.h"
#include "test_rng.h"

#define MAXCOLS 8
#define MAXROWS 512
#define NTABLES 3

/* ---- the model ---- */

typedef struct {
    int type;
    int64_t i;
    double r;
    uint8_t *p; /* owned */
    size_t len;
} mval;

typedef struct {
    mval c[MAXCOLS];
} mrow;

typedef struct {
    const char *name;
    int exists;
    int nkey, ncols, autokey;
    int types[MAXCOLS];
    int notnull[MAXCOLS];
    mval dflt[MAXCOLS];
    mrow *rows[MAXROWS];
    int nrows;
    int64_t counter;
    /* one secondary index (spec §5): a(v, n), unique c(val) */
    const char *idx_name;
    int idx_on, idx_unique, nidx_cols;
    int idx_cols[2];
} mtable;

typedef struct {
    mtable t[NTABLES];
} model;

static void mval_free(mval *v)
{
    free(v->p);
    memset(v, 0, sizeof(*v));
}

static void mval_set(mval *d, const idb_val *s)
{
    mval_free(d);
    d->type = s->type;
    d->i = s->i;
    d->r = s->r;
    if (s->type == IDB_TEXT || s->type == IDB_BLOB) {
        d->p = malloc(s->len ? s->len : 1);
        memcpy(d->p, s->len ? s->p : "", s->len);
        d->len = s->len;
    }
}

static idb_val as_val(const mval *m)
{
    idb_val v = {.type = m->type, .i = m->i, .r = m->r, .p = m->p ? m->p : (const void *)"",
                 .len = m->len};
    return v;
}

static void model_free(model *m)
{
    for (int t = 0; t < NTABLES; t++) {
        for (int r = 0; r < m->t[t].nrows; r++) {
            for (int c = 0; c < MAXCOLS; c++)
                mval_free(&m->t[t].rows[r]->c[c]);
            free(m->t[t].rows[r]);
        }
        for (int c = 0; c < MAXCOLS; c++)
            mval_free(&m->t[t].dflt[c]);
    }
    memset(m, 0, sizeof(*m));
}

static void model_copy(model *d, const model *s)
{
    *d = *s;
    for (int t = 0; t < NTABLES; t++) {
        for (int c = 0; c < MAXCOLS; c++) {
            idb_val v = as_val(&s->t[t].dflt[c]);

            memset(&d->t[t].dflt[c], 0, sizeof(mval));
            mval_set(&d->t[t].dflt[c], &v);
        }
        for (int r = 0; r < s->t[t].nrows; r++) {
            d->t[t].rows[r] = calloc(1, sizeof(mrow));
            for (int c = 0; c < MAXCOLS; c++) {
                idb_val v = as_val(&s->t[t].rows[r]->c[c]);

                mval_set(&d->t[t].rows[r]->c[c], &v);
            }
        }
    }
}

/* The model's own value order: NULL first, numbers by value, bytes by memcmp then length. */
static int mcmp(const mval *a, const mval *b)
{
    size_t n;
    int c;

    if (a->type == IDB_NULL || b->type == IDB_NULL)
        return (b->type == IDB_NULL) - (a->type == IDB_NULL);
    if (a->type == IDB_INT)
        return a->i < b->i ? -1 : a->i > b->i;
    if (a->type == IDB_REAL)
        return a->r < b->r ? -1 : a->r > b->r;
    n = a->len < b->len ? a->len : b->len;
    c = n ? memcmp(a->p, b->p, n) : 0;
    return c ? c : a->len < b->len ? -1 : a->len > b->len;
}

static int key_cmp(const mtable *t, const mval *a, const mval *b)
{
    for (int c = 0; c < t->nkey; c++) {
        int k = mcmp(&a[c], &b[c]);

        if (k)
            return k;
    }
    return 0;
}

/* Index of the row with this key, or -(insertion point) - 1. */
static int find_row(const mtable *t, const mval *key)
{
    int lo = 0, hi = t->nrows;

    while (lo < hi) {
        int mid = (lo + hi) / 2, c = key_cmp(t, t->rows[mid]->c, key);

        if (c == 0)
            return mid;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return -lo - 1;
}

static void model_put(mtable *t, const mval *row)
{
    int at = find_row(t, row);
    mrow *r;

    if (at < 0) {
        at = -at - 1;
        memmove(&t->rows[at + 1], &t->rows[at], (size_t)(t->nrows - at) * sizeof(mrow *));
        t->rows[at] = calloc(1, sizeof(mrow));
        t->nrows++;
    }
    r = t->rows[at];
    for (int c = 0; c < t->ncols; c++) {
        idb_val v = as_val(&row[c]);

        mval_set(&r->c[c], &v);
    }
    if (t->autokey && row[0].type == IDB_INT && row[0].i > t->counter)
        t->counter = row[0].i;
}

static void model_delete(mtable *t, int at)
{
    for (int c = 0; c < MAXCOLS; c++)
        mval_free(&t->rows[at]->c[c]);
    free(t->rows[at]);
    memmove(&t->rows[at], &t->rows[at + 1], (size_t)(t->nrows - at - 1) * sizeof(mrow *));
    t->nrows--;
}

static void model_dump(const model *m, idb_buf *out)
{
    char line[48];

    out->len = 0;
    for (int ti = 0; ti < NTABLES; ti++) {
        const mtable *t = &m->t[ti];

        idb_buf_put(out, t->name, strlen(t->name));
        idb_buf_put_u8(out, '\n');
        if (!t->exists) {
            idb_buf_put(out, "-\n", 2);
            continue;
        }
        for (int r = 0; r < t->nrows; r++) {
            for (int c = 0; c < t->ncols; c++) {
                idb_val v = as_val(&t->rows[r]->c[c]);

                dump_val(out, &v);
            }
            idb_buf_put_u8(out, '\n');
        }
        idb_buf_put(out, line,
                    (size_t)snprintf(line, sizeof line, "next_id %lld\n", (long long)t->counter));
    }
}

/* ---- the run ---- */

typedef struct {
    idb *db;
    char dir[600];
    model m;        /* committed state */
    model pend;     /* the open write transaction's state */
    test_rng r;
    uint64_t seed;
    long op;
    int bad;
    int manual_seal;
    long scans, idx_scans, scan_rows, unique_refused, savepoints, sp_rollbacks;
    uint64_t log_limit;
    size_t cache;
    long seals;
    long compactions;
    idb *peer;      /* background seeds: a second writable handle that only seals and compacts */
    long peer_seals, peer_compactions;
    test_rng cr; /* compaction points (hand seeds), apart from the workload's stream */
    idb_buf a, b;   /* dumps */
    uint8_t bytes[4][64];
} run;

static run R;

#define EXPECT(got, want, what)                                                               \
    do {                                                                                      \
        long long g_ = (long long)(got), w_ = (long long)(want);                              \
        if (g_ != w_ && R.bad++ < 5)                                                          \
            fprintf(stderr, "seed %llu op %ld: %s: got %lld want %lld\n",                     \
                    (unsigned long long)R.seed, R.op, what, g_, w_);                          \
    } while (0)

static const char *KTEXT[] = {"", "a", "b", "zz"};

static void setup_model(model *m)
{
    mtable *a = &m->t[0], *b = &m->t[1], *c = &m->t[2];

    memset(m, 0, sizeof(*m));
    *a = (mtable){.name = "a", .exists = 1, .nkey = 2, .ncols = 6,
                  .types = {IDB_TEXT, IDB_INT, IDB_TEXT, IDB_INT, IDB_REAL, IDB_BLOB}};
    a->notnull[0] = a->notnull[3] = 1;
    a->dflt[3] = (mval){.type = IDB_INT};
    a->idx_name = "a_vn";
    a->nidx_cols = 2;
    a->idx_cols[0] = 2;
    a->idx_cols[1] = 3;
    *b = (mtable){.name = "b", .exists = 1, .nkey = 1, .ncols = 2, .autokey = 1,
                  .types = {IDB_INT, IDB_TEXT}};
    *c = (mtable){.name = "c", .exists = 0, .nkey = 1, .ncols = 2, .types = {IDB_BLOB, IDB_INT},
                  .idx_name = "c_val", .idx_unique = 1, .nidx_cols = 1, .idx_cols = {1}};
}

/* Another row (key != row's) has row's indexed values in t's unique index, none NULL. */
static int unique_clash(const mtable *t, const mval *row)
{
    if (!t->idx_on || !t->idx_unique)
        return 0;
    for (int i = 0; i < t->nidx_cols; i++) {
        if (row[t->idx_cols[i]].type == IDB_NULL)
            return 0;
    }
    for (int r = 0; r < t->nrows; r++) {
        int same = key_cmp(t, t->rows[r]->c, row) != 0;

        for (int i = 0; same && i < t->nidx_cols; i++)
            same = mcmp(&t->rows[r]->c[t->idx_cols[i]], &row[t->idx_cols[i]]) == 0;
        if (same)
            return 1;
    }
    return 0;
}

static void create_tables(idb *db)
{
    static const idb_col_def A[] = {
        {.name = "k1", .type = IDB_TEXT, .flags = IDB_COL_NOT_NULL},
        {.name = "k2", .type = IDB_INT},
        {.name = "v", .type = IDB_TEXT},
        {.name = "n", .type = IDB_INT, .flags = IDB_COL_NOT_NULL, .dflt = {.type = IDB_INT}},
        {.name = "r", .type = IDB_REAL},
        {.name = "blob", .type = IDB_BLOB}};
    static const idb_col_def B[] = {{.name = "id", .type = IDB_INT}, {.name = "body", .type = IDB_TEXT}};
    /* small inline limits: many values (indexed text, appended text) live in blob extents */
    idb_table_def a = {.name = "a", .cols = A, .ncols = 6, .nkey = 2, .blob_inline_max = 4};
    idb_table_def b = {.name = "b", .cols = B, .ncols = 2, .nkey = 1, .flags = IDB_KEY_AUTO,
                       .blob_inline_max = 8};

    EXPECT(idb_table_create(db, &a), 0, "create a");
    EXPECT(idb_table_create(db, &b), 0, "create b");
}

/* Compaction at test scale: 2-3 level-0 segments, ~4 KiB level-1 segments, small
 * dictionaries, level 1 or 2 by seed. */
static void small_compaction(idb *db)
{
    db->ccfg.l0_trigger = 2 + (int)(R.seed % 2);
    db->ccfg.l1_seg_bytes = 4096;
    db->ccfg.block = 4096;
    db->ccfg.level = R.seed % 2 ? 1 : 2;
    db->ccfg.dict_min = 8192;
    db->ccfg.dict_bytes = 2048;
}

static idb *reopen(void)
{
    /* the background seeds never wait for LOCK: only another writer may make them EBUSY */
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE, .cache_bytes = R.cache,
                  .lock_timeout_ms = R.manual_seal ? 0 : -1};
    idb *db = NULL;

    if (R.db)
        R.compactions += (long)R.db->compactions * !R.manual_seal; /* the thread's */
    idb_close(R.db);
    EXPECT(idb_open(R.dir, &o, &db, NULL, 0), 0, "open");
    R.db = db;
    if (db) {
        db->log_limit = R.log_limit;
        small_compaction(db);
    }
    return db;
}

/* The peer's threads look for frozen logs and due compactions (after each commit). */
static void kick_peer(void)
{
    if (!R.peer)
        return;
    idb_seal_kick(R.peer);
    idb_compact_kick(R.peer);
}

/* Compact now (the hand-sealed seeds): due, or forced. */
static void compact_now(int force)
{
    int rc = idb_compact_step(R.db, force);

    EXPECT(rc < 0 ? rc : 0, 0, "compact");
    R.compactions += rc == 1;
}

/* Seal every frozen log now (the hand-sealed seeds). */
static void seal_now(void)
{
    int rc;

    while ((rc = idb_seal_step(R.db)) == 1)
        R.seals++;
    EXPECT(rc, 0, "seal");
}

static void compare_all(const model *m, const char *when)
{
    static const char *const names[] = {"a", "b", "c"};

    EXPECT(dump_store(R.db, names, NTABLES, &R.a), 0, "dump");
    model_dump(m, &R.b);
    if (R.a.len != R.b.len || memcmp(R.a.p, R.b.p, R.a.len) != 0) {
        EXPECT(1, 0, when);
        if (R.bad <= 2)
            fprintf(stderr, "store:\n%.*s\nmodel:\n%.*s\n", (int)R.a.len, (const char *)R.a.p,
                    (int)R.b.len, (const char *)R.b.p);
    }
}

/* A random value for column c of table t (always the right type unless wrong_type). */
static idb_val gen_val(const mtable *t, int c, int slot, int wrong_type)
{
    static const double REALS[] = {0.0, -0.0, 1.5, -2.25, 1e300};
    idb_val v = {.type = t->types[c]};
    size_t n;

    if (wrong_type) {
        v.type = t->types[c] == IDB_INT ? IDB_TEXT : IDB_INT;
        v.p = "";
        return v;
    }
    if (!t->notnull[c] && rng_below(&R.r, 6) == 0)
        return (idb_val){.type = IDB_NULL};
    switch (v.type) {
    case IDB_INT:
        v.i = rng_below(&R.r, 3) ? (int64_t)rng_below(&R.r, 5) - 1 : (int64_t)rng_next(&R.r);
        break;
    case IDB_REAL:
        v.r = REALS[rng_below(&R.r, 5)];
        break;
    default:
        if (c < t->nkey && v.type == IDB_TEXT) {
            v.p = KTEXT[rng_below(&R.r, 4)];
            v.len = strlen(v.p);
            break;
        }
        n = rng_below(&R.r, c < t->nkey ? 3 : 12);
        for (size_t i = 0; i < n; i++)
            R.bytes[slot][i] = (uint8_t)("\0\1az\xff"[rng_below(&R.r, 5)]);
        v.p = R.bytes[slot];
        v.len = n;
        break;
    }
    return v;
}

/* A key for table t: small domains so keys repeat. */
static void gen_key(const mtable *t, idb_val *key)
{
    for (int c = 0; c < t->nkey; c++) {
        key[c] = gen_val(t, c, c, 0);
        if (key[c].type == IDB_INT && !t->autokey)
            key[c].i = (int64_t)rng_below(&R.r, 3) - 1;
        else if (key[c].type == IDB_INT)
            key[c].i = 1 + (int64_t)rng_below(&R.r, (uint64_t)t->counter + 3);
    }
}

static void to_mvals(const mtable *t, const idb_val *row, int n, mval *out)
{
    memset(out, 0, sizeof(mval) * MAXCOLS);
    for (int c = 0; c < t->ncols; c++) {
        idb_val v = c < n ? row[c] : as_val(&t->dflt[c]);

        mval_set(&out[c], &v);
    }
}

static void free_mvals(mval *v)
{
    for (int c = 0; c < MAXCOLS; c++)
        mval_free(&v[c]);
}

static int row_same(const mtable *t, const idb_val *got, const mval *want, int n)
{
    for (int c = 0; c < n; c++) {
        mval g = {0};

        mval_set(&g, &got[c]);
        if (g.type != want[c].type || mcmp(&g, &want[c]) != 0 ||
            (g.type == IDB_REAL && memcmp(&g.r, &want[c].r, sizeof g.r) != 0)) {
            mval_free(&g);
            return 0;
        }
        mval_free(&g);
    }
    (void)t;
    return 1;
}

/* get on txn tx against model m. */
static void op_get(idb_txn *tx, const model *m, int ti)
{
    const mtable *t = &m->t[ti];
    idb_val key[2], row[MAXCOLS];
    mval mk[MAXCOLS] = {{0}};
    int at, rc;

    if (!t->exists)
        return;
    gen_key(t, key);
    to_mvals(t, key, t->nkey, mk);
    at = find_row(t, mk);
    rc = idb_get(tx, t->name, key, row, t->ncols);
    EXPECT(rc, at >= 0 ? 0 : IDB_ENOTFOUND, "get");
    if (rc == 0 && at >= 0 && !row_same(t, row, t->rows[at]->c, t->ncols))
        EXPECT(1, 0, "get row");
    free_mvals(mk);
}

/* put or put_new of a random row (sometimes short, sometimes with a type error). */
static void op_put(idb_txn *tx, int ti, int must_new)
{
    mtable *t = &R.pend.t[ti];
    idb_val row[MAXCOLS];
    mval mr[MAXCOLS];
    int n = t->ncols, bad_col = -1, want, at;

    if (!t->exists)
        return;
    gen_key(t, row);
    for (int c = t->nkey; c < t->ncols; c++)
        row[c] = gen_val(t, c, c < 4 ? c : 3, 0);
    if (rng_below(&R.r, 4) == 0)
        n = t->nkey + (int)rng_below(&R.r, (uint64_t)(t->ncols - t->nkey + 1));
    if (rng_below(&R.r, 20) == 0 && n > t->nkey) {
        bad_col = t->nkey + (int)rng_below(&R.r, (uint64_t)(n - t->nkey));
        row[bad_col] = gen_val(t, bad_col, 0, 1);
    }
    to_mvals(t, row, n, mr);
    at = find_row(t, mr);
    want = bad_col >= 0 ? IDB_ETYPE : must_new && at >= 0 ? IDB_EEXIST : 0;
    for (int c = 0; c < t->ncols && want == 0; c++) {
        if (mr[c].type == IDB_NULL && t->notnull[c])
            want = IDB_ETYPE;
    }
    if (want == 0 && unique_clash(t, mr)) {
        want = IDB_EEXIST;
        R.unique_refused++;
    }
    EXPECT(must_new ? idb_put_new(tx, t->name, row, n) : idb_put(tx, t->name, row, n), want,
           must_new ? "put_new" : "put");
    if (want == 0)
        model_put(t, mr);
    free_mvals(mr);
}

static void op_update(idb_txn *tx, int ti)
{
    mtable *t = &R.pend.t[ti];
    idb_val key[2], vals[2];
    int cols[2], n = 1 + (int)rng_below(&R.r, 2), at, clash = 0;
    mval mk[MAXCOLS];

    if (!t->exists || t->ncols == t->nkey)
        return;
    gen_key(t, key);
    for (int i = 0; i < n; i++) {
        cols[i] = t->nkey + (int)rng_below(&R.r, (uint64_t)(t->ncols - t->nkey));
        vals[i] = gen_val(t, cols[i], 2 + i, 0);
    }
    if (n == 2 && cols[0] == cols[1])
        n = 1;
    to_mvals(t, key, t->nkey, mk);
    at = find_row(t, mk);
    if (at >= 0) { /* the updated row, to check the unique index */
        idb_val full[MAXCOLS];

        for (int c = 0; c < t->ncols; c++)
            full[c] = as_val(&t->rows[at]->c[c]);
        for (int i = 0; i < n; i++)
            full[cols[i]] = vals[i];
        free_mvals(mk);
        to_mvals(t, full, t->ncols, mk);
        clash = unique_clash(t, mk);
        R.unique_refused += clash;
    }
    EXPECT(idb_update(tx, t->name, key, cols, vals, n),
           at < 0 ? IDB_ENOTFOUND : clash ? IDB_EEXIST : 0, "update");
    for (int i = 0; at >= 0 && !clash && i < n; i++)
        mval_set(&t->rows[at]->c[cols[i]], &vals[i]);
    free_mvals(mk);
}

static void op_append(idb_txn *tx, int ti)
{
    mtable *t = &R.pend.t[ti];
    idb_val key[2];
    mval mk[MAXCOLS], *cell;
    int col, at, want;
    size_t len = rng_below(&R.r, 6);
    const char *suffix = "\0+ab\xff";

    if (!t->exists || t->ncols == t->nkey)
        return;
    gen_key(t, key);
    col = t->nkey + (int)rng_below(&R.r, (uint64_t)(t->ncols - t->nkey));
    to_mvals(t, key, t->nkey, mk);
    at = find_row(t, mk);
    want = t->types[col] != IDB_TEXT && t->types[col] != IDB_BLOB ? IDB_ETYPE
           : at < 0 ? IDB_ENOTFOUND : 0;
    EXPECT(idb_append(tx, t->name, key, col, suffix, len), want, "append");
    if (want == 0 && len) {
        cell = &t->rows[at]->c[col];
        cell->p = realloc(cell->p, cell->len + len);
        memcpy(cell->p + cell->len, suffix, len);
        cell->len += len;
        cell->type = t->types[col];
    }
    free_mvals(mk);
}

static void op_delete(idb_txn *tx, int ti)
{
    mtable *t = &R.pend.t[ti];
    idb_val key[2];
    mval mk[MAXCOLS];
    int at;

    if (!t->exists)
        return;
    gen_key(t, key);
    to_mvals(t, key, t->nkey, mk);
    at = find_row(t, mk);
    EXPECT(idb_delete(tx, t->name, key), at >= 0 ? 1 : 0, "delete");
    if (at >= 0)
        model_delete(t, at);
    free_mvals(mk);
}

static void op_next_id(idb_txn *tx)
{
    mtable *t = &R.pend.t[1];
    int64_t id = 0;
    idb_val row[2] = {{.type = IDB_INT}, {.type = IDB_TEXT, .p = "n", .len = 1}};
    mval mr[MAXCOLS];

    EXPECT(idb_next_id(tx, "b", &id), 0, "next_id");
    EXPECT(id, t->counter + 1, "next_id value");
    t->counter++;
    if (rng_below(&R.r, 2)) {
        row[0].i = id;
        EXPECT(idb_put_new(tx, "b", row, 2), 0, "put_new id");
        to_mvals(t, row, 2, mr);
        model_put(t, mr);
        free_mvals(mr);
    }
}

#include "test_idb_diff_scan.h"

/* Savepoints (spec v2 §23.6): the model keeps a copy of the pending state per open savepoint. */
#define MAXSP 4
static model sp_model[MAXSP];
static int nsp;

static void sp_drop_to(int depth)
{
    while (nsp > depth)
        model_free(&sp_model[--nsp]);
}

static void op_savepoint(idb_txn *tx)
{
    int sp = 0, k;

    if (nsp < MAXSP && rng_below(&R.r, 2) == 0) {
        EXPECT(idb_savepoint(tx, &sp), 0, "savepoint");
        EXPECT(sp, nsp + 1, "savepoint depth");
        model_copy(&sp_model[nsp++], &R.pend);
        R.savepoints++;
        return;
    }
    if (nsp == 0)
        return;
    k = 1 + (int)rng_below(&R.r, (uint64_t)nsp);
    if (rng_below(&R.r, 2) == 0) { /* back to savepoint k, which stays open */
        EXPECT(idb_savepoint_rollback(tx, k), 0, "savepoint rollback");
        sp_drop_to(k);
        model_free(&R.pend);
        model_copy(&R.pend, &sp_model[k - 1]);
        R.sp_rollbacks++;
    } else {
        EXPECT(idb_savepoint_release(tx, k), 0, "savepoint release");
        sp_drop_to(k - 1);
    }
    EXPECT(idb_savepoint_rollback(tx, nsp + 1), IDB_EARG, "closed savepoint");
}

static void write_txn(void)
{
    idb_txn *tx;
    int nops = 1 + (int)rng_below(&R.r, 8);

    if (idb_begin(R.db, IDB_WRITE, &tx) != 0) {
        EXPECT(1, 0, "begin write");
        return;
    }
    model_copy(&R.pend, &R.m);
    for (int i = 0; i < nops; i++, R.op++) {
        int ti = (int)rng_below(&R.r, NTABLES);

        switch (rng_below(&R.r, 12)) {
        case 10:
        case 11:
            op_savepoint(tx);
            break;
        case 0:
        case 1:
            op_put(tx, ti, 0);
            break;
        case 2:
            op_put(tx, ti, 1);
            break;
        case 3:
            op_update(tx, ti);
            break;
        case 4:
            op_append(tx, ti);
            break;
        case 5:
            op_delete(tx, ti);
            break;
        case 6:
            op_next_id(tx);
            break;
        case 7:
            op_scan(tx, &R.pend, ti); /* the overlay merged with the store */
            break;
        default:
            op_get(tx, &R.pend, ti); /* reads its own writes */
            break;
        }
    }
    sp_drop_to(0);
    if (rng_below(&R.r, 5) == 0) {
        idb_rollback(tx);
        model_free(&R.pend);
        return;
    }
    EXPECT(idb_commit(tx, NULL), 0, "commit");
    model_free(&R.m);
    R.m = R.pend;
    memset(&R.pend, 0, sizeof R.pend);
    kick_peer();
    if (R.manual_seal && rng_below(&R.r, 4) == 0)
        seal_now();
    if (R.manual_seal && rng_below(&R.cr, 6) == 0) /* its own stream: the workload stays */
        compact_now(rng_below(&R.cr, 4) == 0);
    compare_all(&R.m, "after commit");
}

/* Create t's index; a unique index over duplicate values is IDB_EEXIST (and not created). */
static void index_step(mtable *t)
{
    const char *cols[2];
    int dup = 0;

    for (int i = 0; i < t->nidx_cols; i++)
        cols[i] = t->idx_cols[i] == 1 ? "val" : t->idx_cols[i] == 2 ? "v" : "n";
    t->idx_on = 1;
    for (int r = 0; t->idx_unique && r < t->nrows && !dup; r++)
        dup = unique_clash(t, t->rows[r]->c);
    t->idx_on = !dup;
    EXPECT(idb_index_create(R.db, t->name, t->idx_name, cols, t->nidx_cols, t->idx_unique),
           dup ? IDB_EEXIST : 0, "index_create");
}

/* Between transactions: add a column to "a", create "c", or create an index. */
static void schema_step(void)
{
    static const char *NAMES[] = {"x6", "x7"};
    mtable *a = &R.m.t[0], *c = &R.m.t[2];
    uint64_t pick = rng_below(&R.r, 3);

    if (pick == 0 && !a->idx_on) {
        index_step(a);
    } else if (pick == 1 && c->exists && !c->idx_on) {
        index_step(c);
    } else if (!c->exists && rng_below(&R.r, 2)) {
        static const idb_col_def C[] = {{.name = "key", .type = IDB_BLOB}, {.name = "val", .type = IDB_INT}};
        idb_table_def def = {.name = "c", .cols = C, .ncols = 2, .nkey = 1};

        EXPECT(idb_table_create(R.db, &def), 0, "create c");
        c->exists = 1;
    } else if (a->ncols < MAXCOLS) {
        int type = IDB_INT + (int)rng_below(&R.r, 4);
        idb_val d = rng_below(&R.r, 2) ? gen_val(&(mtable){.types = {type}, .notnull = {1}}, 0, 0, 0)
                                       : (idb_val){.type = IDB_NULL};
        idb_col_def col = {.name = NAMES[a->ncols - 6], .type = type, .dflt = d};

        EXPECT(idb_column_add(R.db, "a", &col), 0, "column_add");
        a->types[a->ncols] = type;
        mval_set(&a->dflt[a->ncols], &d);
        for (int r = 0; r < a->nrows; r++)
            mval_set(&a->rows[r]->c[a->ncols], &d);
        a->ncols++;
    }
    compare_all(&R.m, "after schema change");
}

static void one_seed(uint64_t seed, long ntxn, const char *base)
{
    idb_txn *held = NULL;
    model held_m = {0};
    int held_left = 0;

    memset(&R, 0, sizeof R);
    R.seed = seed;
    R.r.s = seed;
    R.cr.s = seed * 7919 + 1;
    R.manual_seal = seed % 4 == 1 || seed % 4 == 2;
    idb_seal_default = !R.manual_seal;
    idb_compact_default = !R.manual_seal;
    R.log_limit = 1024 + rng_below(&R.r, 4096); /* a freeze every few transactions */
    R.cache = rng_below(&R.r, 2) ? 1 : 0;       /* 1 byte: every block read is a decode */
    snprintf(R.dir, sizeof R.dir, "%s/s%llu.idb", base, (unsigned long long)seed);
    setup_model(&R.m);
    if (!reopen())
        return;
    create_tables(R.db);
    if (!R.manual_seal) {
        idb_opts po = {.sync = IDB_SYNC_NONE, .lock_timeout_ms = -1};

        EXPECT(idb_open(R.dir, &po, &R.peer, NULL, 0), 0, "open peer");
        if (R.peer)
            small_compaction(R.peer);
    }
    for (long i = 0; i < ntxn && R.bad == 0; i++) {
        uint64_t pick = rng_below(&R.r, 100);

        if (pick < 2)
            schema_step();
        else if (pick < 4 && !held) {
            EXPECT(idb_begin(R.db, IDB_READ, &held), 0, "begin read");
            model_copy(&held_m, &R.m);
            held_left = 1 + (int)rng_below(&R.r, 20);
        } else if (pick < 5) {
            if (held) { /* the store cannot close under an open snapshot */
                idb_rollback(held);
                held = NULL;
                model_free(&held_m);
            }
            reopen();
            compare_all(&R.m, "after reopen");
        } else {
            write_txn();
        }
        if (held && --held_left == 0) {
            for (int g = 0; g < 20; g++, R.op++) {
                if (g % 4 == 3)
                    op_scan(held, &held_m, (int)rng_below(&R.r, NTABLES));
                else
                    op_get(held, &held_m, (int)rng_below(&R.r, NTABLES));
            }
            idb_rollback(held);
            held = NULL;
            model_free(&held_m);
        }
    }
    if (held) {
        idb_rollback(held);
        model_free(&held_m);
    }
    reopen();
    compare_all(&R.m, "final reopen");
    for (int s = 0; s < 40; s++, R.op++) { /* scans of the reopened store */
        idb_txn *t = NULL;

        EXPECT(idb_begin(R.db, IDB_READ, &t), 0, "begin read");
        if (t)
            op_scan(t, &R.m, (int)rng_below(&R.r, NTABLES));
        idb_rollback(t);
    }
    if (R.peer) {
        R.peer_seals = (long)R.peer->seals;
        R.peer_compactions = (long)R.peer->compactions;
        CHECK_EQ_INT(R.peer->seal_error, 0);
        CHECK_EQ_INT(R.peer->compact_error, 0);
        idb_close(R.peer); /* joins its threads */
        R.peer = NULL;
    }
    if (R.manual_seal)
        seal_now();
    compact_now(1); /* the reads below run on level 1 only */
    compare_all(&R.m, "after the last compaction");
    if (R.db) {
        char report[4096];
        int rc;

        R.compactions += (long)R.db->compactions * !R.manual_seal;
        rc = idb_check(R.dir, IDB_CHECK_DEEP, report, sizeof report);
        if (rc)
            fprintf(stderr, "seed %llu: idb_check:\n%s", (unsigned long long)seed, report);
        CHECK_EQ_INT(rc, 0);
    }
    printf("diff: seed %llu, %ld txns, %ld ops, rows a=%d b=%d c=%d, %s seals, %d segments, "
           "%ld scans (%ld index, %ld rows), %ld unique refusals, %ld savepoints (%ld rolled "
           "back to), %ld compactions (peer: %ld seals, %ld compactions), %d mismatches\n",
           (unsigned long long)seed, ntxn, R.op, R.m.t[0].nrows, R.m.t[1].nrows, R.m.t[2].nrows,
           R.manual_seal ? "hand" : "background", R.db ? R.db->man.nsegs : -1, R.scans,
           R.idx_scans, R.scan_rows, R.unique_refused, R.savepoints, R.sp_rollbacks,
           R.compactions, R.peer_seals, R.peer_compactions, R.bad);
    CHECK_EQ_INT(R.bad, 0);
    CHECK(R.sp_rollbacks > 0);
    CHECK(R.db && R.db->man.nsegs > 0); /* the reads above spanned segments */
    idb_close(R.db);
    model_free(&R.m);
    idb_buf_free(&R.a);
    idb_buf_free(&R.b);
}

IDB_TEST_MAIN("test_idb_diff")
{
    const char *base = idb_test_dir("test_idb_diff");
    uint64_t seed = idb_test_arg_u64("--seed", 0);
    long ntxn = (long)idb_test_arg_u64("--txns", 1500);

    if (seed) {
        one_seed(seed, ntxn, base);
        return 0;
    }
    for (uint64_t s = 1; s <= 4; s++)
        one_seed(s, ntxn, base);
    return 0;
}
