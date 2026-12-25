/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_txn.c
 * @brief Tests the store and row calls through the public API: open/create/LOCK, schema calls,
 *        each row call's results and errors, read-your-writes, snapshot isolation, next_id,
 *        appends, column defaults, reopen, the commit frame's clock and store id, sync levels,
 *        and a failed write (handle fails, earlier commits survive, the torn tail is cut).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

#include "idb_internal.h"
#include "idb_io.h"
#include "idb_log.h"

static const idb_col_def KV[] = {
    {.name = "k", .type = IDB_TEXT, .flags = IDB_COL_NOT_NULL},
    {.name = "v", .type = IDB_TEXT},
    {.name = "n", .type = IDB_INT, .flags = IDB_COL_NOT_NULL, .dflt = {.type = IDB_INT, .i = 7}},
};
static const idb_col_def MSG[] = {
    {.name = "id", .type = IDB_INT},
    {.name = "body", .type = IDB_TEXT},
    {.name = "blob", .type = IDB_BLOB},
};

#define TXT(s) ((idb_val){.type = IDB_TEXT, .p = (s), .len = sizeof(s) - 1})
#define INT(x) ((idb_val){.type = IDB_INT, .i = (x)})
#define NUL ((idb_val){.type = IDB_NULL})

static char DIR[600];

static int text_is(const idb_val *v, const char *s)
{
    return v->type == IDB_TEXT && v->len == strlen(s) && memcmp(v->p, s, v->len) == 0;
}

static idb *open_db(const char *dir, uint32_t flags, const struct idb_io *io, int sync)
{
    idb_opts o = {.flags = flags, .io = io, .sync = sync};
    idb *db = NULL;
    char err[128];
    int rc = idb_open(dir, &o, &db, err, sizeof err);

    if (rc)
        fprintf(stderr, "open %s: %s (%s)\n", dir, idb_error_name(rc), err);
    return db;
}

static void make_tables(idb *db)
{
    idb_table_def kv = {.name = "kv", .cols = KV, .ncols = 3, .nkey = 1};
    idb_table_def msg = {.name = "msg", .cols = MSG, .ncols = 3, .nkey = 1, .flags = IDB_KEY_AUTO};

    CHECK_EQ_INT(idb_table_create(db, &kv), 0);
    CHECK_EQ_INT(idb_table_create(db, &msg), 0);
    CHECK_EQ_INT(idb_table_create(db, &kv), IDB_EEXIST);
}

static void opening(void)
{
    char missing[700];
    idb *db, *db2 = NULL, *ro;
    idb_opts o = {0};

    snprintf(missing, sizeof missing, "%s/missing", DIR);
    CHECK_EQ_INT(idb_open(missing, &o, &db2, NULL, 0), IDB_ENOTFOUND);
    o.reserved[0] = &o;
    CHECK_EQ_INT(idb_open(missing, &o, &db2, NULL, 0), IDB_EARG);
    db = open_db(DIR, IDB_OPEN_CREATE, NULL, 0);
    CHECK(db != NULL);
    if (!db)
        return;
    /* LOCK is taken per write transaction, so a second writable handle opens (test_idb_lock) */
    o.reserved[0] = NULL;
    CHECK_EQ_INT(idb_open(DIR, &o, &db2, NULL, 0), 0);
    idb_close(db2);
    ro = open_db(DIR, IDB_OPEN_READONLY, NULL, 0);
    CHECK(ro != NULL);
    make_tables(db);
    idb_close(ro);
    idb_close(db);
}

static void row_calls(void)
{
    idb *db = open_db(DIR, 0, NULL, 0);
    idb_txn *t, *r;
    idb_val row[3], key = TXT("a");
    idb_val put[3] = {TXT("a"), TXT("one"), INT(1)};
    int cols[1] = {1};
    idb_val nv = TXT("uno");
    uint64_t seq = 0;

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_put(t, "kv", put, 3), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), 0); /* read-your-writes */
    CHECK(text_is(&row[0], "a") && text_is(&row[1], "one") && row[2].i == 1);
    CHECK_EQ_INT(idb_put_new(t, "kv", put, 3), IDB_EEXIST);
    CHECK_EQ_INT(idb_update(t, "kv", &key, cols, &nv, 1), 0);
    CHECK_EQ_INT(idb_append(t, "kv", &key, 1, "!", 1), 0); /* onto a row put in this txn */
    CHECK_EQ_INT(idb_get(t, "nope", &key, row, 3), IDB_ENOTFOUND);
    put[2] = TXT("x");
    CHECK_EQ_INT(idb_put(t, "kv", put, 3), IDB_ETYPE);
    put[2] = NUL;
    CHECK_EQ_INT(idb_put(t, "kv", put, 3), IDB_ETYPE); /* NOT NULL */
    CHECK_EQ_INT(idb_put(t, "kv", put, 2), 0);         /* n takes its default */
    put[0] = TXT("b");
    CHECK_EQ_INT(idb_put_new(t, "kv", put, 2), 0);
    CHECK_EQ_INT(idb_commit(t, &seq), 0);
    CHECK_EQ_INT(seq, 3); /* two schema commits came first */

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &r), 0);
    CHECK_EQ_INT(idb_get(r, "kv", &key, row, 3), 0);
    CHECK(text_is(&row[1], "one") && row[2].i == 7); /* the last put won */
    CHECK_EQ_INT(idb_put(r, "kv", put, 3), IDB_EREADONLY);
    CHECK_EQ_INT(idb_get(r, "kv", &key, row, 4), IDB_EARG);
    CHECK_EQ_INT(idb_commit(r, &seq), 0);
    CHECK_EQ_INT(seq, 3);

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    nv = TXT("ONE");
    CHECK_EQ_INT(idb_update(t, "kv", &key, cols, &nv, 1), 0);
    CHECK_EQ_INT(idb_append(t, "kv", &key, 1, "+", 1), 0);
    CHECK_EQ_INT(idb_append(t, "kv", &key, 2, "+", 1), IDB_ETYPE); /* an int column */
    CHECK_EQ_INT(idb_append(t, "kv", &key, 0, "+", 1), IDB_EARG);  /* the key */
    key = TXT("zz");
    CHECK_EQ_INT(idb_append(t, "kv", &key, 1, "+", 1), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_update(t, "kv", &key, cols, &nv, 1), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_delete(t, "kv", &key), 0);
    key = TXT("b");
    CHECK_EQ_INT(idb_delete(t, "kv", &key), 1);
    CHECK_EQ_INT(idb_delete(t, "kv", &key), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_commit(t, &seq), 0);
    CHECK_EQ_INT(seq, 4);
    idb_close(db);
}

/* Values from a get stay valid through write calls; a long transaction's temporaries do not
 * pile up. */
static void value_lifetimes(void)
{
    idb *db = open_db(DIR, 0, NULL, 0);
    idb_txn *t;
    idb_val key = TXT("a"), row[3], copy = TXT("copy");
    int cols[1] = {1};
    size_t work_after_first = 0;

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), 0);
    row[0] = copy;
    CHECK_EQ_INT(idb_put(t, "kv", row, 3), 0);
    CHECK_EQ_INT(idb_update(t, "kv", &copy, cols, &row[1], 1), 0); /* row[1] from the get */
    CHECK(text_is(&row[1], "ONE+"));
    for (int i = 0; i < 20000; i++) {
        CHECK_EQ_INT(idb_update(t, "kv", &copy, cols, &row[1], 1), 0);
        if (i == 0)
            work_after_first = t->work.bytes;
    }
    CHECK(t->work.bytes == work_after_first && t->scratch.bytes <= 16384);
    CHECK_EQ_INT(idb_get(t, "kv", &copy, row, 3), 0);
    CHECK(text_is(&row[1], "ONE+"));
    idb_rollback(t);
    idb_close(db);
}

static void snapshots_and_appends(void)
{
    idb *db = open_db(DIR, 0, NULL, 0);
    idb_txn *t, *old, *t2;
    idb_val key = TXT("a"), row[3];
    idb_opts o = {.lock_timeout_ms = -1};

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &old), 0);
    for (int i = 0; i < 5; i++) {
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_append(t, "kv", &key, 1, "ab", 2), 0);
        CHECK_EQ_INT(idb_append(t, "kv", &key, 1, "c", 1), 0); /* two pieces in one txn */
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    CHECK_EQ_INT(idb_get(old, "kv", &key, row, 2), 0);
    CHECK(text_is(&row[1], "ONE+")); /* the snapshot does not move */
    idb_rollback(old);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 2), 0);
    CHECK(text_is(&row[1], "ONE+abcabcabcabcabc"));
    idb_rollback(t);
    /* a second write txn on the handle waits, then IDB_EBUSY */
    db->lock_timeout_ms = o.lock_timeout_ms;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t2), IDB_EBUSY);
    db->lock_timeout_ms = 20;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t2), IDB_EBUSY);
    idb_rollback(t);
    idb_close(db);
    db = open_db(DIR, 0, NULL, 0); /* replay gives the same row */
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 2), 0);
    CHECK(text_is(&row[1], "ONE+abcabcabcabcabc"));
    idb_rollback(t);
    idb_close(db);
}

static void next_ids(void)
{
    idb *db = open_db(DIR, 0, NULL, 0);
    idb_txn *t;
    int64_t id = 0, prev = 0;
    idb_val row[3] = {INT(0), TXT("hello"), NUL};

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_next_id(t, "kv", &id), IDB_EARG); /* not an auto table */
    for (int i = 0; i < 3; i++) {
        CHECK_EQ_INT(idb_next_id(t, "msg", &id), 0);
        CHECK(id == prev + 1);
        prev = id;
        row[0] = INT(id);
        CHECK_EQ_INT(idb_put_new(t, "msg", row, 3), 0);
    }
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_next_id(t, "msg", &id), 0);
    CHECK_EQ_INT(id, 4);
    idb_rollback(t); /* never committed: 4 may come again */
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    row[0] = INT(100); /* an explicit key above the counter moves it */
    CHECK_EQ_INT(idb_put(t, "msg", row, 3), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    idb_close(db);
    db = open_db(DIR, 0, NULL, 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_next_id(t, "msg", &id), 0);
    CHECK_EQ_INT(id, 101);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    idb_close(db);
}

static void column_defaults(void)
{
    idb *db = open_db(DIR, 0, NULL, 0);
    idb_col_def extra = {.name = "extra", .type = IDB_REAL, .dflt = {.type = IDB_REAL, .r = 2.5}};
    idb_val key = TXT("a"), row[4];
    idb_val put[4] = {TXT("c"), NUL, INT(3), {.type = IDB_REAL, .r = -1}};
    idb_txn *t;

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_column_add(db, "kv", &extra), 0);
    CHECK_EQ_INT(idb_column_add(db, "kv", &extra), IDB_ESCHEMA);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 4), 0);
    CHECK(row[3].type == IDB_REAL && row[3].r == 2.5); /* written before the column existed */
    CHECK_EQ_INT(idb_put(t, "kv", put, 4), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    idb_close(db);
    db = open_db(DIR, 0, NULL, 0);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    key = TXT("c");
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 4), 0);
    CHECK(row[3].r == -1 && row[1].type == IDB_NULL);
    idb_rollback(t);
    idb_close(db);
}

/* ---- I/O wrappers: count syncs, or fail a write half way ---- */

typedef struct {
    struct idb_io io;
    int datasyncs, fullsyncs;
    int fail_pwrite; /* > 0: the n-th pwrite (counting down) writes half then -EIO */
} fault_io;

static fault_io FIO;

static int f_fdatasync(void *ctx, int fd)
{
    FIO.datasyncs++;
    return idb_io_posix()->fdatasync(ctx, fd);
}

static int f_full(void *ctx, int fd)
{
    FIO.fullsyncs++;
    return idb_io_posix()->full_fsync(ctx, fd);
}

static ssize_t f_pwrite(void *ctx, int fd, const void *p, size_t n, uint64_t off)
{
    if (FIO.fail_pwrite > 0 && --FIO.fail_pwrite == 0) {
        idb_io_posix()->pwrite(ctx, fd, p, n / 2, off);
        return -EIO;
    }
    return idb_io_posix()->pwrite(ctx, fd, p, n, off);
}

static const struct idb_io *fault_backend(void)
{
    FIO.io = *idb_io_posix();
    FIO.io.fdatasync = f_fdatasync;
    FIO.io.full_fsync = f_full;
    FIO.io.pwrite = f_pwrite;
    return &FIO.io;
}

static int put_one(idb *db, const char *k, uint64_t *seq)
{
    idb_txn *t;
    idb_val row[3] = {{.type = IDB_TEXT, .p = k, .len = strlen(k)}, TXT("v"), INT(1)};
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_put(t, "kv", row, 3);
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, seq);
}

static void sync_levels(void)
{
    const struct idb_io *io = fault_backend();
    int levels[3] = {IDB_SYNC_NONE, IDB_SYNC_DATA, IDB_SYNC_FULL};

    for (int i = 0; i < 3; i++) {
        idb *db = open_db(DIR, 0, io, levels[i]);
        idb_txn *t;

        CHECK(db != NULL);
        if (!db)
            return;
        FIO.datasyncs = FIO.fullsyncs = 0;
        CHECK_EQ_INT(put_one(db, "s", NULL), 0);
        CHECK_EQ_INT(put_one(db, "s", NULL), 0);
        CHECK_EQ_INT(FIO.datasyncs, levels[i] == IDB_SYNC_DATA ? 2 : 0);
        CHECK_EQ_INT(FIO.fullsyncs, levels[i] == IDB_SYNC_FULL ? 2 : 0);
        /* an empty write transaction writes and syncs nothing */
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
        CHECK_EQ_INT(FIO.datasyncs + FIO.fullsyncs, levels[i] == IDB_SYNC_NONE ? 0 : 2);
        idb_close(db);
    }
}

/* Every commit frame carries the wall clock and this store's id. */
typedef struct {
    uint64_t lo, hi;
    const uint8_t *store_id;
    int bad, n;
} commit_check;

static int check_commit(void *arg, const idb_log_txn *txn)
{
    commit_check *c = arg;

    c->n++;
    if (memcmp(txn->store_id, c->store_id, IDB_STORE_ID_LEN) != 0)
        c->bad++;
    if (c->lo && (txn->wall_us < c->lo || txn->wall_us > c->hi))
        c->bad++;
    return 0;
}

static void commit_frames(void)
{
    idb *db = open_db(DIR, 0, NULL, 0);
    uint64_t lo = idb_wall_us(), seq = 0;
    uint8_t store_id[IDB_STORE_ID_LEN];
    commit_check c = {.store_id = store_id};
    char path[700];
    FILE *f;
    uint8_t *buf;
    long n;
    idb_log_scan_result res;

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(put_one(db, "clock", &seq), 0);
    memcpy(store_id, db->store_id, sizeof store_id);
    idb_close(db);
    snprintf(path, sizeof path, "%s/%s", DIR, IDB_LOG_NAME);
    f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    CHECK(fread(buf, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    CHECK_EQ_INT(idb_log_scan(buf, (size_t)n, 1, check_commit, &c, &res), 0);
    CHECK(c.n == (int)seq && c.bad == 0);
    /* the last commit's clock is the time it was made */
    c.lo = lo;
    c.hi = idb_wall_us();
    c.n = 0;
    CHECK_EQ_INT(idb_log_scan(buf, (size_t)n, 1, check_commit, &c, &res), 0);
    CHECK(c.bad == (int)seq - 1); /* only the last one is inside [lo, hi] */
    free(buf);
}

static void failed_write(void)
{
    const struct idb_io *io = fault_backend();
    idb *db = open_db(DIR, 0, io, 0);
    idb_txn *t;
    idb_val key = TXT("before"), row[3];
    idb_io_stat_t st;
    char path[700];

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(put_one(db, "before", NULL), 0);
    FIO.fail_pwrite = 1;
    CHECK_EQ_INT(put_one(db, "lost", NULL), IDB_EIO);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), IDB_EFAILED);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0); /* reads still work */
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), 0);
    idb_rollback(t);
    idb_close(db);
    /* the half-written transaction is cut at the next writer's open */
    snprintf(path, sizeof path, "%s/%s", DIR, IDB_LOG_NAME);
    db = open_db(DIR, 0, NULL, 0);
    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_io_posix()->stat(NULL, path, &st), 0);
    CHECK(st.size == db->log_end);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), 0);
    key = TXT("lost");
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), IDB_ENOTFOUND);
    idb_rollback(t);
    CHECK_EQ_INT(put_one(db, "after", NULL), 0);
    idb_close(db);
}

static void read_only(void)
{
    idb *db = open_db(DIR, IDB_OPEN_READONLY, NULL, 0);
    idb_txn *t;
    idb_col_def c = {.name = "z", .type = IDB_INT};

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), IDB_EREADONLY);
    CHECK_EQ_INT(idb_column_add(db, "kv", &c), IDB_EREADONLY);
    idb_close(db);
}

IDB_TEST_MAIN("test_idb_txn")
{
    snprintf(DIR, sizeof DIR, "%s/store.idb", idb_test_dir("test_idb_txn"));
    opening();
    row_calls();
    value_lifetimes();
    snapshots_and_appends();
    next_ids();
    column_defaults();
    sync_levels();
    commit_frames();
    failed_write();
    read_only();
    return 0;
}
