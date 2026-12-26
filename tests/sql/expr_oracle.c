/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_oracle.c
 * @brief The expression differential (spec v2 §22, §26.4): SQLite 3.54.0 (fetched by
 *        tests/sql/fetch_oracle.sh, test-only) and IngotDB's evaluator run the same statements
 *        and their canonical results (expr_run.h) must be identical: types, integer values, REAL
 *        bits, text and blob bytes, error messages and prepare-time error offsets.
 *
 * @status Test tool (make expr-oracle); never linked into the library.
 * @issues None
 * @todo None
 *
 *   expr_oracle cases  FIXTURE FILE...     statements of FILE (one per line) on both sides
 *   expr_oracle golden FIXTURE FILE        SQLite's results as "<result>\t<sql>" lines
 *   expr_oracle self   FIXTURE FILE        IngotDB's results in the same form (for cases SQLite
 *                                          has no answer to: IngotDB's "unsupported" refusals)
 *   expr_oracle fuzz   SEED N              N random statements (no FROM with parameters,
 *                                          scalar and aggregate over random typed tables)
 *   expr_oracle real   SEED N              N random doubles: real -> text, quote(), and text ->
 *                                          REAL / INTEGER / NUMERIC casts of their texts
 *   expr_oracle date   SEED N              N random date/time calls (Phase 12b)
 *   expr_oracle printf SEED N              N random printf() / format() calls
 *   expr_oracle limit  SEED N              the same with SQLITE_LIMIT_LENGTH = ER_SMALL_LIMIT
 *   expr_oracle digest KIND SEED N         the FNV-1a digest of SQLite's results for a stream
 *                                          (fuzz, real, date, printf, limit: the values
 *                                          tests/test_sql_expr.c checks IngotDB against)
 * Every mode pins 'now' (ER_NOW_JDMS, through the VFS clock) and TZ (ER_TZ) on both sides, and
 * local time to the bench's fake zone (SQLite's LOCALTIME_FAULT hook); a leading --real-tz uses
 * the C library's localtime under ER_TZ on both sides instead.
 * FIXTURE is a file of CREATE TABLE t / INSERT statements, or "-" for none.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"

#include "sql/expr_run.h"
#include "sql/affinity.h"
#include "sql/fmt_real.h"
#include "sql/num.h"

#define NPARAMS 6

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *z = malloc((size_t)n + 1);
    if (z && fread(z, 1, (size_t)n, f) != (size_t)n) {
        free(z);
        z = NULL;
    }
    if (z)
        z[n] = 0;
    fclose(f);
    return z;
}

static void sqlite_value(er_buf *b, sqlite3_stmt *st, int i)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    switch (sqlite3_column_type(st, i)) {
    case SQLITE_INTEGER:
        idb_sql_value_set_int(&v, sqlite3_column_int64(st, i));
        break;
    case SQLITE_FLOAT:
        idb_sql_value_set_real(&v, sqlite3_column_double(st, i));
        break;
    case SQLITE_TEXT: {
        const char *z = (const char *)sqlite3_column_text(st, i);
        idb_sql_value_set_text(&v, z, sqlite3_column_bytes(st, i));
        break;
    }
    case SQLITE_BLOB: {
        const void *z = sqlite3_column_blob(st, i);
        idb_sql_value_set_blob(&v, z, sqlite3_column_bytes(st, i));
        break;
    }
    default:
        break;
    }
    er_buf_value(b, &v);
    idb_sql_value_clear(&v);
}

static void bind_value(sqlite3_stmt *st, int i, const idb_sql_value *v)
{
    switch (v->type) {
    case IDB_SQL_INTEGER: sqlite3_bind_int64(st, i, v->i); break;
    case IDB_SQL_FLOAT: sqlite3_bind_double(st, i, v->r); break;
    case IDB_SQL_TEXT: sqlite3_bind_text(st, i, v->z, v->n, SQLITE_TRANSIENT); break;
    case IDB_SQL_BLOB:
        if (v->zero)
            sqlite3_bind_zeroblob(st, i, v->n);
        else
            sqlite3_bind_blob(st, i, v->z, v->n, SQLITE_TRANSIENT);
        break;
    default: sqlite3_bind_null(st, i); break;
    }
}

static void run_sqlite(sqlite3 *db, const char *sql, const idb_sql_value *params, int nparams,
                       er_buf *out)
{
    sqlite3_stmt *st = NULL;
    int rc;

    er_buf_reset(out);
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        er_buf_printf(out, "error@%d: %s", sqlite3_error_offset(db), sqlite3_errmsg(db));
        sqlite3_finalize(st);
        return;
    }
    for (int i = 0; i < nparams && i < sqlite3_bind_parameter_count(st); i++)
        bind_value(st, i + 1, &params[i]);
    er_buf_add(out, "ok", 2);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        er_buf_add(out, "[", 1);
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            if (i)
                er_buf_add(out, ",", 1);
            sqlite_value(out, st, i);
        }
        er_buf_add(out, "]", 1);
    }
    if (rc != SQLITE_DONE)
        er_buf_printf(out, " error: %s", sqlite3_errmsg(db));
    sqlite3_finalize(st);
}

static sqlite3 *open_db(void)
{
    sqlite3 *db = NULL;

    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        fprintf(stderr, "sqlite3_open failed\n");
        exit(2);
    }
    return db;
}

/* Load FIXTURE into both sides ("-" = none). */
static int load_fixture(const char *path, sqlite3 *db, er_table *t, int *have)
{
    char err[512];

    *have = 0;
    if (strcmp(path, "-") == 0)
        return 0;
    char *sql = slurp(path);
    if (!sql) {
        fprintf(stderr, "cannot read %s\n", path);
        return -1;
    }
    char *msg = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &msg) != SQLITE_OK) {
        fprintf(stderr, "%s: sqlite: %s\n", path, msg);
        sqlite3_free(msg);
        free(sql);
        return -1;
    }
    if (er_table_load(t, sql, err, sizeof err)) {
        fprintf(stderr, "%s: ingotdb: %s\n", path, err);
        free(sql);
        return -1;
    }
    free(sql);
    *have = 1;
    return 0;
}

/* Each non-empty, non-comment line of a case file is one statement. */
static int each_line(char *text, int (*fn)(void *, const char *), void *user)
{
    int bad = 0;

    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (line[0] == 0 || (line[0] == '-' && line[1] == '-'))
            continue;
        bad += fn(user, line);
    }
    return bad;
}

typedef struct {
    sqlite3 *db;
    er_table *t;
    int golden;     /* 1: print SQLite's results; 2: print IngotDB's */
    er_buf a, b;
} case_ctx;

static int one_case(void *user, const char *sql)
{
    case_ctx *c = user;

    if (c->golden == 2) {
        er_run_ingot(sql, c->t, NULL, 0, &c->b);
        printf("%s\t%s\n", c->b.z, sql);
        return 0;
    }
    run_sqlite(c->db, sql, NULL, 0, &c->a);
    if (c->golden) {
        printf("%s\t%s\n", c->a.z, sql);
        return 0;
    }
    er_run_ingot(sql, c->t, NULL, 0, &c->b);
    if (strcmp(c->a.z, c->b.z) == 0)
        return 0;
    printf("MISMATCH %s\n  sqlite:  %s\n  ingotdb: %s\n", sql, c->a.z, c->b.z);
    return 1;
}

static int cmd_cases(int argc, char **argv, int golden)
{
    case_ctx c = {0};
    er_table t;
    int have, bad = 0, n = 0;

    er_table_init(&t);
    c.db = open_db();
    if (load_fixture(argv[0], c.db, &t, &have))
        return 2;
    c.t = have ? &t : NULL;
    c.golden = golden;
    for (int i = 1; i < argc; i++) {
        char *text = slurp(argv[i]);
        if (!text) {
            fprintf(stderr, "cannot read %s\n", argv[i]);
            return 2;
        }
        for (char *p = text; *p; p++)
            n += *p == '\n';
        bad += each_line(text, one_case, &c);
        free(text);
    }
    if (!golden)
        printf("cases: %d lines, %d mismatches\n", n, bad);
    er_buf_free(&c.a);
    er_buf_free(&c.b);
    er_table_free(&t);
    sqlite3_close(c.db);
    return bad ? 1 : 0;
}

/* ---- fuzz: the shared stream, SQLite mirrors each random table ---- */

typedef struct {
    sqlite3 *db;
} mirror;

static void mirror_schema(void *user, const er_table *t)
{
    mirror *m = user;
    er_buf b = {0};

    if (m->db)
        sqlite3_close(m->db);
    m->db = open_db(); /* a fresh connection: last_insert_rowid / changes start at 0 */
    er_buf_printf(&b, "CREATE TABLE t(");
    for (int i = 0; i < t->ncols; i++)
        er_buf_printf(&b, "%s%s %s", i ? ", " : "", t->name[i], t->type[i]);
    er_buf_printf(&b, ")");
    if (sqlite3_exec(m->db, b.z, NULL, NULL, NULL) != SQLITE_OK) {
        fprintf(stderr, "create: %s\n", sqlite3_errmsg(m->db));
        exit(2);
    }
    er_buf_free(&b);
}

static void mirror_row(void *user, const er_table *t, const idb_sql_value *raw)
{
    mirror *m = user;
    er_buf b = {0};
    sqlite3_stmt *st = NULL;

    er_buf_printf(&b, "INSERT INTO t VALUES (");
    for (int i = 0; i < t->ncols; i++)
        er_buf_printf(&b, "%s?", i ? ", " : "");
    er_buf_printf(&b, ")");
    sqlite3_prepare_v2(m->db, b.z, -1, &st, NULL);
    for (int i = 0; i < t->ncols; i++)
        bind_value(st, i + 1, &raw[i]);
    if (sqlite3_step(st) != SQLITE_DONE) {
        fprintf(stderr, "insert: %s\n", sqlite3_errmsg(m->db));
        exit(2);
    }
    sqlite3_finalize(st);
    er_buf_free(&b);
}

static void print_context(const er_fuzz *f)
{
    er_buf b = {0};

    for (int i = 0; i < f->nparams; i++) {
        er_buf_printf(&b, "%s?%d=", i ? " " : "", i + 1);
        er_buf_value(&b, &f->params[i]);
    }
    printf("  params:  %s\n", b.z ? b.z : "");
    if (f->from_table) {
        er_buf_reset(&b);
        for (int i = 0; i < f->t.ncols; i++)
            er_buf_printf(&b, "%s%s %s", i ? ", " : "", f->t.name[i], f->t.type[i]);
        printf("  table:   t(%s), %d rows\n", b.z, f->t.nrows);
    }
    er_buf_free(&b);
}

/* Walk the stream; digest != NULL: only hash SQLite's results. */
static int cmd_fuzz(uint64_t seed, long n, uint64_t *digest)
{
    er_rng r = {seed};
    er_fuzz f;
    mirror m = {NULL};
    er_table_sink sink = {mirror_schema, mirror_row, &m};
    er_buf a = {0}, b = {0};
    long bad = 0, errors = 0;
    uint64_t h = 0xcbf29ce484222325u;

    er_fuzz_init(&f);
    for (long i = 0; i < n; i++) {
        er_fuzz_next(&f, &r, i, &sink);
        run_sqlite(m.db, f.sql.z, f.params, f.nparams, &a);
        errors += strncmp(a.z, "ok", 2) != 0 || strstr(a.z, " error: ") != NULL;
        if (digest) {
            h = er_fnv(h, f.sql.z, f.sql.n);
            h = er_fnv(h, a.z, a.n);
            continue;
        }
        er_run_ingot(f.sql.z, &f.t, f.params, f.nparams, &b);
        if (strcmp(a.z, b.z) != 0 && bad++ < 40) {
            printf("MISMATCH #%ld %s\n  sqlite:  %s\n  ingotdb: %s\n", i, f.sql.z, a.z, b.z);
            print_context(&f);
        }
    }
    if (digest)
        *digest = h;
    else
        printf("fuzz: seed %llu, %ld statements (%ld errors on both sides), %ld mismatches\n",
               (unsigned long long)seed, n, errors, bad);
    er_buf_free(&a);
    er_buf_free(&b);
    er_fuzz_free(&f);
    sqlite3_close(m.db);
    return bad ? 1 : 0;
}

/* ---- real <-> text ---- */

static const char *col_text(sqlite3_stmt *st, int i, int *n)
{
    *n = sqlite3_column_bytes(st, i);
    return (const char *)sqlite3_column_text(st, i);
}

/* Cast text (n bytes) on IngotDB's side to aff; the canonical value into out. */
static void ingot_cast(const char *z, int n, int aff, er_buf *out)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    idb_sql_value_set_text(&v, z, n);
    idb_sql_cast(&v, aff);
    er_buf_value(out, &v);
    idb_sql_value_clear(&v);
}

static int cmd_real(uint64_t seed, long n, uint64_t *digest)
{
    sqlite3 *db = open_db();
    sqlite3_stmt *render = NULL, *parse = NULL;
    er_rng r = {seed};
    er_buf a = {0}, b = {0};
    long bad = 0;
    uint64_t h = 0xcbf29ce484222325u;

    sqlite3_prepare_v2(db, "SELECT CAST(?1 AS TEXT), quote(?1)", -1, &render, NULL);
    sqlite3_prepare_v2(db, "SELECT CAST(?1 AS REAL), CAST(?1 AS INTEGER), CAST(?1 AS NUMERIC)",
                       -1, &parse, NULL);
    for (long i = 0; i < n; i++) {
        double d = er_gen_double(&r);
        char ours[IDB_SQL_REAL_TEXT_MAX], q[64], txt[96];
        int len, qlen, tn;

        sqlite3_bind_double(render, 1, d);
        sqlite3_step(render);
        const char *s1 = col_text(render, 0, &len), *s2 = col_text(render, 1, &qlen);
        if (digest) {
            h = er_fnv(h, s1, (size_t)len);
            h = er_fnv(h, "\n", 1);
        } else {
            int on = idb_sql_real_to_text(d, 17, ours);
            idb_sql_sbuf sb;
            sb_init(&sb, q, sizeof q);
            idb_sql_fmt_real(&sb, d, 'g', 17, IDB_SQL_FMT_ALT2 | IDB_SQL_FMT_ZEROPAD);
            if ((on != len || memcmp(ours, s1, (size_t)len)) && bad++ < 40)
                printf("RENDER %a: sqlite %s, ingotdb %s\n", d, s1, ours);
            if (((int)sb.len != qlen || memcmp(q, s2, (size_t)qlen)) && bad++ < 40)
                printf("QUOTE %a: sqlite %s, ingotdb %s\n", d, s2, q);
        }
        sqlite3_reset(render);

        tn = er_gen_numtext(&r, d, txt, (int)sizeof txt);
        sqlite3_bind_text(parse, 1, txt, tn, SQLITE_TRANSIENT);
        sqlite3_step(parse);
        er_buf_reset(&a);
        for (int c = 0; c < 3; c++) {
            if (c)
                er_buf_add(&a, ",", 1);
            sqlite_value(&a, parse, c);
        }
        sqlite3_reset(parse);
        if (digest) {
            h = er_fnv(h, a.z, a.n);
            continue;
        }
        er_buf_reset(&b);
        ingot_cast(txt, tn, IDB_SQL_AFF_REAL, &b);
        er_buf_add(&b, ",", 1);
        ingot_cast(txt, tn, IDB_SQL_AFF_INTEGER, &b);
        er_buf_add(&b, ",", 1);
        ingot_cast(txt, tn, IDB_SQL_AFF_NUMERIC, &b);
        if (strcmp(a.z, b.z) != 0 && bad++ < 40)
            printf("PARSE '%s': sqlite %s, ingotdb %s\n", txt, a.z, b.z);
    }
    if (digest)
        *digest = h;
    else
        printf("real: seed %llu, %ld doubles and %ld texts, %ld mismatches\n",
               (unsigned long long)seed, n, n, bad);
    sqlite3_finalize(render);
    sqlite3_finalize(parse);
    sqlite3_close(db);
    er_buf_free(&a);
    er_buf_free(&b);
    return bad ? 1 : 0;
}

/* ---- pinned clock and zone (spec §26.2) ---- */

static sqlite3_vfs pin_vfs;

static int pin_time64(sqlite3_vfs *vfs, sqlite3_int64 *out)
{
    (void)vfs;
    *out = ER_NOW_JDMS;
    return SQLITE_OK;
}

static int pin_time(sqlite3_vfs *vfs, double *out)
{
    (void)vfs;
    *out = (double)ER_NOW_JDMS / 86400000.0;
    return SQLITE_OK;
}

/* SQLite's xAltLocaltime: (const time_t *, struct tm *). */
static int alt_localtime(const void *t, void *tm)
{
    return er_localtime(NULL, t, tm);
}

/* 'now' through a copy of the default VFS with a fixed clock; TZ; the zone hook. */
static void pin_sqlite(void)
{
    sqlite3_vfs *orig;

    er_pin_time();
    sqlite3_initialize();
    orig = sqlite3_vfs_find(NULL);
    if (!orig || orig->iVersion < 2) {
        fprintf(stderr, "no default VFS to pin\n");
        exit(2);
    }
    pin_vfs = *orig;
    pin_vfs.zName = "expr-pinned-clock";
    pin_vfs.xCurrentTime = pin_time;
    pin_vfs.xCurrentTimeInt64 = pin_time64;
    sqlite3_vfs_register(&pin_vfs, 1);
    if (er_fake_zone)
        sqlite3_test_control(SQLITE_TESTCTRL_LOCALTIME_FAULT, 2, alt_localtime);
}

/* ---- date / printf streams ---- */

static void print_params(const idb_sql_value *p, int n)
{
    er_buf b = {0};

    for (int i = 0; i < n; i++) {
        er_buf_printf(&b, "%s?%d=", i ? " " : "", i + 1);
        er_buf_value(&b, &p[i]);
    }
    printf("  params:  %s\n", b.z ? b.z : "");
    er_buf_free(&b);
}

/* kind 'd' (date), 'p' (printf) or 'l' (printf with SQLITE_LIMIT_LENGTH 4096 on both sides,
 * so the limit's edge is reached with small strings); digest != NULL: only hash SQLite's results. */
static int cmd_stream(int kind, uint64_t seed, long n, uint64_t *digest)
{
    sqlite3 *db = open_db();
    er_rng r = {seed};
    er_buf sql = {0}, a = {0}, b = {0};
    idb_sql_value params[6];
    int np = 0;
    long bad = 0, errors = 0, values = 0;
    uint64_t h = 0xcbf29ce484222325u;

    er_max_length = kind == 'l' ? ER_SMALL_LIMIT : 0;
    if (kind == 'l')
        sqlite3_limit(db, SQLITE_LIMIT_LENGTH, (int)ER_SMALL_LIMIT);
    for (int i = 0; i < 6; i++)
        idb_sql_value_init(&params[i]);
    for (long i = 0; i < n; i++) {
        if (kind == 'd')
            er_gen_date(&r, &sql, params, &np);
        else
            er_gen_printf(&r, &sql, params, &np);
        run_sqlite(db, sql.z, params, np, &a);
        int err = strncmp(a.z, "ok", 2) != 0 || strstr(a.z, " error: ") != NULL;
        if (err && !digest && errors < 3)
            printf("example error: %.200s -> %.200s\n", sql.z, a.z);
        errors += err;
        values += strstr(a.z, "[n]") == NULL && strstr(a.z, "[n,n]") == NULL;
        if (digest) {
            h = er_fnv(h, sql.z, sql.n);
            h = er_fnv(h, a.z, a.n);
            continue;
        }
        er_run_ingot(sql.z, NULL, params, np, &b);
        if (strcmp(a.z, b.z) != 0 && bad++ < 40) {
            printf("MISMATCH #%ld %s\n  sqlite:  %s\n  ingotdb: %s\n", i, sql.z, a.z, b.z);
            print_params(params, np);
        }
    }
    if (digest)
        *digest = h;
    else
        printf("%s: seed %llu, %ld calls (%ld not all NULL, %ld errors on both sides), "
               "%ld mismatches\n",
               kind == 'd' ? "date" : kind == 'l' ? "limit" : "printf",
               (unsigned long long)seed, n, values, errors, bad);
    for (int i = 0; i < 6; i++)
        idb_sql_value_clear(&params[i]);
    er_buf_free(&sql);
    er_buf_free(&a);
    er_buf_free(&b);
    sqlite3_close(db);
    return bad ? 1 : 0;
}

/* ---- JSON (Phase 13) ---- */

#define JSON_FIXTURE "tests/sql/expr/json_fixture.sql"

/* Random JSON calls (every third over the json fixture table); digest != NULL: only hash
 * SQLite's results. */
static int cmd_json(uint64_t seed, long n, uint64_t *digest)
{
    sqlite3 *db = open_db();
    er_rng r = {seed};
    er_table t;
    er_buf sql = {0}, a = {0}, b = {0};
    long bad = 0, errors = 0;
    uint64_t h = 0xcbf29ce484222325u;
    int have;

    er_table_init(&t);
    if (load_fixture(JSON_FIXTURE, db, &t, &have))
        return 2;
    for (long i = 0; i < n; i++) {
        er_gen_json_select(&r, &sql, i % 3 == 2);
        run_sqlite(db, sql.z, NULL, 0, &a);
        errors += strstr(a.z, "error") != NULL;
        if (digest) {
            h = er_fnv(h, sql.z, sql.n);
            h = er_fnv(h, a.z, a.n);
            continue;
        }
        er_run_ingot(sql.z, &t, NULL, 0, &b);
        if (strcmp(a.z, b.z) != 0 && bad++ < 40)
            printf("MISMATCH #%ld %s\n  sqlite:  %s\n  ingotdb: %s\n", i, sql.z, a.z, b.z);
    }
    if (digest)
        *digest = h;
    else
        printf("json: seed %llu, %ld statements (%ld with errors), %ld mismatches\n",
               (unsigned long long)seed, n, errors, bad);
    er_buf_free(&sql);
    er_buf_free(&a);
    er_buf_free(&b);
    er_table_free(&t);
    sqlite3_close(db);
    return bad ? 1 : 0;
}

/* Random json_each / json_tree scans: every column, row by row. */
static int cmd_each(uint64_t seed, long n, uint64_t *digest)
{
    sqlite3 *db = open_db();
    er_rng r = {seed};
    er_each_case c = {0};
    er_buf sql = {0}, a = {0}, b = {0};
    long bad = 0;
    uint64_t h = 0xcbf29ce484222325u;

    for (long i = 0; i < n; i++) {
        idb_sql_value params[2];
        er_each_next(&r, i, &c);
        er_each_sql(&c, &sql);
        int np = er_each_params(&c, params);
        run_sqlite(db, sql.z, params, np, &a);
        idb_sql_value_clear(&params[0]);
        idb_sql_value_clear(&params[1]);
        if (digest) {
            h = er_fnv(h, sql.z, sql.n);
            h = er_fnv(h, c.doc.z, c.doc.n);
            h = er_fnv(h, a.z, a.n);
            continue;
        }
        er_run_each_ingot(&c, &b);
        if (strcmp(a.z, b.z) != 0 && bad++ < 20) {
            er_buf d = {0};
            idb_sql_value v;
            idb_sql_value_init(&v);
            if (c.is_blob)
                idb_sql_value_set_blob(&v, c.doc.z, (int64_t)c.doc.n);
            else
                idb_sql_value_set_text(&v, c.doc.z, (int64_t)c.doc.n);
            er_buf_value(&d, &v);
            idb_sql_value_clear(&v);
            printf("MISMATCH #%ld %s\n  doc:     %s\n  root:    %s\n  sqlite:  %s\n  ingotdb: %s\n",
                   i, sql.z, d.z, c.root_kind == 1 ? c.root.z : c.root_kind ? "NULL" : "-", a.z,
                   b.z);
            er_buf_free(&d);
        }
    }
    if (digest)
        *digest = h;
    else
        printf("each: seed %llu, %ld scans, %ld mismatches\n", (unsigned long long)seed, n, bad);
    er_each_free(&c);
    er_buf_free(&sql);
    er_buf_free(&a);
    er_buf_free(&b);
    sqlite3_close(db);
    return bad ? 1 : 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: expr_oracle [--real-tz] cases|golden|self FIXTURE FILE... | "
                    "fuzz|real|date|printf|limit|json|each SEED N | digest KIND SEED N\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--real-tz") == 0) {
        er_fake_zone = 0;
        argc--;
        argv++;
    }
    pin_sqlite();
    if (argc >= 4 && strcmp(argv[1], "cases") == 0)
        return cmd_cases(argc - 2, argv + 2, 0);
    if (argc == 4 && strcmp(argv[1], "golden") == 0)
        return cmd_cases(argc - 2, argv + 2, 1);
    if (argc == 4 && strcmp(argv[1], "self") == 0)
        return cmd_cases(argc - 2, argv + 2, 2);
    if (argc == 4 && strcmp(argv[1], "fuzz") == 0)
        return cmd_fuzz(strtoull(argv[2], NULL, 0), strtol(argv[3], NULL, 0), NULL);
    if (argc == 4 && strcmp(argv[1], "real") == 0)
        return cmd_real(strtoull(argv[2], NULL, 0), strtol(argv[3], NULL, 0), NULL);
    if (argc == 4 && (strcmp(argv[1], "date") == 0 || strcmp(argv[1], "printf") == 0 ||
                      strcmp(argv[1], "limit") == 0))
        return cmd_stream(argv[1][0], strtoull(argv[2], NULL, 0), strtol(argv[3], NULL, 0), NULL);
    if (argc == 4 && strcmp(argv[1], "json") == 0)
        return cmd_json(strtoull(argv[2], NULL, 0), strtol(argv[3], NULL, 0), NULL);
    if (argc == 4 && strcmp(argv[1], "each") == 0)
        return cmd_each(strtoull(argv[2], NULL, 0), strtol(argv[3], NULL, 0), NULL);
    if (argc == 5 && strcmp(argv[1], "digest") == 0) {
        uint64_t h = 0;
        uint64_t seed = strtoull(argv[3], NULL, 0);
        long n = strtol(argv[4], NULL, 0);
        if (strcmp(argv[2], "fuzz") == 0)
            cmd_fuzz(seed, n, &h);
        else if (strcmp(argv[2], "real") == 0)
            cmd_real(seed, n, &h);
        else if (strcmp(argv[2], "date") == 0 || strcmp(argv[2], "printf") == 0 ||
                 strcmp(argv[2], "limit") == 0)
            cmd_stream(argv[2][0], seed, n, &h);
        else if (strcmp(argv[2], "json") == 0)
            cmd_json(seed, n, &h);
        else if (strcmp(argv[2], "each") == 0)
            cmd_each(seed, n, &h);
        else
            return usage();
        printf("%s %llu %ld %016llx\n", argv[2], (unsigned long long)seed, n,
               (unsigned long long)h);
        return 0;
    }
    return usage();
}
