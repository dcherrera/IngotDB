/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fmt_real.h
 * @brief Doubles to text the way SQLite 3.54.0's printf does (%f, %e, %g with its "!" and "#"
 *        flags), and the real -> text rendering every REAL takes when it becomes TEXT (spec
 *        v2 §22.4: "%!.17g", shortest round trip).
 *
 * @status Complete: rendering, round() ("%!.*f"), quote() ("%!0.17g"), printf()'s %f %e %E %g
 *         %G with width and every flag, and the date functions' "%06.3f" / "%.16g" / "%.3f".
 * @issues Trailing-zero removal and zero padding edit the text in place, so the buffer must hold
 *         the whole result (a too-small buffer gives a wrong length, not just a truncated text):
 *         size it with idb_sql_fmt_real_need.
 * @todo None
 */
#ifndef IDB_SQL_FMT_REAL_H
#define IDB_SQL_FMT_REAL_H

#include <stddef.h>
#include <stdint.h>

#include "sql/sbuf.h"

enum {
    IDB_SQL_FMT_ALT2 = 1u << 0,    /* '!': up to 20 digits, shortest round trip at 17, keep ".0" */
    IDB_SQL_FMT_ALT = 1u << 1,     /* '#': keep the decimal point and trailing zeros */
    IDB_SQL_FMT_ZEROPAD = 1u << 2, /* '0': infinity as 9.0e+999, NaN as null */
    IDB_SQL_FMT_PLUS = 1u << 3,    /* '+': a '+' before positive values */
    IDB_SQL_FMT_SPACE = 1u << 4,   /* ' ': a space before positive values */
    IDB_SQL_FMT_LEFT = 1u << 5,    /* '-': pad the field on the right */
    IDB_SQL_FMT_COMMA = 1u << 6    /* ',': thousands separators before the point */
};

/** Append r formatted with conv ('f', 'e', 'E', 'g', 'G'), precision (< 0: 6) and flags. */
void idb_sql_fmt_real(idb_sql_sbuf *b, double r, char conv, int precision, unsigned flags);

/** The same in a field of width bytes: spaces before ('-': after), or with '0' zeros after the
 *  sign. NaN and infinity rendered as text are padded with spaces only. */
void idb_sql_fmt_real_w(idb_sql_sbuf *b, double r, char conv, int precision, int width,
                        unsigned flags);

/** The bytes SQLite's printf reserves before it renders these arguments (szBufNeeded, never less
 *  than idb_sql_fmt_real_w writes); 0 for NaN / infinity rendered as text (nothing reserved). */
int64_t idb_sql_fmt_real_need(double r, char conv, int precision, int width, unsigned flags);

/** Largest text idb_sql_real_to_text writes, NUL included. */
#define IDB_SQL_REAL_TEXT_MAX 32

/** r as SQLite renders a REAL as TEXT ("%!.*g", digits = 17 by default); returns the length. */
int idb_sql_real_to_text(double r, int digits, char *out);

#endif /* IDB_SQL_FMT_REAL_H */
