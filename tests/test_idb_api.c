/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_api.c
 * @brief Tests that every ingotdb.h call links, that the built calls refuse NULL handles with
 *        IDB_EARG (clearing out-pointers), and that the calls not built yet say IDB_ENOTIMPL.
 *
 * @status Active. Each call's ENOTIMPL check is replaced by real tests when the call is built.
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "ingotdb.h"

IDB_TEST_MAIN("test_idb_api")
{
    idb_opts o = {0};
    idb *db = (idb *)&o; /* non-NULL sentinels: the calls must overwrite out-pointers */
    idb_txn *t = (idb_txn *)&o;
    idb_iter *it = (idb_iter *)&o;
    char err[16] = "x";
    char report[16] = "x";
    uint64_t seq = 7, n = 7;
    int64_t id = 7;
    idb_val key = {.type = IDB_INT, .i = 1};
    idb_val row[2] = {{.type = IDB_INT, .i = 1}, {.type = IDB_TEXT, .p = "a", .len = 1}};
    int col = 1;
    const char *cols[] = {"a"};
    idb_col_def cdef = {.name = "a", .type = IDB_TEXT};
    idb_table_def tdef = {.name = "t", .cols = &cdef, .ncols = 1, .nkey = 1};
    idb_range r = {.table = "t"};

    /* built: NULL handles and paths are IDB_EARG */
    o.flags = IDB_OPEN_CREATE;
    CHECK_EQ_INT(idb_open(NULL, &o, &db, err, sizeof err), IDB_EARG);
    CHECK(db == NULL);
    CHECK(err[0] == '\0');
    CHECK_EQ_INT(idb_open("", &o, &db, err, sizeof err), IDB_EARG);
    CHECK_EQ_INT(idb_table_create(NULL, &tdef), IDB_EARG);
    CHECK_EQ_INT(idb_column_add(NULL, "t", &cdef), IDB_EARG);
    CHECK_EQ_INT(idb_begin(NULL, IDB_WRITE, &t), IDB_EARG);
    CHECK(t == NULL);
    CHECK_EQ_INT(idb_commit(NULL, &seq), IDB_EARG);
    CHECK_EQ_INT(seq, 0);
    CHECK_EQ_INT(idb_get(NULL, "t", &key, row, 2), IDB_EARG);
    CHECK_EQ_INT(idb_put(NULL, "t", row, 2), IDB_EARG);
    CHECK_EQ_INT(idb_put_new(NULL, "t", row, 2), IDB_EARG);
    CHECK_EQ_INT(idb_update(NULL, "t", &key, &col, &row[1], 1), IDB_EARG);
    CHECK_EQ_INT(idb_append(NULL, "t", &key, 1, "b", 1), IDB_EARG);
    CHECK_EQ_INT(idb_delete(NULL, "t", &key), IDB_EARG);
    CHECK_EQ_INT(idb_next_id(NULL, "t", &id), IDB_EARG);
    CHECK_EQ_INT(id, 0);

    /* not built yet */
    CHECK_EQ_INT(idb_index_create(NULL, "t", "i", cols, 1, 0), IDB_ENOTIMPL);
    CHECK_EQ_INT(idb_scan(NULL, &r, &it), IDB_ENOTIMPL);
    CHECK(it == NULL);
    CHECK_EQ_INT(idb_iter_next(NULL, row, 2), IDB_ENOTIMPL);
    CHECK_EQ_INT(idb_count(NULL, &r, &n), IDB_ENOTIMPL);
    CHECK_EQ_INT(n, 0);
    CHECK_EQ_INT(idb_snapshot_copy(NULL, "unused-copy.idb"), IDB_ENOTIMPL);
    CHECK_EQ_INT(idb_check("unused.idb", 0, report, sizeof report), IDB_ENOTIMPL);
    CHECK(report[0] == '\0');

    /* void calls: NULL is a no-op */
    idb_rollback(NULL);
    idb_iter_free(NULL);
    idb_close(NULL);

    /* nothing was created on disk */
    CHECK(access("unused.idb", F_OK) != 0);
    CHECK(access("unused-copy.idb", F_OK) != 0);
    return 0;
}
