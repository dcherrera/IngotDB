/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_undo.c
 * @brief The write-transaction undo log (spec v2 §23.6): savepoints (nesting, ROLLBACK TO keeps
 *        the savepoint, RELEASE closes the inner ones), what a rollback takes back (rows, index
 *        entries, ids, a schema change), atomic row calls (a failed call changes nothing, its
 *        id bump included), the overlay cap, an iterator open across a rollback, and a commit
 *        after everything was rolled back writing nothing.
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
};

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    return db;
}

static idb_val I(int64_t i)
{
    return (idb_val){.type = IDB_INT, .i = i};
}

static idb_val T(const char *s)
{
    return (idb_val){.type = IDB_TEXT, .p = s, .len = strlen(s)};
}

static int put2(idb_txn *t, int64_t id, const char *name)
{
    idb_val row[2] = {I(id), T(name)};

    return idb_put(t, "p", row, 2);
}

/* "id:name,..." of table p as t sees it (by_index: through the unique index on name). */
static void rows_of(idb_txn *t, int by_index, char *out, size_t cap)
{
    idb_range r = {.table = "p", .index = by_index ? "p_name" : NULL};
    idb_iter *it;
    idb_val row[2];
    size_t n = 0;

    out[0] = '\0';
    if (idb_scan(t, &r, &it) != 0) {
        snprintf(out, cap, "scan failed");
        return;
    }
    while (idb_iter_next(it, row, 2) == 1)
        n += (size_t)snprintf(out + n, cap - n, "%s%lld:%.*s", n ? "," : "", (long long)row[0].i,
                              (int)row[1].len, (const char *)row[1].p);
    idb_iter_free(it);
}

#define CHECK_ROWS(t, idx, want)                                                    \
    do {                                                                            \
        char got_[512];                                                             \
        rows_of(t, idx, got_, sizeof got_);                                         \
        CHECK(strcmp(got_, want) == 0);                                             \
        if (strcmp(got_, want) != 0)                                                \
            fprintf(stderr, "  rows: got \"%s\" want \"%s\"\n", got_, want);        \
    } while (0)

static void test_savepoints(idb *db)
{
    idb_txn *t;
    int a = 0, b = 0, c = 0;
    int64_t id = 0;

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(put2(t, 1, "one"), 0);
    CHECK_EQ_INT(idb_savepoint(t, &a), 0);
    CHECK_EQ_INT(a, 1);
    CHECK_EQ_INT(put2(t, 2, "two"), 0);
    CHECK_EQ_INT(put2(t, 1, "uno"), 0); /* replaces a version written before the savepoint */
    CHECK_EQ_INT(idb_savepoint(t, &b), 0);
    CHECK_EQ_INT(b, 2);
    CHECK_EQ_INT(idb_delete(t, "p", &(idb_val){.type = IDB_INT, .i = 2}), 1);
    CHECK_EQ_INT(idb_next_id(t, "p", &id), 0);
    CHECK_EQ_INT(id, 3); /* put 2 moved the counter */
    CHECK_EQ_INT(idb_savepoint(t, &c), 0);
    CHECK_EQ_INT(put2(t, 3, "three"), 0);
    CHECK_ROWS(t, 0, "1:uno,3:three");
    CHECK_ROWS(t, 1, "3:three,1:uno");

    /* back to b: the delete, next_id and row 3 go; c is closed, b stays open */
    CHECK_EQ_INT(idb_savepoint_rollback(t, 2), 0);
    CHECK_ROWS(t, 0, "1:uno,2:two");
    CHECK_ROWS(t, 1, "2:two,1:uno");
    CHECK_EQ_INT(idb_savepoint_rollback(t, 3), IDB_EARG);
    CHECK_EQ_INT(put2(t, 4, "four"), 0);
    CHECK_EQ_INT(idb_savepoint_rollback(t, 2), 0); /* b again */
    CHECK_ROWS(t, 0, "1:uno,2:two");
    /* back to a: row 2, its counter move and "uno" go too */
    CHECK_EQ_INT(idb_savepoint_rollback(t, 1), 0);
    CHECK_ROWS(t, 0, "1:one");
    CHECK_ROWS(t, 1, "1:one");
    CHECK_EQ_INT(idb_next_id(t, "p", &id), 0);
    CHECK_EQ_INT(id, 2); /* the counter as it was at a, plus one */
    /* release keeps the changes; a savepoint opened later still rolls back */
    CHECK_EQ_INT(idb_savepoint_release(t, 1), 0);
    CHECK_EQ_INT(idb_savepoint_release(t, 1), IDB_EARG);
    CHECK_EQ_INT(idb_savepoint(t, &a), 0);
    CHECK_EQ_INT(a, 1);
    CHECK_EQ_INT(put2(t, 5, "five"), 0);
    CHECK_EQ_INT(idb_savepoint_rollback(t, 1), 0);
    CHECK_EQ_INT(idb_savepoint_rollback(t, 0), IDB_EARG);
    CHECK_EQ_INT(idb_savepoint(NULL, &a), IDB_EARG);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);

    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_ROWS(t, 0, "1:one");
    CHECK_ROWS(t, 1, "1:one");
    CHECK_EQ_INT(idb_savepoint(t, &a), IDB_EREADONLY);
    idb_rollback(t);
}

/* A put whose unique-index check fails, on an id table with a key above the counter: the
 * counter must not move (the call is atomic). Then the overlay cap. */
static void test_atomic_calls(idb *db)
{
    idb_txn *t;
    int64_t id = 0, now;
    uint64_t seq0 = 0, seq1 = 0;
    int sp;

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_next_id(t, "p", &now), 0); /* the counter as it stands, plus one */
    CHECK_EQ_INT(put2(t, 1000, "one"), IDB_EEXIST); /* "one" is taken by row 1 */
    CHECK_ROWS(t, 0, "1:one");
    CHECK_EQ_INT(idb_next_id(t, "p", &id), 0);
    CHECK_EQ_INT(id, now + 1); /* not 1001 */
    idb_rollback(t);

    /* the cap: a write past it is IDB_ENOMEM and changes nothing, with or without a savepoint */
    idb_overlay_cap = 3u << 20;
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    {
        static char big[60000];
        int rc = 0, n = 0;

        memset(big, 'x', sizeof big - 1);
        CHECK_EQ_INT(idb_savepoint(t, &sp), 0);
        for (n = 0; n < 1000 && rc == 0; n++) {
            snprintf(big, 16, "%08d", n); /* a different name each, for the unique index */
            big[8] = 'x';
            rc = put2(t, 100 + n, big);
        }
        CHECK_EQ_INT(rc, IDB_ENOMEM);
        CHECK(n > 5 && n < 40);
        CHECK_EQ_INT(idb_get(t, "p", &(idb_val){.type = IDB_INT, .i = 100 + n - 1}, NULL, 0),
                     IDB_ENOTFOUND);
        CHECK_EQ_INT(idb_savepoint_rollback(t, sp), 0);
        CHECK_ROWS(t, 0, "1:one");
    }
    idb_rollback(t);
    idb_overlay_cap = IDB_OVERLAY_CAP;

    /* everything rolled back: the commit writes nothing (the seq stays) */
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_commit(t, &seq0), 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_savepoint(t, &sp), 0);
    CHECK_EQ_INT(put2(t, 7, "seven"), 0);
    CHECK_EQ_INT(idb_next_id(t, "p", &id), 0);
    CHECK_EQ_INT(idb_savepoint_rollback(t, sp), 0);
    CHECK_EQ_INT(idb_commit(t, &seq1), 0);
    CHECK_EQ_INT(seq1, seq0);
}

/* An iterator open across a rollback keeps working (it may see either state), and a schema
 * change made in the transaction is taken back. */
static void test_iter_and_schema(idb *db)
{
    idb_txn *t;
    idb_iter *it;
    idb_range r = {.table = "p"};
    idb_val row[2];
    idb_schema *s;
    int sp, n = 0, rc;
    static const idb_col_def QC[] = {{.name = "k", .type = IDB_INT}};
    idb_table_def q = {.name = "q", .cols = QC, .ncols = 1, .nkey = 1};

    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_savepoint(t, &sp), 0);
    for (int i = 0; i < 50; i++) {
        char name[16];

        snprintf(name, sizeof name, "n%02d", i);
        CHECK_EQ_INT(put2(t, 10 + i, name), 0);
    }
    CHECK_EQ_INT(idb_scan(t, &r, &it), 0);
    CHECK_EQ_INT(idb_iter_next(it, row, 2), 1);
    CHECK_EQ_INT(idb_iter_next(it, row, 2), 1);
    CHECK_EQ_INT(idb_savepoint_rollback(t, sp), 0);
    while ((rc = idb_iter_next(it, row, 2)) == 1)
        n++;
    CHECK_EQ_INT(rc, 0);
    CHECK(n <= 48);
    idb_iter_free(it);

    /* a table created inside the transaction, then rolled back */
    CHECK_EQ_INT(idb_savepoint(t, &sp), 0);
    CHECK_EQ_INT(sp, 2);
    {
        size_t m = idb_undo_call_begin(t);

        CHECK_EQ_INT(idb_txn_schema_edit(t, &s), 0);
        CHECK_EQ_INT(idb_schema_add_table(s, &q), 0);
        CHECK_EQ_INT(idb_txn_schema_set(t, s), 0);
        CHECK_EQ_INT(idb_undo_call_end(t, m, 0), 0);
    }
    CHECK_EQ_INT(idb_put(t, "q", &(idb_val){.type = IDB_INT, .i = 1}, 1), 0);
    CHECK(idb_schema_table(t->schema, "q") != NULL);
    CHECK_EQ_INT(t->schema->gen, t->snap_schema->gen + 1);
    CHECK_EQ_INT(idb_savepoint_rollback(t, sp), 0);
    CHECK(idb_schema_table(t->schema, "q") == NULL);
    CHECK(t->new_schema == NULL);
    CHECK_EQ_INT(idb_put(t, "q", &(idb_val){.type = IDB_INT, .i = 1}, 1), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK(idb_schema_table(t->schema, "q") == NULL);
    CHECK_ROWS(t, 0, "1:one");
    idb_rollback(t);
}

IDB_TEST_MAIN("test_idb_undo")
{
    const char *names[] = {"name"};
    idb_table_def def = {.name = "p", .cols = COLS, .ncols = 2, .nkey = 1, .flags = IDB_KEY_AUTO};
    idb *db;

    snprintf(DIR, sizeof DIR, "%s/undo.idb", idb_test_dir("test_idb_undo"));
    db = open_db();
    if (!db)
        return 1;
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    CHECK_EQ_INT(idb_index_create(db, "p", "p_name", names, 1, 1), 0);
    test_savepoints(db);
    test_atomic_calls(db);
    test_iter_and_schema(db);
    idb_close(db);
    db = open_db(); /* what was committed survives a reopen */
    if (db) {
        idb_txn *t;

        CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
        CHECK_ROWS(t, 0, "1:one");
        CHECK_ROWS(t, 1, "1:one");
        idb_rollback(t);
        idb_close(db);
    }
    return 0;
}
