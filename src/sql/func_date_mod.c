/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_date_mod.c
 * @brief Date/time modifiers and the argument walk (date_int.h), SQLite 3.54.0's parseModifier
 *        and isDate: 'NNN days|hours|minutes|seconds|months|years', '(+|-)HH:MM[:SS[.FFF]]',
 *        '(+|-)YYYY-MM-DD[ HH:MM[:SS[.FFF]]]', 'start of' / 'end of' day|month|year,
 *        'weekday N', 'unixepoch', 'julianday', 'auto', 'localtime', 'utc', 'subsec',
 *        'subsecond', 'ceiling', 'floor'.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/date_int.h"
#include "sql/num.h"
#include "sql/parse.h"

/* 'NNN <unit>': the unit's largest NNN and its seconds (float, as SQLite stores them). */
static const struct {
    unsigned char len;
    char name[7];
    float limit;
    float xform;
} xform_type[] = {
    {6, "second", 4.6427e+14f, 1.0f},     {6, "minute", 7.7379e+12f, 60.0f},
    {4, "hour", 1.2897e+11f, 3600.0f},    {3, "day", 5373485.0f, 86400.0f},
    {5, "month", 176546.0f, 2592000.0f},  {4, "year", 14713.0f, 31536000.0f},
};

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int is_space(char c)
{
    return idb_sql_isspace((unsigned char)c);
}

/* A raw number becomes a julian day or a unix time by its size ('auto'). */
static void auto_adjust(idb_date *p)
{
    if (!p->raw_s || p->valid_jd) {
        p->raw_s = 0;
    } else if (p->s >= -21086676 * (int64_t)10000          /* -4713-11-24 12:00:00 */
               && p->s <= (25340230 * (int64_t)10000) + 799) { /* 9999-12-31 23:59:59 */
        double r = p->s * 1000.0 + 210866760000000.0;
        idb_date_clear_ymd_hms_tz(p);
        p->ijd = (int64_t)(r + 0.5);
        p->valid_jd = 1;
        p->raw_s = 0;
    }
}

/* Months past 12 (or below 1) roll into the year. */
static void normalize_month(idb_date *p)
{
    int x = p->M > 0 ? (p->M - 1) / 12 : (p->M - 12) / 12;
    p->Y += x;
    p->M -= x * 12;
}

/* 'utc': the UTC time whose local time is p (three refinements, as SQLite). */
static int to_utc(idb_date *p, idb_sql_func_ctx *c)
{
    int64_t orig, guess, err = 0;
    int cnt = 0;

    idb_date_compute_jd(p);
    guess = orig = p->ijd;
    do {
        idb_date nw;
        memset(&nw, 0, sizeof nw);
        guess -= err;
        nw.ijd = guess;
        nw.valid_jd = 1;
        if (idb_date_to_localtime(&nw, c))
            return 1;
        idb_date_compute_jd(&nw);
        err = nw.ijd - orig;
    } while (err && cnt++ < 3);
    memset(p, 0, sizeof *p);
    p->ijd = guess;
    p->valid_jd = 1;
    p->is_utc = 1;
    p->is_local = 0;
    return 0;
}

/* 'start of ...' (end = 0) and 'end of ...' (end = 1). */
static int start_end(idb_date *p, const char *z, int end)
{
    if (!p->valid_jd && !p->valid_ymd && !p->valid_hms)
        return 1;
    idb_date_compute_ymd(p);
    p->valid_hms = 1;
    p->h = end ? 23 : 0;
    p->m = end ? 59 : 0;
    p->s = end ? 59.999 : 0.0;
    p->raw_s = 0;
    p->tz = 0;
    p->valid_jd = 0;
    if (idb_date_ieq(z, "month")) {
        if (!end) {
            p->D = 1;
            return 0;
        }
        p->D = 1;
        p->M++;
        if (p->M > 12) {
            p->Y++;
            p->M = 1;
        }
        idb_date_compute_floor(p);
        idb_date_compute_jd(p);
        p->ijd -= (p->nfloor + 1) * 86400000;
        idb_date_clear_ymd_hms_tz(p);
        return 0;
    }
    if (idb_date_ieq(z, "year")) {
        p->M = end ? 12 : 1;
        p->D = end ? 31 : 1;
        return 0;
    }
    return idb_date_ieq(z, "day") ? 0 : 1;
}

/* 'weekday N': forward (or with a '-', backward) to weekday N, 0 = Sunday. */
static int weekday(idb_date *p, const char *z)
{
    double r;
    int n;

    if (!idb_date_nieq(z, "weekday ", 8) || idb_sql_atof(&z[8], &r) <= 0 || r < -6.0 ||
        r > 6.0 || !idb_sql_real_same_as_int(r, (int64_t)(n = (int)r)))
        return 1;
    idb_date_compute_ymd_hms(p);
    p->tz = 0;
    p->valid_jd = 0;
    idb_date_compute_jd(p);
    int64_t Z = ((p->ijd + 129600000) / 86400000) % 7;
    if (n < 0)
        n = -n;
    if (Z != n) {
        if (Z > n)
            Z -= 7;
        p->ijd += (n - Z) * 86400000;
        if (strchr(z + 8, '-') != 0)
            p->ijd -= 7 * 86400000;
    }
    idb_date_clear_ymd_hms_tz(p);
    return 0;
}

/* The numeric modifiers: '+-YYYY-MM-DD[ HH:MM...]', '+-HH:MM[:SS.FFF]', 'NNN unit'. */
static int numeric(idb_date *p, const char *z)
{
    double r, rounder;
    int i, n, Y, M, D, h, m;
    const char *z2 = z;
    char z0 = z[0], small[64], *copy;

    for (n = 1; z[n]; n++) {
        if (z[n] == ':' || is_space(z[n]))
            break;
        if (z[n] == '-') {
            if (n == 5 && idb_date_get_digits(&z[1], "40f", &Y) == 1)
                break;
            if (n == 6 && idb_date_get_digits(&z[1], "50f", &Y) == 1)
                break;
        }
    }
    copy = n < (int)sizeof small ? small : malloc((size_t)n + 1);
    if (!copy)
        return 1;
    memcpy(copy, z, (size_t)n);
    copy[n] = 0;
    int bad = idb_sql_atof(copy, &r) <= 0;
    if (copy != small)
        free(copy);
    if (bad)
        return 1;
    if (z[n] == '-') {
        /* (+|-)YYYY-MM-DD adds or takes off years, months (0-11) and days (0-30) */
        if (z0 != '+' && z0 != '-')
            return 1;
        if (n == 5) {
            if (idb_date_get_digits(&z[1], "40f-20a-20d", &Y, &M, &D) != 3)
                return 1;
        } else {
            if (idb_date_get_digits(&z[1], "50f-20a-20d", &Y, &M, &D) != 3)
                return 1;
            z++;
        }
        if (M >= 12 || D >= 31)
            return 1;
        idb_date_compute_ymd_hms(p);
        p->valid_jd = 0;
        if (z0 == '-') {
            p->Y -= Y;
            p->M -= M;
            D = -D;
        } else {
            p->Y += Y;
            p->M += M;
        }
        normalize_month(p);
        idb_date_compute_floor(p);
        idb_date_compute_jd(p);
        p->valid_hms = 0;
        p->valid_ymd = 0;
        p->ijd += (int64_t)D * 86400000;
        if (z[11] == 0)
            return 0;
        if (is_space(z[11]) && idb_date_get_digits(&z[12], "20c:20e", &h, &m) == 2) {
            z2 = &z[12];
            n = 2;
        } else {
            return 1;
        }
    }
    if (z2[n] == ':') {
        /* (+|-)HH:MM[:SS[.FFF]] adds or takes off a time of day */
        idb_date tx;
        int64_t day;
        if (!idb_sql_isdigit((unsigned char)*z2))
            z2++;
        memset(&tx, 0, sizeof tx);
        if (idb_date_parse_hhmmss(z2, &tx))
            return 1;
        idb_date_compute_jd(&tx);
        tx.ijd -= 43200000;
        day = tx.ijd / 86400000;
        tx.ijd -= day * 86400000;
        if (z0 == '-')
            tx.ijd = -tx.ijd;
        idb_date_compute_jd(p);
        idb_date_clear_ymd_hms_tz(p);
        p->ijd += tx.ijd;
        return 0;
    }
    /* 'NNN unit[s]' */
    z += n;
    while (is_space(*z))
        z++;
    n = (int)strlen(z);
    if (n < 3 || n > 10)
        return 1;
    if (lower((unsigned char)z[n - 1]) == 's')
        n--;
    idb_date_compute_jd(p);
    rounder = r < 0 ? -0.5 : +0.5;
    p->nfloor = 0;
    int rc = 1;
    for (i = 0; i < (int)(sizeof xform_type / sizeof xform_type[0]); i++) {
        if (xform_type[i].len != n || !idb_date_nieq(xform_type[i].name, z, n) ||
            !(r > -xform_type[i].limit && r < xform_type[i].limit))
            continue;
        if (i == 4) { /* months */
            idb_date_compute_ymd_hms(p);
            p->M += (int)r;
            normalize_month(p);
            idb_date_compute_floor(p);
            p->valid_jd = 0;
            r -= (int)r;
        } else if (i == 5) { /* years */
            int y = (int)r;
            idb_date_compute_ymd_hms(p);
            p->Y += y;
            idb_date_compute_floor(p);
            p->valid_jd = 0;
            r -= (int)r;
        }
        idb_date_compute_jd(p);
        p->ijd += (int64_t)(r * 1000.0 * xform_type[i].xform + rounder);
        rc = 0;
        break;
    }
    idb_date_clear_ymd_hms_tz(p);
    return rc;
}

/* parseModifier: 0 when z (a modifier, argument idx) applied to p, 1 when not (NULL result; an
 * error is raised on c only for a local-time failure). */
static int parse_modifier(idb_sql_func_ctx *c, const char *z, idb_date *p, int idx)
{
    switch (lower((unsigned char)z[0])) {
    case 'a':
        if (!idb_date_ieq(z, "auto"))
            return 1;
        if (idx > 1)
            return 1;
        auto_adjust(p);
        return 0;
    case 'c':
        if (!idb_date_ieq(z, "ceiling"))
            return 1;
        idb_date_compute_jd(p);
        idb_date_clear_ymd_hms_tz(p);
        p->nfloor = 0;
        return 0;
    case 'e':
        if (!idb_date_nieq(z, "end of ", 7))
            return 1;
        return start_end(p, z + 7, 1);
    case 'f':
        if (!idb_date_ieq(z, "floor"))
            return 1;
        idb_date_compute_jd(p);
        p->ijd -= p->nfloor * 86400000;
        idb_date_clear_ymd_hms_tz(p);
        return 0;
    case 'j':
        if (!idb_date_ieq(z, "julianday"))
            return 1;
        if (idx > 1)
            return 1;
        if (p->valid_jd && p->raw_s) {
            p->raw_s = 0;
            return 0;
        }
        return 1;
    case 'l': {
        if (!idb_date_ieq(z, "localtime"))
            return 1;
        int rc = p->is_local ? 0 : idb_date_to_localtime(p, c);
        p->is_utc = 0;
        p->is_local = 1;
        return rc;
    }
    case 'u':
        if (idb_date_ieq(z, "unixepoch") && p->raw_s) {
            if (idx > 1)
                return 1;
            double r = p->s * 1000.0 + 210866760000000.0;
            if (r >= 0.0 && r < 464269060800000.0) {
                idb_date_clear_ymd_hms_tz(p);
                p->ijd = (int64_t)(r + 0.5);
                p->valid_jd = 1;
                p->raw_s = 0;
                return 0;
            }
            return 1;
        }
        if (idb_date_ieq(z, "utc"))
            return p->is_utc ? 0 : to_utc(p, c);
        return 1;
    case 'w':
        return weekday(p, z);
    case 's':
        if (!idb_date_nieq(z, "start of ", 9)) {
            if (idb_date_ieq(z, "subsec") || idb_date_ieq(z, "subsecond")) {
                p->use_subsec = 1;
                return 0;
            }
            return 1;
        }
        return start_end(p, z + 9, 0);
    case '+': case '-': case '0': case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': case '8': case '9':
        return numeric(p, z);
    default:
        return 1;
    }
}

int idb_date_is_date(idb_sql_func_ctx *c, int argc, idb_sql_value **argv, idb_date *p)
{
    int type;
    const char *z;

    memset(p, 0, sizeof *p);
    if (argc == 0)
        return idb_date_set_now(c, p);
    type = idb_sql_value_type(argv[0]);
    if (type == IDB_SQL_FLOAT || type == IDB_SQL_INTEGER) {
        idb_date_set_raw_number(p, idb_sql_value_double(argv[0]));
    } else {
        z = idb_sql_func_arg_text(c, argv[0]);
        if (!z || idb_date_parse_date_or_time(c, z, p))
            return 1;
    }
    for (int i = 1; i < argc; i++) {
        z = idb_sql_func_arg_text(c, argv[i]);
        if (!z || parse_modifier(c, z, p, i))
            return 1;
    }
    idb_date_compute_jd(p);
    if (p->is_error || !idb_date_valid_jd(p->ijd))
        return 1;
    if (argc == 1 && p->valid_ymd && p->D > 28)
        p->valid_ymd = 0; /* normalize YYYY-MM-DD: 2023-02-31 is 2023-03-03 */
    return 0;
}
