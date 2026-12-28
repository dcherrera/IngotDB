/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_printf.c
 * @brief printf() and format() (spec v2 §21.4): SQLite 3.54.0's sqlite3_str_vappendf in its
 *        SQLITE_PRINTF_SQLFUNC mode, where every argument is a SQL value read as an integer, a
 *        double or text by the conversion that consumes it.
 *
 * @status Complete: every conversion SQLite's table knows (d i u x X o c s z q Q w j J p r n f e
 *         E g G %), the '-' '+' ' ' '#' '!' '0' ',' flags, widths and precisions (literal or
 *         '*'), 'l'/'ll' (accepted, no effect), and the TOOBIG limits of its string accumulator.
 * @issues None
 * @todo None
 *
 * Ported from SQLite (printf.c, public domain) step for step. %T and %S (internal-only) stop the
 * output where they stand, as does any unknown conversion; %n consumes nothing.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "sql/fmt_real.h"
#include "sql/func.h"
#include "sql/parse.h"
#include "sql/str.h"

enum {
    ET_RADIX, ET_FLOAT, ET_EXP, ET_GENERIC, ET_SIZE, ET_STRING, ET_DYNSTRING, ET_PERCENT,
    ET_CHARX, ET_ESCAPE_Q_LOWER, ET_ESCAPE_Q, ET_TOKEN, ET_SRCITEM, ET_POINTER, ET_ESCAPE_W,
    ET_ORDINAL, ET_DECIMAL, ET_ESCAPE_J_LOWER, ET_ESCAPE_J, ET_INVALID
};

#define FLAG_SIGNED 1
#define ET_BUFSIZE 70 /* SQLITE_PRINT_BUF_SIZE */
#define FP_PRECISION_LIMIT 100000000

typedef struct {
    char fmttype;
    unsigned char base, flags, type, charset, prefix;
    char next; /* next entry with the same hash, 0 = end */
} et_info;

static const char digits_tab[] = "0123456789ABCDEF0123456789abcdef";
static const char hex_lower[] = "0123456789abcdef";
static const char prefix_tab[] = "-x0\000X0";
/* SQLite's fmtinfo[], hashed by character % 25. */
static const et_info fmtinfo[25] = {
    {'d', 10, 1, ET_DECIMAL, 0, 0, 0},        {'e', 0, 1, ET_EXP, 30, 0, 0},
    {'f', 0, 1, ET_FLOAT, 0, 0, 0},           {'g', 0, 1, ET_GENERIC, 30, 0, 0},
    {'j', 0, 0, ET_ESCAPE_J_LOWER, 0, 0, 0},  {'i', 10, 1, ET_DECIMAL, 0, 0, 0},
    {'Q', 0, 4, ET_ESCAPE_Q, 0, 0, 4},        {'p', 16, 0, ET_POINTER, 0, 1, 0},
    {'S', 0, 0, ET_SRCITEM, 0, 0, 0},         {'T', 0, 0, ET_TOKEN, 0, 0, 0},
    {'n', 0, 0, ET_SIZE, 0, 0, 0},            {'o', 8, 0, ET_RADIX, 0, 2, 0},
    {'%', 0, 0, ET_PERCENT, 0, 0, 7},         {'q', 0, 4, ET_ESCAPE_Q_LOWER, 0, 0, 16},
    {'r', 10, 1, ET_ORDINAL, 0, 0, 0},        {'s', 0, 4, ET_STRING, 0, 0, 0},
    {'X', 16, 0, ET_RADIX, 0, 4, 0},          {'u', 10, 0, ET_DECIMAL, 0, 0, 0},
    {'w', 0, 4, ET_ESCAPE_W, 0, 0, 0},        {'E', 0, 1, ET_EXP, 14, 0, 18},
    {'x', 16, 0, ET_RADIX, 16, 1, 0},         {'G', 0, 1, ET_GENERIC, 14, 0, 0},
    {'z', 0, 4, ET_DYNSTRING, 0, 0, 0},       {'J', 0, 0, ET_ESCAPE_J, 0, 0, 0},
    {'c', 0, 0, ET_CHARX, 0, 0, 23},
};

/* The SQL arguments (SQLite's PrintfArguments), or with ap set the C arguments of
 * idb_sql_vmprintf (SQLite's non-SQLFUNC mode: each conversion reads its C type). */
typedef struct {
    idb_sql_func_ctx *c;
    idb_sql_value **argv;
    int n, used;
    va_list *ap;
} pf_args;

static int64_t arg_int(pf_args *a)
{
    if (a->ap)
        return va_arg(*a->ap, int);
    if (a->n <= a->used)
        return 0;
    return idb_sql_value_int64(a->argv[a->used++]);
}

static double arg_double(pf_args *a)
{
    if (a->ap)
        return va_arg(*a->ap, double);
    if (a->n <= a->used)
        return 0.0;
    return idb_sql_value_double(a->argv[a->used++]);
}

static const char *arg_text(pf_args *a)
{
    if (a->ap)
        return va_arg(*a->ap, const char *);
    if (a->n <= a->used)
        return NULL;
    return idb_sql_func_arg_text(a->c, a->argv[a->used++]);
}

/* (int) of an i64 argument, as C's conversion wraps it on every platform SQLite runs on. */
static int64_t as_int32(int64_t v)
{
    uint32_t u = (uint32_t)(uint64_t)v;
    return u > 0x7fffffffu ? (int64_t)u - 4294967296 : (int64_t)u;
}

/* printfTempBuf: a scratch buffer of n bytes, or NULL with the accumulator's error set. */
static char *temp_buf(idb_sql_str *acc, int64_t n)
{
    char *z;

    if (acc->err)
        return NULL;
    if (n > acc->limit) {
        idb_sql_str_fail(acc, IDB_SQL_TOOBIG);
        return NULL;
    }
    z = malloc((size_t)n);
    if (!z)
        idb_sql_str_fail(acc, IDB_SQL_NOMEM);
    return z;
}

typedef struct {
    int left, prefix, alt, alt2, zeropad, thousand;
    int nlong;          /* 'l' count (C arguments: int, long, long long) */
    int64_t width, precision;
} pf_spec;

/* An integer conversion's argument: a SQL value, or the C type its 'l's and sign name. */
static int64_t arg_integer(pf_args *a, const pf_spec *f, int is_signed)
{
    if (!a->ap)
        return arg_int(a);
    if (is_signed)
        return f->nlong > 1 ? va_arg(*a->ap, long long)
               : f->nlong ? va_arg(*a->ap, long) : va_arg(*a->ap, int);
    return (int64_t)(f->nlong > 1 ? va_arg(*a->ap, unsigned long long)
                     : f->nlong ? va_arg(*a->ap, unsigned long) : va_arg(*a->ap, unsigned int));
}

/* Integer conversions (etDECIMAL, etRADIX, etORDINAL, etPOINTER) into zout[0..nout); the text
 * is *text, *length bytes. Returns 0, or -1 when the scratch buffer could not be had. */
static int fmt_integer(idb_sql_str *acc, const et_info *info, int xtype, pf_spec *f,
                       pf_args *args, char *buf, char **extra, const char **text, int64_t *length)
{
    uint64_t lv;
    char prefix;
    char *zout, *bp;
    int64_t nout;

    if (xtype != ET_DECIMAL)
        f->thousand = 0;
    if (info->flags & FLAG_SIGNED) {
        int64_t v = arg_integer(args, f, 1);
        if (v < 0) {
            lv = ~(uint64_t)v + 1;
            prefix = '-';
        } else {
            lv = (uint64_t)v;
            prefix = (char)f->prefix;
        }
    } else if (xtype == ET_POINTER && args->ap) {
        lv = (uint64_t)(uintptr_t)va_arg(*args->ap, void *);
        prefix = 0;
    } else {
        lv = (uint64_t)arg_integer(args, f, 0);
        prefix = 0;
    }
    if (lv == 0)
        f->alt = 0;
    if (f->zeropad && f->precision < f->width - (prefix != 0))
        f->precision = f->width - (prefix != 0);
    if (f->precision < ET_BUFSIZE - 10 - ET_BUFSIZE / 3) {
        nout = ET_BUFSIZE;
        zout = buf;
    } else {
        int64_t n = f->precision + 10;
        if (f->thousand)
            n += f->precision / 3;
        zout = *extra = temp_buf(acc, n);
        if (!zout)
            return -1;
        nout = n;
    }
    bp = &zout[nout - 1];
    if (xtype == ET_ORDINAL) {
        static const char ord[] = "thstndrd";
        int x = (int)(lv % 10);
        if (x >= 4 || (lv / 10) % 10 == 1)
            x = 0;
        *(--bp) = ord[x * 2 + 1];
        *(--bp) = ord[x * 2];
    }
    const char *cset = &digits_tab[info->charset];
    do {
        *(--bp) = cset[lv % info->base];
        lv /= info->base;
    } while (lv > 0);
    int64_t len = &zout[nout - 1] - bp;
    if (f->precision > len) {
        int64_t nn = f->precision - len;
        bp -= nn;
        memset(bp, '0', (size_t)nn);
        len = f->precision;
    }
    if (f->thousand) {
        int64_t nn = (len - 1) / 3, ix = (len - 1) % 3 + 1;
        bp -= nn;
        for (int64_t ii = 0; nn > 0; ii++) {
            bp[ii] = bp[ii + nn];
            ix--;
            if (ix == 0) {
                bp[++ii] = (char)f->thousand;
                nn--;
                ix = 3;
            }
        }
    }
    if (prefix)
        *(--bp) = prefix;
    if (f->alt && info->prefix) {
        for (const char *pre = &prefix_tab[info->prefix]; *pre; pre++)
            *(--bp) = *pre;
    }
    *text = bp;
    *length = &zout[nout - 1] - bp;
    return 0;
}

/* %f %e %E %g %G: rendered straight into the accumulator (returns 1), or as NaN / Inf text in
 * buf for the generic field (returns 0). */
static int fmt_float(idb_sql_str *acc, const et_info *info, pf_spec *f, pf_args *args, char *buf,
                     int64_t *length)
{
    double r = arg_double(args);
    unsigned fl = (f->alt ? IDB_SQL_FMT_ALT : 0) | (f->alt2 ? IDB_SQL_FMT_ALT2 : 0) |
                  (f->zeropad ? IDB_SQL_FMT_ZEROPAD : 0) | (f->left ? IDB_SQL_FMT_LEFT : 0) |
                  (f->thousand ? IDB_SQL_FMT_COMMA : 0) |
                  (f->prefix == '+' ? IDB_SQL_FMT_PLUS : f->prefix == ' ' ? IDB_SQL_FMT_SPACE : 0);
    idb_sql_sbuf sb;

    if (f->precision < 0)
        f->precision = 6;
    if (f->precision > FP_PRECISION_LIMIT)
        f->precision = FP_PRECISION_LIMIT;
    int prec = (int)f->precision, width = (int)f->width;
    int64_t need = idb_sql_fmt_real_need(r, info->fmttype, prec, width, fl);
    if (need == 0) {
        sb_init(&sb, buf, ET_BUFSIZE);
        idb_sql_fmt_real_w(&sb, r, info->fmttype, prec, 0, fl);
        *length = (int64_t)sb.len;
        return 0;
    }
    if (idb_sql_str_reserve(acc, need))
        return 1;
    sb_init(&sb, acc->z + acc->n, (size_t)need + 1);
    idb_sql_fmt_real_w(&sb, r, info->fmttype, prec, width, fl);
    acc->n += (int64_t)sb.len;
    acc->z[acc->n] = 0;
    return 1;
}

/* %j / %J: a JSON string body (with quotes for %J, null for a NULL). */
static void fmt_json(idb_sql_str *acc, int xtype, const pf_spec *f, pf_args *args)
{
    const char *esc = arg_text(args);
    int64_t start = acc->n, i, j, px;

    if (!esc) {
        if (xtype == ET_ESCAPE_J)
            idb_sql_str_append(acc, "null", 4);
    } else {
        if (xtype == ET_ESCAPE_J)
            idb_sql_str_append(acc, "\"", 1);
        px = f->precision;
        if (px < 0) {
            px = 0x7fffffff;
        } else if (f->alt2) { /* precision in characters */
            for (i = 0; i < px && esc[i]; i++)
                if ((esc[i] & 0xc0) == 0x80)
                    px++;
            if (i == px)
                while ((esc[px] & 0xc0) == 0x80)
                    px++;
        }
        for (i = j = 0; i < px; i++) {
            unsigned char ch = (unsigned char)esc[i];
            if (ch <= 0x1f || ch == '"' || ch == '\\') {
                if (j < i)
                    idb_sql_str_append(acc, &esc[j], i - j);
                j = i + 1;
                if (ch == 0)
                    break;
                idb_sql_str_appendchar(acc, 1, '\\');
                if (ch > 0x1f) {
                    idb_sql_str_appendchar(acc, 1, (char)ch);
                } else if (((1u << ch) & 0x3700) != 0) {
                    idb_sql_str_appendchar(acc, 1, "btn?fr"[ch - 8]);
                } else {
                    idb_sql_str_append(acc, "u00", 3);
                    idb_sql_str_appendchar(acc, 1, hex_lower[ch >> 4]);
                    idb_sql_str_appendchar(acc, 1, hex_lower[ch & 0xf]);
                }
            }
        }
        if (j < i)
            idb_sql_str_append(acc, &esc[j], i - j);
        if (xtype == ET_ESCAPE_J)
            idb_sql_str_append(acc, "\"", 1);
    }
    if (f->width > 0 && acc->err == 0) {
        int64_t n = acc->n - start, len = n;
        if (f->alt2 && n > 0)
            for (i = start; acc->z[i]; i++)
                if ((acc->z[i] & 0xc0) == 0x80)
                    len--;
        if (f->width > len) {
            int64_t sp = f->width - len;
            idb_sql_str_appendchar(acc, sp, ' ');
            if (!f->left && n > 0 && acc->err == 0) {
                char *zz = acc->z + start;
                memmove(zz + sp, zz, (size_t)n);
                memset(zz, ' ', (size_t)sp);
            }
        }
    }
}

/* %q %Q %w. Returns 0, or -1 when the scratch buffer could not be had. */
static int fmt_escape(idb_sql_str *acc, int xtype, pf_spec *f, pf_args *args, char *buf,
                      char **extra, const char **text, int64_t *length)
{
    const char *esc = arg_text(args);
    int64_t i, j, k, n;
    int need_quote = 0;
    char ch, q;
    char *bp;

    if (!esc)
        esc = xtype == ET_ESCAPE_Q ? "NULL" : "(NULL)";
    else if (xtype == ET_ESCAPE_Q)
        need_quote = 1;
    if (xtype == ET_ESCAPE_W) {
        q = '"';
        f->alt = 0;
    } else {
        q = '\'';
    }
    k = f->precision;
    for (i = n = 0; k != 0 && (ch = esc[i]) != 0; i++, k--) {
        if (ch == q)
            n++;
        if (f->alt2 && (ch & 0xc0) == 0xc0)
            while ((esc[i + 1] & 0xc0) == 0x80)
                i++;
    }
    if (f->alt) { /* %#q / %#Q: unistr()-style escapes for control characters and '\' */
        int64_t nback = 0, nctrl = 0;
        for (k = 0; k < i; k++) {
            if (esc[k] == '\\')
                nback++;
            else if ((unsigned char)esc[k] <= 0x1f)
                nctrl++;
        }
        if (nctrl || xtype == ET_ESCAPE_Q_LOWER) {
            n += nback + 5 * nctrl;
            if (xtype == ET_ESCAPE_Q) {
                n += 10;
                need_quote = 2;
            }
        } else {
            f->alt = 0;
        }
    }
    n += i + 3;
    if (n > ET_BUFSIZE) {
        bp = *extra = temp_buf(acc, n);
        if (!bp)
            return -1;
    } else {
        bp = buf;
    }
    j = 0;
    if (need_quote) {
        if (need_quote == 2) {
            memcpy(&bp[j], "unistr('", 8);
            j += 8;
        } else {
            bp[j++] = '\'';
        }
    }
    k = i;
    for (i = 0; i < k; i++) {
        bp[j++] = ch = esc[i];
        if (ch == q) {
            bp[j++] = ch;
        } else if (f->alt && ch == '\\') {
            bp[j++] = '\\';
        } else if (f->alt && (unsigned char)ch <= 0x1f) {
            bp[j - 1] = '\\';
            bp[j++] = 'u';
            bp[j++] = '0';
            bp[j++] = '0';
            bp[j++] = ch >= 0x10 ? '1' : '0';
            bp[j++] = hex_lower[ch & 0xf];
        }
    }
    if (need_quote) {
        bp[j++] = '\'';
        if (need_quote == 2)
            bp[j++] = ')';
    }
    bp[j] = 0;
    *text = bp;
    *length = j;
    return 0;
}

/* %c: the first character of the text argument (a NUL byte for NULL), repeated precision times. */
static void fmt_char(idb_sql_str *acc, pf_spec *f, pf_args *args, char *buf, int64_t *length)
{
    const char *t = args->ap ? NULL : arg_text(args);
    int64_t len = 1;

    if (args->ap) { /* a C unsigned int: the code point as UTF-8 */
        unsigned ch = va_arg(*args->ap, unsigned);
        if (ch < 0x80) {
            buf[0] = (char)(ch & 0xff);
        } else if (ch < 0x800) {
            buf[0] = (char)(0xc0 + ((ch >> 6) & 0x1f));
            buf[1] = (char)(0x80 + (ch & 0x3f));
            len = 2;
        } else if (ch < 0x10000) {
            buf[0] = (char)(0xe0 + ((ch >> 12) & 0x0f));
            buf[1] = (char)(0x80 + ((ch >> 6) & 0x3f));
            buf[2] = (char)(0x80 + (ch & 0x3f));
            len = 3;
        } else {
            buf[0] = (char)(0xf0 + ((ch >> 18) & 0x07));
            buf[1] = (char)(0x80 + ((ch >> 12) & 0x3f));
            buf[2] = (char)(0x80 + ((ch >> 6) & 0x3f));
            buf[3] = (char)(0x80 + (ch & 0x3f));
            len = 4;
        }
    } else if (t) {
        int c = (unsigned char)*t++;
        buf[0] = (char)c;
        if ((c & 0xc0) == 0xc0)
            while (len < 4 && (t[0] & 0xc0) == 0x80)
                buf[len++] = *t++;
    } else {
        buf[0] = 0;
    }
    if (f->precision > 1) {
        int64_t prior = 1;
        f->width -= f->precision - 1;
        if (f->width > 1 && !f->left) {
            idb_sql_str_appendchar(acc, f->width - 1, ' ');
            f->width = 0;
        }
        idb_sql_str_append(acc, buf, len);
        f->precision--;
        while (f->precision > 1) {
            if (prior > f->precision - 1)
                prior = f->precision - 1;
            int64_t ncopy = len * prior;
            if (idb_sql_str_reserve(acc, ncopy))
                break;
            idb_sql_str_append(acc, &acc->z[acc->n - ncopy], ncopy);
            f->precision -= prior;
            prior *= 2;
        }
    }
    *length = len;
}

/* Parse one conversion's flags, width and precision (fmt at the character after '%'). Returns
 * the conversion character; *pfmt is left on it. */
static int parse_spec(const char **pfmt, pf_spec *f, pf_args *args)
{
    const char *fmt = *pfmt;
    int c = (unsigned char)*fmt, done = 0;

    memset(f, 0, sizeof *f);
    f->precision = -1;
    do {
        switch (c) {
        case '-': f->left = 1; break;
        case '+': f->prefix = '+'; break;
        case ' ': f->prefix = ' '; break;
        case '#': f->alt = 1; break;
        case '!': f->alt2 = 1; break;
        case '0': f->zeropad = 1; break;
        case ',': f->thousand = ','; break;
        default: done = 1; break;
        case 'l':
            f->nlong = 1;
            c = (unsigned char)*++fmt;
            if (c == 'l') {
                f->nlong = 2;
                c = (unsigned char)*++fmt;
            }
            done = 1;
            break;
        case '1': case '2': case '3': case '4': case '5':
        case '6': case '7': case '8': case '9': {
            unsigned wx = (unsigned)(c - '0');
            while ((c = (unsigned char)*++fmt) >= '0' && c <= '9')
                wx = wx * 10 + (unsigned)(c - '0');
            f->width = wx & 0x7fffffff;
            if (c != '.' && c != 'l')
                done = 1;
            else
                fmt--;
            break;
        }
        case '*': {
            f->width = as_int32(arg_int(args));
            if (f->width < 0) {
                f->left = 1;
                f->width = f->width >= -2147483647 ? -f->width : 0;
            }
            if ((c = (unsigned char)fmt[1]) != '.' && c != 'l') {
                c = (unsigned char)*++fmt;
                done = 1;
            }
            break;
        }
        case '.': {
            c = (unsigned char)*++fmt;
            if (c == '*') {
                f->precision = as_int32(arg_int(args));
                if (f->precision < 0)
                    f->precision = f->precision >= -2147483647 ? -f->precision : -1;
                c = (unsigned char)*++fmt;
            } else {
                unsigned px = 0;
                while (c >= '0' && c <= '9') {
                    px = px * 10 + (unsigned)(c - '0');
                    c = (unsigned char)*++fmt;
                }
                f->precision = px & 0x7fffffff;
            }
            if (c == 'l')
                --fmt;
            else
                done = 1;
            break;
        }
        }
    } while (!done && (c = (unsigned char)*++fmt) != 0);
    *pfmt = fmt;
    return c;
}

static const et_info *lookup(int c)
{
    int idx = c % 25;

    if (fmtinfo[idx].fmttype == c)
        return &fmtinfo[idx];
    idx = fmtinfo[idx].next;
    return fmtinfo[idx].fmttype == c ? &fmtinfo[idx] : NULL;
}

static void pf_format(idb_sql_str *acc, const char *fmt, pf_args *args)
{
    char buf[ET_BUFSIZE];

    for (int c; (c = (unsigned char)*fmt) != 0; ++fmt) {
        const char *text = NULL;
        int64_t length = 0;
        char *extra = NULL;
        pf_spec f;

        if (c != '%') {
            const char *pct = strchr(fmt, '%');
            text = fmt;
            fmt = pct ? pct : fmt + strlen(fmt);
            idb_sql_str_append(acc, text, fmt - text);
            if (*fmt == 0)
                break;
        }
        if (*++fmt == 0) {
            idb_sql_str_append(acc, "%", 1);
            break;
        }
        c = parse_spec(&fmt, &f, args);
        const et_info *info = lookup(c);
        int xtype = info ? info->type : ET_INVALID;
        switch (xtype) {
        case ET_POINTER:
        case ET_ORDINAL:
        case ET_RADIX:
        case ET_DECIMAL:
            if (fmt_integer(acc, info, xtype, &f, args, buf, &extra, &text, &length))
                return;
            break;
        case ET_FLOAT:
        case ET_EXP:
        case ET_GENERIC:
            if (fmt_float(acc, info, &f, args, buf, &length))
                continue;
            text = buf;
            break;
        case ET_SIZE:
            if (args->ap) /* C %n: the bytes so far */
                *va_arg(*args->ap, int *) = (int)acc->n;
            length = f.width = 0;
            break;
        case ET_PERCENT:
            text = "%";
            length = 1;
            break;
        case ET_CHARX:
            fmt_char(acc, &f, args, buf, &length);
            text = buf;
            f.alt2 = 1;
            break;
        case ET_STRING:
        case ET_DYNSTRING:
            text = arg_text(args);
            if (text && xtype == ET_DYNSTRING && args->ap)
                extra = (char *)(uintptr_t)text; /* C %z: freed once copied */
            if (!text)
                text = "";
            if (f.precision >= 0) {
                if (f.alt2) { /* precision in characters */
                    const unsigned char *z = (const unsigned char *)text;
                    while (f.precision-- > 0 && z[0])
                        if (*z++ >= 0xc0)
                            while ((*z & 0xc0) == 0x80)
                                z++;
                    length = z - (const unsigned char *)text;
                } else {
                    for (length = 0; length < f.precision && text[length]; length++) {
                    }
                }
            } else {
                length = (int64_t)strlen(text);
            }
            break;
        case ET_ESCAPE_J_LOWER:
        case ET_ESCAPE_J:
            fmt_json(acc, xtype, &f, args);
            continue;
        case ET_ESCAPE_Q_LOWER:
        case ET_ESCAPE_Q:
        case ET_ESCAPE_W:
            if (fmt_escape(acc, xtype, &f, args, buf, &extra, &text, &length))
                return;
            break;
        default: /* %T, %S (internal only) and unknown conversions end the output */
            return;
        }
        if (f.alt2 && f.width > 0 && (xtype == ET_CHARX || xtype == ET_STRING ||
                                      xtype == ET_DYNSTRING || xtype == ET_ESCAPE_Q_LOWER ||
                                      xtype == ET_ESCAPE_Q || xtype == ET_ESCAPE_W)) {
            for (int64_t ii = length - 1; ii >= 0; ii--) /* width in characters */
                if ((text[ii] & 0xc0) == 0x80)
                    f.width++;
        }
        f.width -= length;
        if (f.width > 0) {
            if (!f.left)
                idb_sql_str_appendchar(acc, f.width, ' ');
            idb_sql_str_append(acc, text, length);
            if (f.left)
                idb_sql_str_appendchar(acc, f.width, ' ');
        } else {
            idb_sql_str_append(acc, text, length);
        }
        free(extra);
    }
}

static void printf_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    pf_args a = {c, argv + 1, argc - 1, 0, NULL};
    const char *fmt;
    idb_sql_str acc;

    if (argc < 1 || (fmt = idb_sql_func_arg_text(c, argv[0])) == NULL)
        return;
    idb_sql_str_init(&acc, c);
    pf_format(&acc, fmt, &a);
    if (c->rc) { /* an argument's text could not be had */
        idb_sql_str_free(&acc);
        return;
    }
    idb_sql_str_result(c, &acc);
}

const idb_sql_func_def idb_sql_func_printf[] = {
    {"printf", 0, -1, IDB_SQL_FUNC_CONST, 0, printf_fn, NULL},
    {"format", 0, -1, IDB_SQL_FUNC_CONST, 0, printf_fn, NULL},
};
const int idb_sql_func_printf_count =
    (int)(sizeof idb_sql_func_printf / sizeof idb_sql_func_printf[0]);

char *idb_sql_printf_c(const char *fmt, va_list ap)
{
    pf_args a = {NULL, NULL, 0, 0, NULL};
    idb_sql_str acc;
    va_list cp;

    va_copy(cp, ap);
    a.ap = &cp;
    idb_sql_str_init(&acc, NULL);
    pf_format(&acc, fmt, &a);
    va_end(cp);
    if (acc.err) {
        idb_sql_str_free(&acc);
        return NULL;
    }
    return acc.z ? acc.z : calloc(1, 1);
}
