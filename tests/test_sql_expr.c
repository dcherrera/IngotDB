/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_expr.c
 * @brief Expressions, values and core functions against SQLite 3.54.0's own results, without
 *        SQLite: every case file in tests/sql/expr/ must give the result recorded in its golden
 *        file (make expr-golden, from the oracle), and the seeded fuzz and real <-> text streams
 *        must hash to the digests the oracle recorded in tests/sql/expr/digests.txt (the
 *        expression fuzz, real <-> text, and Phase 12b's date/time and printf() calls).
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * A digest mismatch says only that something differs; `make expr-fuzz` / `make expr-real` with
 * the same seed and count name the statement.
 */
#include <dirent.h>

#include "test_harness.h"

#include "sql/affinity.h"
#include "sql/expr_run.h"
#include "sql/fmt_real.h"

#define EXPR_DIR "tests/sql/expr"

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    if (buf)
        buf[n] = '\0';
    fclose(f);
    return buf;
}

/* One golden file: "<result>\t<sql>" per line. Returns the number of cases. */
static int check_golden(const char *path, const er_table *t)
{
    char *text = slurp(path);
    er_buf out = {0};
    int cases = 0, shown = 0;

    CHECK(text != NULL);
    if (!text)
        return 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        CHECK(tab != NULL);
        if (!tab)
            continue;
        *tab = 0;
        er_run_ingot(tab + 1, t, NULL, 0, &out);
        cases++;
        if (strcmp(out.z, line) != 0) {
            CHECK(0);
            if (shown++ < 10)
                fprintf(stderr, "%s: %s\n  want %s\n  got  %s\n", path, tab + 1, line, out.z);
        }
    }
    er_buf_free(&out);
    free(text);
    return cases;
}

static uint64_t fuzz_digest(uint64_t seed, long n)
{
    er_rng r = {seed};
    er_fuzz f;
    er_buf out = {0};
    uint64_t h = 0xcbf29ce484222325u;

    er_fuzz_init(&f);
    for (long i = 0; i < n; i++) {
        er_fuzz_next(&f, &r, i, NULL);
        er_run_ingot(f.sql.z, &f.t, f.params, f.nparams, &out);
        h = er_fnv(h, f.sql.z, f.sql.n);
        h = er_fnv(h, out.z, out.n);
    }
    er_buf_free(&out);
    er_fuzz_free(&f);
    return h;
}

static void cast_text(const char *z, int n, int aff, er_buf *out)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    idb_sql_value_set_text(&v, z, n);
    idb_sql_cast(&v, aff);
    er_buf_value(out, &v);
    idb_sql_value_clear(&v);
}

static uint64_t real_digest(uint64_t seed, long n)
{
    er_rng r = {seed};
    er_buf b = {0};
    uint64_t h = 0xcbf29ce484222325u;

    for (long i = 0; i < n; i++) {
        double d = er_gen_double(&r);
        char txt[IDB_SQL_REAL_TEXT_MAX], num[96];
        int len = idb_sql_real_to_text(d, 17, txt);
        h = er_fnv(h, txt, (size_t)len);
        h = er_fnv(h, "\n", 1);
        int tn = er_gen_numtext(&r, d, num, (int)sizeof num);
        er_buf_reset(&b);
        cast_text(num, tn, IDB_SQL_AFF_REAL, &b);
        er_buf_add(&b, ",", 1);
        cast_text(num, tn, IDB_SQL_AFF_INTEGER, &b);
        er_buf_add(&b, ",", 1);
        cast_text(num, tn, IDB_SQL_AFF_NUMERIC, &b);
        h = er_fnv(h, b.z, b.n);
    }
    er_buf_free(&b);
    return h;
}

/* A Phase 12b stream on IngotDB: 'd' date/time calls, 'p' printf() calls, 'l' printf() calls
 * under SQLITE_LIMIT_LENGTH = ER_SMALL_LIMIT. */
static uint64_t call_digest(int kind, uint64_t seed, long n)
{
    er_rng r = {seed};
    er_buf sql = {0}, out = {0};
    idb_sql_value params[6];
    int np = 0;
    uint64_t h = 0xcbf29ce484222325u;

    er_max_length = kind == 'l' ? ER_SMALL_LIMIT : 0;
    for (int i = 0; i < 6; i++)
        idb_sql_value_init(&params[i]);
    for (long i = 0; i < n; i++) {
        if (kind == 'd')
            er_gen_date(&r, &sql, params, &np);
        else
            er_gen_printf(&r, &sql, params, &np);
        er_run_ingot(sql.z, NULL, params, np, &out);
        h = er_fnv(h, sql.z, sql.n);
        h = er_fnv(h, out.z, out.n);
    }
    for (int i = 0; i < 6; i++)
        idb_sql_value_clear(&params[i]);
    er_buf_free(&sql);
    er_buf_free(&out);
    return h;
}

static uint64_t json_digest(uint64_t seed, long n)
{
    er_rng r = {seed};
    er_table t;
    er_buf sql = {0}, out = {0};
    uint64_t h = 0xcbf29ce484222325u;
    char err[512];
    char *fixture = slurp(EXPR_DIR "/json_fixture.sql");

    er_table_init(&t);
    CHECK(fixture != NULL);
    if (fixture && er_table_load(&t, fixture, err, sizeof err) != 0) {
        CHECK(0);
        fprintf(stderr, "json_fixture: %s\n", err);
    }
    free(fixture);
    for (long i = 0; i < n; i++) {
        er_gen_json_select(&r, &sql, i % 3 == 2);
        er_run_ingot(sql.z, &t, NULL, 0, &out);
        h = er_fnv(h, sql.z, sql.n);
        h = er_fnv(h, out.z, out.n);
    }
    er_buf_free(&sql);
    er_buf_free(&out);
    er_table_free(&t);
    return h;
}

static uint64_t each_digest(uint64_t seed, long n)
{
    er_rng r = {seed};
    er_each_case c = {0};
    er_buf sql = {0}, out = {0};
    uint64_t h = 0xcbf29ce484222325u;

    for (long i = 0; i < n; i++) {
        er_each_next(&r, i, &c);
        er_each_sql(&c, &sql);
        er_run_each_ingot(&c, &out);
        h = er_fnv(h, sql.z, sql.n);
        h = er_fnv(h, c.doc.z, c.doc.n);
        h = er_fnv(h, out.z, out.n);
    }
    er_each_free(&c);
    er_buf_free(&sql);
    er_buf_free(&out);
    return h;
}

static void check_digests(void)
{
    char *text = slurp(EXPR_DIR "/digests.txt");
    char kind[16];
    unsigned long long seed, want;
    long n;

    CHECK(text != NULL);
    if (!text)
        return;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (line[0] == '#' || sscanf(line, "%15s %llu %ld %llx", kind, &seed, &n, &want) != 4)
            continue;
        uint64_t got = strcmp(kind, "fuzz") == 0   ? fuzz_digest(seed, n)
                       : strcmp(kind, "real") == 0 ? real_digest(seed, n)
                       : strcmp(kind, "json") == 0 ? json_digest(seed, n)
                       : strcmp(kind, "each") == 0 ? each_digest(seed, n)
                                                   : call_digest(kind[0], seed, n);
        if (got != want) {
            CHECK(0);
            fprintf(stderr, "digest %s %llu %ld: want %016llx got %016llx\n", kind, seed, n,
                    want, (unsigned long long)got);
        }
    }
    free(text);
}

IDB_TEST_MAIN("test_sql_expr")
{
    er_table t;
    char err[512];
    char *fixture = slurp(EXPR_DIR "/fixture.sql");
    int cases = 0;

    er_pin_time(); /* the oracle's TZ; 'now' and local time are pinned in the runner */
    er_table_init(&t);
    CHECK(fixture != NULL);
    if (fixture && er_table_load(&t, fixture, err, sizeof err) != 0) {
        CHECK(0);
        fprintf(stderr, "fixture: %s\n", err);
    }
    free(fixture);

    DIR *d = opendir(EXPR_DIR "/golden");
    CHECK(d != NULL);
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        size_t n = strlen(e->d_name);
        if (n < 8 || strcmp(e->d_name + n - 7, ".expect") != 0)
            continue;
        char path[512];
        snprintf(path, sizeof path, "%s/golden/%s", EXPR_DIR, e->d_name);
        cases += check_golden(path, &t);
    }
    if (d)
        closedir(d);
    CHECK(cases > 0);
    check_digests();
    er_table_free(&t);
    printf("test_sql_expr: %d golden cases\n", cases);
    return 0;
}
