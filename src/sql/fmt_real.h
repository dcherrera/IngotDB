/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fmt_real.h
 * @brief Doubles to text the way SQLite 3.54.0's printf does (%f, %e, %g with its "!" and "#"
 *        flags), and the real -> text rendering every REAL takes when it becomes TEXT (spec
 *        v2 §22.4: "%!.17g", shortest round trip).
 *
 * @status Complete for the forms 12a uses: rendering, round() ("%!.*f") and quote() ("%!0.17g").
 * @issues Trailing-zero removal edits the text in place, so the buffer must hold the whole result
 *         (a too-small buffer gives a wrong length, not just a truncated text).
 * @todo Phase 12b (printf/format): field width, '-' and ',' flags, through the same digits path.
 */
#ifndef IDB_SQL_FMT_REAL_H
#define IDB_SQL_FMT_REAL_H

#include <stddef.h>

#include "sql/sbuf.h"

enum {
    IDB_SQL_FMT_ALT2 = 1u << 0,    /* '!': up to 20 digits, shortest round trip at 17, keep ".0" */
    IDB_SQL_FMT_ALT = 1u << 1,     /* '#': keep the decimal point and trailing zeros */
    IDB_SQL_FMT_ZEROPAD = 1u << 2, /* '0': infinity as 9.0e+999, NaN as null */
    IDB_SQL_FMT_PLUS = 1u << 3,    /* '+': a '+' before positive values */
    IDB_SQL_FMT_SPACE = 1u << 4    /* ' ': a space before positive values */
};

/** Append r formatted with conv ('f', 'e', 'E', 'g', 'G'), precision (< 0: 6) and flags. */
void idb_sql_fmt_real(idb_sql_sbuf *b, double r, char conv, int precision, unsigned flags);

/** Largest text idb_sql_real_to_text writes, NUL included. */
#define IDB_SQL_REAL_TEXT_MAX 32

/** r as SQLite renders a REAL as TEXT ("%!.*g", digits = 17 by default); returns the length. */
int idb_sql_real_to_text(double r, int digits, char *out);

#endif /* IDB_SQL_FMT_REAL_H */
