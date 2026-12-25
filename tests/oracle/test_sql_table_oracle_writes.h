/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_table_oracle_writes.h
 * @brief Part 3 of test_sql_table_oracle.c (included once): random write transactions with
 *        savepoints on SQLite (as SQL) and on IngotDB (storage calls), compared after every
 *        statement.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * Tables (made by the DDL part): t(a INTEGER PRIMARY KEY, b UNIQUE, c) with t_c(c), t_bc
 * UNIQUE(b, c), t_a(a); s(id INTEGER PRIMARY KEY AUTOINCREMENT, v UNIQUE). Storage columns:
 * t = rowid, a (NULL), b, c; s = rowid, id (NULL), v.
 */

typedef struct {
    long stmts, conflicts, new_rowids, savepoints, sp_rollbacks, commits, rollbacks, reopens;
} wstats;

static wstats W;

/* A value from a small domain, so unique conflicts (and 1 == 1.0) are common. */
static idb_val small_val(uint8_t *buf)
{
    static const char *const text[] = {"1", "a", "", "a\0b"};
    static const size_t tlen[] = {1, 1, 0, 3};
    idb_val v = {.type = IDB_NULL};
    uint64_t k = rng_below(&R, 4);

    switch (rng_below(&R, 6)) {
    case 0:
        break;
    case 1:
    case 2:
        v = (idb_val){.type = IDB_INT, .i = (int64_t)rng_below(&R, 6)};
        break;
    case 3:
        v = (idb_val){.type = IDB_REAL, .r = rng_below(&R, 3) ? (double)rng_below(&R, 6) : 1.5};
        break;
    default:
        memcpy(buf, text[k], tlen[k]);
        v = (idb_val){.type = rng_below(&R, 3) ? IDB_TEXT : IDB_BLOB, .p = buf, .len = tlen[k]};
        break;
    }
    return v;
}

static int same_val(sqlite3_stmt *st, int col, const idb_val *v)
{
    int type = sqlite3_column_type(st, col);
    const void *p;
    int n;

    switch (type) {
    case SQLITE_NULL:
        return v->type == IDB_NULL;
    case SQLITE_INTEGER:
        return v->type == IDB_INT && v->i == sqlite3_column_int64(st, col);
    case SQLITE_FLOAT:
        return v->type == IDB_REAL && !(v->r < sqlite3_column_double(st, col)) &&
               !(v->r > sqlite3_column_double(st, col));
    default:
        p = type == SQLITE_TEXT ? (const void *)sqlite3_column_text(st, col)
                                : sqlite3_column_blob(st, col);
        n = sqlite3_column_bytes(st, col);
        return v->type == (type == SQLITE_TEXT ? IDB_TEXT : IDB_BLOB) && v->len == (size_t)n &&
               (n == 0 || memcmp(p, v->p, (size_t)n) == 0);
    }
}

/* Table contents (SQLite query vs an IngotDB scan of the storage columns cols[]), row by row. */
static void same_rows(sqlite3 *db, idb_txn *t, const char *sql, const char *table,
                      const char *index, const int *cols, int ncols, const char *when)
{
    idb_range r = {.table = table, .index = index};
    idb_val row[4];
    sqlite3_stmt *st;
    idb_iter *it;
    long n = 0;
    int a, b = 0;

    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (idb_scan(t, &r, &it) != 0) {
        EXPECT(0, "%s: scan %s failed", when, table);
        sqlite3_finalize(st);
        return;
    }
    for (;;) {
        a = sqlite3_step(st) == SQLITE_ROW;
        b = idb_iter_next(it, row, idb_schema_table(t->schema, table)->ncols);
        if (!a || b != 1)
            break;
        for (int c = 0; c < ncols; c++)
            EXPECT(same_val(st, c, &row[cols[c]]), "%s: %s row %ld column %d differs", when,
                   index ? index : table, n, c);
        n++;
    }
    EXPECT(!a && b == 0, "%s: %s: SQLite %s, IngotDB %d after %ld rows", when,
           index ? index : table, a ? "has more" : "ended", b, n);
    idb_iter_free(it);
    sqlite3_finalize(st);
}

static void compare_state(sqlite3 *db, idb_txn *t, const char *when)
{
    static const int TC[] = {0, 2, 3}, TI[] = {0}, SC[] = {0, 2};

    same_rows(db, t, "SELECT a, b, c FROM t ORDER BY a", "t", NULL, TC, 3, when);
    same_rows(db, t, "SELECT a FROM t ORDER BY b, a", "t", "sqlite_autoindex_t_1", TI, 1, when);
    same_rows(db, t, "SELECT a FROM t ORDER BY c, a", "t", "t_c", TI, 1, when);
    same_rows(db, t, "SELECT id, v FROM s ORDER BY id", "s", NULL, SC, 2, when);
}

/* Run one statement on SQLite: its rc (DONE / CONSTRAINT / ...). */
static int sq(sqlite3 *db, const char *sql, const idb_val *vals, int n)
{
    sqlite3_stmt *st;
    int rc;

    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    for (int i = 0; i < n; i++)
        bind_val(st, i + 1, &vals[i]);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc;
}

/* INSERT into t or s, a new rowid (NULL) or an explicit one. */
static void op_insert(sqlite3 *db, idb_txn *t, int on_s)
{
    uint8_t b1[8], b2[8];
    idb_val rowid = rng_below(&R, 2) ? (idb_val){.type = IDB_NULL}
                                     : (idb_val){.type = IDB_INT, .i = (int64_t)rng_below(&R, 34) - 3};
    idb_val b = small_val(b1), c = small_val(b2), row[4];
    int64_t id = 0;
    int src, rc;

    if (on_s) {
        idb_val v2[2] = {rowid, b};

        src = sq(db, "INSERT INTO s(id, v) VALUES(?, ?)", v2, 2);
    } else {
        idb_val v3[3] = {rowid, b, c};

        src = sq(db, "INSERT INTO t(a, b, c) VALUES(?, ?, ?)", v3, 3);
    }
    rc = rowid.type == IDB_NULL ? idb_sql_rowid_new(t, on_s ? "s" : "t", &id) : 0;
    if (rowid.type != IDB_NULL)
        id = rowid.i;
    W.new_rowids += rowid.type == IDB_NULL;
    row[0] = (idb_val){.type = IDB_INT, .i = id};
    row[1] = (idb_val){.type = IDB_NULL};
    row[2] = b;
    row[3] = c;
    if (rc == 0)
        rc = idb_put_new(t, on_s ? "s" : "t", row, on_s ? 3 : 4);
    EXPECT((src == SQLITE_DONE) == (rc == 0), "insert %s rowid %lld: SQLite %d, IngotDB %s",
           on_s ? "s" : "t", (long long)id, src, idb_error_name(rc));
    if (src == SQLITE_DONE && rc == 0)
        EXPECT(sqlite3_last_insert_rowid(db) == id, "insert %s: SQLite rowid %lld, IngotDB %lld",
               on_s ? "s" : "t", (long long)sqlite3_last_insert_rowid(db), (long long)id);
    W.conflicts += src == SQLITE_CONSTRAINT;
}

static void op_update(sqlite3 *db, idb_txn *t)
{
    uint8_t b1[8], b2[8];
    idb_val key = {.type = IDB_INT, .i = (int64_t)rng_below(&R, 34) - 3};
    idb_val vals[3] = {small_val(b1), small_val(b2), key};
    int cols[2] = {2, 3};
    int src = sq(db, "UPDATE t SET b = ?, c = ? WHERE a = ?", vals, 3);
    int rc = idb_update(t, "t", &key, cols, vals, 2);

    if (rc == IDB_ENOTFOUND)
        rc = 0; /* SQLite: no row, no change */
    EXPECT((src == SQLITE_DONE) == (rc == 0), "update %lld: SQLite %d, IngotDB %s",
           (long long)key.i, src, idb_error_name(rc));
    W.conflicts += src == SQLITE_CONSTRAINT;
}

static void op_delete(sqlite3 *db, idb_txn *t, int on_s)
{
    idb_val key = {.type = IDB_INT, .i = (int64_t)rng_below(&R, 34) - 3};
    int src = sq(db, on_s ? "DELETE FROM s WHERE id = ?" : "DELETE FROM t WHERE a = ?", &key, 1);
    int rc = idb_delete(t, on_s ? "s" : "t", &key);

    EXPECT(src == SQLITE_DONE && rc >= 0 && sqlite3_changes(db) == rc, "delete: SQLite %d/%d, "
           "IngotDB %d", src, sqlite3_changes(db), rc);
}

static void op_savepoint(sqlite3 *db, idb_txn *t, int *depth)
{
    char sql[64];
    int sp = 0, k;

    if (*depth < 5 && rng_below(&R, 2) == 0) {
        snprintf(sql, sizeof sql, "SAVEPOINT sp%d", *depth + 1);
        EXPECT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK, "%s", sql);
        EXPECT(idb_savepoint(t, &sp) == 0 && sp == *depth + 1, "savepoint %d", sp);
        (*depth)++;
        W.savepoints++;
        return;
    }
    if (*depth == 0)
        return;
    k = 1 + (int)rng_below(&R, (uint64_t)*depth);
    if (rng_below(&R, 3)) {
        snprintf(sql, sizeof sql, "ROLLBACK TO sp%d", k);
        EXPECT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK, "%s", sql);
        EXPECT(idb_savepoint_rollback(t, k) == 0, "rollback to %d", k);
        *depth = k;
        W.sp_rollbacks++;
    } else {
        snprintf(sql, sizeof sql, "RELEASE sp%d", k);
        EXPECT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK, "%s", sql);
        EXPECT(idb_savepoint_release(t, k) == 0, "release %d", k);
        *depth = k - 1;
    }
}

static void writes(sqlite3 *db, idb **idb_db, const idb_opts *o, long ntxn)
{
    for (long x = 0; x < ntxn && BAD == 0; x++) {
        int nops = 1 + (int)rng_below(&R, 12), depth = 0;
        idb_txn *t;
        char when[64];

        if (rng_below(&R, 50) == 0) {
            idb_close(*idb_db);
            *idb_db = NULL;
            CHECK_EQ_INT(idb_open(DIR, o, idb_db, NULL, 0), 0);
            if (!*idb_db)
                return;
            W.reopens++;
        }
        sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
        CHECK_EQ_INT(idb_begin(*idb_db, IDB_WRITE, &t), 0);
        for (int i = 0; i < nops && BAD == 0; i++, W.stmts++) {
            switch (rng_below(&R, 8)) {
            case 0:
            case 1:
                op_insert(db, t, 0);
                break;
            case 2:
                op_insert(db, t, 1);
                break;
            case 3:
                op_update(db, t);
                break;
            case 4:
                op_delete(db, t, (int)rng_below(&R, 2));
                break;
            default:
                op_savepoint(db, t, &depth);
                break;
            }
            snprintf(when, sizeof when, "txn %ld stmt %d", x, i);
            compare_state(db, t, when);
        }
        if (rng_below(&R, 5) == 0) {
            sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
            idb_rollback(t);
            W.rollbacks++;
        } else {
            EXPECT(sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK, "commit");
            EXPECT(idb_commit(t, NULL) == 0, "commit");
            W.commits++;
        }
        CHECK_EQ_INT(idb_begin(*idb_db, IDB_READ, &t), 0);
        compare_state(db, t, "after the transaction");
        idb_rollback(t);
    }
    printf("oracle writes: %ld statements, %ld conflicts, %ld new rowids, %ld savepoints (%ld "
           "rolled back to), %ld commits, %ld rollbacks, %ld reopens, %ld mismatches\n",
           W.stmts, W.conflicts, W.new_rowids, W.savepoints, W.sp_rollbacks, W.commits,
           W.rollbacks, W.reopens, BAD);
    CHECK(W.conflicts > 0 && W.sp_rollbacks > 0 && W.new_rowids > 0);
}
