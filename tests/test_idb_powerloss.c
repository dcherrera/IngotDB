/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_powerloss.c
 * @brief Spec §14.2 suite 3: power cuts and I/O faults.
 *
 * @status Active (make test).
 * @issues None
 * @todo None
 *
 * Cuts: the workload of test_kill_work.h runs in this process on a store through the recording
 * backend (idb_io_record.h), sealing and compacting by hand so the trace is the same every run.
 * Then for every k from 0 to the trace's length, and each variant (only what was fsynced; every
 * write since too; two random prefixes with a torn sector), the image of a power cut after op
 * k must: pass idb_check (deep); hold exactly the transactions up to L, acked(k) <= L <=
 * acked(k) + 1, every row equal to the model after L (test_kill_check.h); and take one more
 * commit after a writable open.
 *
 * Faults: the same workload through test_fault_io.h. For every fsync, every write (--write-step
 * apart in make test) and every rename of a clean run, one run where that call fails. A
 * transaction that meets it fails with IDB_EIO or IDB_ENOSPC; the handle then either refuses
 * writes (IDB_EFAILED: the run stops) or goes on (the same transaction is tried again, and
 * must commit). A fault in a seal or compaction may do either. Afterwards the store
 * reopens through POSIX with every acked commit (L = acked or one more), passes idb_check and
 * takes a commit. And one run with every write short: every commit must succeed.
 *
 *   test_idb_powerloss                  24 transactions, writes every 4th (make test)
 *   test_idb_powerloss --txns 60 --write-step 1
 *   test_idb_powerloss --seed N
 */
#define _XOPEN_SOURCE 700
#include "test_harness.h"

#include <dirent.h>
#include <ftw.h>
#include <inttypes.h>

#include "idb_internal.h"
#include "idb_io_record.h"
#include "test_fault_io.h"
#include "test_kill_check.h"
#include "test_kill_work.h"

#define LOG_LIMIT (4u << 10)
#define SEAL_EVERY 3
#define COMPACT_EVERY 7

static const char *BASE;

static int rm_one(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    (void)ftw;
    return flag == FTW_DP ? rmdir(path) : unlink(path);
}

/* rm -r path, only under this test's directory. */
static void rm_tree(const char *path)
{
    if (strncmp(path, BASE, strlen(BASE)) == 0 && path[strlen(BASE)] == '/')
        nftw(path, rm_one, 16, FTW_DEPTH | FTW_PHYS);
}

/* The workload on dir through io, transactions 1..ntxns (committed with IDB_SYNC_NONE when n % 4
 * == 2 or the active log is within 1 KiB of its freeze, so the last commit of a log often has
 * no sync and only the freeze's own fsync of it keeps it). *acked = the last commit that returned 0, *durable = the last such with a
 * sync; *failed_rc = the first failed transaction's code (0 = none). mark: rec_mark each acked
 * commit. arm: the fault backend is armed for the run. @return 0, or 1 = something was wrong */
static int workload(const char *dir, const struct idb_io *io, uint64_t seed, uint64_t ntxns,
                    int mark, int arm, uint64_t *acked, uint64_t *durable, int *failed_rc)
{
    idb_opts o = {.sync = IDB_SYNC_DATA, .io = io};
    idb *db = NULL;
    int rc, bad = 0, retried = 0;

    *acked = *durable = 0;
    *failed_rc = 0;
    idb_seal_default = 0;
    idb_compact_default = 0;
    rc = idb_open(dir, &o, &db, NULL, 0);
    if (rc) {
        fprintf(stderr, "powerloss: open: %s\n", idb_error_name(rc));
        return 1;
    }
    db->log_limit = LOG_LIMIT;
    db->ccfg.l0_trigger = 2;
    db->ccfg.dict_min = 4u << 10;
    db->ccfg.dict_bytes = 4u << 10;
    FIO.armed = arm;
    for (uint64_t n = 1; n <= ntxns; n++) {
        idb_txn *t = NULL;
        int nosync = 0;

        rc = kw_has_junk(seed, n) ? kw_txn_do(db, seed, n, 1) : 0;
        if (rc == 0)
            rc = idb_begin(db, IDB_WRITE, &t);
        if (rc == 0) {
            kw_txn w;

            kw_gen(seed, n, 0, &w);
            rc = kw_run(t, &w, n, KW_SBUF, KW_BBUF);
            if (rc) {
                idb_rollback(t);
            } else { /* some commits without a sync: durable once a later one syncs */
                nosync = n % 4 == 2 || db->log_end + 1024 >= db->log_limit;
                db->sync = nosync ? IDB_SYNC_NONE : IDB_SYNC_DATA;
                rc = idb_commit(t, NULL);
                db->sync = IDB_SYNC_DATA;
            }
        }
        if (rc) {
            /* a fault fails a call with EIO / ENOSPC; a handle whose commit or install met one
             * earlier (even a commit that stood, its next log not made) refuses writes */
            int ok = arm && FIO.hit && (rc == IDB_EIO || rc == IDB_ENOSPC || rc == IDB_EFAILED);

            *failed_rc = *failed_rc ? *failed_rc : rc;
            if (!ok || (retried && rc != IDB_EFAILED)) { /* the fault was once */
                fprintf(stderr, "powerloss: txn %" PRIu64 ": %s\n", n, idb_error_name(rc));
                bad = 1;
                break;
            }
            if (rc == IDB_EFAILED)
                break;
            retried = 1; /* the handle goes on: the same transaction again (the fault was once) */
            n--;
            continue;
        }
        retried = 0;
        *acked = n;
        if (!nosync)
            *durable = n;
        if (mark)
            rec_mark(n, !nosync);
        if (n % SEAL_EVERY == 0) {
            rc = idb_seal_step(db);
            if (rc < 0 && !arm) {
                fprintf(stderr, "powerloss: seal: %s\n", idb_error_name(rc));
                bad = 1;
            }
        }
        if (n % COMPACT_EVERY == 0) {
            rc = idb_compact_step(db, 0);
            if (rc < 0 && !arm) {
                fprintf(stderr, "powerloss: compact: %s\n", idb_error_name(rc));
                bad = 1;
            }
        }
    }
    FIO.armed = 0;
    idb_close(db);
    return bad;
}

/* One more commit on dir (through POSIX) after its last transaction. @return 0 or 1 */
static int continue_store(const char *dir, uint64_t seed)
{
    idb_opts o = {.sync = IDB_SYNC_DATA};
    idb *db = NULL;
    uint64_t last = 0;
    int rc = idb_open(dir, &o, &db, NULL, 0);

    if (rc == 0)
        rc = kw_last_txn(db, &last);
    if (rc == 0)
        rc = kw_txn_do(db, seed, last + 1, 0);
    idb_close(db);
    if (rc)
        fprintf(stderr, "powerloss: a commit after recovery: %s\n", idb_error_name(rc));
    return rc != 0;
}

/* What a crash left in dir: every transaction up to lo is there, none past hi. @return 0 or 1 */
static int check_left(const char *dir, uint64_t seed, uint64_t lo, uint64_t hi)
{
    kw_model m;
    int bad;

    kw_model_init(&m);
    bad = kw_check_store(dir) != 0 || kw_verify_range(dir, &m, seed, lo, hi) != 0 ||
          continue_store(dir, seed) != 0;
    kw_model_free(&m);
    return bad;
}

/* Files in dir/sub. */
static int count_files(const char *dir, const char *sub)
{
    char path[800];
    DIR *d;
    struct dirent *e;
    int n = 0;

    if (snprintf(path, sizeof path, "%s/%s", dir, sub) >= (int)sizeof path || !(d = opendir(path)))
        return 0;
    while ((e = readdir(d)))
        n += e->d_name[0] != '.';
    closedir(d);
    return n;
}

/* ---- cuts ---- */

static int run_cuts(uint64_t seed, uint64_t ntxns, long *images)
{
    char dir[700], cut[700];
    const struct idb_io *io;
    uint64_t acked, durable;
    size_t n;
    int frc, bad;
    static const int VARIANT[] = {REC_DURABLE, REC_ALL, REC_RANDOM, REC_RANDOM, REC_NAMES,
                                  REC_NAMES};
    static const char *const VNAME[] = {"durable", "all", "random", "names"};

    if (snprintf(dir, sizeof dir, "%s/store.idb", BASE) >= (int)sizeof dir ||
        snprintf(cut, sizeof cut, "%s/cut", BASE) >= (int)sizeof cut || kw_setup(dir) != 0)
        return 1;
    io = rec_start(dir);
    if (!io)
        return 1;
    bad = workload(dir, io, seed, ntxns, 1, 0, &acked, &durable, &frc);
    n = rec_len();
    printf("powerloss: %" PRIu64 " transactions (%" PRIu64 " the last with a sync), %zu recorded "
           "calls, %d dictionaries\n", acked, durable, n, count_files(dir, "dict"));
    for (size_t k = 0; k <= n && !bad; k++) {
        for (int v = 0; v < 6 && !bad; v++) {
            int variant = VARIANT[v];
            uint64_t lo = rec_acked_at(k, 1), hi = rec_acked_at(k, 0) + 1;

            rm_tree(cut);
            if (rec_cut(k, variant, seed ^ (uint64_t)(k * 4 + (size_t)v) * UINT64_C(0x9E3779B97F4A7C15), cut) != 0) {
                fprintf(stderr, "powerloss: writing the image failed\n");
                bad = 1;
                break;
            }
            (*images)++;
            bad = check_left(cut, seed, lo, hi);
            if (bad)
                fprintf(stderr, "powerloss: FAILED: cut after call %zu of %zu (%s, want txn %"
                        PRIu64 "-%" PRIu64 "), seed %" PRIu64 "\n", k, n, VNAME[variant], lo, hi,
                        seed);
        }
    }
    rec_stop();
    rm_tree(cut);
    rm_tree(dir);
    return bad;
}

/* ---- faults ---- */

/* One run with the nth call of cls failing. *hit = it did fail somewhere. @return 0 or 1 */
static int run_fault(uint64_t seed, uint64_t ntxns, int cls, long nth, int *hit)
{
    char dir[700];
    uint64_t acked, durable;
    int frc, bad;

    if (snprintf(dir, sizeof dir, "%s/fault.idb", BASE) >= (int)sizeof dir)
        return 1;
    rm_tree(dir);
    if (kw_setup(dir) != 0)
        return 1;
    bad = workload(dir, fault_io_init(cls, nth, seed + (uint64_t)nth), seed, ntxns, 0, 1, &acked,
                   &durable, &frc);
    *hit = FIO.hit;
    if (cls == FI_SHORT && frc) {
        fprintf(stderr, "powerloss: a commit failed with short writes: %s\n", idb_error_name(frc));
        bad = 1;
    }
    if (!bad) /* no power was lost: every acked commit stays; the failed one may stand */
        bad = check_left(dir, seed, acked, acked + 1);
    if (bad)
        fprintf(stderr, "powerloss: FAILED: %s at call %ld (acked %" PRIu64 ", commit rc %s), "
                "seed %" PRIu64 "\n", FI_NAMES[cls], nth, acked, idb_error_name(frc), seed);
    rm_tree(dir);
    return bad;
}

static int run_faults(uint64_t seed, uint64_t ntxns, long write_step, long *runs)
{
    long count[FI_COUNT];
    int hit, bad;

    bad = run_fault(seed, ntxns, FI_FSYNC, 0, &hit); /* clean: count the calls */
    memcpy(count, FIO.seen, sizeof count);
    printf("powerloss: a clean run makes %ld fsyncs, %ld writes, %ld renames\n", count[FI_FSYNC],
           count[FI_WRITE], count[FI_RENAME]);
    for (int cls = 0; cls < FI_SHORT && !bad; cls++) {
        long step = cls == FI_WRITE ? write_step : 1, hits = 0;

        for (long j = 1; j <= count[cls] && !bad; j += step) {
            bad = run_fault(seed, ntxns, cls, j, &hit);
            hits += hit;
            (*runs)++;
        }
        if (!bad && hits == 0) {
            fprintf(stderr, "powerloss: no %s was ever injected\n", FI_NAMES[cls]);
            bad = 1;
        }
    }
    if (!bad) {
        bad = run_fault(seed, ntxns, FI_SHORT, 0, &hit);
        (*runs)++;
    }
    return bad;
}

IDB_TEST_MAIN("test_idb_powerloss")
{
    uint64_t seed = (uint64_t)idb_test_arg_u64("--seed", 20270102);
    uint64_t ntxns = (uint64_t)idb_test_arg_u64("--txns", 24);
    long write_step = (long)idb_test_arg_u64("--write-step", 4);
    long images = 0, runs = 0;

    if (ntxns < 1 || ntxns > 10000 || write_step < 1)
        return 1;
    BASE = idb_test_dir("test_idb_powerloss");
    CHECK_EQ_INT(run_cuts(seed, ntxns, &images), 0);
    CHECK_EQ_INT(run_faults(seed, ntxns, write_step, &runs), 0);
    printf("powerloss: %ld cut images, %ld fault runs, seed %" PRIu64 "\n", images, runs, seed);
    return 0;
}
