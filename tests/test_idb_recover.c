/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_recover.c
 * @brief Log recovery at every truncation point of a real store's log: a workload of puts,
 *        updates, appends, deletes, next_ids, a column add and a table create is recorded
 *        (whole-store dump after each commit); then the log is cut at every byte and reopened.
 *        Each reopen must show exactly the state after the last whole commit, the writer must
 *        cut the torn tail, a read-only open must not, and the store must take new writes.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>
#include <stdlib.h>

#include "idb_internal.h"
#include "test_idb_dump.h"
#include "test_rng.h"

#define NTXN 40

static const char *const TABLES[] = {"kv", "msg", "late"};
static const idb_col_def KV[] = {
    {.name = "k", .type = IDB_TEXT}, {.name = "v", .type = IDB_TEXT}, {.name = "n", .type = IDB_INT}};
static const idb_col_def MSG[] = {{.name = "id", .type = IDB_INT}, {.name = "body", .type = IDB_TEXT}};
static const idb_col_def EXTRA = {.name = "extra", .type = IDB_BLOB,
                                  .dflt = {.type = IDB_BLOB, .p = "\0d", .len = 2}};

typedef struct {
    idb_buf dump;
    uint64_t end;
} snap;

static snap SNAP[NTXN + 1];
static int NSNAP;

static idb *open_at(const char *dir, uint32_t flags)
{
    idb_opts o = {.flags = flags, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    return idb_open(dir, &o, &db, NULL, 0) == 0 ? db : NULL;
}

static void record(idb *db)
{
    snap *s = &SNAP[NSNAP++];

    CHECK_EQ_INT(dump_store(db, TABLES, 3, &s->dump), 0);
    s->end = db->log_end;
}

/* One random data transaction. */
static int data_txn(idb *db, test_rng *r)
{
    char k[2] = {(char)('a' + rng_below(r, 6)), 0};
    idb_val key = {.type = IDB_TEXT, .p = k, .len = 1};
    idb_val row[4] = {key, {.type = IDB_TEXT, .p = "val", .len = 3}, {.type = IDB_INT, .i = 0}};
    int cols[1] = {2};
    idb_txn *t;
    int64_t id;
    int rc = idb_begin(db, IDB_WRITE, &t);

    for (int op = 0, n = 1 + (int)rng_below(r, 4); rc >= 0 && op < n; op++) {
        row[2].i = (int64_t)rng_next(r);
        switch (rng_below(r, 6)) {
        case 0:
            rc = idb_put(t, "kv", row, 3);
            break;
        case 1:
            rc = idb_update(t, "kv", &key, cols, &row[2], 1);
            break;
        case 2:
            rc = idb_append(t, "kv", &key, 1, "+x", 2);
            break;
        case 3:
            rc = idb_delete(t, "kv", &key);
            break;
        default:
            rc = idb_next_id(t, "msg", &id);
            if (rc == 0) {
                idb_val m[2] = {{.type = IDB_INT, .i = id}, {.type = IDB_TEXT, .p = k, .len = 1}};

                rc = idb_put(t, "msg", m, 2);
            }
            break;
        }
        if (rc == IDB_ENOTFOUND)
            rc = 0;
    }
    if (rc < 0) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

static void workload(const char *dir)
{
    idb *db = open_at(dir, IDB_OPEN_CREATE);
    idb_table_def kv = {.name = "kv", .cols = KV, .ncols = 3, .nkey = 1};
    idb_table_def msg = {.name = "msg", .cols = MSG, .ncols = 2, .nkey = 1, .flags = IDB_KEY_AUTO};
    idb_table_def late = {.name = "late", .cols = MSG, .ncols = 2, .nkey = 1};
    test_rng r = {5};

    CHECK(db != NULL);
    if (!db)
        return;
    record(db);
    CHECK_EQ_INT(idb_table_create(db, &kv), 0);
    record(db);
    CHECK_EQ_INT(idb_table_create(db, &msg), 0);
    record(db);
    while (NSNAP <= NTXN) {
        int rc = NSNAP == 12 ? idb_column_add(db, "kv", &EXTRA)
                 : NSNAP == 25 ? idb_table_create(db, &late) : data_txn(db, &r);

        CHECK_EQ_INT(rc, 0);
        if (SNAP[NSNAP - 1].end != db->log_end)
            record(db);
    }
    idb_close(db);
}

static int write_file(const char *path, const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(p, 1, n, f) == n;

    if (f)
        fclose(f);
    return ok ? 0 : -1;
}

static uint8_t *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *p = NULL;
    long len;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    p = malloc(len > 0 ? (size_t)len : 1);
    if (p && fread(p, 1, (size_t)len, f) != (size_t)len) {
        free(p);
        p = NULL;
    }
    fclose(f);
    *n = (size_t)len;
    return p;
}

/* Reopen at cut n; @return the number of failed expectations. */
static int check_cut(const char *cut_dir, const char *log_path, const uint8_t *log, size_t n,
                     idb_buf *tmp)
{
    int k = 0, bad = 0, ro = n % 5 == 0;
    idb *db;
    size_t size = 0;
    uint8_t *after;

    while (k + 1 < NSNAP && SNAP[k + 1].end <= n)
        k++;
    if (write_file(log_path, log, n) != 0)
        return 1;
    db = open_at(cut_dir, ro ? IDB_OPEN_READONLY : 0);
    if (n < IDB_LOG_HDR_SIZE)
        return db ? (idb_close(db), 1) : 0; /* a cut header is corruption */
    if (!db)
        return 1;
    bad += dump_store(db, TABLES, 3, tmp) != 0;
    bad += tmp->len != SNAP[k].dump.len || memcmp(tmp->p, SNAP[k].dump.p, tmp->len) != 0;
    bad += db->log_end != SNAP[k].end;
    if (!ro && n % 3 == 0) { /* the store takes a new write after recovery */
        idb_txn *t;
        idb_val row[2] = {{.type = IDB_INT, .i = 424242}, {.type = IDB_TEXT, .p = "z", .len = 1}};

        if (k >= 2 && idb_begin(db, IDB_WRITE, &t) == 0) {
            bad += idb_put(t, "msg", row, 2) != 0;
            bad += idb_commit(t, NULL) != 0;
        }
    }
    idb_close(db);
    after = read_file(log_path, &size);
    bad += !after;
    /* the writer cut the torn tail (then maybe appended); a reader left the file alone */
    if (after && ro)
        bad += size != n;
    else if (after)
        bad += size < SNAP[k].end || memcmp(after, log, SNAP[k].end) != 0 ||
               (n % 3 != 0 && size != SNAP[k].end);
    free(after);
    return bad;
}

IDB_TEST_MAIN("test_idb_recover")
{
    const char *base = idb_test_dir("test_idb_recover");
    char dir[600], cut_dir[600], path[700], log_path[700];
    uint8_t *log, *store;
    size_t nlog = 0, nstore = 0;
    idb_buf tmp = {0};
    int bad = 0;

    snprintf(dir, sizeof dir, "%s/src.idb", base);
    snprintf(cut_dir, sizeof cut_dir, "%s/cut.idb", base);
    workload(dir);
    CHECK_EQ_INT(NSNAP, NTXN + 1);
    snprintf(path, sizeof path, "%s/%s", dir, IDB_LOG_NAME);
    log = read_file(path, &nlog);
    snprintf(path, sizeof path, "%s/STORE", dir);
    store = read_file(path, &nstore);
    CHECK(log && store && nlog == SNAP[NSNAP - 1].end);
    if (!log || !store)
        return 1;
    mkdir(cut_dir, 0700);
    snprintf(path, sizeof path, "%s/log", cut_dir);
    mkdir(path, 0700);
    snprintf(path, sizeof path, "%s/STORE", cut_dir);
    CHECK_EQ_INT(write_file(path, store, nstore), 0);
    /* the workload never freezes its log, so MANIFEST-000001 still names it */
    for (int i = 0; i < 2; i++) {
        static const char *const names[2] = {"CURRENT", "MANIFEST-000001"};
        uint8_t *f;
        size_t nf = 0;

        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        f = read_file(path, &nf);
        CHECK(f != NULL);
        snprintf(path, sizeof path, "%s/%s", cut_dir, names[i]);
        CHECK_EQ_INT(f ? write_file(path, f, nf) : -1, 0);
        free(f);
    }
    snprintf(log_path, sizeof log_path, "%s/%s", cut_dir, IDB_LOG_NAME);
    for (size_t n = 0; n <= nlog; n++) {
        int b = check_cut(cut_dir, log_path, log, n, &tmp);

        if (b && bad < 5)
            fprintf(stderr, "cut at %zu of %zu: %d failed expectations\n", n, nlog, b);
        bad += b;
    }
    printf("recover: %d commits, %zu-byte log, %zu cuts\n", NSNAP - 1, nlog, nlog + 1);
    CHECK_EQ_INT(bad, 0);
    for (int i = 0; i < NSNAP; i++)
        idb_buf_free(&SNAP[i].dump);
    idb_buf_free(&tmp);
    free(log);
    free(store);
    return 0;
}
