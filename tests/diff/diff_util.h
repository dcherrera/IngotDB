/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_util.h
 * @brief Growable byte buffer, the corpus text escape, and the typed value encoding the corpus,
 *        the dumps and the reports share (n, i<int>, r<hex bits>, f<decimal>, t<text>, b<hex>,
 *        z<len>; docs/difftest.md).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef DIFF_UTIL_H
#define DIFF_UTIL_H

#include <stddef.h>
#include <stdint.h>

#include "diff_backend.h"

typedef struct {
    char *p;
    size_t n, cap;
} dbuf;

void dbuf_put(dbuf *b, const void *p, size_t n);
void dbuf_puts(dbuf *b, const char *s);
void dbuf_printf(dbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void dbuf_free(dbuf *b);

/* Escape p[0..n) for one corpus field: backslash, TAB, LF, CR and other control bytes. */
void diff_escape(dbuf *b, const char *p, size_t n);
/* Undo diff_escape in place; returns the new length, or (size_t)-1 on a bad escape. */
size_t diff_unescape(char *p, size_t n);

/* Append v's encoding. */
void diff_value_put(dbuf *b, const diff_value *v);
/* Decode one field (already unescaped) into *v; TEXT/BLOB bytes are malloc'd into *owned (the
 * caller frees). 0 on success, -1 on a malformed field. */
int diff_value_parse(const char *f, size_t n, diff_value *v, char **owned);

/* Same class and value; REAL bit-equal, or within max_ulps when max_ulps > 0. */
int diff_value_eq(const diff_value *a, const diff_value *b, int max_ulps);
/* A total order (class, then value) for sorting rows into a multiset. */
int diff_value_cmp(const diff_value *a, const diff_value *b);

/* A malloc'd copy of v whose bytes live in the same block (free with free()). */
diff_value *diff_value_dup(const diff_value *v);

#endif /* DIFF_UTIL_H */
