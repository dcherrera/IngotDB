/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file compat_util.h
 * @brief Transcript helpers for compat_calls.c, written against sqlite3.h names (the file that
 *        includes this has already included sqlite3.h or idb_sqlite_compat.h): a call's result
 *        with the connection's error state, rows, and every accessor's view of one value.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#ifndef IDB_COMPAT_UTIL_H
#define IDB_COMPAT_UTIL_H

#include <stdio.h>

/* A result and the error state after it: code, extended code, message. */
static void st(sqlite3 *db, const char *what, int rc)
{
    if (!db) {
        printf("%s rc=%d\n", what, rc);
        return;
    }
    printf("%s rc=%d ec=%d/%d '%s'\n", what, rc, sqlite3_errcode(db), sqlite3_extended_errcode(db),
           sqlite3_errmsg(db));
}

static double zero(void)
{
    static volatile double z = 0.0;
    return z;
}

static void put_text(const unsigned char *z, int n)
{
    putchar('\'');
    for (int i = 0; i < n; i++) {
        if (z[i] < 0x20 || z[i] >= 0x7f)
            printf("\\x%02x", z[i]);
        else
            putchar(z[i]);
    }
    putchar('\'');
}

/* One value by its own type (bytes after the pointer, as the stores read it). */
static void put_col(sqlite3_stmt *s, int i)
{
    switch (sqlite3_column_type(s, i)) {
    case SQLITE_INTEGER:
        printf("i%lld", (long long)sqlite3_column_int64(s, i));
        break;
    case SQLITE_FLOAT:
        printf("r%.17g", sqlite3_column_double(s, i));
        break;
    case SQLITE_TEXT: {
        const unsigned char *z = sqlite3_column_text(s, i);
        printf("t");
        put_text(z, sqlite3_column_bytes(s, i));
        break;
    }
    case SQLITE_BLOB: {
        const unsigned char *b = sqlite3_column_blob(s, i);
        int n = sqlite3_column_bytes(s, i);
        printf("b");
        for (int k = 0; k < n; k++)
            printf("%02x", b[k]);
        if (!b)
            printf("(NULL)");
        break;
    }
    default:
        printf("n");
    }
}

static int step_one(sqlite3 *db, sqlite3_stmt *s, const char *pre)
{
    int rc = sqlite3_step(s);

    printf("%sstep rc=%d", pre, rc);
    if (rc == SQLITE_ROW) {
        for (int i = 0; i < sqlite3_column_count(s); i++) {
            putchar(' ');
            put_col(s, i);
        }
    }
    printf(" ec=%d '%s'\n", sqlite3_extended_errcode(db), sqlite3_errmsg(db));
    return rc;
}

static void step_all(sqlite3 *db, sqlite3_stmt *s, const char *pre)
{
    if (!s) {
        printf("%sno statement\n", pre);
        return;
    }
    while (step_one(db, s, pre) == SQLITE_ROW) {
    }
}

static void print_query(sqlite3 *db, const char *sql, const char *pre)
{
    sqlite3_stmt *s = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &s, NULL);

    if (rc != SQLITE_OK) {
        printf("%sprepare rc=%d '%s'\n", pre, rc, sqlite3_errmsg(db));
        return;
    }
    step_all(db, s, pre);
    sqlite3_finalize(s);
}

/* Every accessor on column i, in the order a store might call them (type first). */
static void conversions(sqlite3_stmt *s, int i)
{
    int t0 = sqlite3_column_type(s, i);
    long long i64 = (long long)sqlite3_column_int64(s, i);
    int i32 = sqlite3_column_int(s, i);
    double d = sqlite3_column_double(s, i);
    int t1 = sqlite3_column_type(s, i);
    const void *b = sqlite3_column_blob(s, i);
    int nb = sqlite3_column_bytes(s, i);
    const unsigned char *z = sqlite3_column_text(s, i);
    int nz = sqlite3_column_bytes(s, i);
    int t2 = sqlite3_column_type(s, i);

    printf("  col %d type %d/%d/%d int64 %lld int %d double %.17g blob %s bytes %d text ", i, t0,
           t1, t2, i64, i32, d, b ? "set" : "NULL", nb);
    if (z)
        put_text(z, nz);
    else
        printf("NULL");
    printf(" bytes %d\n", nz);
}

/* The text first, then the numbers (a column read as text, then parsed). */
static void conversions_text_first(sqlite3_stmt *s, int i)
{
    const unsigned char *z = sqlite3_column_text(s, i);
    int nz = sqlite3_column_bytes(s, i);
    int t = sqlite3_column_type(s, i);
    long long i64 = (long long)sqlite3_column_int64(s, i);
    double d = sqlite3_column_double(s, i);

    printf("  text-first %d %s bytes %d type %d int64 %lld double %.17g\n", i, z ? "set" : "NULL",
           nz, t, i64, d);
}

#endif /* IDB_COMPAT_UTIL_H */
