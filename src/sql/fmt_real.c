/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fmt_real.c
 * @brief SQLite 3.54.0's floating-point printf conversions (fmt_real.h), from its
 *        sqlite3_str_vappendf etFLOAT / etEXP / etGENERIC case.
 *
 * @status Complete: precision, field width and the '!', '#', '0', '+', ' ', '-', ',' flags.
 * @issues None
 * @todo None
 */
#include <string.h>

#include "sql/fmt_real.h"
#include "sql/num.h"

#define PRECISION_LIMIT 100000000

/* The decode and the choices SQLite makes before it writes a digit. */
typedef struct {
    idb_sql_fpdecode s;
    int text;        /* 1: the result is NaN / null / Inf text (no digits) */
    char prefix;     /* sign character or 0 */
    char type;       /* 'f' or 'e' after %g's choice */
    int precision;   /* digits after the point, after %g's adjustment */
    int rtz;         /* remove trailing zeros */
    int e2;          /* SQLite's e2 (digits before the point - 1, or 0 for 'e') */
} prep;

static void prepare(prep *p, double r, char conv, int precision, unsigned flags)
{
    int alt = (flags & IDB_SQL_FMT_ALT) != 0, alt2 = (flags & IDB_SQL_FMT_ALT2) != 0;
    char flag_prefix = (flags & IDB_SQL_FMT_PLUS) ? '+' : (flags & IDB_SQL_FMT_SPACE) ? ' ' : 0;
    char type = conv == 'G' || conv == 'g' ? 'g' : conv == 'f' ? 'f' : 'e';
    int round;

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
    idb_sql_fp_decode(&p->s, r, round, alt2 ? 20 : 16);
    p->text = 0;
    if (p->s.special == 2 || (p->s.special && !(flags & IDB_SQL_FMT_ZEROPAD))) {
        p->text = 1;
        p->prefix = p->s.sign == '-' ? '-' : flag_prefix;
        return;
    }
    if (p->s.special) { /* '0': infinity as 9.0e+999 */
        p->s.buf[0] = '9';
        p->s.z = p->s.buf;
        p->s.idp = 1000;
        p->s.n = 1;
    }
    if (p->s.sign == '-')
        p->prefix = alt && !flag_prefix && type == 'f' && p->s.idp <= round ? 0 : '-';
    else
        p->prefix = flag_prefix;
    if (type == 'g') {
        int exp = p->s.idp - 1;
        precision--;
        p->rtz = !alt;
        if (exp < -4 || exp > precision) {
            type = 'e';
        } else {
            precision -= exp;
            type = 'f';
        }
    } else {
        p->rtz = alt2;
    }
    p->type = type;
    p->precision = precision;
    p->e2 = type == 'e' ? 0 : p->s.idp - 1;
}

int64_t idb_sql_fmt_real_need(double r, char conv, int precision, int width, unsigned flags)
{
    prep p;

    prepare(&p, r, conv, precision, flags);
    if (p.text)
        return 0;
    int64_t need = (p.e2 > 0 ? p.e2 : 0) + (int64_t)p.precision + width + 10;
    if ((flags & IDB_SQL_FMT_COMMA) && p.e2 > 0)
        need += (p.e2 + 2) / 3;
    return need;
}

static void put_zeros(idb_sql_sbuf *b, int64_t n)
{
    static const char zeros[] = "0000000000000000";

    while (n > 0) {
        int k = n < 16 ? (int)n : 16;
        sb_putn(b, zeros, (size_t)k);
        n -= k;
    }
}

static void put_spaces(idb_sql_sbuf *b, int64_t n)
{
    static const char spaces[] = "                ";

    while (n > 0) {
        int k = n < 16 ? (int)n : 16;
        sb_putn(b, spaces, (size_t)k);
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

/* Widen the field written after start to width bytes: spaces before (or after, '-'), or zeros
 * after the first adj bytes (the sign). A truncated buffer only counts the length. */
static void pad_field(idb_sql_sbuf *b, size_t start, int64_t width, int left, int zero, int adj)
{
    size_t length = b->len - start;

    if ((int64_t)length >= width)
        return;
    size_t pad = (size_t)(width - (int64_t)length);
    if (left) {
        put_spaces(b, (int64_t)pad);
        return;
    }
    if (zero)
        put_zeros(b, (int64_t)pad);
    else
        put_spaces(b, (int64_t)pad);
    if (b->len >= b->cap)
        return;
    if (!zero)
        adj = 0;
    size_t at = start + (size_t)adj;
    memmove(b->buf + at + pad, b->buf + at, length - (size_t)adj);
    memset(b->buf + at, zero ? '0' : ' ', pad);
}

void idb_sql_fmt_real_w(idb_sql_sbuf *b, double r, char conv, int precision, int width,
                        unsigned flags)
{
    prep p;
    int alt = (flags & IDB_SQL_FMT_ALT) != 0, alt2 = (flags & IDB_SQL_FMT_ALT2) != 0;
    int left = (flags & IDB_SQL_FMT_LEFT) != 0, comma = (flags & IDB_SQL_FMT_COMMA) != 0;
    char echar = conv == 'E' || conv == 'G' ? 'E' : 'e';
    size_t start = b->len;
    int j, e2, dp;

    prepare(&p, r, conv, precision, flags);
    if (p.text) { /* SQLite's generic field: space padding only */
        if (p.s.special == 2) {
            sb_puts(b, (flags & IDB_SQL_FMT_ZEROPAD) ? "null" : "NaN");
        } else {
            if (p.prefix)
                sb_putc(b, p.prefix);
            sb_puts(b, "Inf");
        }
        pad_field(b, start, width, left, 0, 0);
        return;
    }
    precision = p.precision;
    e2 = p.e2;
    dp = precision > 0 || alt || alt2;
    if (p.prefix)
        sb_putc(b, p.prefix);
    j = 0;
    if (e2 < 0) {
        sb_putc(b, '0');
    } else if (comma) {
        for (; e2 >= 0; e2--) {
            sb_putc(b, j < p.s.n ? p.s.z[j++] : '0');
            if (e2 % 3 == 0 && e2 > 1)
                sb_putc(b, ',');
        }
    } else {
        j = e2 + 1 < p.s.n ? e2 + 1 : p.s.n;
        sb_putn(b, p.s.z, (size_t)j);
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
        int nn = p.s.n - j < precision ? p.s.n - j : precision;
        if (nn > 0) {
            sb_putn(b, p.s.z + j, (size_t)nn);
            precision -= nn;
        }
        if (precision > 0 && !p.rtz)
            put_zeros(b, precision);
    }
    if (p.rtz && dp)
        trim_zeros(b, start, alt2);
    if (p.type == 'e')
        put_exponent(b, echar, p.s.idp - 1);
    pad_field(b, start, width, left, (flags & IDB_SQL_FMT_ZEROPAD) != 0, p.prefix != 0);
}

void idb_sql_fmt_real(idb_sql_sbuf *b, double r, char conv, int precision, unsigned flags)
{
    idb_sql_fmt_real_w(b, r, conv, precision, 0, flags);
}

int idb_sql_real_to_text(double r, int digits, char *out)
{
    idb_sql_sbuf b;

    sb_init(&b, out, IDB_SQL_REAL_TEXT_MAX);
    idb_sql_fmt_real(&b, r, 'g', digits, IDB_SQL_FMT_ALT2);
    return (int)b.len;
}
