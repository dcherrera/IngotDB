/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file tok.h
 * @brief SQL token codes, the tokenizer (SQLite 3.54.0's rules byte for byte) and the keyword
 *        table with SQLite's keyword-to-identifier fallback set.
 *
 * @status Complete for SQLite 3.54.0's default build (no ordered-set aggregates, so WITHIN is an
 *         identifier).
 * @issues None
 * @todo None
 *
 * The token codes are IngotDB's own numbers; the names follow SQLite's TK_* names so the parser
 * reads like parse.y. Keyword classes as SQLite: LIKE, GLOB and REGEXP are TK_LIKE_KW; the seven
 * join words (CROSS FULL INNER LEFT NATURAL OUTER RIGHT) are TK_JOIN_KW; CURRENT_DATE/TIME/
 * TIMESTAMP are TK_CTIME_KW; TEMP and TEMPORARY are TK_TEMP; AUTOINCREMENT is TK_AUTOINCR.
 */
#ifndef IDB_SQL_TOK_H
#define IDB_SQL_TOK_H

#include <stddef.h>
#include <stdint.h>

#define IDB_SQL_TOKEN_LIST(X) \
    X(SEMI) X(EXPLAIN) X(QUERY) X(PLAN) X(BEGIN) X(TRANSACTION) X(DEFERRED) X(IMMEDIATE)        \
    X(EXCLUSIVE) X(COMMIT) X(END) X(ROLLBACK) X(SAVEPOINT) X(RELEASE) X(TO) X(TABLE) X(CREATE)  \
    X(IF) X(NOT) X(EXISTS) X(TEMP) X(LP) X(RP) X(AS) X(COMMA) X(WITHOUT) X(ABORT) X(ACTION)    \
    X(AFTER) X(ANALYZE) X(ASC) X(ATTACH) X(BEFORE) X(BY) X(CASCADE) X(CAST) X(CONFLICT)        \
    X(DATABASE) X(DESC) X(DETACH) X(EACH) X(FAIL) X(OR) X(AND) X(IS) X(MATCH) X(LIKE_KW)       \
    X(BETWEEN) X(IN) X(ISNULL) X(NOTNULL) X(NE) X(EQ) X(GT) X(LE) X(LT) X(GE) X(ESCAPE) X(ID)  \
    X(COLUMNKW) X(DO) X(FOR) X(IGNORE) X(INITIALLY) X(INSTEAD) X(NO) X(KEY) X(OF) X(OFFSET)    \
    X(PRAGMA) X(RAISE) X(RECURSIVE) X(REPLACE) X(RESTRICT) X(ROW) X(ROWS) X(TRIGGER) X(VACUUM) \
    X(VIEW) X(VIRTUAL) X(WITH) X(NULLS) X(FIRST) X(LAST) X(CURRENT) X(FOLLOWING) X(PARTITION)  \
    X(PRECEDING) X(RANGE) X(UNBOUNDED) X(EXCLUDE) X(GROUPS) X(OTHERS) X(TIES) X(GENERATED)     \
    X(ALWAYS) X(MATERIALIZED) X(REINDEX) X(RENAME) X(CTIME_KW) X(BITAND) X(BITOR) X(LSHIFT)    \
    X(RSHIFT) X(PLUS) X(MINUS) X(STAR) X(SLASH) X(REM) X(CONCAT) X(PTR) X(COLLATE) X(BITNOT)   \
    X(ON) X(INDEXED) X(STRING) X(JOIN_KW) X(CONSTRAINT) X(DEFAULT) X(NULL) X(PRIMARY) X(UNIQUE) \
    X(CHECK) X(REFERENCES) X(AUTOINCR) X(INSERT) X(DELETE) X(UPDATE) X(SET) X(DEFERRABLE)      \
    X(FOREIGN) X(DROP) X(UNION) X(ALL) X(EXCEPT) X(INTERSECT) X(SELECT) X(VALUES) X(DISTINCT)  \
    X(DOT) X(FROM) X(JOIN) X(USING) X(ORDER) X(GROUP) X(HAVING) X(LIMIT) X(WHERE) X(RETURNING) \
    X(INTO) X(NOTHING) X(FLOAT) X(BLOB) X(INTEGER) X(VARIABLE) X(CASE) X(WHEN) X(THEN) X(ELSE) \
    X(INDEX) X(ALTER) X(ADD) X(WINDOW) X(OVER) X(FILTER) X(QNUMBER) X(SPACE) X(COMMENT)        \
    X(ILLEGAL)

enum {
    TK_EOF = 0, /* end of input (the parser sees it as a zero-length SEMI, as SQLite does) */
#define IDB_SQL_TK_ENUM(name) TK_##name,
    IDB_SQL_TOKEN_LIST(IDB_SQL_TK_ENUM)
#undef IDB_SQL_TK_ENUM
    TK_COUNT
};

/** Name of a token code ("SEMI", "LIKE_KW", ...); "?" for an unknown code. */
const char *idb_sql_token_name(int type);

/**
 * Length of the token starting at z (NUL-terminated) and its type in *type, exactly as SQLite's
 * sqlite3GetToken: TK_SPACE and TK_COMMENT for skippable text, TK_ILLEGAL for bytes that start no
 * token (an unterminated quote, a lone '!', '#5' style registers are VARIABLE). At the NUL it
 * returns 0 with TK_ILLEGAL. WINDOW, OVER and FILTER come back as keywords; the caller decides
 * from context (idb_sql_window_keyword) whether they stay keywords.
 */
size_t idb_sql_get_token(const unsigned char *z, int *type);

/**
 * SQLite's context rule for WINDOW / OVER / FILTER. z points just after the keyword, prev is the
 * type of the previous non-space token (TK_EOF at the start). Returns the keyword's own type when
 * it acts as a keyword, else TK_ID.
 */
int idb_sql_window_keyword(int type, const unsigned char *z, int prev);

/** Keyword lookup: the TK_* code for the n bytes at z (any case), or TK_ID if not a keyword. */
int idb_sql_keyword_code(const char *z, size_t n);

/** 1 if type is a keyword SQLite lets fall back to an identifier where the keyword cannot parse. */
int idb_sql_token_fallback(int type);

/** 1 if c may appear in an identifier (SQLite's IdChar: alnum, '_', '$', bytes >= 0x80). */
int idb_sql_id_char(unsigned char c);

/** Number of keywords, and the i-th one in upper case (for the printer's quoting rule, tests). */
int idb_sql_keyword_count(void);
const char *idb_sql_keyword_name(int i);

#endif /* IDB_SQL_TOK_H */
