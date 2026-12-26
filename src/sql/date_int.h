/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file date_int.h
 * @brief The date/time functions' shared state (spec v2 §21.4, v3 §33.6): SQLite 3.54.0's
 *        DateTime and the date.c routines that parse, convert and shift it, split over
 *        func_date.c (parsing, julian day <-> calendar, local time), func_date_mod.c (modifiers
 *        and the argument walk) and func_date_fn.c (the SQL functions).
 *
 * @status Complete.
 * @issues None
 * @todo Phase 28 (CHECK constraints, generated columns, index expressions): SQLite's
 *       sqlite3NotPureFunc refuses 'now', 'localtime' and 'utc' there; every call here is
 *       outside such a context, so they are always allowed.
 *
 * Ported from SQLite (date.c, public domain) step for step: the same field validity rules, the
 * same floating-point steps and the same integer truncations, so results are bit-identical.
 */
#ifndef IDB_SQL_DATE_INT_H
#define IDB_SQL_DATE_INT_H

#include <stdint.h>

#include "sql/func.h"

/* A date and time (SQLite's DateTime; the bit fields are bytes here). */
typedef struct {
    int64_t ijd;           /* julian day * 86400000 */
    int Y, M, D;           /* year, month, day */
    int h, m;              /* hour, minute */
    int tz;                /* time zone offset in minutes */
    double s;              /* seconds */
    char valid_jd;         /* ijd is valid */
    char valid_ymd;        /* Y, M, D are valid */
    char valid_hms;        /* h, m, s are valid */
    char nfloor;           /* days to take off for "floor" */
    unsigned char raw_s;   /* s holds a raw number (julian day or unix time, not yet decided) */
    unsigned char is_error;
    unsigned char use_subsec;
    unsigned char is_utc;
    unsigned char is_local;
} idb_date;

/* (int64_t)r and (int)r as SQLite 3.54.0 on the reference Mac (arm64, fcvtzs) computes them: NaN
 * gives 0 and out-of-range values saturate. In C the casts are undefined there; only a seconds
 * field with 300+ fraction digits (NaN after Inf / Inf) reaches them. x86 builds of SQLite give
 * INT64_MIN / INT_MIN instead (spec v2 §22.9). */
static inline int64_t idb_date_i64(double r)
{
    if (r != r)
        return 0;
    if (r >= 9223372036854775808.0)
        return INT64_MAX;
    if (r < -9223372036854775808.0)
        return INT64_MIN;
    return (int64_t)r;
}

static inline int idb_date_int(double r)
{
    if (r != r)
        return 0;
    if (r >= 2147483648.0)
        return INT32_MAX;
    if (r < -2147483648.0)
        return INT32_MIN;
    return (int)r;
}

/* 9999-12-31 23:59:59.999 as ijd (SQLite's INT_464269060799999). */
#define IDB_DATE_MAX_JD ((((int64_t)0x1a640) << 32) | 0x1072fdff)

int idb_date_get_digits(const char *z, const char *fmt, ...);
int idb_date_parse_hhmmss(const char *z, idb_date *p);
void idb_date_error(idb_date *p);
void idb_date_compute_jd(idb_date *p);
void idb_date_compute_floor(idb_date *p);
int idb_date_valid_jd(int64_t ijd);
void idb_date_compute_ymd(idb_date *p);
void idb_date_compute_hms(idb_date *p);
void idb_date_compute_ymd_hms(idb_date *p);
void idb_date_clear_ymd_hms_tz(idb_date *p);
/** 'now' (the statement's time, read once). Returns the number of errors (0 or 1). */
int idb_date_set_now(idb_sql_func_ctx *c, idb_date *p);
/** The first argument's text form: a date, a time, 'now', a number or 'subsec'. */
int idb_date_parse_date_or_time(idb_sql_func_ctx *c, const char *z, idb_date *p);
void idb_date_set_raw_number(idb_date *p, double r);
/** p (UTC) to local time. 0, or 1 with "local time unavailable" raised on c. */
int idb_date_to_localtime(idb_date *p, idb_sql_func_ctx *c);
/** ASCII case-insensitive compare of NUL-terminated strings (sqlite3_stricmp == 0). */
int idb_date_ieq(const char *a, const char *b);
/** The same over the first n bytes (sqlite3_strnicmp == 0). */
int idb_date_nieq(const char *a, const char *b, int n);

/** The modifiers of argv[1..] applied to argv[0] (SQLite's isDate). 0, or 1 = NULL result. */
int idb_date_is_date(idb_sql_func_ctx *c, int argc, idb_sql_value **argv, idb_date *p);

#endif /* IDB_SQL_DATE_INT_H */
