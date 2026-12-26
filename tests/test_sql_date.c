/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_date.c
 * @brief Date/time and printf() properties the golden files cannot show (spec v2 §21.4, §22.7):
 *        'now' is read once per statement, the C library's local time under the bench TZ gives
 *        the values the POSIX rule says (checked against SQLite with expr_oracle --real-tz), and
 *        seeded round trips hold on IngotDB alone.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "sql/expr_run.h"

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

/* sql (with params) must give want. */
static void expect(const char *sql, const er_table *t, const idb_sql_value *p, int np,
                   const char *want)
{
    er_buf out = {0};

    er_run_ingot(sql, t, p, np, &out);
    if (strcmp(out.z, want) != 0) {
        CHECK(0);
        fprintf(stderr, "%s\n  want %s\n  got  %s\n", sql, want, out.z);
    }
    er_buf_free(&out);
}

/* SQLite reads the clock once per statement, however many rows and calls use 'now'. */
static void check_clock_once(const er_table *t)
{
    long before = er_clock_reads;
    er_buf out = {0};

    er_run_ingot("SELECT datetime('now'), julianday(), unixepoch('subsec'), CURRENT_TIMESTAMP, "
                 "strftime('%s', 'now') FROM t", t, NULL, 0, &out);
    CHECK(strncmp(out.z, "ok[", 3) == 0);
    CHECK(t->nrows > 1);
    CHECK(er_clock_reads - before == 1);
    before = er_clock_reads;
    er_run_ingot("SELECT datetime('2024-01-01'), printf('%d', 1) FROM t", t, NULL, 0, &out);
    CHECK(er_clock_reads == before); /* no 'now': no read */
    er_run_ingot("SELECT date('now')", NULL, NULL, 0, &out);
    er_run_ingot("SELECT date('now')", NULL, NULL, 0, &out);
    CHECK(er_clock_reads - before == 2); /* a new statement reads it again */
    er_buf_free(&out);
}

/* The C library under ER_TZ (IDB6IDT,M3.2.0,M11.1.0: UTC-6, UTC-5 from the second Sunday of
 * March 02:00 to the first Sunday of November 02:00). Same values from SQLite (--real-tz). */
static void check_real_localtime(void)
{
    er_fake_zone = 0;
    expect("SELECT datetime('2026-01-15 12:00', 'localtime'), datetime('2026-07-01 12:00', "
           "'localtime')", NULL, NULL, 0, "ok[t:'2026-01-15 06:00:00',t:'2026-07-01 07:00:00']");
    expect("SELECT datetime('2026-03-08 07:59', 'localtime'), datetime('2026-03-08 08:00', "
           "'localtime'), datetime('2026-11-01 06:59', 'localtime'), datetime('2026-11-01 07:00', "
           "'localtime')", NULL, NULL, 0,
           "ok[t:'2026-03-08 01:59:00',t:'2026-03-08 03:00:00',t:'2026-11-01 01:59:00',"
           "t:'2026-11-01 01:00:00']");
    expect("SELECT datetime('2026-07-01 07:00', 'utc'), datetime('2026-01-15 06:00', 'utc'), "
           "datetime('1900-07-01 12:00', 'localtime'), datetime('2100-01-01 12:00', 'localtime')",
           NULL, NULL, 0,
           "ok[t:'2026-07-01 12:00:00',t:'2026-01-15 12:00:00',t:'1900-07-01 07:00:00',"
           "t:'2100-01-01 06:00:00']");
    er_fake_zone = 1;
}

static void put_rand_date(er_rng *r, char *buf, size_t cap)
{
    int y = er_below(r, 10000), mo = 1 + er_below(r, 12), d = 1 + er_below(r, 28);
    int h = er_below(r, 24), mi = er_below(r, 60), s = er_below(r, 60), ms = er_below(r, 1000);
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d", y, mo, d, h, mi, s, ms);
}

/* Round trips on IngotDB alone, over seeded random dates and numbers. */
static void check_properties(void)
{
    er_rng r = {20261225};
    idb_sql_value p[2];
    char a[128], b[128];
    int bad = 0;

    idb_sql_value_init(&p[0]);
    idb_sql_value_init(&p[1]);
    for (int i = 0; i < 20000 && bad < 10; i++) {
        er_buf out = {0};
        put_rand_date(&r, a, sizeof a);
        put_rand_date(&r, b, sizeof b);
        idb_sql_value_set_text(&p[0], a, (int64_t)strlen(a));
        idb_sql_value_set_text(&p[1], b, (int64_t)strlen(b));
        er_run_ingot("SELECT datetime(julianday(?1), 'subsec') = datetime(?1, 'subsec'), "
                     "datetime(unixepoch(?1), 'unixepoch') = datetime(?1), "
                     "strftime('%s', ?1) = CAST(unixepoch(?1) AS TEXT), "
                     "datetime(?2, timediff(?1, ?2)) = datetime(?1), "
                     "date(?1, 'start of month', '+1 month', '-1 day') = date(?1, 'end of month'), "
                     "strftime('%F %T', ?1) = datetime(?1), "
                     "round((julianday(?1) - julianday(?2)) * 86400000) = "
                     "round((unixepoch(?1, 'subsec') - unixepoch(?2, 'subsec')) * 1000)",
                     NULL, p, 2, &out);
        if (strcmp(out.z, "ok[i:1,i:1,i:1,i:1,i:1,i:1,i:1]") != 0) {
            CHECK(0);
            fprintf(stderr, "date round trip %s / %s: %s\n", a, b, out.z);
            bad++;
        }
        int64_t v = (int64_t)er_next(&r);
        v >>= er_below(&r, 64);
        idb_sql_value_set_int(&p[0], v);
        idb_sql_value_set_int(&p[1], 1 + er_below(&r, 40));
        er_run_ingot("SELECT printf('%d', ?1) = CAST(?1 AS TEXT), "
                     "replace(printf('%,d', ?1), ',', '') = printf('%d', ?1), "
                     "length(printf('%*d', ?2, ?1)) = max(?2, length(?1)), "
                     "printf('%-*d|', ?2, ?1) = printf('%s', ?1) || printf('%*s', max(?2 - length(?1), 0), '') || '|', "
                     "printf('%!.17g', CAST(?1 AS REAL)) = CAST(CAST(?1 AS REAL) AS TEXT), "
                     "printf('%x', ?1) = lower(printf('%X', ?1))",
                     NULL, p, 2, &out);
        if (strcmp(out.z, "ok[i:1,i:1,i:1,i:1,i:1,i:1]") != 0) {
            CHECK(0);
            fprintf(stderr, "printf property %lld / %lld: %s\n", (long long)v,
                    (long long)p[1].i, out.z);
            bad++;
        }
        er_buf_free(&out);
    }
    idb_sql_value_clear(&p[0]);
    idb_sql_value_clear(&p[1]);
}

IDB_TEST_MAIN("test_sql_date")
{
    er_table t;
    char err[512];
    char *fixture = slurp("tests/sql/expr/fixture.sql");

    er_pin_time();
    er_table_init(&t);
    CHECK(fixture != NULL);
    if (fixture && er_table_load(&t, fixture, err, sizeof err) != 0) {
        CHECK(0);
        fprintf(stderr, "fixture: %s\n", err);
    }
    free(fixture);
    check_clock_once(&t);
    check_real_localtime();
    check_properties();
    er_table_free(&t);
    return 0;
}
