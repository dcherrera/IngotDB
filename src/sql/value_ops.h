/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file value_ops.h
 * @brief The value operators (spec v2 §22.4): arithmetic with integer overflow to REAL, bit
 *        operators and shifts, concatenation, NOT, ~ and three-valued truth. One function per
 *        SQLite opcode (OP_Add .. OP_Remainder, OP_BitAnd .. OP_ShiftRight, OP_Concat, OP_Not,
 *        OP_BitNot), so the Phase 14b VM calls the same code the expression evaluator does.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * Operands are read, never changed; out may not alias an operand.
 */
#ifndef IDB_SQL_VALUE_OPS_H
#define IDB_SQL_VALUE_OPS_H

#include "sql/value.h"

enum {
    IDB_SQL_ARITH_ADD = 1, IDB_SQL_ARITH_SUB, IDB_SQL_ARITH_MUL, IDB_SQL_ARITH_DIV, IDB_SQL_ARITH_REM,
    IDB_SQL_BIT_AND, IDB_SQL_BIT_OR, IDB_SQL_BIT_LSHIFT, IDB_SQL_BIT_RSHIFT
};

/** left <op> right for + - * / %: NULL in, NULL out; / 0 and % 0 are NULL; overflow -> REAL. */
void idb_sql_op_arith(int op, const idb_sql_value *left, const idb_sql_value *right,
                      idb_sql_value *out);

/** & | << >> over the operands' integer values (shifts by a negative count reverse). */
void idb_sql_op_bit(int op, const idb_sql_value *left, const idb_sql_value *right,
                    idb_sql_value *out);

/** left || right as TEXT (numbers as their text, BLOB bytes as is). IDB_SQL_TOOBIG past the
 *  length limit, IDB_SQL_NOMEM. */
int idb_sql_op_concat(const idb_sql_value *left, const idb_sql_value *right, idb_sql_value *out);

/** NOT v: NULL stays NULL. */
void idb_sql_op_not(const idb_sql_value *v, idb_sql_value *out);

/** ~v: NULL stays NULL. */
void idb_sql_op_bitnot(const idb_sql_value *v, idb_sql_value *out);

/** sqlite3VdbeBooleanValue: 1 / 0 for a non-NULL value, if_null for NULL. */
int idb_sql_value_truth(const idb_sql_value *v, int if_null);

#endif /* IDB_SQL_VALUE_OPS_H */
