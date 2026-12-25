/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file num.h
 * @brief Number <-> text conversions and checked 64-bit arithmetic with SQLite 3.54.0's exact
 *        results (spec v2 §22.4): text -> real (sqlite3AtoF, the rsc/fpfmt algorithm), text ->
 *        integer (sqlite3Atoi64), literal integers (sqlite3DecOrHexToI64), integer -> text, and the
 *        decimal decode every real -> text rendering starts from (sqlite3FpDecode).
 *
 * @status Complete for the conversions the value layer, CAST and the literal binder use.
 * @issues None
 * @todo None
 *
 * Ported from SQLite 3.54.0 (public domain) step for step: the same digit limits, the same
 * 19-digit mantissa and rounding, so every result is bit-identical to the oracle's. Text input is
 * UTF-8; idb_sql_atof needs a NUL-terminated string (SQLite's rule: a NUL ends the number).
 */
#ifndef IDB_SQL_NUM_H
#define IDB_SQL_NUM_H

#include <stdint.h>

#define IDB_SQL_I64_MAX INT64_MAX
#define IDB_SQL_I64_MIN INT64_MIN

/**
 * Text to real (sqlite3AtoF). Leading/trailing whitespace ignored. Returns > 0 when the whole
 * input is a number, < 0 when only a prefix is, 0 when no prefix is; low bits: 1 = digits seen,
 * 2 = decimal point or exponent, 4 = exactly zero, 8 = more than ~19 significant digits.
 */
int idb_sql_atof(const char *z, double *out);

/**
 * Decimal text (n bytes, need not be NUL-terminated) to i64 (sqlite3Atoi64): -1 no digits,
 * 0 fits, 1 extra non-space text after, 2 too large, 3 exactly 9223372036854775808.
 */
int idb_sql_atoi64(const char *z, int n, int64_t *out);

/** A literal's text (decimal or 0x hex, NUL-terminated) to i64; codes as idb_sql_atoi64 (0..3). */
int idb_sql_dec_or_hex_to_i64(const char *z, int64_t *out);

/** 1 and *out set when z starts with an integer that fits in 32 bits (sqlite3GetInt32). */
int idb_sql_get_int32(const char *z, int *out);

/** v as decimal text into out (>= 21 bytes), NUL-terminated; returns the length. */
int idb_sql_i64_to_text(int64_t v, char *out);

/** The decimal digits of a double (SQLite's FpDecode). */
typedef struct {
    int n;           /* significant digits in z (not NUL-terminated) */
    int idp;         /* position of the decimal point: value = 0.z * 10^idp */
    char sign;       /* '+' or '-' */
    char special;    /* 0 finite, 1 infinity, 2 NaN */
    char *z;         /* digits, inside buf */
    char buf[24];
} idb_sql_fpdecode;

/**
 * Decode r. round <= 0: keep -round digits after the decimal point (at most mxround in all);
 * round > 0: keep min(round, mxround) significant digits. round == 17 tries 15-16 digits first
 * and keeps them when they read back to r (the "!" flag's shortest round trip).
 */
void idb_sql_fp_decode(idb_sql_fpdecode *p, double r, int round, int mxround);

/** The double nearest d * 10^p (SQLite's sqlite3Fp10Convert2). */
double idb_sql_fp10_to_double(uint64_t d, int p);

/** *a += b; returns 1 (and leaves *a) on overflow. */
int idb_sql_add_i64(int64_t *a, int64_t b);
int idb_sql_sub_i64(int64_t *a, int64_t b);
int idb_sql_mul_i64(int64_t *a, int64_t b);

/** r converted toward zero, saturating at the i64 range (sqlite3RealToI64). */
int64_t idb_sql_real_to_i64(double r);

/** 1 when r and i are the same value within r's precision (sqlite3RealSameAsInt). */
int idb_sql_real_same_as_int(double r, int64_t i);

/** 1 for NaN and +-Inf. */
int idb_sql_is_overflow(double r);

/** 1 for NaN. */
int idb_sql_is_nan(double r);

/* SQLite's ASCII-only character classes (sqlite3Isspace etc.). */
int idb_sql_isspace(int c);
int idb_sql_isdigit(int c);
int idb_sql_isxdigit(int c);
int idb_sql_hex_to_int(int c);

#endif /* IDB_SQL_NUM_H */
