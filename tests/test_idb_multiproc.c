/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_multiproc.c
 * @brief Spec §14.2 suite 5: IDB_TEST_MAX_CHILDREN (4) processes write and read one store at
 *        once. Each write transaction moves money between two accounts and adds 1 to the
 *        child's counter and to the total counter; each read transaction checks its snapshot.
 *
 * @status Active. Log freezes (every ~64 KiB) and seals (each child's background seal thread)
 *         run during the test; compaction joins in Phase 5.
 * @issues None
 * @todo None
 *
 * Invariants, checked in every reader snapshot of every child:
 *   - bank transfer: the balances sum to the starting total;
 *   - the total counter equals the sum of the per-child counters (one snapshot, one commit);
 *   - a child's snapshot seq and the total counter never go backwards.
 * And at the end, by the parent: every child's counter equals the commits it was acked (no lost
 * increments, none counted twice), the total equals their sum, and logs were frozen and sealed
 * into segments during the run.
 *
 * Then the upkeep phase (spec §12, maintenance holds): child 0 alone writes, with
 * lock_timeout_ms < 0 (no wait); children 1-3 read and run seal and compaction steps on their
 * own handles, so installs of four processes race child 0's writes. Child 0 must never get
 * IDB_EBUSY: only another writer may make it fail, and there is none.
 *
 *   test_idb_multiproc                 10 s (make test)
 *   test_idb_multiproc --seconds 60    the spec's 60 s run
 *   test_idb_multiproc --seed N        replay a seed
 * Run it under a process limit: tests/run_capped.sh test_idb_multiproc.
 */
#include "test_harness.h"

#include <inttypes.h>
#include <stdint.h>

#include "idb_internal.h"
#include "test_rng.h"
#include "test_spawn.h"

#define NACCT 8
#define START 1000
#define TOTAL_KEY 100
#define CHILD_LOG_LIMIT (64u << 10) /* freeze every ~64 KiB so manifests change during the run */

static const idb_col_def ACCT[] = {{.name = "id", .type = IDB_INT}, {.name = "bal", .type = IDB_INT}};
static const idb_col_def CTR[] = {{.name = "k", .type = IDB_INT}, {.name = "n", .type = IDB_INT}};
/* blob rows: body (70 KiB, a blob extent) is a pattern of h, so any snapshot can check it */
static const idb_col_def DOC[] = {{.name = "k", .type = IDB_INT}, {.name = "h", .type = IDB_INT},
                                  {.name = "body", .type = IDB_BLOB}};
#define DOC_BYTES (70u << 10)

static void doc_body(uint8_t *p, int64_t h)
{
    for (size_t i = 0; i < DOC_BYTES; i++)
        p[i] = (uint8_t)((uint64_t)h * 2654435761u + i / 64);
}

#define INT(x) ((idb_val){.type = IDB_INT, .i = (x)})

static int get_int(idb_txn *t, const char *table, int64_t k, int64_t *v)
{
    idb_val key = INT(k), row[2];
    int rc = idb_get(t, table, &key, row, 2);

    *v = rc == 0 ? row[1].i : 0;
    return rc;
}

static int put_int(idb_txn *t, const char *table, int64_t k, int64_t v)
{
    idb_val row[2] = {INT(k), INT(v)};

    return idb_put(t, table, row, 2);
}

/* ---- the child ---- */

typedef struct {
    long acked, busy, reads, bad, errors, compactions, seals;
    int last_error;
} child_stats;

static uint8_t DOCBUF[DOC_BYTES];

/* One write transaction: a transfer plus both counters. @return idb_commit's code */
static int child_write(idb *db, int me, test_rng *rng)
{
    int a = (int)(rng_next(rng) % NACCT), b = (int)(rng_next(rng) % (NACCT - 1));
    int64_t amt = (int64_t)(rng_next(rng) % 50), ba, bb, mine, total;
    idb_txn *t;
    int rc;

    b += b >= a;
    rc = idb_begin(db, IDB_WRITE, &t);
    if (rc)
        return rc;
    rc = get_int(t, "acct", a, &ba);
    if (rc == 0)
        rc = get_int(t, "acct", b, &bb);
    if (rc == 0)
        rc = get_int(t, "ctr", me, &mine);
    if (rc == 0)
        rc = get_int(t, "ctr", TOTAL_KEY, &total);
    if (rc == 0)
        rc = put_int(t, "acct", a, ba - amt);
    if (rc == 0)
        rc = put_int(t, "acct", b, bb + amt);
    if (rc == 0)
        rc = put_int(t, "ctr", me, mine + 1);
    if (rc == 0)
        rc = put_int(t, "ctr", TOTAL_KEY, total + 1);
    if (rc == 0 && rng_next(rng) % 40 == 0) { /* replace a blob row: shards die and get rewritten */
        int64_t h = (int64_t)(rng_next(rng) >> 2);
        idb_val row[3] = {INT(me * 4 + (int64_t)(rng_next(rng) % 4)), INT(h),
                          {.type = IDB_BLOB, .p = DOCBUF, .len = DOC_BYTES}};

        doc_body(DOCBUF, h);
        rc = idb_put(t, "doc", row, 3);
    }
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

/* One read transaction. @return 0, 1 = an invariant broke, or < 0 an error */
static int child_read(idb *db, uint64_t *last_seq, int64_t *last_total)
{
    idb_txn *t;
    int64_t sum = 0, ctrs = 0, v, total = 0;
    uint64_t seq = 0;
    int rc = idb_begin(db, IDB_READ, &t), bad = 0;

    if (rc)
        return rc;
    for (int i = 0; i < NACCT && rc == 0; i++) {
        rc = get_int(t, "acct", i, &v);
        sum += v;
    }
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN && rc == 0; i++) {
        rc = get_int(t, "ctr", i, &v);
        ctrs += v;
    }
    if (rc == 0)
        rc = get_int(t, "ctr", TOTAL_KEY, &total);
    if (rc == 0 && total % 8 == 0) { /* a blob row, whole */
        idb_val key = INT((int64_t)(total / 8 % (IDB_TEST_MAX_CHILDREN * 4))), row[3];

        rc = idb_get(t, "doc", &key, row, 3);
        if (rc == 0) {
            doc_body(DOCBUF, row[1].i);
            bad += row[2].len != DOC_BYTES || memcmp(row[2].p, DOCBUF, DOC_BYTES) != 0;
        }
        rc = rc == IDB_ENOTFOUND ? 0 : rc;
    }
    if (rc == 0)
        rc = idb_commit(t, &seq);
    else
        idb_rollback(t);
    if (rc)
        return rc;
    bad += sum != (int64_t)NACCT * START;
    bad += ctrs != total;
    bad += seq < *last_seq || total < *last_total;
    *last_seq = seq;
    *last_total = total;
    return bad ? 1 : 0;
}

/* argv: --idb-child <dir> <index> <seconds> <seed> <result file> <mode: mix | upkeep> */
static int child_main(int argc, char **argv)
{
    idb_opts o = {0};
    int upkeep;
    idb *db = NULL;
    test_rng rng;
    child_stats st = {0};
    pid_t parent = getppid();
    uint64_t last_seq = 0;
    int64_t last_total = 0, until;
    int me;
    FILE *f;

    if (argc != 8 || (strcmp(argv[7], "mix") != 0 && strcmp(argv[7], "upkeep") != 0))
        return 2;
    upkeep = strcmp(argv[7], "upkeep") == 0;
    me = atoi(argv[3]);
    if (me < 0 || me >= IDB_TEST_MAX_CHILDREN || atoi(argv[4]) < 1 || atoi(argv[4]) > 600)
        return 2;
    until = idb_mono_ns() + (int64_t)atoi(argv[4]) * 1000000000;
    rng.s = (uint64_t)strtoull(argv[5], NULL, 0) * 31u + (uint64_t)(unsigned)me;
    if (upkeep && me == 0)
        o.lock_timeout_ms = -1; /* the one writer: never waits for LOCK */
    if (idb_open(argv[2], &o, &db, NULL, 0) != 0)
        return 3;
    db->log_limit = CHILD_LOG_LIMIT;
    while (idb_mono_ns() < until && getppid() == parent) {
        int rc;

        if (upkeep && me > 0 && rng_next(&rng) % 2) { /* this handle's own installs */
            rc = rng_next(&rng) % 2 ? idb_seal_step(db) : idb_compact_step(db, 0);
            st.seals += rc == 1;
            rc = rc == 1 || rc == IDB_EBUSY ? 0 : rc;
        } else if ((!upkeep || me == 0) && rng_next(&rng) % 3) {
            rc = child_write(db, me, &rng);
            if (rc == 0)
                st.acked++;
            else if (rc == IDB_EBUSY)
                st.busy++;
        } else {
            rc = child_read(db, &last_seq, &last_total);
            st.reads++;
            if (rc == 1)
                st.bad++, rc = 0;
        }
        if (rc && rc != IDB_EBUSY) {
            st.errors++;
            st.last_error = rc;
            break;
        }
    }
    st.compactions = (long)db->compactions;
    st.seals += (long)db->seals * !upkeep;
    idb_close(db);
    f = fopen(argv[6], "w");
    if (!f)
        return 4;
    fprintf(f, "%ld %ld %ld %ld %ld %d %ld %ld\n", st.acked, st.busy, st.reads, st.bad, st.errors,
            st.last_error, st.compactions, st.seals);
    fclose(f);
    return st.bad || st.errors ? 1 : 0;
}

/* ---- the parent ---- */

static int setup(const char *dir)
{
    idb_table_def acct = {.name = "acct", .cols = ACCT, .ncols = 2, .nkey = 1};
    idb_table_def ctr = {.name = "ctr", .cols = CTR, .ncols = 2, .nkey = 1};
    idb_opts o = {.flags = IDB_OPEN_CREATE};
    idb *db = NULL;
    idb_txn *t;
    int rc = idb_open(dir, &o, &db, NULL, 0);

    if (rc == 0)
        rc = idb_table_create(db, &acct);
    if (rc == 0)
        rc = idb_table_create(db, &ctr);
    if (rc == 0) {
        idb_table_def doc = {.name = "doc", .cols = DOC, .ncols = 3, .nkey = 1};

        rc = idb_table_create(db, &doc);
    }
    if (rc == 0)
        rc = idb_begin(db, IDB_WRITE, &t);
    for (int i = 0; i < NACCT && rc == 0; i++)
        rc = put_int(t, "acct", i, START);
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN && rc == 0; i++)
        rc = put_int(t, "ctr", i, 0);
    if (rc == 0)
        rc = put_int(t, "ctr", TOTAL_KEY, 0);
    if (rc == 0)
        rc = idb_commit(t, NULL);
    idb_close(db);
    return rc;
}

static int read_stats(const char *path, child_stats *st)
{
    FILE *f = fopen(path, "r");
    int n;

    if (!f)
        return -1;
    n = fscanf(f, "%ld %ld %ld %ld %ld %d %ld %ld", &st->acked, &st->busy, &st->reads, &st->bad,
               &st->errors, &st->last_error, &st->compactions, &st->seals);
    fclose(f);
    return n == 8 ? 0 : -1;
}

/* Run the 4 children in mode for seconds; their stats into st. */
static void run_phase(const char *dir, const char *base, const char *mode, unsigned long long seconds,
                      unsigned long long seed, child_stats *st)
{
    char secs[24], seeds[24], idx[IDB_TEST_MAX_CHILDREN][16], res[IDB_TEST_MAX_CHILDREN][700];
    idb_test_children kids = {{0}, {0}, 0};

    snprintf(secs, sizeof secs, "%llu", seconds);
    snprintf(seeds, sizeof seeds, "%llu", seed);
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN; i++) {
        const char *args[7];

        snprintf(idx[i], sizeof idx[i], "%d", i);
        snprintf(res[i], sizeof res[i], "%s/child-%s-%d.txt", base, mode, i);
        args[0] = dir;
        args[1] = idx[i];
        args[2] = secs;
        args[3] = seeds;
        args[4] = res[i];
        args[5] = mode;
        args[6] = NULL;
        CHECK_EQ_INT(idb_test_spawn(&kids, idb_test_argv[0], args), i);
    }
    /* children stop on their own at the deadline; 30 s more, then they are killed */
    CHECK_EQ_INT(idb_test_wait_all(&kids, (int)seconds + 30), 0);
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN; i++) {
        memset(&st[i], 0, sizeof st[i]);
        CHECK(i < kids.n && idb_test_child_ok(&kids, i));
        CHECK_EQ_INT(read_stats(res[i], &st[i]), 0);
        if (st[i].bad || st[i].errors)
            fprintf(stderr, "%s child %d: %ld broken snapshots, %ld errors (last %s)\n", mode, i,
                    st[i].bad, st[i].errors, idb_error_name(st[i].last_error));
        CHECK(st[i].reads > 0);
    }
}

IDB_TEST_MAIN_CHILD("test_idb_multiproc", child_main)
{
    const char *base = idb_test_dir("test_idb_multiproc");
    unsigned long long seconds = idb_test_arg_u64("--seconds", 10);
    unsigned long long seed = idb_test_arg_u64("--seed", 20261225);
    unsigned long long upkeep_s = seconds / 3 > 2 ? seconds / 3 : 2;
    char dir[600];
    child_stats st[IDB_TEST_MAX_CHILDREN] = {{0}}, up[IDB_TEST_MAX_CHILDREN] = {{0}};
    long acked = 0, reads = 0, busy = 0, compactions = 0, up_installs = 0;
    idb *db = NULL;
    idb_txn *t;

    if (seconds < 1 || seconds > 600)
        return 1;
    printf("multiproc: %d processes, %llu s, seed %llu\n", IDB_TEST_MAX_CHILDREN, seconds, seed);
    snprintf(dir, sizeof dir, "%s/store.idb", base);
    CHECK_EQ_INT(setup(dir), 0);
    run_phase(dir, base, "mix", seconds, seed, st);
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN; i++) {
        CHECK(st[i].acked > 0);
        acked += st[i].acked;
        reads += st[i].reads;
        busy += st[i].busy;
        compactions += st[i].compactions;
    }
    run_phase(dir, base, "upkeep", upkeep_s, seed + 1, up);
    CHECK(up[0].acked > 0);
    CHECK_EQ_INT(up[0].busy, 0); /* the store's upkeep never made the lone writer busy */
    for (int i = 0; i < IDB_TEST_MAX_CHILDREN; i++) {
        st[i].acked += up[i].acked;
        acked += up[i].acked;
        up_installs += up[i].seals + up[i].compactions;
    }
    CHECK(up_installs >= 1);
    {
        idb_opts o = {.flags = IDB_OPEN_READONLY};

        CHECK_EQ_INT(idb_open(dir, &o, &db, NULL, 0), 0);
    }
    if (!db)
        return 1;
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    {
        int64_t v, sum = 0;

        for (int i = 0; i < NACCT; i++) {
            CHECK_EQ_INT(get_int(t, "acct", i, &v), 0);
            sum += v;
        }
        CHECK_EQ_INT(sum, (int64_t)NACCT * START);
        for (int i = 0; i < IDB_TEST_MAX_CHILDREN; i++) {
            CHECK_EQ_INT(get_int(t, "ctr", i, &v), 0);
            CHECK_EQ_INT(v, st[i].acked); /* no lost increments, none twice */
        }
        CHECK_EQ_INT(get_int(t, "ctr", TOTAL_KEY, &v), 0);
        CHECK_EQ_INT(v, acked);
    }
    idb_rollback(t);
    CHECK(db->man.gen > 1 && db->man.nsegs >= 1); /* logs were frozen and sealed meanwhile */
    CHECK(compactions >= 1);                       /* ... and compacted */
    printf("multiproc: %ld commits, %ld reader snapshots, %ld busy, %d logs, %d segments, "
           "%ld compactions, %d blob shards, manifest gen %" PRIu64 "\n", acked, reads, busy,
           db->nlogs, db->man.nsegs, compactions, db->man.nblobs, db->man.gen);
    printf("multiproc upkeep: %llu s, lone no-wait writer %ld commits, %ld busy; %ld installs "
           "by all 4 handles\n", upkeep_s, up[0].acked, up[0].busy, up_installs);
    idb_close(db);
    {
        char report[4096];
        int crc = idb_check(dir, IDB_CHECK_DEEP, report, sizeof report);

        if (crc)
            fprintf(stderr, "idb_check:\n%s", report);
        CHECK_EQ_INT(crc, 0);
    }
    return 0;
}
