/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_gen_fmt.c
 * @brief The Phase 12b streams (expr_run.h): the bench's pinned clock and zone, and seeded
 *        random date/time and printf() calls. Deterministic for a seed on every platform.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/expr_run.h"

int er_fake_zone = 1;
int64_t er_max_length;
long er_clock_reads;

void er_pin_time(void)
{
    setenv("TZ", ER_TZ, 1);
    tzset();
}

int64_t er_clock(void *user)
{
    (void)user;
    er_clock_reads++;
    return ER_NOW_JDMS;
}

int er_localtime(void *user, const time_t *t, struct tm *out)
{
    struct tm utc;
    time_t lt;

    (void)user;
    if (!gmtime_r(t, &utc))
        return 1;
    if (utc.tm_year + 1900 == 2037 && utc.tm_mon == 11)
        return 1;
    lt = *t + (utc.tm_yday >= 69 && utc.tm_yday < 307 ? -16200 : -19800);
    lt += 60 * (utc.tm_year % 4);
    return gmtime_r(&lt, out) == NULL;
}

/* ---- shared pieces ---- */

typedef struct {
    er_rng *r;
    er_buf *sql;
    idb_sql_value *params;
    int *nparams;
} gen;

static int pick(gen *g, int n)
{
    return er_below(g->r, n);
}

/* text as a SQL string literal */
static void put_lit(er_buf *b, const char *z, size_t n)
{
    er_buf_add(b, "'", 1);
    for (size_t i = 0; i < n; i++) {
        if (z[i] == '\'')
            er_buf_add(b, "'", 1);
        er_buf_add(b, &z[i], 1);
    }
    er_buf_add(b, "'", 1);
}

/* An argument: usually the text as a literal, sometimes a parameter (text, blob, or the number
 * the text reads as), NULL now and then. */
static void put_arg(gen *g, const char *z)
{
    int k = pick(g, 20);
    size_t n = strlen(z);

    if (k == 0) {
        er_buf_add(g->sql, "NULL", 4);
    } else if (k <= 3 && *g->nparams < 6) {
        idb_sql_value *v = &g->params[(*g->nparams)++];
        if (k == 1)
            idb_sql_value_set_text(v, z, (int64_t)n);
        else if (k == 2)
            idb_sql_value_set_blob(v, z, (int64_t)n);
        else
            idb_sql_value_set_real(v, atof(z));
        er_buf_printf(g->sql, "?%d", *g->nparams);
    } else {
        put_lit(g->sql, z, n);
    }
}

/* ---- date/time ---- */

static void put_digits(er_buf *b, int v, int width)
{
    er_buf_printf(b, "%0*d", width, v);
}

static int gen_year(gen *g)
{
    static const int years[] = {2026, 2000, 1970, 1969, 2037, 2038, 1900, 1582, 0, 1, 9999,
                                4713, 4714, 10000, 14712, 2024, 2100, 1600, 2001, 2004};
    return pick(g, 3) ? years[pick(g, (int)(sizeof years / sizeof years[0]))] : pick(g, 10000);
}

static void gen_time_part(gen *g, er_buf *b)
{
    static const int hs[] = {0, 1, 2, 3, 12, 23, 24, 11, 13};
    int h = pick(g, 3) ? pick(g, 24) : hs[pick(g, 9)];
    int m = pick(g, 8) ? pick(g, 60) : (pick(g, 2) ? 0 : 60);

    put_digits(b, h, 2);
    er_buf_add(b, ":", 1);
    put_digits(b, m, 2);
    if (pick(g, 4)) {
        int s = pick(g, 8) ? pick(g, 60) : (pick(g, 2) ? 59 : 60);
        er_buf_add(b, ":", 1);
        put_digits(b, s, 2);
        if (pick(g, 2)) {
            int nd = 1 + pick(g, 6);
            er_buf_add(b, ".", 1);
            for (int i = 0; i < nd; i++)
                er_buf_printf(b, "%d", pick(g, 3) ? pick(g, 10) : 9);
        }
    }
    if (pick(g, 3) == 0) {
        static const char *const tz[] = {"Z", "z", "+05:30", "-08:00", "+00:00", "-00:00",
                                         " +01:00 ", "+5:00", "+14:00", "+15:00", "+01:60",
                                         "Zx", " Z", "-14:59", "+12:45", "+0530"};
        er_buf_printf(b, "%s", tz[pick(g, (int)(sizeof tz / sizeof tz[0]))]);
    }
}

static void gen_timestring(gen *g, er_buf *b)
{
    int k = pick(g, 16);

    if (k < 8) {
        int y = gen_year(g), neg = pick(g, 12) == 0;
        int mo = pick(g, 10) ? 1 + pick(g, 12) : (pick(g, 2) ? 0 : 13);
        int d = pick(g, 6) ? 1 + pick(g, 28) : (int[]){29, 30, 31, 0, 32}[pick(g, 5)];
        if (neg)
            er_buf_add(b, "-", 1);
        put_digits(b, y, 4);
        er_buf_printf(b, "-%02d-%02d", mo, d);
        if (pick(g, 3)) {
            static const char *const sep[] = {" ", "T", "  ", "t", " T", "\t"};
            er_buf_printf(b, "%s", sep[pick(g, 6)]);
            gen_time_part(g, b);
        }
    } else if (k < 10) {
        gen_time_part(g, b);
    } else if (k < 12) {
        double v;
        switch (pick(g, 5)) {
        case 0: v = (double)pick(g, 5373490);
            v += pick(g, 1000) / 1000.0;
            break;
        case 1: v = (double)((int64_t)(er_next(g->r) % 600000000000) - 300000000000); break;
        case 2: v = (double)(pick(g, 2000000000)); break;
        case 3: v = 2440587.5 + pick(g, 40000) - 20000;
            v += pick(g, 86400) / 86400.0;
            break;
        default: v = (double)(pick(g, 200) - 100); break;
        }
        if (pick(g, 2))
            er_buf_printf(b, "%.17g", v);
        else
            er_buf_printf(b, "%lld", (long long)v);
    } else if (k < 14) {
        static const char *const kw[] = {"now", "NOW", "Now", "subsec", "subsecond", "SUBSEC"};
        er_buf_printf(b, "%s", kw[pick(g, 6)]);
    } else {
        static const char *const junk[] = {"", "x", "2024-1-1", "2024-01-01x", "24:00",
                                           "24:00:01", " 2024-01-01", "2024-01-01 ", "12:30 ",
                                           "1e5", " 2451545 ", "0x10", "now ", "2024/01/01",
                                           "12:30:45.", "99999-01-01", "+2024-01-01"};
        er_buf_printf(b, "%s", junk[pick(g, (int)(sizeof junk / sizeof junk[0]))]);
    }
}

static const char *const units[] = {"second", "minute", "hour", "day", "month", "year"};

static void gen_modifier(gen *g, er_buf *b)
{
    static const char *const kw[] = {"unixepoch", "julianday", "auto", "localtime", "utc",
                                      "subsec", "subsecond", "ceiling", "floor", "UTC",
                                      "LocalTime", "start of week", "end of week", "weekday",
                                      "localtime ", "", "x"};
    static const char *const se[] = {"start of day", "start of month", "start of year",
                                      "end of day", "end of month", "end of year",
                                      "Start Of Month", "END OF YEAR"};
    static const double big[] = {4.6427e+14, 7.7379e+12, 1.2897e+11, 5373485.0, 176546.0, 14713.0};
    int k = pick(g, 24);

    if (k < 8) {
        int u = pick(g, 6), sign = pick(g, 3);
        if (sign)
            er_buf_add(b, sign == 1 ? "+" : "-", 1);
        switch (pick(g, 6)) {
        case 0: er_buf_printf(b, "%d", pick(g, 1000)); break;
        case 1: {
            int ip = pick(g, 100);
            er_buf_printf(b, "%d.%d", ip, pick(g, 1000));
            break;
        }
        case 2: er_buf_printf(b, "%.17g", big[u] * (0.5 + pick(g, 100) / 99.0)); break;
        case 3: er_buf_printf(b, "%d", pick(g, 40)); break;
        case 4: {
            int mant = pick(g, 10);
            er_buf_printf(b, "%de%d", mant, pick(g, 6));
            break;
        }
        default: er_buf_printf(b, "0.%d", pick(g, 100000)); break;
        }
        er_buf_add(b, "  ", pick(g, 8) ? 1 : 2);
        const char *name = units[u];
        for (int i = 0; name[i]; i++) {
            char ch = name[i];
            if (pick(g, 10) == 0)
                ch = (char)(ch - 32);
            er_buf_add(b, &ch, 1);
        }
        if (pick(g, 2))
            er_buf_add(b, pick(g, 6) ? "s" : "S", 1);
    } else if (k < 11) {
        if (pick(g, 3))
            er_buf_add(b, pick(g, 2) ? "+" : "-", 1);
        gen_time_part(g, b);
    } else if (k < 14) {
        int y5 = pick(g, 6) == 0;
        er_buf_add(b, pick(g, 2) ? "+" : (pick(g, 6) ? "-" : "0"), 1);
        put_digits(b, pick(g, 2) ? pick(g, 20) : pick(g, 15000), y5 ? 5 : 4);
        int mo = pick(g, 13);
        er_buf_printf(b, "-%02d-%02d", mo, pick(g, 32));
        if (pick(g, 3) == 0) {
            er_buf_add(b, " ", 1);
            gen_time_part(g, b);
        }
    } else if (k < 16) {
        er_buf_printf(b, "%s", se[pick(g, 8)]);
    } else if (k < 18) {
        static const char *const wd[] = {"0", "1", "2", "3", "4", "5", "6", "7", "-1", "-6",
                                         "-0", "1.5", " 3", "3.0", "-7", "x"};
        er_buf_printf(b, "weekday %s", wd[pick(g, 16)]);
    } else {
        er_buf_printf(b, "%s", kw[pick(g, (int)(sizeof kw / sizeof kw[0]))]);
    }
}

static void gen_strftime_format(gen *g, er_buf *b)
{
    static const char specs[] = "dEfFGgHkIljJmMpPRsSTuwUVWY%";
    static const char lits[] = "-: /T%x\xc3\x84";
    int n = 1 + pick(g, 6);

    for (int i = 0; i < n; i++) {
        int k = pick(g, 10);
        if (k < 7) {
            char spec = specs[pick(g, (int)sizeof specs - 1)];
            if (spec == 'E' && pick(g, 3))
                spec = 'd'; /* unknown specifiers: rare (they make the whole result NULL) */
            er_buf_printf(b, "%%%c", spec);
        } else if (k < 9) {
            er_buf_add(b, &lits[pick(g, (int)sizeof lits - 1)], 1);
        } else if (pick(g, 4) == 0) {
            er_buf_add(b, "%", 1); /* a trailing '%' or a "%%" */
        }
    }
}

static void gen_date_call(gen *g)
{
    static const char *const fns[] = {"date", "time", "datetime", "julianday", "unixepoch",
                                      "strftime", "timediff", "datetime", "strftime",
                                      "julianday"};
    er_buf t = {0};
    int f = pick(g, 40);
    const char *name;

    if (f == 0) {
        static const char *const cur[] = {"CURRENT_DATE", "CURRENT_TIME", "CURRENT_TIMESTAMP",
                                          "current_date", "Current_Timestamp"};
        er_buf_printf(g->sql, "%s", cur[pick(g, 5)]);
        return;
    }
    name = fns[f % 10];
    er_buf_printf(g->sql, "%s(", name);
    if (strcmp(name, "timediff") == 0) {
        for (int i = 0; i < 2; i++) {
            er_buf_reset(&t);
            gen_timestring(g, &t);
            if (i)
                er_buf_add(g->sql, ", ", 2);
            put_arg(g, t.z ? t.z : "");
        }
        er_buf_add(g->sql, ")", 1);
        er_buf_free(&t);
        return;
    }
    int first = 1;
    if (strcmp(name, "strftime") == 0) {
        er_buf_reset(&t);
        gen_strftime_format(g, &t);
        put_arg(g, t.z ? t.z : "");
        first = 0;
    }
    if (pick(g, 12) != 0) { /* else no time value at all: 'now' */
        er_buf_reset(&t);
        gen_timestring(g, &t);
        if (!first)
            er_buf_add(g->sql, ", ", 2);
        put_arg(g, t.z ? t.z : "");
        int nmods = pick(g, 5);
        for (int i = 0; i < nmods; i++) {
            er_buf_reset(&t);
            gen_modifier(g, &t);
            er_buf_add(g->sql, ", ", 2);
            put_arg(g, t.z ? t.z : "");
        }
    }
    er_buf_add(g->sql, ")", 1);
    er_buf_free(&t);
}

void er_gen_date(er_rng *r, er_buf *sql, idb_sql_value *params, int *nparams)
{
    gen g = {r, sql, params, nparams};
    int calls = 1 + pick(&g, 2);

    for (int i = 0; i < 6; i++)
        idb_sql_value_set_null(&params[i]);
    *nparams = 0;
    er_buf_reset(sql);
    er_buf_add(sql, "SELECT ", 7);
    for (int i = 0; i < calls; i++) {
        if (i)
            er_buf_add(sql, ", ", 2);
        gen_date_call(&g);
    }
}

/* ---- printf ---- */

/* One conversion; returns the number of arguments it consumes. *star_bits says which of them
 * are '*' values: bit 2i = argument i is a width, bit 2i + 1 = a precision. */
static int gen_conversion(gen *g, er_buf *b, int *star_bits)
{
    static const char convs[] = "diuxXocszqQwjJprnfeEgG%dsfgcq";
    static const char flags[] = "-+ #!0,";
    char conv = convs[pick(g, (int)sizeof convs - 1)];
    int big_ok = conv != 'c' && conv != 'f' && conv != 'e' && conv != 'E' && conv != 'g' &&
                 conv != 'G';
    int nargs = 0;

    *star_bits = 0;
    er_buf_add(b, "%", 1);
    for (int i = pick(g, 4); i > 0; i--)
        er_buf_add(b, &flags[pick(g, 7)], 1);
    switch (pick(g, 12)) {
    case 0: case 1: case 2: case 3: case 4: break;
    case 5: case 6: case 7: case 8: er_buf_printf(b, "%d", 1 + pick(g, 25)); break;
    case 9: er_buf_add(b, "*", 1); *star_bits |= 1 << (2 * nargs++); break;
    case 10: er_buf_printf(b, "%d", pick(g, 3) ? 4080 + pick(g, 20) : 1500000000); break;
    default: er_buf_printf(b, "%s", pick(g, 2) ? "2147483648" : "4294967297"); break;
    }
    switch (pick(g, 10)) {
    case 0: case 1: case 2: case 3: case 4: break;
    case 5: case 6: er_buf_printf(b, ".%d", pick(g, 22)); break;
    case 7: er_buf_printf(b, ".%d", pick(g, 4) ? pick(g, 22) : 4080 + pick(g, 20)); break;
    case 8: er_buf_add(b, ".*", 2); *star_bits |= 2 << (2 * nargs++); break;
    default:
        if (big_ok)
            er_buf_printf(b, ".%s", pick(g, 2) ? "1000000000" : "4294967296");
        else
            er_buf_add(b, ".", 1);
        break;
    }
    if (pick(g, 6) == 0)
        er_buf_add(b, "ll", pick(g, 2) ? 1 : 2);
    if (pick(g, 40) == 0) {
        static const char bad[] = "TSkKyb";
        er_buf_add(b, &bad[pick(g, 6)], 1);
        return nargs;
    }
    er_buf_add(b, &conv, 1);
    return nargs + (conv != '%' && conv != 'n');
}

/* star: 1 = a '*' width (huge ones fail fast as TOOBIG), 2 = a '*' precision (small: a huge
 * one would make %c or %f build a 100 MB+ string before failing). */
static void random_arg(gen *g, idb_sql_value *v, int star)
{
    if (star) {
        static const int64_t stars[] = {0, 1, 5, 12, -3, -12, 30, -1, 4094, -4095, 2147483647,
                                        -2147483648LL, 4294967301LL, 1500000000};
        int i = pick(g, star == 2 || pick(g, 4) ? 10 : 14);
        idb_sql_value_set_int(v, stars[i]);
        return;
    }
    if (pick(g, 6) == 0) {
        static const char *const utf[] = {"\xc3\x84pfel", "\xe2\x82\xac", "a\xf0\x9f\x98\x80z",
                                          "it's", "\"q\"", "a\\b", "\t\n\x01", "\xc3"};
        const char *z = utf[pick(g, 8)];
        idb_sql_value_set_text(v, z, (int64_t)strlen(z));
        return;
    }
    er_random_value(g->r, v);
}

void er_gen_printf(er_rng *r, er_buf *sql, idb_sql_value *params, int *nparams)
{
    static const char *const lits[] = {"x", " ", "\xc3\x84", "'", "ab", "%", ": "};
    gen g = {r, sql, params, nparams};
    er_buf fmt = {0};
    int need = 0, star_at[16], star_kind[16], nstar = 0;

    for (int i = 0; i < 6; i++)
        idb_sql_value_set_null(&params[i]);
    *nparams = 0;
    for (int i = 1 + pick(&g, 4); i > 0; i--) {
        if (pick(&g, 4) == 0) {
            er_buf_printf(&fmt, "%s", lits[pick(&g, 7)]);
        } else {
            int bits;
            int n = gen_conversion(&g, &fmt, &bits);
            for (int k = 0; k < n; k++)
                if (((bits >> (2 * k)) & 3) && nstar < 16) {
                    star_kind[nstar] = (bits >> (2 * k)) & 3;
                    star_at[nstar++] = need + k;
                }
            need += n;
        }
    }
    int nargs = need + pick(&g, 3) - 1;
    if (nargs < 0)
        nargs = 0;
    if (nargs > 5)
        nargs = 5;
    er_buf_reset(sql);
    er_buf_printf(sql, "SELECT %s(", pick(&g, 4) ? "printf" : "format");
    if (pick(&g, 10) == 0 && fmt.z) {
        idb_sql_value_set_text(&params[(*nparams)++], fmt.z, (int64_t)fmt.n);
        er_buf_add(sql, "?1", 2);
    } else {
        put_lit(sql, fmt.z ? fmt.z : "", fmt.n);
    }
    for (int i = 0; i < nargs; i++) {
        int star = 0;
        for (int k = 0; k < nstar; k++)
            if (star_at[k] == i)
                star = star_kind[k];
        random_arg(&g, &params[*nparams], star);
        er_buf_printf(sql, ", ?%d", ++*nparams);
    }
    er_buf_add(sql, ")", 1);
    er_buf_free(&fmt);
}
