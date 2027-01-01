/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_kill_check.h
 * @brief What the crash suites (spec §14.2 suites 2 and 3) do with a store the workload of
 *        test_kill_work.h ran on: make it, run one transaction, and check what a crash left
 *        against the model (the transaction bound, every row, the ids, idb_check).
 *
 * @status Used by test_idb_kill and test_idb_powerloss.
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_KILL_CHECK_H
#define IDB_TEST_KILL_CHECK_H

#include <inttypes.h>
#include <stdio.h>

#include "ingotdb.h"
#include "test_kill_work.h"

static uint8_t KW_SBUF[1024], KW_BBUF[20000];

/* The last transaction number the store holds (0 = none yet). @return 0 or an IDB_E code */
static inline int kw_last_txn(idb *db, uint64_t *n)
{
    idb_txn *t;
    idb_val key = KW_I(0), row[2];
    int rc = idb_begin(db, IDB_READ, &t);

    *n = 0;
    if (rc)
        return rc;
    rc = idb_get(t, "m", &key, row, 2);
    if (rc == 0)
        *n = (uint64_t)row[1].i;
    idb_rollback(t);
    return rc == IDB_ENOTFOUND ? 0 : rc;
}

/* One workload transaction (junk: the rolled-back one). @return 0 or an IDB_E code */
static inline int kw_txn_do(idb *db, uint64_t seed, uint64_t n, int junk)
{
    kw_txn w;
    idb_txn *t;
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    kw_gen(seed, n, junk, &w);
    rc = kw_run(t, &w, n, KW_SBUF, KW_BBUF);
    if (rc || junk) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

static inline int kw_setup(const char *dir)
{
    idb_table_def r = {.name = "r", .cols = KW_R, .ncols = 4, .nkey = 1,
                       .blob_inline_max = KW_INLINE_MAX};
    idb_table_def m = {.name = "m", .cols = KW_M, .ncols = 2, .nkey = 1};
    idb_table_def ids = {.name = "ids", .cols = KW_IDS, .ncols = 2, .nkey = 1,
                         .flags = IDB_KEY_AUTO};
    idb_opts o = {.flags = IDB_OPEN_CREATE};
    idb *db = NULL;
    int rc = idb_open(dir, &o, &db, NULL, 0);

    if (rc == 0)
        rc = idb_table_create(db, &r);
    if (rc == 0)
        rc = idb_table_create(db, &m);
    if (rc == 0)
        rc = idb_table_create(db, &ids);
    idb_close(db);
    return rc;
}

/* Compare the store with the model, moving the model up to the store's L first; L must be in
 * [lo, hi]. @return 0 or 1 (a mismatch, already printed) */
static inline int kw_verify_range(const char *dir, kw_model *m, uint64_t seed, uint64_t lo,
                                  uint64_t hi)
{
    idb_opts o = {.flags = IDB_OPEN_READONLY};
    idb *db = NULL;
    idb_txn *t = NULL;
    idb_iter *it = NULL;
    idb_range all = {.table = "r"};
    uint64_t last = 0, count = 0;
    int bad = 0, rc, rows = 0, want = 0;
    idb_val row[4];

    rc = idb_open(dir, &o, &db, NULL, 0);
    if (rc == 0)
        rc = kw_last_txn(db, &last);
    if (rc) {
        fprintf(stderr, "crash: read-only open / read: %s\n", idb_error_name(rc));
        idb_close(db);
        return 1;
    }
    if (last < lo || last > hi) {
        fprintf(stderr, "crash: store at txn %" PRIu64 ", want %" PRIu64 "-%" PRIu64 ", model %"
                PRIu64 "\n", last, lo, hi, m->n);
        bad = 1;
    }
    while (!bad && m->n < last)
        kw_model_apply(m, seed);
    rc = bad ? 0 : idb_begin(db, IDB_READ, &t);
    if (rc == 0 && !bad)
        rc = idb_scan(t, &all, &it);
    while (rc == 0 && !bad && (rc = idb_iter_next(it, row, 4)) == 1) {
        int64_t k = row[0].i;
        const kw_row *w = k >= 0 && k < KW_NKEYS ? &m->r[k] : NULL;

        rc = 0;
        rows++;
        if (!w || !w->present || row[1].i != w->v ||
            (row[2].type == IDB_NULL) != w->snull ||
            (!w->snull && (row[2].len != w->slen || memcmp(row[2].p, w->s, w->slen) != 0)) ||
            (row[3].type == IDB_NULL) != (w->bl == 0) || (w->bl && row[3].len != w->bl)) {
            fprintf(stderr, "crash: row %" PRId64 " differs from the model at txn %" PRIu64 "\n", k,
                    m->n);
            bad = 1;
        } else if (w->bl) {
            kw_fill(KW_BBUF, w->bh, w->bl, 0);
            if (memcmp(row[3].p, KW_BBUF, w->bl) != 0) {
                fprintf(stderr, "crash: row %" PRId64 " blob bytes differ\n", k);
                bad = 1;
            }
        }
    }
    idb_iter_free(it);
    it = NULL;
    for (int i = 0; i < KW_NKEYS; i++)
        want += m->r[i].present;
    if (rc == 0 && !bad && rows != want) {
        fprintf(stderr, "crash: %d rows, the model has %d\n", rows, want);
        bad = 1;
    }
    if (rc == 0 && !bad) { /* ids: one per committed next_id, the newest 8 in txn order */
        idb_range ids = {.table = "ids", .flags = IDB_RANGE_REVERSE, .limit = 8};
        idb_range idall = {.table = "ids"};

        rc = idb_count(t, &idall, &count);
        if (rc == 0 && count != m->nids) {
            fprintf(stderr, "crash: %" PRIu64 " ids rows, %zu next_id calls committed\n", count,
                    m->nids);
            bad = 1;
        }
        if (rc == 0 && !bad)
            rc = idb_scan(t, &ids, &it);
        for (size_t i = 0; rc == 0 && !bad && (rc = idb_iter_next(it, row, 2)) == 1; i++) {
            rc = 0;
            if (i >= m->nids || (uint64_t)row[1].i != m->ids[m->nids - 1 - i]) {
                fprintf(stderr, "crash: ids row %" PRId64 " holds txn %" PRId64 ", want %" PRIu64 "\n",
                        row[0].i, row[1].i, i < m->nids ? m->ids[m->nids - 1 - i] : 0);
                bad = 1;
            }
        }
        idb_iter_free(it);
    }
    if (rc < 0) {
        fprintf(stderr, "crash: reading the store: %s\n", idb_error_name(rc));
        bad = 1;
    }
    if (t)
        idb_rollback(t);
    idb_close(db);
    return bad || m->oom;
}

/* kw_verify_range with L = acked or acked + 1 (committed, its ack lost). acked = the higher of
 * the last ack and the L the writer opened at. */
static inline int kw_verify(const char *dir, kw_model *m, uint64_t seed, uint64_t acked)
{
    return kw_verify_range(dir, m, seed, acked, acked + 1);
}

static inline int kw_check_store(const char *dir)
{
    char report[8192];
    int rc = idb_check(dir, IDB_CHECK_DEEP, report, sizeof report);

    if (rc)
        fprintf(stderr, "crash: idb_check: %s\n%s", idb_error_name(rc), report);
    return rc;
}

#endif /* IDB_TEST_KILL_CHECK_H */
