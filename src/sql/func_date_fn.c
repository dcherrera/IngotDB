/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_date_fn.c
 * @brief The date/time SQL functions (spec v2 §21.4, v3 §33.6) as SQLite 3.54.0 defines them:
 *        julianday, unixepoch, date, time, datetime, strftime (every specifier 3.54.0 knows),
 *        timediff, current_date, current_time, current_timestamp.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * strftime's numbers go through SQLite's printf rules ("%02d", "%2d", "%06.3f", "%.16g", "%.3f");
 * an unknown specifier (or a trailing '%') makes the result NULL.
 */
#include <string.h>

#include "sql/date_int.h"
#include "sql/fmt_real.h"
#include "sql/parse.h"
#include "sql/str.h"

#define UNIX_EPOCH_S (21086676 * (int64_t)10000) /* 1970-01-01 as julian day seconds */

/* SQLite's "%d" family: width, zero padding after the sign, or spaces before. */
static void put_int(idb_sql_str *s, int64_t v, int width, int zero)
{
    char buf[32], *bp = buf + sizeof buf;
    uint64_t lv = v < 0 ? ~(uint64_t)v + 1 : (uint64_t)v;
    int prefix = v < 0, len, prec = -1;

    if (zero && prec < width - prefix)
        prec = width - prefix;
    do {
        *(--bp) = (char)('0' + lv % 10);
        lv /= 10;
    } while (lv > 0);
    len = (int)(buf + sizeof buf - bp);
    while (len < prec) {
        *(--bp) = '0';
        len++;
    }
    if (prefix) {
        *(--bp) = '-';
        len++;
    }
    if (width > len)
        idb_sql_str_appendchar(s, width - len, ' ');
    idb_sql_str_append(s, bp, len);
}

/* SQLite's "%<width>.<prec><conv>" of a double (width with '0' when zero). */
static void put_real(idb_sql_str *s, double r, char conv, int prec, int width, int zero)
{
    char buf[64];
    idb_sql_sbuf b;

    sb_init(&b, buf, sizeof buf);
    idb_sql_fmt_real_w(&b, r, conv, prec, width, zero ? IDB_SQL_FMT_ZEROPAD : 0);
    idb_sql_str_append(s, buf, (int64_t)b.len);
}

static void result_text(idb_sql_func_ctx *c, const char *z, int n)
{
    idb_sql_func_result_rc(c, idb_sql_value_set_text(c->result, z, n));
}

static void julianday_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_date x;

    if (idb_date_is_date(c, argc, argv, &x) == 0) {
        idb_date_compute_jd(&x);
        idb_sql_value_set_real(c->result, (double)x.ijd / 86400000.0);
    }
}

static void unixepoch_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_date x;

    if (idb_date_is_date(c, argc, argv, &x) == 0) {
        idb_date_compute_jd(&x);
        if (x.use_subsec)
            idb_sql_value_set_real(c->result,
                                   (double)(x.ijd - 21086676 * (int64_t)10000000) / 1000.0);
        else
            idb_sql_value_set_int(c->result, x.ijd / 1000 - UNIX_EPOCH_S);
    }
}

/* "YYYY-MM-DD" into z (11 bytes, a '-' first for negative years); returns the length. */
static int put_date(char *z, const idb_date *x)
{
    int Y = x->Y < 0 ? -x->Y : x->Y, o = x->Y < 0;

    z[0] = '-';
    z[o + 0] = (char)('0' + (Y / 1000) % 10);
    z[o + 1] = (char)('0' + (Y / 100) % 10);
    z[o + 2] = (char)('0' + (Y / 10) % 10);
    z[o + 3] = (char)('0' + Y % 10);
    z[o + 4] = '-';
    z[o + 5] = (char)('0' + (x->M / 10) % 10);
    z[o + 6] = (char)('0' + x->M % 10);
    z[o + 7] = '-';
    z[o + 8] = (char)('0' + (x->D / 10) % 10);
    z[o + 9] = (char)('0' + x->D % 10);
    return o + 10;
}

/* "HH:MM:SS" or, with subsec, "HH:MM:SS.SSS" into z; returns the length. */
static int put_time(char *z, const idb_date *x)
{
    int s;

    z[0] = (char)('0' + (x->h / 10) % 10);
    z[1] = (char)('0' + x->h % 10);
    z[2] = ':';
    z[3] = (char)('0' + (x->m / 10) % 10);
    z[4] = (char)('0' + x->m % 10);
    z[5] = ':';
    if (x->use_subsec) {
        s = idb_date_int(1000.0 * x->s + 0.5);
        z[6] = (char)('0' + (s / 10000) % 10);
        z[7] = (char)('0' + (s / 1000) % 10);
        z[8] = '.';
        z[9] = (char)('0' + (s / 100) % 10);
        z[10] = (char)('0' + (s / 10) % 10);
        z[11] = (char)('0' + s % 10);
        return 12;
    }
    s = idb_date_int(x->s);
    z[6] = (char)('0' + (s / 10) % 10);
    z[7] = (char)('0' + s % 10);
    return 8;
}

static void datetime_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_date x;
    char z[32];

    if (idb_date_is_date(c, argc, argv, &x) == 0) {
        idb_date_compute_ymd_hms(&x);
        int n = put_date(z, &x);
        z[n++] = ' ';
        n += put_time(z + n, &x);
        result_text(c, z, n);
    }
}

static void time_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_date x;
    char z[16];

    if (idb_date_is_date(c, argc, argv, &x) == 0) {
        idb_date_compute_hms(&x);
        result_text(c, z, put_time(z, &x));
    }
}

static void date_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_date x;
    char z[16];

    if (idb_date_is_date(c, argc, argv, &x) == 0) {
        idb_date_compute_ymd(&x);
        result_text(c, z, put_date(z, &x));
    }
}

/* Day of the year, 0-based (Jan 1 = 0). */
static int days_after_jan01(const idb_date *d)
{
    idb_date jan01 = *d;

    jan01.valid_jd = 0;
    jan01.M = 1;
    jan01.D = 1;
    idb_date_compute_jd(&jan01);
    return (int)((d->ijd - jan01.ijd + 43200000) / 86400000);
}

/* 0 = Monday .. 6 = Sunday. */
static int days_after_monday(const idb_date *d)
{
    return (int)((d->ijd + 43200000) / 86400000) % 7;
}

/* 0 = Sunday .. 6 = Saturday. */
static int days_after_sunday(const idb_date *d)
{
    return (int)((d->ijd + 129600000) / 86400000) % 7;
}

/* The Thursday of x's ISO week (for %G, %g, %V). */
static idb_date iso_thursday(const idb_date *x)
{
    idb_date y = *x;

    y.ijd += (3 - days_after_monday(x)) * 86400000;
    y.valid_ymd = 0;
    idb_date_compute_ymd(&y);
    return y;
}

/* One specifier; returns 0, or 1 for an unknown one. */
static int strftime_spec(idb_sql_str *s, char cf, const idb_date *x)
{
    switch (cf) {
    case 'd': put_int(s, x->D, 2, 1); break;
    case 'e': put_int(s, x->D, 2, 0); break;
    case 'f': put_real(s, x->s > 59.999 ? 59.999 : x->s, 'f', 3, 6, 1); break;
    case 'F':
        put_int(s, x->Y, 4, 1);
        idb_sql_str_append(s, "-", 1);
        put_int(s, x->M, 2, 1);
        idb_sql_str_append(s, "-", 1);
        put_int(s, x->D, 2, 1);
        break;
    case 'G': put_int(s, iso_thursday(x).Y, 4, 1); break;
    case 'g': put_int(s, iso_thursday(x).Y % 100, 2, 1); break;
    case 'H': put_int(s, x->h, 2, 1); break;
    case 'k': put_int(s, x->h, 2, 0); break;
    case 'I':
    case 'l': {
        int h = x->h;
        if (h > 12)
            h -= 12;
        if (h == 0)
            h = 12;
        put_int(s, h, 2, cf == 'I');
        break;
    }
    case 'j': put_int(s, days_after_jan01(x) + 1, 3, 1); break;
    case 'J': put_real(s, (double)x->ijd / 86400000.0, 'g', 16, 0, 0); break;
    case 'm': put_int(s, x->M, 2, 1); break;
    case 'M': put_int(s, x->m, 2, 1); break;
    case 'p': idb_sql_str_append(s, x->h >= 12 ? "PM" : "AM", 2); break;
    case 'P': idb_sql_str_append(s, x->h >= 12 ? "pm" : "am", 2); break;
    case 'R':
        put_int(s, x->h, 2, 1);
        idb_sql_str_append(s, ":", 1);
        put_int(s, x->m, 2, 1);
        break;
    case 's':
        if (x->use_subsec)
            put_real(s, (double)(x->ijd - 21086676 * (int64_t)10000000) / 1000.0, 'f', 3, 0, 0);
        else
            put_int(s, x->ijd / 1000 - UNIX_EPOCH_S, 0, 0);
        break;
    case 'S': put_int(s, idb_date_int(x->s), 2, 1); break;
    case 'T':
        put_int(s, x->h, 2, 1);
        idb_sql_str_append(s, ":", 1);
        put_int(s, x->m, 2, 1);
        idb_sql_str_append(s, ":", 1);
        put_int(s, idb_date_int(x->s), 2, 1);
        break;
    case 'u':
    case 'w': {
        char ch = (char)(days_after_sunday(x) + '0');
        if (ch == '0' && cf == 'u')
            ch = '7';
        idb_sql_str_appendchar(s, 1, ch);
        break;
    }
    case 'U': put_int(s, (days_after_jan01(x) - days_after_sunday(x) + 7) / 7, 2, 1); break;
    case 'V': {
        idb_date y = iso_thursday(x);
        put_int(s, days_after_jan01(&y) / 7 + 1, 2, 1);
        break;
    }
    case 'W': put_int(s, (days_after_jan01(x) - days_after_monday(x) + 7) / 7, 2, 1); break;
    case 'Y': put_int(s, x->Y, 4, 1); break;
    case '%': idb_sql_str_appendchar(s, 1, '%'); break;
    default: return 1;
    }
    return 0;
}

static void strftime_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_date x;
    const char *fmt;
    idb_sql_str s;
    size_t i, j;

    if (argc == 0)
        return;
    fmt = idb_sql_func_arg_text(c, argv[0]);
    if (!fmt || idb_date_is_date(c, argc - 1, argv + 1, &x))
        return;
    idb_sql_str_init(&s, c);
    idb_date_compute_jd(&x);
    idb_date_compute_ymd_hms(&x);
    for (i = j = 0; fmt[i]; i++) {
        if (fmt[i] != '%')
            continue;
        if (j < i)
            idb_sql_str_append(&s, fmt + j, (int64_t)(i - j));
        i++;
        j = i + 1;
        if (strftime_spec(&s, fmt[i], &x)) {
            idb_sql_str_free(&s);
            return;
        }
    }
    if (j < i)
        idb_sql_str_append(&s, fmt + j, (int64_t)(i - j));
    idb_sql_str_result(c, &s);
}

static void ctime_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    time_fn(c, 0, argv);
}

static void cdate_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    date_fn(c, 0, argv);
}

static void ctimestamp_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    datetime_fn(c, 0, argv);
}

/* Move d2 a month at a time until it passes d1 (step -1 backward, +1 forward). */
static void timediff_months(const idb_date *d1, idb_date *d2, int *Y, int *M, int step)
{
    while (step < 0 ? d1->ijd < d2->ijd : d1->ijd > d2->ijd) {
        (*M)--;
        if (*M < 0) {
            *M = 11;
            (*Y)--;
        }
        d2->M += step;
        if (d2->M < 1) {
            d2->M = 12;
            d2->Y--;
        } else if (d2->M > 12) {
            d2->M = 1;
            d2->Y++;
        }
        d2->valid_jd = 0;
        idb_date_compute_jd(d2);
    }
}

/* timediff(A, B): "+YYYY-MM-DD HH:MM:SS.SSS", the time to add to B to reach A. */
static void timediff_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    char sign;
    int Y, M;
    idb_date d1, d2;
    idb_sql_str s;

    (void)argc;
    if (idb_date_is_date(c, 1, &argv[0], &d1) || idb_date_is_date(c, 1, &argv[1], &d2))
        return;
    idb_date_compute_ymd_hms(&d1);
    idb_date_compute_ymd_hms(&d2);
    int forward = d1.ijd >= d2.ijd;
    sign = forward ? '+' : '-';
    Y = forward ? d1.Y - d2.Y : d2.Y - d1.Y;
    if (Y) {
        d2.Y = d1.Y;
        d2.valid_jd = 0;
        idb_date_compute_jd(&d2);
    }
    M = forward ? d1.M - d2.M : d2.M - d1.M;
    if (M < 0) {
        Y--;
        M += 12;
    }
    if (M != 0) {
        d2.M = d1.M;
        d2.valid_jd = 0;
        idb_date_compute_jd(&d2);
    }
    timediff_months(&d1, &d2, &Y, &M, forward ? -1 : +1);
    d1.ijd = forward ? d1.ijd - d2.ijd : d2.ijd - d1.ijd;
    d1.ijd += (int64_t)1486995408 * 100000;
    idb_date_clear_ymd_hms_tz(&d1);
    idb_date_compute_ymd_hms(&d1);
    idb_sql_str_init(&s, c);
    s.limit = 100;
    idb_sql_str_appendchar(&s, 1, sign);
    put_int(&s, Y, 4, 1);
    idb_sql_str_append(&s, "-", 1);
    put_int(&s, M, 2, 1);
    idb_sql_str_append(&s, "-", 1);
    put_int(&s, d1.D - 1, 2, 1);
    idb_sql_str_append(&s, " ", 1);
    put_int(&s, d1.h, 2, 1);
    idb_sql_str_append(&s, ":", 1);
    put_int(&s, d1.m, 2, 1);
    idb_sql_str_append(&s, ":", 1);
    put_real(&s, d1.s, 'f', 3, 6, 1);
    idb_sql_str_result(c, &s);
}

/* All read 'now' at most once per statement, so they are constant within one (SQLite's
 * SQLITE_FUNC_CONSTANT / SLOCHNG: both count as constant for its parse-time rewrites). */
#define K IDB_SQL_FUNC_CONST
const idb_sql_func_def idb_sql_func_date[] = {
    {"julianday", 0, -1, K, 0, julianday_fn, NULL},
    {"unixepoch", 0, -1, K, 0, unixepoch_fn, NULL},
    {"date", 0, -1, K, 0, date_fn, NULL},
    {"time", 0, -1, K, 0, time_fn, NULL},
    {"datetime", 0, -1, K, 0, datetime_fn, NULL},
    {"strftime", 0, -1, K, 0, strftime_fn, NULL},
    {"timediff", 2, 2, K, 0, timediff_fn, NULL},
    {"current_time", 0, 0, K, 0, ctime_fn, NULL},
    {"current_timestamp", 0, 0, K, 0, ctimestamp_fn, NULL},
    {"current_date", 0, 0, K, 0, cdate_fn, NULL},
};
const int idb_sql_func_date_count = (int)(sizeof idb_sql_func_date / sizeof idb_sql_func_date[0]);
