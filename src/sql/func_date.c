/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_date.c
 * @brief Date/time parsing and conversion (date_int.h): ISO-8601 dates and times with time
 *        zones, julian day <-> calendar (Meeus, as SQLite 3.54.0 computes it), the statement's
 *        'now', and UTC -> local time through localtime_r with SQLite's 1970-2037 year mapping.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdarg.h>
#include <string.h>
#include <time.h>

#include "sql/date_int.h"
#include "sql/num.h"
#include "sql/parse.h"

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

int idb_date_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (lower((unsigned char)*a) != lower((unsigned char)*b))
            return 0;
    return *a == *b;
}

int idb_date_nieq(const char *a, const char *b, int n)
{
    for (; n > 0; a++, b++, n--) {
        if (lower((unsigned char)*a) != lower((unsigned char)*b))
            return 0;
        if (!*a)
            return 1;
    }
    return 1;
}

static int is_digit(char c)
{
    return idb_sql_isdigit((unsigned char)c);
}

static int is_space(char c)
{
    return idb_sql_isspace((unsigned char)c);
}

/* getDigits: fmt holds 4 characters per integer (digits, minimum, maximum code a-f, separator
 * or NUL for the last). Returns the number of integers converted. */
int idb_date_get_digits(const char *z, const char *fmt, ...)
{
    static const unsigned short mx[] = {12, 14, 24, 31, 59, 14712};
    va_list ap;
    int cnt = 0;
    char next;

    va_start(ap, fmt);
    do {
        int n = fmt[0] - '0', min = fmt[1] - '0', val = 0;
        int max = mx[fmt[2] - 'a'];
        next = fmt[3];
        while (n--) {
            if (!is_digit(*z))
                goto end;
            val = val * 10 + *z - '0';
            z++;
        }
        if (val < min || val > max || (next != 0 && next != *z))
            goto end;
        *va_arg(ap, int *) = val;
        z++;
        cnt++;
        fmt += 4;
    } while (next);
end:
    va_end(ap);
    return cnt;
}

/* "(+|-)HH:MM" or "Z" after a time; nothing is no error. Returns 1 on a parse error. */
static int parse_timezone(const char *z, idb_date *p)
{
    int sgn = 0, hr, mn, c;

    while (is_space(*z))
        z++;
    p->tz = 0;
    c = *z;
    if (c == '-') {
        sgn = -1;
    } else if (c == '+') {
        sgn = +1;
    } else if (c == 'Z' || c == 'z') {
        z++;
        p->is_local = 0;
        p->is_utc = 1;
        goto zulu;
    } else {
        return c != 0;
    }
    z++;
    if (idb_date_get_digits(z, "20b:20e", &hr, &mn) != 2)
        return 1;
    z += 5;
    p->tz = sgn * (mn + hr * 60);
    if (p->tz == 0) {
        p->is_local = 0;
        p->is_utc = 1;
    }
zulu:
    while (is_space(*z))
        z++;
    return *z != 0;
}

/* HH:MM, HH:MM:SS or HH:MM:SS.FFFF (then an optional time zone). Returns 1 on error. */
int idb_date_parse_hhmmss(const char *z, idb_date *p)
{
    int h, m, s;
    double ms = 0.0;

    if (idb_date_get_digits(z, "20c:20e", &h, &m) != 2)
        return 1;
    z += 5;
    if (*z == ':') {
        z++;
        if (idb_date_get_digits(z, "20e", &s) != 1)
            return 1;
        z += 2;
        if (*z == '.' && is_digit(z[1])) {
            double scale = 1.0;
            z++;
            while (is_digit(*z)) {
                ms = ms * 10.0 + *z - '0';
                scale *= 10.0;
                z++;
            }
            ms /= scale;
            if (ms > 0.999) /* truncate: no sub-millisecond rounding up */
                ms = 0.999;
        }
    } else {
        s = 0;
    }
    if (h == 24 && (m != 0 || s != 0 || ms != 0.0))
        return 1;
    p->valid_jd = 0;
    p->raw_s = 0;
    p->valid_hms = 1;
    p->h = h;
    p->m = m;
    p->s = s + ms;
    return parse_timezone(z, p) ? 1 : 0;
}

void idb_date_error(idb_date *p)
{
    memset(p, 0, sizeof *p);
    p->is_error = 1;
}

/* Calendar -> julian day (Meeus p. 61), proleptic Gregorian. */
void idb_date_compute_jd(idb_date *p)
{
    int Y, M, D, A, B, X1, X2;

    if (p->valid_jd)
        return;
    if (p->valid_ymd) {
        Y = p->Y;
        M = p->M;
        D = p->D;
    } else {
        Y = 2000; /* no date: 2000-01-01 */
        M = 1;
        D = 1;
        if (p->valid_hms && p->h == 24) {
            p->h = 0;
            D = 2;
        }
    }
    if (Y < -4713 || Y > 9999 || p->raw_s) {
        idb_date_error(p);
        return;
    }
    if (M <= 2) {
        Y--;
        M += 12;
    }
    A = (Y + 4800) / 100;
    B = 38 - A + (A / 4);
    X1 = 36525 * (Y + 4716) / 100;
    X2 = 306001 * (M + 1) / 10000;
    p->ijd = (int64_t)((X1 + X2 + D + B - 1524.5) * 86400000);
    p->valid_jd = 1;
    if (p->valid_hms) {
        p->ijd += p->h * 3600000 + p->m * 60000 + idb_date_i64(p->s * 1000 + 0.5);
        if (p->tz) {
            p->ijd -= p->tz * 60000;
            p->valid_ymd = 0;
            p->valid_hms = 0;
            p->tz = 0;
            p->is_utc = 1;
            p->is_local = 0;
        }
    }
}

/* Day-of-month overflow: nfloor = days past the end of the month. */
void idb_date_compute_floor(idb_date *p)
{
    if (p->valid_hms && p->h == 24) {
        p->h = 0;
        p->D++;
    }
    if (p->D <= 28)
        p->nfloor = 0;
    else if ((1 << p->M) & 0x15aa)
        p->nfloor = 0;
    else if (p->M != 2)
        p->nfloor = (char)(p->D == 31);
    else if (p->Y % 4 != 0 || (p->Y % 100 == 0 && p->Y % 400 != 0))
        p->nfloor = (char)(p->D - 28);
    else
        p->nfloor = (char)(p->D - 29);
}

/* [-]YYYY-MM-DD, then optionally [ |T]time. Returns 1 when not a date. */
static int parse_yyyymmdd(const char *z, idb_date *p)
{
    int Y, M, D, neg;

    if (z[0] == '-') {
        z++;
        neg = 1;
    } else {
        neg = 0;
    }
    if (idb_date_get_digits(z, "40f-21a-21d", &Y, &M, &D) != 3)
        return 1;
    z += 10;
    while (is_space(*z) || *z == 'T')
        z++;
    if (idb_date_parse_hhmmss(z, p) == 0) {
        /* the time too */
    } else if (*z == 0) {
        p->valid_hms = 0;
    } else {
        return 1;
    }
    p->valid_jd = 0;
    p->valid_ymd = 1;
    p->Y = neg ? -Y : Y;
    p->M = M;
    p->D = D;
    idb_date_compute_floor(p);
    if (p->tz)
        idb_date_compute_jd(p);
    return 0;
}

/* The system clock as SQLite's unix VFS reads it (unixCurrentTimeInt64). */
static int64_t system_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)24405875 * 8640000 + 1000 * (int64_t)ts.tv_sec + ts.tv_nsec / 1000000;
}

/* sqlite3StmtCurrentTime: the first read of the statement is kept. */
static int64_t statement_now(idb_sql_func_ctx *c)
{
    idb_sql_env *e = c->env;
    int64_t t;

    if (e && e->now_jdms)
        return e->now_jdms;
    t = e && e->now ? e->now(e->now_user) : system_now();
    if (t < 0)
        t = 0;
    if (e)
        e->now_jdms = t;
    return t;
}

int idb_date_set_now(idb_sql_func_ctx *c, idb_date *p)
{
    p->ijd = statement_now(c);
    if (p->ijd > 0) {
        p->valid_jd = 1;
        p->is_utc = 1;
        p->is_local = 0;
        idb_date_clear_ymd_hms_tz(p);
        return 0;
    }
    return 1;
}

/* A number: a julian day when in range (kept raw too: 'unixepoch' / 'auto' may reread it). */
void idb_date_set_raw_number(idb_date *p, double r)
{
    p->s = r;
    p->raw_s = 1;
    if (r >= 0.0 && r < 5373484.5) {
        p->ijd = (int64_t)(r * 86400000.0 + 0.5);
        p->valid_jd = 1;
    }
}

int idb_date_parse_date_or_time(idb_sql_func_ctx *c, const char *z, idb_date *p)
{
    double r;

    if (parse_yyyymmdd(z, p) == 0)
        return 0;
    if (idb_date_parse_hhmmss(z, p) == 0)
        return 0;
    if (idb_date_ieq(z, "now"))
        return idb_date_set_now(c, p);
    if (idb_sql_atof(z, &r) > 0) {
        idb_date_set_raw_number(p, r);
        return 0;
    }
    if (idb_date_ieq(z, "subsec") || idb_date_ieq(z, "subsecond")) {
        p->use_subsec = 1;
        return idb_date_set_now(c, p);
    }
    return 1;
}

int idb_date_valid_jd(int64_t ijd)
{
    return ijd >= 0 && ijd <= IDB_DATE_MAX_JD;
}

/* Julian day -> Y, M, D. */
void idb_date_compute_ymd(idb_date *p)
{
    int Z, alpha, A, B, C, D, E, X1;

    if (p->valid_ymd)
        return;
    if (!p->valid_jd) {
        p->Y = 2000;
        p->M = 1;
        p->D = 1;
    } else if (!idb_date_valid_jd(p->ijd)) {
        idb_date_error(p);
        return;
    } else {
        Z = (int)((p->ijd + 43200000) / 86400000);
        alpha = (int)((Z + 32044.75) / 36524.25) - 52;
        A = Z + 1 + alpha - ((alpha + 100) / 4) + 25;
        B = A + 1524;
        C = (int)((B - 122.1) / 365.25);
        D = (36525 * (C & 32767)) / 100;
        E = (int)((B - D) / 30.6001);
        X1 = (int)(30.6001 * E);
        p->D = B - D - X1;
        p->M = E < 14 ? E - 1 : E - 13;
        p->Y = p->M > 2 ? C - 4716 : C - 4715;
    }
    p->valid_ymd = 1;
}

/* Julian day -> h, m, s. */
void idb_date_compute_hms(idb_date *p)
{
    int day_ms, day_min;

    if (p->valid_hms)
        return;
    idb_date_compute_jd(p);
    day_ms = (int)((p->ijd + 43200000) % 86400000);
    p->s = (day_ms % 60000) / 1000.0;
    day_min = day_ms / 60000;
    p->m = day_min % 60;
    p->h = day_min / 60;
    p->raw_s = 0;
    p->valid_hms = 1;
}

void idb_date_compute_ymd_hms(idb_date *p)
{
    idb_date_compute_ymd(p);
    idb_date_compute_hms(p);
}

void idb_date_clear_ymd_hms_tz(idb_date *p)
{
    p->valid_ymd = 0;
    p->valid_hms = 0;
    p->tz = 0;
}

/* osLocaltime: the connection's hook, or the C library (tzset() first, as localtime() does). */
static int os_localtime(idb_sql_func_ctx *c, const time_t *t, struct tm *out)
{
    idb_sql_env *e = c->env;

    if (e && e->localtime)
        return e->localtime(e->localtime_user, t, out);
    tzset();
    return localtime_r(t, out) == NULL;
}

int idb_date_to_localtime(idb_date *p, idb_sql_func_ctx *c)
{
    time_t t;
    struct tm loc;
    int year_diff;

    memset(&loc, 0, sizeof loc);
    idb_date_compute_jd(p);
    if (p->ijd < 2108667600 * (int64_t)100000     /* 1970-01-01 */
        || p->ijd > 2130141456 * (int64_t)100000) { /* 2038-01-18 */
        /* localtime_r is trusted for 1970-2037 only: map the year into that range and back */
        idb_date x = *p;
        idb_date_compute_ymd_hms(&x);
        year_diff = (2000 + x.Y % 4) - x.Y;
        x.Y += year_diff;
        x.valid_jd = 0;
        idb_date_compute_jd(&x);
        t = (time_t)(x.ijd / 1000 - 21086676 * (int64_t)10000);
    } else {
        year_diff = 0;
        t = (time_t)(p->ijd / 1000 - 21086676 * (int64_t)10000);
    }
    if (os_localtime(c, &t, &loc)) {
        idb_sql_func_error(c, IDB_SQL_ERROR, "local time unavailable");
        return 1;
    }
    p->Y = loc.tm_year + 1900 - year_diff;
    p->M = loc.tm_mon + 1;
    p->D = loc.tm_mday;
    p->h = loc.tm_hour;
    p->m = loc.tm_min;
    p->s = loc.tm_sec + (double)(p->ijd % 1000) * 0.001;
    p->valid_ymd = 1;
    p->valid_hms = 1;
    p->valid_jd = 0;
    p->raw_s = 0;
    p->tz = 0;
    p->is_error = 0;
    return 0;
}
