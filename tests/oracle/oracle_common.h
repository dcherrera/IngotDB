/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file oracle_common.h
 * @brief What the SQLite-oracle statement tests share (test_sql_vm_oracle.c,
 *        test_sql_query_oracle.c): the random source, text buffers, bound values, value
 *        canonical forms, and running one statement on SQLite and on IngotDB.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_ORACLE_COMMON_H
#define IDB_TEST_ORACLE_COMMON_H

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include "ingotdb.h"
#include "sql/codegen.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

#define ORACLE_UNUSED __attribute__((unused))

static long BAD;
static int TRACE; /* --trace 1: print every statement */
static uint64_t RNG;

#define EXPECT(cond, ...)                                                                    \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            if (BAD++ < 12) {                                                                \
                fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);                              \
                fprintf(stderr, __VA_ARGS__);                                                \
                fputc('\n', stderr);                                                         \
            }                                                                                \
        }                                                                                    \
    } while (0)

static ORACLE_UNUSED uint64_t rnd(void)
{
    uint64_t z = (RNG += 0x9e3779b97f4a7c15u);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}

static ORACLE_UNUSED int below(int n)
{
    return n > 0 ? (int)(rnd() % (uint64_t)n) : 0;
}

/* ---- text buffers ---- */

typedef struct {
    char *z;
    size_t n, cap;
} tbuf;

static ORACLE_UNUSED void tb_printf(tbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static ORACLE_UNUSED void tb_printf(tbuf *b, const char *fmt, ...)
{
    va_list ap;
    int k;

    for (;;) {
        va_start(ap, fmt);
        k = vsnprintf(b->z ? b->z + b->n : NULL, b->z ? b->cap - b->n : 0, fmt, ap);
        va_end(ap);
        if (k < 0)
            return;
        if (b->z && b->n + (size_t)k < b->cap) {
            b->n += (size_t)k;
            return;
        }
        size_t cap = (b->cap + (size_t)k + 64) * 2;
        char *z = realloc(b->z, cap);
        if (!z)
            exit(2);
        b->z = z;
        b->cap = cap;
    }
}

/* fmt with its one "%s" replaced by arg (fmt is one of the generator's own templates). */
static ORACLE_UNUSED void tb_fill(tbuf *b, const char *fmt, const char *arg)
{
    const char *at = strstr(fmt, "%s");

    if (!at) {
        tb_printf(b, "%s", fmt);
        return;
    }
    tb_printf(b, "%.*s%s%s", (int)(at - fmt), fmt, arg, at + 2);
}

static ORACLE_UNUSED void tb_reset(tbuf *b)
{
    b->n = 0;
    if (b->z)
        b->z[0] = 0;
}

/* ---- values ---- */

#define NPARAM 8

static idb_sql_value PARAMS[NPARAM];

static ORACLE_UNUSED void random_value(idb_sql_value *v)
{
    static const char *texts[] = {"", "a", "B", "10", " 5", "abc", "x%", "2.5", "-1", "zz", "A"};
    static const int64_t ints[] = {0, 1, 2, 3, 5, 7, 10, -1, -3, 100, INT64_MAX, INT64_MIN, 9007199254740993LL};
    static const double reals[] = {1.5, -0.0, 2.0, 0.1, 1e308, -2.5, 3.0, 100.0};
    int k = below(20);

    idb_sql_value_clear(v);
    if (k < 2) {
        return; /* NULL */
    } else if (k < 9) {
        idb_sql_value_set_int(v, ints[below(k < 6 ? 7 : (int)(sizeof ints / sizeof ints[0]))]);
    } else if (k < 12) {
        idb_sql_value_set_real(v, reals[below((int)(sizeof reals / sizeof reals[0]))]);
    } else if (k < 18) {
        const char *t = texts[below((int)(sizeof texts / sizeof texts[0]))];
        idb_sql_value_set_text(v, t, (int64_t)strlen(t));
    } else {
        idb_sql_value_set_blob(v, k == 18 ? "\x00" : "AB", k == 18 ? 1 : 2);
    }
}

static ORACLE_UNUSED void canon(tbuf *b, int type, int64_t i, double r, const unsigned char *z, int n)
{
    uint64_t bits;

    switch (type) {
    case SQLITE_INTEGER:
        tb_printf(b, "i:%lld", (long long)i);
        break;
    case SQLITE_FLOAT:
        memcpy(&bits, &r, 8);
        tb_printf(b, "r:%016llx", (unsigned long long)bits);
        break;
    case SQLITE_TEXT:
    case SQLITE_BLOB:
        tb_printf(b, "%c:", type == SQLITE_TEXT ? 't' : 'b');
        for (int k = 0; k < n; k++)
            tb_printf(b, "%02x", z[k]);
        break;
    default:
        tb_printf(b, "n");
    }
}

static ORACLE_UNUSED void canon_sq(tbuf *b, sqlite3_stmt *st, int c)
{
    int t = sqlite3_column_type(st, c);
    const unsigned char *z = t == SQLITE_BLOB ? sqlite3_column_blob(st, c) : sqlite3_column_text(st, c);

    canon(b, t, sqlite3_column_int64(st, c), sqlite3_column_double(st, c), z, sqlite3_column_bytes(st, c));
}

static ORACLE_UNUSED void canon_idb(tbuf *b, idb_sql_value *v)
{
    canon(b, v->type, v->i, v->r, (const unsigned char *)v->z, v->n);
}

/* ---- the two sides ---- */

typedef struct {
    sqlite3 *sq;
    idb *db;
    idb_sql_conn *c, *off; /* planner on, planner off */
    char dir[700];
} sides;

static ORACLE_UNUSED int open_idb(sides *s)
{
    idb_opts o = {0};
    char err[200];

    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    if (idb_open(s->dir, &o, &s->db, err, sizeof err) != 0)
        return -1;
    if (idb_sql_conn_open(s->db, &s->c) || idb_sql_conn_open(s->db, &s->off))
        return -1;
    idb_sql_conn_set_plan(s->off, IDB_SQL_PLAN_SCAN);
    return 0;
}

static ORACLE_UNUSED void close_idb(sides *s)
{
    idb_sql_conn_close(s->off);
    idb_sql_conn_close(s->c);
    idb_close(s->db);
    s->off = s->c = NULL;
    s->db = NULL;
}

/* One execution's result: "P<rc>:<msg>" when it did not prepare, else the rows (one per
 * line, sorted unless ordered), then "R<rc>/<ext>:<msg>". */
typedef struct {
    tbuf rows, tail;
    int prepared, nrows;
} result;

static ORACLE_UNUSED int cmp_lines(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static ORACLE_UNUSED void sort_rows(tbuf *b)
{
    char **v = NULL;
    size_t n = 0;
    tbuf o = {0};

    for (char *p = b->z, *e; p && *p; p = e + 1) {
        e = strchr(p, '\n');
        *e = 0;
        v = realloc(v, sizeof *v * (n + 1));
        v[n++] = p;
    }
    if (n > 1)
        qsort(v, n, sizeof *v, cmp_lines);
    for (size_t i = 0; i < n; i++)
        tb_printf(&o, "%s\n", v[i]);
    free(v);
    tb_reset(b);
    if (o.z)
        tb_printf(b, "%s", o.z);
    free(o.z);
}

static ORACLE_UNUSED void run_sq(sqlite3 *db, const char *sql, int nparam, int ordered, result *r)
{
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);

    tb_reset(&r->rows);
    tb_reset(&r->tail);
    r->nrows = 0;
    r->prepared = rc == SQLITE_OK;
    if (rc != SQLITE_OK) {
        tb_printf(&r->tail, "P%d:%s", rc, sqlite3_errmsg(db));
        return;
    }
    for (int i = 0; i < nparam && i < sqlite3_bind_parameter_count(st); i++) {
        idb_sql_value *v = &PARAMS[i];
        if (v->type == IDB_SQL_INTEGER)
            sqlite3_bind_int64(st, i + 1, v->i);
        else if (v->type == IDB_SQL_FLOAT)
            sqlite3_bind_double(st, i + 1, v->r);
        else if (v->type == IDB_SQL_TEXT)
            sqlite3_bind_text(st, i + 1, v->n ? v->z : "", v->n, SQLITE_TRANSIENT);
        else if (v->type == IDB_SQL_BLOB)
            sqlite3_bind_blob(st, i + 1, v->n ? v->z : "", v->n, SQLITE_TRANSIENT);
    }
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        for (int c = 0; c < sqlite3_column_count(st); c++) {
            if (c)
                tb_printf(&r->rows, ",");
            canon_sq(&r->rows, st, c);
        }
        tb_printf(&r->rows, "\n");
        r->nrows++;
    }
    tb_printf(&r->tail, "R%d/%d:%s", rc, rc == SQLITE_DONE ? 0 : sqlite3_extended_errcode(db),
              rc == SQLITE_DONE ? "" : sqlite3_errmsg(db));
    sqlite3_finalize(st);
    if (!ordered)
        sort_rows(&r->rows);
}

static ORACLE_UNUSED void run_idb(idb_sql_conn *c, const char *sql, int nparam, int ordered, result *r)
{
    idb_sql_prep *st = NULL;
    int rc = idb_sql_prepare(c, sql, -1, &st, NULL);

    tb_reset(&r->rows);
    tb_reset(&r->tail);
    r->nrows = 0;
    r->prepared = rc == IDB_VM_OK && st;
    if (!r->prepared) {
        tb_printf(&r->tail, "P%d:%s", rc, idb_sql_conn_errmsg(c));
        return;
    }
    for (int i = 0; i < nparam && i < idb_sql_bind_count(st); i++)
        idb_sql_bind(st, i + 1, &PARAMS[i]);
    while ((rc = idb_sql_prep_step(st)) == IDB_VM_ROW) {
        for (int k = 0; k < idb_sql_prep_column_count(st); k++) {
            if (k)
                tb_printf(&r->rows, ",");
            canon_idb(&r->rows, idb_sql_column_value(st, k));
        }
        tb_printf(&r->rows, "\n");
        r->nrows++;
    }
    tb_printf(&r->tail, "R%d/%d:%s", rc, rc == IDB_VM_DONE ? 0 : idb_sql_conn_errcode(c),
              rc == IDB_VM_DONE ? "" : idb_sql_conn_errmsg(c));
    idb_sql_prep_finalize(st);
    if (!ordered)
        sort_rows(&r->rows);
}

#endif /* IDB_TEST_ORACLE_COMMON_H */
