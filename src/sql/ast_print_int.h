/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ast_print_int.h
 * @brief Helpers shared by the SQL printer's two files (ast_print.c: expressions and SELECT,
 *        ast_print_stmt.c: the other statements); not an API.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_AST_PRINT_INT_H
#define IDB_SQL_AST_PRINT_INT_H

#include "sql/parse.h"
#include "sql/sbuf.h"

#define p_name idb_sqlpr_name
#define p_names idb_sqlpr_names
#define p_type idb_sqlpr_type
#define p_list idb_sqlpr_list
#define p_sortlist idb_sqlpr_sortlist
#define p_expr idb_sqlpr_expr
#define p_select idb_sqlpr_select
#define p_with idb_sqlpr_with
#define p_result idb_sqlpr_result
#define p_src idb_sqlpr_src

void p_name(idb_sql_sbuf *b, const idb_sql_name *n);
void p_names(idb_sql_sbuf *b, const idb_sql_name *v, int n);
void p_type(idb_sql_sbuf *b, const char *type, int column);  /* column or CAST type */
void p_list(idb_sql_sbuf *b, const idb_sql_list *l);
void p_sortlist(idb_sql_sbuf *b, const idb_sql_list *l);
void p_expr(idb_sql_sbuf *b, const idb_sql_expr *e);
void p_select(idb_sql_sbuf *b, const idb_sql_select *s);
void p_with(idb_sql_sbuf *b, const idb_sql_with *w);
void p_result(idb_sql_sbuf *b, const idb_sql_list *l);
void p_src(idb_sql_sbuf *b, const idb_sql_src *s);
void idb_sql_print_into(idb_sql_sbuf *b, const idb_sql_stmt *s);  /* one statement */

#endif /* IDB_SQL_AST_PRINT_INT_H */
