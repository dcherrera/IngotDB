/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file value.h
 * @brief SQL values (spec v2 §22.1): the five storage classes, their lifetime, and the
 *        conversions SQLite's sqlite3_value_* accessors make (text of a number, number of a text,
 *        CAST's integerify / realify / numerify / stringify).
 *
 * @status Complete for 12a: every accessor the core functions, operators and CAST need.
 * @issues None
 * @todo None
 *
 * Invariants
 * - TEXT and BLOB bytes are always followed by a NUL (z[n] == 0), so the text -> number parsers
 *   (which stop at a NUL, as SQLite's do) can read them in place. TEXT may hold NULs inside.
 * - own = 1: z is this value's malloc'ed buffer (cap bytes). own = 0: z points at bytes that
 *   outlive the value (a bound literal in the statement's arena, a static string).
 * - A zeroblob (zero = 1) is n zero bytes not yet materialized (z == NULL until needed).
 * - NaN is never stored: setting a NaN REAL stores NULL (SQLite's sqlite3VdbeMemSetDouble).
 * - Accessors that render a number as text (idb_sql_value_text / _bytes / _blob) cache the text
 *   in num[] and leave the type alone, like SQLite's Mem keeping MEM_Int with MEM_Str.
 */
#ifndef IDB_SQL_VALUE_H
#define IDB_SQL_VALUE_H

#include <stdint.h>

#include "sql/fmt_real.h"

/* Storage classes: SQLite's SQLITE_INTEGER .. SQLITE_NULL numbers (typeof() order). */
enum { IDB_SQL_INTEGER = 1, IDB_SQL_FLOAT = 2, IDB_SQL_TEXT = 3, IDB_SQL_BLOB = 4, IDB_SQL_NULL = 5 };

/** SQLITE_MAX_LENGTH: the largest TEXT or BLOB, in bytes. */
#define IDB_SQL_MAX_LENGTH 1000000000

typedef struct {
    uint8_t type;      /* IDB_SQL_INTEGER .. IDB_SQL_NULL */
    uint8_t own;       /* z is malloc'ed by this value */
    uint8_t zero;      /* BLOB of n zero bytes, not materialized */
    uint8_t numtext;   /* num[] holds the text of the INTEGER / FLOAT */
    uint8_t subtype;   /* SQLite's value subtype (74 = JSON text); 0 = none */
    int n;             /* TEXT / BLOB bytes */
    int cap;           /* bytes malloc'ed at z when own */
    int numlen;        /* length of num[] when numtext */
    int64_t i;
    double r;
    char *z;
    char num[IDB_SQL_REAL_TEXT_MAX];
} idb_sql_value;

/** A NULL that holds no memory (same as a zero-filled struct with type NULL). */
void idb_sql_value_init(idb_sql_value *v);

/** Free what v holds; v becomes NULL. */
void idb_sql_value_clear(idb_sql_value *v);

void idb_sql_value_set_null(idb_sql_value *v);
void idb_sql_value_set_int(idb_sql_value *v, int64_t i);
/** NaN stores NULL. */
void idb_sql_value_set_real(idb_sql_value *v, double r);

/** Copy n bytes (n > IDB_SQL_MAX_LENGTH: IDB_SQL_TOOBIG). Returns IDB_SQL_OK / NOMEM / TOOBIG. */
int idb_sql_value_set_text(idb_sql_value *v, const char *z, int64_t n);
int idb_sql_value_set_blob(idb_sql_value *v, const void *z, int64_t n);

/** Borrow z (z[n] must be 0, and z must outlive v and every copy of it). */
void idb_sql_value_set_static(idb_sql_value *v, int type, const char *z, int n);

/** Take a malloc'ed buffer of n + 1 bytes (z[n] = 0 is written). */
int idb_sql_value_take(idb_sql_value *v, int type, char *z, int64_t n);

/** n zero bytes, materialized on first access. TOOBIG above IDB_SQL_MAX_LENGTH. */
int idb_sql_value_set_zeroblob(idb_sql_value *v, int64_t n);

/** dst = a copy of src (owned bytes are copied; borrowed ones stay borrowed). */
int idb_sql_value_copy(idb_sql_value *dst, const idb_sql_value *src);

/** dst takes src's contents; src becomes NULL. */
void idb_sql_value_move(idb_sql_value *dst, idb_sql_value *src);

/* ---- accessors (sqlite3_value_* semantics) ---- */

static inline int idb_sql_value_type(const idb_sql_value *v) { return v->type; }

/** sqlite3_value_subtype / sqlite3_result_subtype. Every setter clears it; copy and move keep
 *  it (a value passed through nullif, coalesce, CASE, min ... keeps its subtype, as in SQLite). */
static inline int idb_sql_value_subtype(const idb_sql_value *v) { return v->subtype; }
static inline void idb_sql_value_set_subtype(idb_sql_value *v, int st) { v->subtype = (uint8_t)st; }

/** INTEGER as is, REAL truncated (saturating), TEXT/BLOB by their leading integer, NULL 0. */
int64_t idb_sql_value_int64(const idb_sql_value *v);

/** REAL as is, INTEGER converted, TEXT/BLOB parsed (0.0 when not a number), NULL 0.0. */
double idb_sql_value_double(const idb_sql_value *v);

/**
 * The text form: TEXT bytes, BLOB bytes as text, a number's rendering (cached in v); NULL for a
 * NULL value. NUL-terminated. A zeroblob is materialized (may fail: NULL with *rc set).
 */
const char *idb_sql_value_text(idb_sql_value *v, int *rc);

/** Bytes of idb_sql_value_text (BLOB: its length, zeroblobs included; NULL: 0). */
int idb_sql_value_bytes(idb_sql_value *v);

/** Materialize a zeroblob in place. */
int idb_sql_value_expand(idb_sql_value *v);

/**
 * sqlite3_value_numeric_type: a TEXT that looks like a number becomes that INTEGER or REAL in
 * place (no affinity loss: '1.0' stays REAL); returns the resulting type.
 */
int idb_sql_value_numeric_type(idb_sql_value *v);

/* ---- conversions (CAST and affinity, spec v2 §22.2) ---- */

/** As CAST(v AS INTEGER): NULL stays NULL. */
void idb_sql_value_integerify(idb_sql_value *v);
/** As CAST(v AS REAL). */
void idb_sql_value_realify(idb_sql_value *v);
/** As CAST(v AS NUMERIC): INTEGER when the text is integral, else REAL. */
void idb_sql_value_numerify(idb_sql_value *v);
/** A number becomes its TEXT rendering (BLOB and NULL unchanged). */
int idb_sql_value_stringify(idb_sql_value *v);

/** v's text form parsed as SQLite's sqlite3MemRealValueRC does (atof return code). */
int idb_sql_value_text_to_real(const idb_sql_value *v, double *out);

/** v (TEXT or BLOB) parsed by idb_sql_atoi64 over its n bytes. */
int idb_sql_value_text_to_i64(const idb_sql_value *v, int64_t *out);

#endif /* IDB_SQL_VALUE_H */
