/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_threads.c
 * @brief Threads on one handle: a writer moves money between accounts while 3 reader threads
 *        (a fixed count) sum every account in their own snapshots. Every snapshot's total must
 *        be the starting total, and each reader's snapshot seq must never go backwards. The
 *        log freezes every 4 KiB, so the handle's seal thread swaps views under the readers.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include "idb_internal.h"
#include "test_rng.h"

#define ACCOUNTS 10
#define READERS 3
#define TRANSFERS 3000
#define START 1000

static idb *DB;
static atomic_int DONE;

typedef struct {
    long snapshots;
    long bad_total;
    long seq_back;
    long errors;
} reader_result;

static int64_t balance(idb_txn *t, int a, int *rc)
{
    idb_val key = {.type = IDB_INT, .i = a}, row[2];

    *rc = idb_get(t, "acct", &key, row, 2);
    return *rc == 0 ? row[1].i : 0;
}

static void *reader(void *arg)
{
    reader_result *res = arg;
    uint64_t last = 0;

    while (!atomic_load(&DONE)) {
        idb_txn *t;
        int64_t total = 0;
        uint64_t seq = 0;
        int rc = idb_begin(DB, IDB_READ, &t);

        if (rc) {
            res->errors++;
            continue;
        }
        for (int a = 0; a < ACCOUNTS && rc == 0; a++)
            total += balance(t, a, &rc);
        res->errors += rc != 0;
        idb_commit(t, &seq);
        res->bad_total += rc == 0 && total != ACCOUNTS * START;
        res->seq_back += seq < last;
        last = seq;
        res->snapshots++;
    }
    return NULL;
}

static int transfer(test_rng *r)
{
    int from = (int)rng_below(r, ACCOUNTS), to = (int)rng_below(r, ACCOUNTS), rc;
    int cols[1] = {1};
    int64_t amount = (int64_t)rng_below(r, 50);
    idb_txn *t;
    idb_val key, v;
    int64_t bf, bt;

    rc = idb_begin(DB, IDB_WRITE, &t);
    if (rc)
        return rc;
    bf = balance(t, from, &rc);
    bt = rc == 0 ? balance(t, to, &rc) : 0;
    if (rc == 0 && from != to) {
        key = (idb_val){.type = IDB_INT, .i = from};
        v = (idb_val){.type = IDB_INT, .i = bf - amount};
        rc = idb_update(t, "acct", &key, cols, &v, 1);
        key.i = to;
        v.i = bt + amount;
        if (rc == 0)
            rc = idb_update(t, "acct", &key, cols, &v, 1);
    }
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

IDB_TEST_MAIN("test_idb_threads")
{
    static const idb_col_def cols[] = {{.name = "id", .type = IDB_INT}, {.name = "bal", .type = IDB_INT}};
    idb_table_def def = {.name = "acct", .cols = cols, .ncols = 2, .nkey = 1};
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    char dir[600];
    pthread_t th[READERS];
    reader_result res[READERS] = {{0}};
    test_rng r = {3};
    idb_txn *t;
    long failed = 0, snaps = 0;

    snprintf(dir, sizeof dir, "%s/store.idb", idb_test_dir("test_idb_threads"));
    CHECK_EQ_INT(idb_open(dir, &o, &DB, NULL, 0), 0);
    if (!DB)
        return 1;
    DB->log_limit = 4096;
    CHECK_EQ_INT(idb_table_create(DB, &def), 0);
    CHECK_EQ_INT(idb_begin(DB, IDB_WRITE, &t), 0);
    for (int a = 0; a < ACCOUNTS; a++) {
        idb_val row[2] = {{.type = IDB_INT, .i = a}, {.type = IDB_INT, .i = START}};

        CHECK_EQ_INT(idb_put(t, "acct", row, 2), 0);
    }
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    for (int i = 0; i < READERS; i++)
        CHECK_EQ_INT(pthread_create(&th[i], NULL, reader, &res[i]), 0);
    for (int i = 0; i < TRANSFERS; i++)
        failed += transfer(&r) != 0;
    atomic_store(&DONE, 1);
    for (int i = 0; i < READERS; i++) {
        pthread_join(th[i], NULL);
        CHECK_EQ_INT(res[i].bad_total, 0);
        CHECK_EQ_INT(res[i].seq_back, 0);
        CHECK_EQ_INT(res[i].errors, 0);
        snaps += res[i].snapshots;
    }
    CHECK_EQ_INT(failed, 0);
    CHECK(snaps > READERS);
    CHECK(DB->seals > 0 && DB->seal_error == 0);
    printf("threads: %d transfers, %ld reader snapshots, %llu seals\n", TRANSFERS, snaps,
           (unsigned long long)DB->seals);
    idb_close(DB);
    return 0;
}
