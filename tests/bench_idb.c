/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file bench_idb.c
 * @brief The spec §17 targets on synthetic history-shaped rows (session text + seq key, ~1 KB
 *        of word text, 5,500 rows, ~5.5 MB logical, all sealed into segments): point gets with
 *        the block cache warm and cold (every get decodes its 16 KiB block), a warm full scan,
 *        a 1-row IDB_SYNC_NONE commit, and opening a store whose active log holds 4 MiB.
 *        Not part of make test: `make bench` (one run; the Mac is shared, timings move ±30%).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "idb_internal.h"
#include "test_rng.h"

#define NROWS 5500
#define NSESS 50

static char DIR[600];
static test_rng R = {20261225};

static const idb_col_def COLS[] = {
    {.name = "session", .type = IDB_TEXT},
    {.name = "seq", .type = IDB_INT},
    {.name = "role", .type = IDB_TEXT},
    {.name = "text", .type = IDB_TEXT},
};

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ~1 KB of words from a 400-word vocabulary (compresses about as transcript text does). */
static size_t gen_text(char *out, size_t cap)
{
    static char vocab[400][12];
    static int init;
    size_t n = 0, want = 600 + rng_below(&R, 900);

    if (!init) {
        for (int w = 0; w < 400; w++) {
            int len = 2 + (int)rng_below(&R, 9);

            for (int i = 0; i < len; i++)
                vocab[w][i] = (char)('a' + rng_below(&R, 26));
            vocab[w][len] = '\0';
        }
        init = 1;
    }
    while (n + 13 < cap && n < want) {
        const char *w = vocab[rng_below(&R, 20) ? rng_below(&R, 60) : rng_below(&R, 400)];

        n += (size_t)snprintf(out + n, cap - n, "%s ", w);
    }
    return n;
}

static idb *open_db(size_t cache)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE, .cache_bytes = cache};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    return db;
}

static void sess_name(char *out, int s)
{
    snprintf(out, 32, "session-%04d-abcdef", s);
}

static uint64_t load(idb *db)
{
    idb_table_def def = {.name = "entries", .cols = COLS, .ncols = 4, .nkey = 2};
    char text[2048], sess[32];
    uint64_t logical = 0;
    idb_txn *t = NULL;

    db->log_limit = 256u << 10;
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    for (int i = 0; i < NROWS; i++) {
        size_t n = gen_text(text, sizeof text);
        idb_val row[4];

        sess_name(sess, i % NSESS);
        row[0] = (idb_val){.type = IDB_TEXT, .p = sess, .len = strlen(sess)};
        row[1] = (idb_val){.type = IDB_INT, .i = i / NSESS};
        row[2] = (idb_val){.type = IDB_TEXT, .p = "assistant", .len = 9};
        row[3] = (idb_val){.type = IDB_TEXT, .p = text, .len = n};
        if (i % 50 == 0)
            CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "entries", row, 4), 0);
        if (i % 50 == 49)
            CHECK_EQ_INT(idb_commit(t, NULL), 0);
        logical += strlen(sess) + 8 + 9 + n;
    }
    db->log_limit = 1;
    {
        idb_val row[4] = {{.type = IDB_TEXT, .p = "zz", .len = 2}, {.type = IDB_INT},
                          {.type = IDB_NULL}, {.type = IDB_NULL}};

        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "entries", row, 4), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0); /* freezes the last log */
    }
    while (idb_seal_step(db) == 1)
        ;
    return logical;
}

/* Mean µs of n random point gets (all columns). */
static double point_gets(idb *db, int n)
{
    char sess[32];
    idb_txn *t;
    idb_val key[2], row[4];
    double t0;
    int bad = 0;

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    t0 = now_s();
    for (int i = 0; i < n; i++) {
        int r = (int)rng_below(&R, NROWS);

        sess_name(sess, r % NSESS);
        key[0] = (idb_val){.type = IDB_TEXT, .p = sess, .len = strlen(sess)};
        key[1] = (idb_val){.type = IDB_INT, .i = r / NSESS};
        bad += idb_get(t, "entries", key, row, 4) != 0;
    }
    t0 = now_s() - t0;
    CHECK_EQ_INT(bad, 0);
    idb_rollback(t);
    return t0 * 1e6 / n;
}

/* Best of 5 full scans: logical MB/s. */
static double scan_mbs(idb *db, uint64_t logical)
{
    double best = 1e9;

    for (int rep = 0; rep < 5; rep++) {
        idb_txn *t;
        idb_iter *it;
        idb_val row[4];
        idb_range r = {.table = "entries"};
        double t0;
        int n = 0;

        CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
        t0 = now_s();
        CHECK_EQ_INT(idb_scan(t, &r, &it), 0);
        while (idb_iter_next(it, row, 4) == 1)
            n++;
        idb_iter_free(it);
        t0 = now_s() - t0;
        idb_rollback(t);
        CHECK_EQ_INT(n, NROWS + 1);
        if (t0 < best)
            best = t0;
    }
    return (double)logical / best / 1e6;
}

static double commits(idb *db, int n)
{
    double t0 = now_s();

    db->log_limit = 1u << 30;
    for (int i = 0; i < n; i++) {
        idb_txn *t;
        idb_val row[4] = {{.type = IDB_TEXT, .p = "bench", .len = 5}, {.type = IDB_INT, .i = i},
                          {.type = IDB_TEXT, .p = "user", .len = 4},
                          {.type = IDB_TEXT, .p = "hello", .len = 5}};

        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "entries", row, 4), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    return (now_s() - t0) * 1e6 / n;
}

/* Median ms of 5 opens of a store whose active log holds ~4 MiB of commits. */
static double open_4mib(void)
{
    char text[2048], sess[32];
    double ms[5];
    idb *db = open_db(0);
    idb_txn *t = NULL;

    if (!db)
        return -1;
    db->log_limit = 1u << 30;
    for (int i = 0; db->log_end < (4u << 20); i++) {
        idb_val row[4];
        size_t n = gen_text(text, sizeof text);

        sess_name(sess, 1000 + i % NSESS);
        row[0] = (idb_val){.type = IDB_TEXT, .p = sess, .len = strlen(sess)};
        row[1] = (idb_val){.type = IDB_INT, .i = i};
        row[2] = (idb_val){.type = IDB_TEXT, .p = "user", .len = 4};
        row[3] = (idb_val){.type = IDB_TEXT, .p = text, .len = n};
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "entries", row, 4), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    idb_close(db);
    for (int i = 0; i < 5; i++) {
        double t0 = now_s();

        db = open_db(0);
        ms[i] = (now_s() - t0) * 1e3;
        idb_close(db);
    }
    for (int i = 0; i < 5; i++) { /* sort for the median */
        for (int j = i + 1; j < 5; j++) {
            if (ms[j] < ms[i]) {
                double x = ms[i];

                ms[i] = ms[j];
                ms[j] = x;
            }
        }
    }
    return ms[2];
}

IDB_TEST_MAIN("bench_idb")
{
    idb *db;
    uint64_t logical, seg_bytes = 0;
    int nsegs;
    double warm, cold, mbs, commit, open_ms;
    idb_cache_stats cs;

    idb_seal_default = 0;
    snprintf(DIR, sizeof DIR, "%s/bench.idb", idb_test_dir("bench_idb"));
    db = open_db(0);
    if (!db)
        return 1;
    logical = load(db);
    nsegs = db->man.nsegs;
    for (int i = 0; i < nsegs; i++)
        seg_bytes += db->man.segs[i].bytes;
    idb_close(db);

    db = open_db(0); /* 8 MiB cache: warm it with one pass, then time */
    (void)point_gets(db, 20000);
    warm = point_gets(db, 20000);
    mbs = scan_mbs(db, logical);
    idb_cache_get_stats(db->cache, &cs);
    idb_close(db);
    db = open_db(1); /* every block read is a decode */
    cold = point_gets(db, 2000);
    commit = commits(db, 10000);
    idb_close(db);
    open_ms = open_4mib();

    printf("bench: %d rows, %.2f MB logical, %d segments %.2f MB (%.2fx), cache %.1f MiB held\n",
           NROWS, (double)logical / 1e6, nsegs, (double)seg_bytes / 1e6,
           (double)logical / (double)seg_bytes, (double)cs.bytes / (1 << 20));
    printf("| metric | measured | spec §17 target |\n|---|---|---|\n");
    printf("| point get, block cached | %.2f us | <= 2x SQLite PK (4.3-11.5 us) |\n", warm);
    printf("| point get, cold 16 KiB L1 block | %.1f us | <= 50 us |\n", cold);
    printf("| commit, IDB_SYNC_NONE, 1 small row | %.1f us | <= 20 us |\n", commit);
    printf("| range scan, warm | %.0f MB/s logical | >= 400 MB/s |\n", mbs);
    printf("| open + memtable rebuild, 4 MiB log | %.1f ms | <= 20 ms |\n", open_ms);
    return 0;
}
