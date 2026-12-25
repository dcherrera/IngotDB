/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse.h
 * @brief The SQL front end's entry points: parse one statement (returning the tail, as
 *        sqlite3_prepare_v2 does), print a tree back to SQL, dump it for tests.
 *
 * @status Complete for SQLite 3.54.0's grammar; semantic checks belong to the binder (Phase 12a+).
 * @issues Nesting limits: SQLite's parser-stack limit (SQLITE_LIMIT_PARSER_DEPTH) counts LALR
 *         stack cells, which a recursive-descent parser does not have; IngotDB reports the same
 *         messages at its own nesting depth (docs/sql.md, "Limits").
 * @todo None
 *
 * Errors follow SQLite's text and order: "near \"X\": syntax error", "incomplete input",
 * "unrecognized token: \"X\"", and the messages SQLite's parser actions raise (unknown join
 * type, ORDER BY placement in a compound, frame specifications, variable numbers, ...). Like
 * SQLite, an error raised by a parser action is replaced by a syntax error on the same token.
 */
#ifndef IDB_SQL_PARSE_H
#define IDB_SQL_PARSE_H

#include <stddef.h>

#include "sql/arena.h"
#include "sql/ast.h"

/* Result codes (SQLite's numbers, spec §23.8). */
enum { IDB_SQL_OK = 0, IDB_SQL_ERROR = 1, IDB_SQL_NOMEM = 7, IDB_SQL_TOOBIG = 18 };

/** Limits; zero fields take SQLite 3.54.0's defaults. */
typedef struct {
    int max_variable_number;   /* SQLITE_LIMIT_VARIABLE_NUMBER, 32766 */
    int max_expr_depth;        /* SQLITE_LIMIT_EXPR_DEPTH, 1000 */
    int max_function_arg;      /* SQLITE_LIMIT_FUNCTION_ARG, 1000 */
    int max_compound_select;   /* SQLITE_LIMIT_COMPOUND_SELECT, 500 */
    int max_column;            /* SQLITE_LIMIT_COLUMN, 2000 */
    long long max_sql_length;  /* SQLITE_LIMIT_SQL_LENGTH, 1000000000 */
    int max_nesting;           /* SQLITE_LIMIT_PARSER_DEPTH, 2500 (stack cells, see parse_core.c);
                                * the default needs ~0.5 MiB of C stack */
    int legacy_schema;         /* reading stored schema text: SQLite's init.busy leniencies */
} idb_sql_parse_opts;

typedef struct {
    int code;                  /* IDB_SQL_* */
    int offset;                /* byte offset of the token the error names; -1 if none */
    const char *msg;           /* full text (no length cap); lives in the parsed statement's
                                * arena, so it is valid until idb_sql_parsed_free */
} idb_sql_error;

/** A named parameter (":x", "@x", "$x", "?N") and its number. */
typedef struct {
    const char *name;
    int index;
} idb_sql_param;

/** One parsed statement. Everything hangs off arena; free with idb_sql_parsed_free. */
typedef struct {
    idb_sql_arena arena;
    const char *sql;           /* NUL-terminated copy of the input; spans index this */
    size_t sql_len;
    idb_sql_stmt *stmt;        /* NULL when the input held no statement (only ';' / space) */
    size_t tail;               /* offset in the input just past this statement and its ';' */
    int nvar;                  /* highest parameter number */
    idb_sql_param *params;     /* named and ?N parameters, in first-use order */
    int nparams;
} idb_sql_parsed;

/**
 * Parse the first statement of sql (nbytes < 0: up to the NUL; else at most nbytes, stopping at a
 * NUL), as sqlite3_prepare_v2 does: leading ';' are skipped, parsing stops after the statement's
 * ';' and out->tail says where the next statement starts.
 * @return IDB_SQL_OK (out filled; out->stmt may be NULL), or an error code with err filled.
 *         out is always safe to pass to idb_sql_parsed_free.
 */
int idb_sql_parse(const char *sql, long long nbytes, const idb_sql_parse_opts *o,
                  idb_sql_parsed *out, idb_sql_error *err);

/** Free a parsed statement (NULL-safe; the struct may be reused after). */
void idb_sql_parsed_free(idb_sql_parsed *p);

/**
 * Print stmt as SQL that parses back to the same tree (idb_sql_dump equal). Writes at most cap
 * bytes including the NUL; returns the length the full text needs (like snprintf).
 */
size_t idb_sql_print(const idb_sql_stmt *stmt, char *buf, size_t cap);

/** Dump flags. */
enum { IDB_SQL_DUMP_SPANS = 1u << 0 /* include source spans (result-column names, texts) */ };

/**
 * Dump stmt (with its source sql for spans) as an indented S-expression, one node per line, for
 * golden tests and AST comparison. Same return convention as idb_sql_print.
 */
size_t idb_sql_dump(const idb_sql_stmt *stmt, const char *sql, unsigned flags, char *buf,
                    size_t cap);

#endif /* IDB_SQL_PARSE_H */
