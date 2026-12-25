/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file sbuf.h
 * @brief Bounded string builder with snprintf semantics (writes what fits, counts everything),
 *        used by the SQL printer and the AST dump.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_SBUF_H
#define IDB_SQL_SBUF_H

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char *buf;
    size_t cap;
    size_t len;  /* length the full output needs (may exceed cap) */
} idb_sql_sbuf;

static inline void sb_init(idb_sql_sbuf *b, char *buf, size_t cap)
{
    b->buf = buf;
    b->cap = cap;
    b->len = 0;
    if (cap)
        buf[0] = '\0';
}

static inline void sb_putn(idb_sql_sbuf *b, const char *s, size_t n)
{
    if (b->len + 1 < b->cap) {
        size_t room = b->cap - 1 - b->len;
        memcpy(b->buf + b->len, s, n < room ? n : room);
        b->buf[b->len + (n < room ? n : room)] = '\0';
    }
    b->len += n;
}

static inline void sb_puts(idb_sql_sbuf *b, const char *s) { sb_putn(b, s, strlen(s)); }

static inline void sb_putc(idb_sql_sbuf *b, char c) { sb_putn(b, &c, 1); }

__attribute__((format(printf, 2, 3))) static inline void sb_printf(idb_sql_sbuf *b,
                                                                   const char *fmt, ...)
{
    char tmp[64];
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0)
        sb_putn(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

/* s with every q doubled, between q's. */
static inline void sb_quoted(idb_sql_sbuf *b, const char *s, char q)
{
    sb_putc(b, q);
    for (; *s; s++) {
        if (*s == q)
            sb_putc(b, q);
        sb_putc(b, *s);
    }
    sb_putc(b, q);
}

#endif /* IDB_SQL_SBUF_H */
