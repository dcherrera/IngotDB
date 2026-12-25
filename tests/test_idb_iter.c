/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_iter.c
 * @brief Scans (spec §9.1) beyond the differential suite's random ones: argument checks,
 *        neighbouring tables never leak into a scan (both directions), versions split across
 *        segments and the memtable (overwrites, deletes, appends), a write transaction
 *        scanning its own writes, a scan that keeps its snapshot while another handle writes
 *        and seals, and idb_count.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"

static char DIR[600];

static const idb_col_def KV[] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_TEXT}};

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    return db;
}

static void put(idb_txn *t, const char *table, int64_t k, const char *v)
{
    idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_TEXT, .p = v, .len = strlen(v)}};

    CHECK_EQ_INT(idb_put(t, table, row, 2), 0);
}

static void commit_puts(idb *db, const char *table, int64_t from, int64_t to, const char *v)
{
    idb_txn *t;

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    for (int64_t k = from; k < to; k++)
        put(t, table, k, v);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
}

/* "k=v,k=v" of a scan into out. */
static int scan_str(idb_txn *t, const idb_range *r, char *out, size_t cap)
{
    idb_iter *it;
    idb_val row[2];
    size_t n = 0;
    int rc = idb_scan(t, r, &it);

    out[0] = '\0';
    if (rc)
        return rc;
    while ((rc = idb_iter_next(it, row, 2)) == 1 && n < cap) {
        n += (size_t)snprintf(out + n, cap - n, "%s%lld=%.*s", n ? "," : "", (long long)row[0].i,
                              (int)row[1].len, (const char *)row[1].p);
    }
    idb_iter_free(it);
    return rc;
}

static void args(idb *db)
{
    idb_txn *t;
    idb_iter *it = (idb_iter *)1;
    idb_val txt = {.type = IDB_TEXT, .p = "x", .len = 1}, two[2] = {{.type = IDB_INT}, {.type = IDB_INT}};
    idb_range r = {.table = "b"};
    idb_val row[3];

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_scan(t, NULL, &it), IDB_EARG);
    CHECK(it == NULL);
    CHECK_EQ_INT(idb_scan(t, &(idb_range){.table = "nope"}, &it), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_scan(t, &(idb_range){.table = "b", .index = "nope"}, &it), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_scan(t, &(idb_range){.table = "b", .lo = &txt, .nlo = 1}, &it), IDB_ETYPE);
    CHECK_EQ_INT(idb_scan(t, &(idb_range){.table = "b", .lo = two, .nlo = 2}, &it), IDB_EARG);
    CHECK_EQ_INT(idb_scan(t, &(idb_range){.table = "b", .flags = 1u << 7}, &it), IDB_EARG);
    r.reserved[1] = &r;
    CHECK_EQ_INT(idb_scan(t, &r, &it), IDB_EARG);
    r.reserved[1] = NULL;
    CHECK_EQ_INT(idb_scan(t, &r, &it), 0);
    CHECK_EQ_INT(idb_iter_next(it, row, 3), IDB_EARG); /* b has 2 columns */
    idb_iter_free(it);
    idb_rollback(t);
}

static void neighbours_and_versions(idb *db)
{
    idb_txn *t;
    char s[512];
    idb_val k3 = {.type = IDB_INT, .i = 3}, k7 = {.type = IDB_INT, .i = 7};
    idb_range all = {.table = "b"}, rev = {.table = "b", .flags = IDB_RANGE_REVERSE};
    uint64_t n;

    commit_puts(db, "a", 0, 5, "A"); /* the tables either side of b */
    commit_puts(db, "c", 0, 5, "C");
    commit_puts(db, "b", 0, 10, "old");
    db->log_limit = 1;
    commit_puts(db, "b", 100, 101, "x"); /* freeze */
    while (idb_seal_step(db) == 1)
        ;
    CHECK(db->view->nsegs > 0);
    commit_puts(db, "b", 2, 4, "new"); /* overwrites in the next segment */
    while (idb_seal_step(db) == 1)
        ;
    db->log_limit = 1u << 30;
    commit_puts(db, "b", 5, 6, "mem"); /* and one in the memtable */
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_delete(t, "b", &k7), 1);
    CHECK_EQ_INT(idb_append(t, "b", &k3, 1, "+", 1), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(scan_str(t, &all, s, sizeof s), 0);
    CHECK(strcmp(s, "0=old,1=old,2=new,3=new+,4=old,5=mem,6=old,8=old,9=old,100=x") == 0);
    if (strcmp(s, "0=old,1=old,2=new,3=new+,4=old,5=mem,6=old,8=old,9=old,100=x") != 0)
        fprintf(stderr, "got %s\n", s);
    CHECK_EQ_INT(scan_str(t, &rev, s, sizeof s), 0);
    CHECK(strcmp(s, "100=x,9=old,8=old,6=old,5=mem,4=old,3=new+,2=new,1=old,0=old") == 0);
    rev.lo = &k3;
    rev.nlo = 1;
    rev.hi = &k7;
    rev.nhi = 1;
    rev.limit = 3;
    CHECK_EQ_INT(scan_str(t, &rev, s, sizeof s), 0);
    CHECK(strcmp(s, "6=old,5=mem,4=old") == 0);
    rev.flags = IDB_RANGE_PREFIX;
    rev.limit = 0;
    CHECK_EQ_INT(scan_str(t, &rev, s, sizeof s), 0);
    CHECK(strcmp(s, "3=new+") == 0);
    CHECK_EQ_INT(idb_count(t, &all, &n), 0);
    CHECK_EQ_INT(n, 10);
    CHECK_EQ_INT(idb_count(t, &(idb_range){.table = "a"}, &n), 0);
    CHECK_EQ_INT(n, 5);
    CHECK_EQ_INT(idb_count(t, &(idb_range){.table = "c", .flags = IDB_RANGE_REVERSE}, &n), 0);
    CHECK_EQ_INT(n, 5);
    idb_rollback(t);
}

static void own_writes(idb *db)
{
    idb_txn *t;
    char s[512];
    idb_val k0 = {.type = IDB_INT, .i = 0}, lo = {.type = IDB_INT, .i = 0}, hi = {.type = IDB_INT, .i = 4};
    idb_range r = {.table = "b", .lo = &lo, .nlo = 1, .hi = &hi, .nhi = 1};

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    put(t, "b", 1, "mine");
    CHECK_EQ_INT(idb_delete(t, "b", &k0), 1);
    CHECK_EQ_INT(scan_str(t, &r, s, sizeof s), 0);
    CHECK(strcmp(s, "1=mine,2=new,3=new+") == 0);
    r.flags = IDB_RANGE_REVERSE;
    CHECK_EQ_INT(scan_str(t, &r, s, sizeof s), 0);
    CHECK(strcmp(s, "3=new+,2=new,1=mine") == 0);
    idb_rollback(t);
}

static void stable_snapshot(idb *db)
{
    idb *other = open_db();
    idb_txn *t;
    idb_iter *it;
    idb_val row[2];
    idb_range r = {.table = "b"};
    int n = 0, rc;

    if (!other)
        return;
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_scan(t, &r, &it), 0);
    CHECK_EQ_INT(idb_iter_next(it, row, 2), 1);
    n++;
    other->log_limit = 1;
    for (int i = 0; i < 6; i++) /* rewrite every row, freeze and seal, under the scan */
        commit_puts(other, "b", 0, 200, "later");
    while (idb_seal_step(other) == 1)
        ;
    while ((rc = idb_iter_next(it, row, 2)) == 1) {
        n++;
        CHECK(!(row[1].len == 5 && memcmp(row[1].p, "later", 5) == 0));
    }
    CHECK_EQ_INT(rc, 0);
    CHECK_EQ_INT(n, 10);
    idb_iter_free(it);
    idb_rollback(t);
    idb_close(other);
    {
        uint64_t c = 0;

        CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
        CHECK_EQ_INT(idb_count(t, &r, &c), 0);
        CHECK_EQ_INT(c, 200);
        idb_rollback(t);
    }
}

IDB_TEST_MAIN("test_idb_iter")
{
    idb *db;
    idb_table_def a = {.name = "a", .cols = KV, .ncols = 2, .nkey = 1};

    idb_seal_default = 0;
    snprintf(DIR, sizeof DIR, "%s/store.idb", idb_test_dir("test_idb_iter"));
    db = open_db();
    if (!db)
        return 0;
    CHECK_EQ_INT(idb_table_create(db, &a), 0);
    a.name = "b";
    CHECK_EQ_INT(idb_table_create(db, &a), 0);
    a.name = "c";
    CHECK_EQ_INT(idb_table_create(db, &a), 0);
    args(db);
    neighbours_and_versions(db);
    own_writes(db);
    stable_snapshot(db);
    idb_close(db);
    return 0;
}
