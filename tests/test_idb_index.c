/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_index.c
 * @brief Secondary indexes (spec §5): idb_index_create's refusals; a build over rows already
 *        in segments and the memtable; a unique index refusing a build over duplicates (no
 *        index left behind) and a second row, with NULLs never conflicting; entries following
 *        put, update, append on an indexed text column and delete; index scans in index
 *        order and counts; an older snapshot that predates the index; reopen and seal.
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

static const idb_col_def COLS[] = {
    {.name = "id", .type = IDB_INT},
    {.name = "name", .type = IDB_TEXT},
    {.name = "age", .type = IDB_INT},
};

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    if (db)
        db->log_limit = 1024;
    return db;
}

static int put3(idb *db, int64_t id, const char *name, int64_t age)
{
    idb_txn *t;
    idb_val row[3] = {{.type = IDB_INT, .i = id},
                      {.type = name ? IDB_TEXT : IDB_NULL, .p = name, .len = name ? strlen(name) : 0},
                      {.type = IDB_INT, .i = age}};
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_put(t, "p", row, 3);
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

/* "id,id,..." of an index scan (prefix lo when name != NULL). */
static int by_index(idb *db, const char *index, const char *name, int reverse, char *out,
                    size_t cap)
{
    idb_txn *t;
    idb_iter *it;
    idb_val lo = {.type = IDB_TEXT, .p = name, .len = name ? strlen(name) : 0}, row[3];
    idb_range r = {.table = "p", .index = index, .lo = name ? &lo : NULL, .nlo = name ? 1 : 0,
                   .flags = (name ? IDB_RANGE_PREFIX : 0) | (reverse ? IDB_RANGE_REVERSE : 0)};
    size_t n = 0;
    int rc = idb_begin(db, IDB_READ, &t);

    out[0] = '\0';
    if (rc)
        return rc;
    rc = idb_scan(t, &r, &it);
    if (rc == 0) {
        while ((rc = idb_iter_next(it, row, 3)) == 1)
            n += (size_t)snprintf(out + n, cap - n, "%s%lld", n ? "," : "", (long long)row[0].i);
        idb_iter_free(it);
    }
    idb_rollback(t);
    return rc < 0 ? rc : 0;
}

static void refusals(idb *db)
{
    const char *name[] = {"name"}, *bad[] = {"nope"}, *twice[] = {"name", "name"};

    CHECK_EQ_INT(idb_index_create(db, "nope", "i", name, 1, 0), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_index_create(db, "p", "i", bad, 1, 0), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_index_create(db, "p", "i", twice, 2, 0), IDB_ESCHEMA);
    CHECK_EQ_INT(idb_index_create(db, "p", "i", name, 0, 0), IDB_ESCHEMA);
    CHECK_EQ_INT(idb_index_create(db, "p", "", name, 1, 0), IDB_ESCHEMA);
    CHECK_EQ_INT(idb_index_create(db, "p", "i", NULL, 1, 0), IDB_EARG);
}

static void build_and_upkeep(idb *db)
{
    const char *name[] = {"name"}, *age[] = {"age"};
    char s[256];
    idb_txn *old, *t;
    idb_val k = {.type = IDB_INT, .i = 4}, row[3];
    int col = 2;
    uint64_t n;

    db->log_limit = 1; /* each commit freezes its log */
    CHECK_EQ_INT(put3(db, 1, "bob", 30), 0);
    CHECK_EQ_INT(put3(db, 2, "amy", 30), 0);
    CHECK_EQ_INT(put3(db, 3, "cat", 41), 0);
    while (idb_seal_step(db) == 1)
        ;
    db->log_limit = 1u << 30;
    CHECK(db->view->nsegs > 0); /* the rows the build reads are in segments ... */
    CHECK_EQ_INT(put3(db, 4, "amy", 52), 0); /* ... and the memtable */
    CHECK_EQ_INT(put3(db, 5, NULL, 52), 0);
    CHECK_EQ_INT(put3(db, 6, NULL, 61), 0);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &old), 0); /* a snapshot from before the index */
    CHECK_EQ_INT(idb_index_create(db, "p", "p_age", age, 1, 1), IDB_EEXIST); /* 30 twice */
    CHECK_EQ_INT(by_index(db, "p_age", NULL, 0, s, sizeof s), IDB_ENOTFOUND); /* none made */
    CHECK_EQ_INT(idb_index_create(db, "p", "p_name", name, 1, 0), 0);
    CHECK_EQ_INT(idb_index_create(db, "p", "p_name", age, 1, 0), IDB_EEXIST);
    CHECK_EQ_INT(by_index(db, "p_name", NULL, 0, s, sizeof s), 0);
    CHECK(strcmp(s, "5,6,2,4,1,3") == 0); /* NULLs first, then by name, then by id */
    CHECK_EQ_INT(by_index(db, "p_name", NULL, 1, s, sizeof s), 0);
    CHECK(strcmp(s, "3,1,4,2,6,5") == 0);
    CHECK_EQ_INT(by_index(db, "p_name", "amy", 0, s, sizeof s), 0);
    CHECK(strcmp(s, "2,4") == 0);
    CHECK_EQ_INT(idb_scan(old, &(idb_range){.table = "p", .index = "p_name"}, &(idb_iter *){0}),
                 IDB_ENOTFOUND);
    idb_rollback(old);

    /* upkeep: update moves the entry, append extends it, delete drops it */
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    row[0] = (idb_val){.type = IDB_TEXT, .p = "zed", .len = 3};
    col = 1;
    CHECK_EQ_INT(idb_update(t, "p", &k, &col, row, 1), 0);
    k.i = 2;
    CHECK_EQ_INT(idb_append(t, "p", &k, 1, "-x", 2), 0); /* amy -> amy-x */
    k.i = 3;
    CHECK_EQ_INT(idb_delete(t, "p", &k), 1);
    CHECK_EQ_INT(by_index(db, "p_name", "amy", 0, s, sizeof s), 0); /* not committed yet */
    CHECK(strcmp(s, "2,4") == 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(by_index(db, "p_name", NULL, 0, s, sizeof s), 0);
    CHECK(strcmp(s, "5,6,2,1,4") == 0);
    CHECK_EQ_INT(by_index(db, "p_name", "amy-x", 0, s, sizeof s), 0);
    CHECK(strcmp(s, "2") == 0);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_count(t, &(idb_range){.table = "p", .index = "p_name"}, &n), 0);
    CHECK_EQ_INT(n, 5);
    CHECK_EQ_INT(idb_get(t, "p", &k, row, 3), IDB_ENOTFOUND);
    idb_rollback(t);
}

static void unique(idb *db)
{
    const char *age[] = {"age"};
    char s[256];
    idb_txn *t;
    idb_val k = {.type = IDB_INT, .i = 1}, v = {.type = IDB_INT, .i = 61};
    int col = 2;

    CHECK_EQ_INT(put3(db, 2, "amy-x", 31), 0); /* ages 30 31 52 53 61 after the next put */
    CHECK_EQ_INT(put3(db, 5, NULL, 53), 0);
    CHECK_EQ_INT(idb_index_create(db, "p", "p_age", age, 1, 1), 0);
    CHECK_EQ_INT(put3(db, 7, "dan", 30), IDB_EEXIST); /* bob has 30 */
    CHECK_EQ_INT(put3(db, 1, "bob", 30), 0);          /* the same row again: no conflict */
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_update(t, "p", &k, &col, &v, 1), IDB_EEXIST); /* 61 is taken */
    v.type = IDB_NULL;
    CHECK_EQ_INT(idb_update(t, "p", &k, &col, &v, 1), 0); /* NULLs never conflict */
    k.i = 2;
    CHECK_EQ_INT(idb_update(t, "p", &k, &col, &v, 1), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(by_index(db, "p_age", NULL, 0, s, sizeof s), 0);
    CHECK(strcmp(s, "1,2,4,5,6") == 0);
}

IDB_TEST_MAIN("test_idb_index")
{
    idb *db;
    idb_table_def p = {.name = "p", .cols = COLS, .ncols = 3, .nkey = 1};
    char s[256];

    idb_seal_default = 0;
    snprintf(DIR, sizeof DIR, "%s/store.idb", idb_test_dir("test_idb_index"));
    db = open_db();
    if (!db)
        return 0;
    CHECK_EQ_INT(idb_table_create(db, &p), 0);
    refusals(db);
    build_and_upkeep(db);
    unique(db);
    while (idb_seal_step(db) == 1)
        ;
    idb_close(db);
    db = open_db(); /* the index and its entries are durable */
    if (!db)
        return 0;
    CHECK_EQ_INT(by_index(db, "p_name", NULL, 0, s, sizeof s), 0);
    CHECK(strcmp(s, "5,6,2,1,4") == 0);
    CHECK_EQ_INT(by_index(db, "p_age", NULL, 0, s, sizeof s), 0);
    CHECK(strcmp(s, "1,2,4,5,6") == 0);
    idb_close(db);
    return 0;
}
