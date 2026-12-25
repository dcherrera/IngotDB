/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fmt_real.c
 * @brief SQLite 3.54.0's floating-point printf conversions (fmt_real.h), from its
 *        sqlite3_str_vappendf etFLOAT / etEXP / etGENERIC case.
 *
 * @status Complete for precision and the '!', '#', '0', '+', ' ' flags (no field width yet).
 * @issues None
 * @todo None
 */
#include "sql/fmt_real.h"
#include "sql/num.h"

#define PRECISION_LIMIT 100000000

static void put_zeros(idb_sql_sbuf *b, int n)
{
    static const char zeros[] = "0000000000000000";

    while (n > 0) {
        int k = n < 16 ? n : 16;
        sb_putn(b, zeros, (size_t)k);
        n -= k;
    }
}

static void put_exponent(idb_sql_sbuf *b, char e, int exp)
{
    sb_putc(b, e);
    if (exp < 0) {
        sb_putc(b, '-');
        exp = -exp;
    } else {
        sb_putc(b, '+');
    }
    if (exp >= 100) {
        sb_putc(b, (char)(exp / 100 + '0'));
        exp %= 100;
    }
    sb_putc(b, (char)(exp / 10 + '0'));
    sb_putc(b, (char)(exp % 10 + '0'));
}

/* Remove trailing zeros (and a bare '.') from what this call appended after start. */
static void trim_zeros(idb_sql_sbuf *b, size_t start, int alt2)
{
    size_t n = b->len;

    if (n > b->cap - 1 || b->cap == 0)
        return; /* truncated output: only the length is being measured; rtz needs the text */
    while (n > start && b->buf[n - 1] == '0')
        n--;
    int bare_point = n > start && b->buf[n - 1] == '.';
    b->len = bare_point && !alt2 ? n - 1 : n;
    b->buf[b->len] = '\0';
    if (bare_point && alt2)
        sb_putc(b, '0'); /* "1.0", not "1." */
}

/* SQLite's special values: returns 1 when the text is complete. */
static int fmt_special(idb_sql_sbuf *b, idb_sql_fpdecode *s, unsigned flags, char prefix)
{
    if (s->special == 2) {
        sb_puts(b, (flags & IDB_SQL_FMT_ZEROPAD) ? "null" : "NaN");
        return 1;
    }
    if (flags & IDB_SQL_FMT_ZEROPAD) {
        s->buf[0] = '9';
        s->z = s->buf;
        s->idp = 1000;
        s->n = 1;
        return 0;
    }
    if (s->sign == '-')
        sb_putc(b, '-');
    else if (prefix)
        sb_putc(b, prefix);
    sb_puts(b, "Inf");
    return 1;
}

void idb_sql_fmt_real(idb_sql_sbuf *b, double r, char conv, int precision, unsigned flags)
{
    idb_sql_fpdecode s;
    int alt = (flags & IDB_SQL_FMT_ALT) != 0, alt2 = (flags & IDB_SQL_FMT_ALT2) != 0;
    char flag_prefix = (flags & IDB_SQL_FMT_PLUS) ? '+' : (flags & IDB_SQL_FMT_SPACE) ? ' ' : 0;
    char type = conv == 'G' || conv == 'g' ? 'g' : conv == 'f' ? 'f' : 'e';
    char echar = conv == 'E' || conv == 'G' ? 'E' : 'e';
    int round, rtz, j, e2, dp;
    char prefix;

    if (precision < 0)
        precision = 6;
    if (precision > PRECISION_LIMIT)
        precision = PRECISION_LIMIT;
    if (type == 'f') {
        round = -precision;
    } else if (type == 'g') {
        if (precision == 0)
            precision = 1;
        round = precision;
    } else {
        round = precision + 1;
    }
    idb_sql_fp_decode(&s, r, round, alt2 ? 20 : 16);
    if (s.special && fmt_special(b, &s, flags, flag_prefix))
        return;
    if (s.sign == '-')
        prefix = alt && !flag_prefix && type == 'f' && s.idp <= round ? 0 : '-';
    else
        prefix = flag_prefix;

    if (type == 'g') {
        int exp = s.idp - 1;
        precision--;
        rtz = !alt;
        if (exp < -4 || exp > precision) {
            type = 'e';
        } else {
            precision -= exp;
            type = 'f';
        }
    } else {
        rtz = alt2;
    }
    e2 = type == 'e' ? 0 : s.idp - 1;
    dp = precision > 0 || alt || alt2;
    size_t start = b->len;

    if (prefix)
        sb_putc(b, prefix);
    j = 0;
    if (e2 < 0) {
        sb_putc(b, '0');
    } else {
        j = e2 + 1 < s.n ? e2 + 1 : s.n;
        sb_putn(b, s.z, (size_t)j);
        e2 -= j;
        if (e2 >= 0) {
            put_zeros(b, e2 + 1);
            e2 = -1;
        }
    }
    if (dp)
        sb_putc(b, '.');
    if (e2 < -1 && precision > 0) {
        int nn = -1 - e2 < precision ? -1 - e2 : precision;
        put_zeros(b, nn);
        precision -= nn;
    }
    if (precision > 0) {
        int nn = s.n - j < precision ? s.n - j : precision;
        if (nn > 0) {
            sb_putn(b, s.z + j, (size_t)nn);
            precision -= nn;
        }
        if (precision > 0 && !rtz)
            put_zeros(b, precision);
    }
    if (rtz && dp)
        trim_zeros(b, start, alt2);
    if (type == 'e')
        put_exponent(b, echar, s.idp - 1);
}

int idb_sql_real_to_text(double r, int digits, char *out)
{
    idb_sql_sbuf b;

    sb_init(&b, out, IDB_SQL_REAL_TEXT_MAX);
    idb_sql_fmt_real(&b, r, 'g', digits, IDB_SQL_FMT_ALT2);
    return (int)b.len;
}
