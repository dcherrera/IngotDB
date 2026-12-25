/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_util.c
 * @brief Byte buffer, corpus escaping and the typed value encoding (see diff_util.h).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "diff_util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void dbuf_put(dbuf *b, const void *p, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n + 1)
            cap *= 2;
        char *q = realloc(b->p, cap);
        if (!q) {
            fprintf(stderr, "idb_difftest: out of memory\n");
            exit(2);
        }
        b->p = q;
        b->cap = cap;
    }
    if (n)
        memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void dbuf_puts(dbuf *b, const char *s)
{
    dbuf_put(b, s, strlen(s));
}

void dbuf_printf(dbuf *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;

    va_start(ap, fmt);
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k < 0)
        return;
    if ((size_t)k < sizeof tmp) {
        dbuf_put(b, tmp, (size_t)k);
        return;
    }
    char *big = malloc((size_t)k + 1);
    if (!big)
        exit(2);
    va_start(ap, fmt);
    vsnprintf(big, (size_t)k + 1, fmt, ap);
    va_end(ap);
    dbuf_put(b, big, (size_t)k);
    free(big);
}

void dbuf_free(dbuf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

void diff_escape(dbuf *b, const char *p, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t run = 0;

    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        char e[4];
        size_t en = 0;

        if (c == '\\') { e[0] = '\\'; e[1] = '\\'; en = 2; }
        else if (c == '\t') { e[0] = '\\'; e[1] = 't'; en = 2; }
        else if (c == '\n') { e[0] = '\\'; e[1] = 'n'; en = 2; }
        else if (c == '\r') { e[0] = '\\'; e[1] = 'r'; en = 2; }
        else if (c < 0x20 || c == 0x7f) {
            e[0] = '\\'; e[1] = 'x'; e[2] = hex[c >> 4]; e[3] = hex[c & 15]; en = 4;
        }
        if (en) {
            dbuf_put(b, p + i - run, run);
            dbuf_put(b, e, en);
            run = 0;
        } else {
            run++;
        }
    }
    dbuf_put(b, p + n - run, run);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

size_t diff_unescape(char *p, size_t n)
{
    size_t o = 0;

    for (size_t i = 0; i < n; i++) {
        if (p[i] != '\\') {
            p[o++] = p[i];
            continue;
        }
        if (++i >= n)
            return (size_t)-1;
        switch (p[i]) {
        case '\\': p[o++] = '\\'; break;
        case 't': p[o++] = '\t'; break;
        case 'n': p[o++] = '\n'; break;
        case 'r': p[o++] = '\r'; break;
        case 'x': {
            if (i + 2 >= n)
                return (size_t)-1;
            int h = hexval(p[i + 1]), l = hexval(p[i + 2]);
            if (h < 0 || l < 0)
                return (size_t)-1;
            p[o++] = (char)(h * 16 + l);
            i += 2;
            break;
        }
        default:
            return (size_t)-1;
        }
    }
    return o;
}

void diff_value_put(dbuf *b, const diff_value *v)
{
    static const char hex[] = "0123456789abcdef";

    switch (v->cls) {
    case DV_NULL:
        dbuf_puts(b, "n");
        break;
    case DV_INT:
        dbuf_printf(b, "i%" PRId64, v->i);
        break;
    case DV_REAL: {
        uint64_t bits;
        memcpy(&bits, &v->r, sizeof bits);
        dbuf_printf(b, "r%016" PRIx64, bits);
        break;
    }
    case DV_TEXT:
        dbuf_puts(b, "t");
        diff_escape(b, v->p, v->n);
        break;
    default:
        dbuf_puts(b, "b");
        for (size_t i = 0; i < v->n; i++) {
            unsigned char c = (unsigned char)v->p[i];
            char h[2] = {hex[c >> 4], hex[c & 15]};
            dbuf_put(b, h, 2);
        }
        break;
    }
}

static int parse_i64(const char *s, size_t n, int64_t *out)
{
    char tmp[32];
    char *end;

    if (n == 0 || n >= sizeof tmp)
        return -1;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    errno = 0;
    long long v = strtoll(tmp, &end, 10);
    if (errno || *end)
        return -1;
    *out = (int64_t)v;
    return 0;
}

/* r<16 hex> (exact bits) or f<decimal> (hand-written corpora). */
static int parse_real(char tag, const char *s, size_t n, double *out)
{
    char tmp[64];
    char *end;

    if (n == 0 || n >= sizeof tmp)
        return -1;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    if (tag == 'f') {
        *out = strtod(tmp, &end);
        return *end ? -1 : 0;
    }
    if (n != 16)
        return -1;
    uint64_t bits = (uint64_t)strtoull(tmp, &end, 16);
    if (*end)
        return -1;
    memcpy(out, &bits, sizeof bits);
    return 0;
}

int diff_value_parse(const char *f, size_t n, diff_value *v, char **owned)
{
    memset(v, 0, sizeof *v);
    *owned = NULL;
    if (n == 0)
        return -1;
    const char *s = f + 1;
    size_t sn = n - 1;
    switch (f[0]) {
    case 'n':
        v->cls = DV_NULL;
        return sn == 0 ? 0 : -1;
    case 'i':
        v->cls = DV_INT;
        return parse_i64(s, sn, &v->i);
    case 'r':
    case 'f':
        v->cls = DV_REAL;
        return parse_real(f[0], s, sn, &v->r);
    case 't':
    case 'b':
    case 'z': {
        int64_t zn = 0;
        if (f[0] == 'z' && (parse_i64(s, sn, &zn) || zn < 0 || zn > (1 << 30)))
            return -1;
        size_t len = f[0] == 't' ? sn : f[0] == 'b' ? sn / 2 : (size_t)zn;
        char *p = calloc(1, len + 1);
        if (!p)
            return -1;
        if (f[0] == 't') {
            memcpy(p, s, sn);
        } else if (f[0] == 'b') {
            for (size_t i = 0; i < len; i++) {
                int h = hexval(s[2 * i]), l = hexval(s[2 * i + 1]);
                if (h < 0 || l < 0 || sn % 2) {
                    free(p);
                    return -1;
                }
                p[i] = (char)(h * 16 + l);
            }
        }
        v->cls = f[0] == 't' ? DV_TEXT : DV_BLOB;
        v->p = p;
        v->n = len;
        *owned = p;
        return 0;
    }
    default:
        return -1;
    }
}

static uint64_t real_order_key(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return (u >> 63) ? ~u : (u | (1ull << 63));
}

int diff_value_eq(const diff_value *a, const diff_value *b, int max_ulps)
{
    if (a->cls != b->cls)
        return 0;
    switch (a->cls) {
    case DV_NULL:
        return 1;
    case DV_INT:
        return a->i == b->i;
    case DV_REAL: {
        uint64_t ka = real_order_key(a->r), kb = real_order_key(b->r);
        uint64_t d = ka > kb ? ka - kb : kb - ka;
        return d <= (uint64_t)(max_ulps > 0 ? max_ulps : 0);
    }
    default:
        return a->n == b->n && (a->n == 0 || memcmp(a->p, b->p, a->n) == 0);
    }
}

int diff_value_cmp(const diff_value *a, const diff_value *b)
{
    if (a->cls != b->cls)
        return a->cls < b->cls ? -1 : 1;
    switch (a->cls) {
    case DV_NULL:
        return 0;
    case DV_INT:
        return a->i < b->i ? -1 : a->i > b->i;
    case DV_REAL: {
        uint64_t ka = real_order_key(a->r), kb = real_order_key(b->r);
        return ka < kb ? -1 : ka > kb;
    }
    default: {
        size_t m = a->n < b->n ? a->n : b->n;
        int c = m ? memcmp(a->p, b->p, m) : 0;
        if (c)
            return c;
        return a->n < b->n ? -1 : a->n > b->n;
    }
    }
}

diff_value *diff_value_dup(const diff_value *v)
{
    size_t extra = (v->cls == DV_TEXT || v->cls == DV_BLOB) ? v->n + 1 : 0;
    diff_value *d = malloc(sizeof *d + extra);

    if (!d) {
        fprintf(stderr, "idb_difftest: out of memory\n");
        exit(2);
    }
    *d = *v;
    if (extra) {
        char *p = (char *)(d + 1);
        if (v->n)
            memcpy(p, v->p, v->n);
        p[v->n] = '\0';
        d->p = p;
    } else {
        d->p = NULL;
        d->n = 0;
    }
    return d;
}
