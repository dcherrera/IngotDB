/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file tok.c
 * @brief The SQL tokenizer: SQLite 3.54.0's character classes and token rules, plus its
 *        WINDOW / OVER / FILTER context rule.
 *
 * @status Complete (ASCII build; SQLite's EBCDIC tables are not carried).
 * @issues None
 * @todo None
 *
 * Every branch mirrors sqlite3GetToken so token boundaries, and therefore the text quoted in
 * "near \"X\": syntax error" and "unrecognized token: \"X\"", are the same bytes SQLite reports.
 */
#include "sql/tok.h"

enum {
    CC_X, CC_KYWD0, CC_KYWD, CC_DIGIT, CC_DOLLAR, CC_VARALPHA, CC_VARNUM, CC_SPACE, CC_QUOTE,
    CC_QUOTE2, CC_PIPE, CC_MINUS, CC_LT, CC_GT, CC_EQ, CC_BANG, CC_SLASH, CC_LP, CC_RP, CC_SEMI,
    CC_PLUS, CC_STAR, CC_PERCENT, CC_COMMA, CC_AND, CC_TILDA, CC_DOT, CC_ID, CC_ILLEGAL, CC_NUL,
    CC_BOM
};

/* SQLite's aiClass[] (ASCII). */
static const unsigned char char_class[256] = {
    29, 28, 28, 28, 28, 28, 28, 28, 28, 7,  7,  28, 7,  7,  28, 28,
    28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28,
    7,  15, 8,  5,  4,  22, 24, 8,  17, 18, 21, 20, 23, 11, 26, 16,
    3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  5,  19, 12, 14, 13, 6,
    5,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
    1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  2,  9,  28, 28, 28, 2,
    8,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
    1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  2,  28, 10, 28, 25, 28,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 30,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
};

static int is_space(unsigned char c) { return c == ' ' || (c >= 0x09 && c <= 0x0d); }
static int is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static int is_xdigit(unsigned char c)
{
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int idb_sql_id_char(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_' ||
           c == '$' || c >= 0x80;
}

/* Digits with '_' separators; a separator turns the token into TK_QNUMBER. */
static size_t scan_digits(const unsigned char *z, size_t i, int (*digit)(unsigned char), int *type)
{
    for (;; i++) {
        if (!digit(z[i])) {
            if (z[i] != '_')
                break;
            *type = TK_QNUMBER;
        }
    }
    return i;
}

static size_t scan_number(const unsigned char *z, int *type)
{
    size_t i;

    *type = TK_INTEGER;
    if (z[0] == '0' && (z[1] == 'x' || z[1] == 'X') && is_xdigit(z[2])) {
        i = scan_digits(z, 3, is_xdigit, type);
    } else {
        i = scan_digits(z, 0, is_digit, type);
        if (z[i] == '.') {
            if (*type == TK_INTEGER)
                *type = TK_FLOAT;
            i = scan_digits(z, i + 1, is_digit, type);
        }
        if ((z[i] == 'e' || z[i] == 'E') &&
            (is_digit(z[i + 1]) || ((z[i + 1] == '+' || z[i + 1] == '-') && is_digit(z[i + 2])))) {
            if (*type == TK_INTEGER)
                *type = TK_FLOAT;
            i = scan_digits(z, i + 2, is_digit, type);
        }
    }
    while (idb_sql_id_char(z[i])) {
        *type = TK_ILLEGAL;
        i++;
    }
    return i;
}

static size_t scan_quoted(const unsigned char *z, int *type)
{
    unsigned char delim = z[0], c = 0;
    size_t i;

    for (i = 1; (c = z[i]) != 0; i++) {
        if (c == delim) {
            if (z[i + 1] == delim)
                i++;
            else
                break;
        }
    }
    if (c == '\'') {
        *type = TK_STRING;
        return i + 1;
    }
    if (c != 0) {
        *type = TK_ID;
        return i + 1;
    }
    *type = TK_ILLEGAL;
    return i;
}

/* $name, @name, :name, #name (with SQLite's TCL-style name(...) and name::x suffixes). */
static size_t scan_named_variable(const unsigned char *z, int *type)
{
    size_t i, n = 0;
    unsigned char c;

    *type = TK_VARIABLE;
    for (i = 1; (c = z[i]) != 0; i++) {
        if (idb_sql_id_char(c)) {
            n++;
        } else if (c == '(' && n > 0) {
            do {
                i++;
            } while ((c = z[i]) != 0 && !is_space(c) && c != ')');
            if (c == ')')
                i++;
            else
                *type = TK_ILLEGAL;
            break;
        } else if (c == ':' && z[i + 1] == ':') {
            i++;
        } else {
            break;
        }
    }
    if (n == 0)
        *type = TK_ILLEGAL;
    return i;
}

static size_t scan_operator(const unsigned char *z, int *type)
{
    switch (char_class[z[0]]) {
    case CC_LP: *type = TK_LP; return 1;
    case CC_RP: *type = TK_RP; return 1;
    case CC_SEMI: *type = TK_SEMI; return 1;
    case CC_PLUS: *type = TK_PLUS; return 1;
    case CC_STAR: *type = TK_STAR; return 1;
    case CC_PERCENT: *type = TK_REM; return 1;
    case CC_COMMA: *type = TK_COMMA; return 1;
    case CC_AND: *type = TK_BITAND; return 1;
    case CC_TILDA: *type = TK_BITNOT; return 1;
    case CC_EQ: *type = TK_EQ; return 1 + (z[1] == '=');
    case CC_LT:
        if (z[1] == '=') { *type = TK_LE; return 2; }
        if (z[1] == '>') { *type = TK_NE; return 2; }
        if (z[1] == '<') { *type = TK_LSHIFT; return 2; }
        *type = TK_LT;
        return 1;
    case CC_GT:
        if (z[1] == '=') { *type = TK_GE; return 2; }
        if (z[1] == '>') { *type = TK_RSHIFT; return 2; }
        *type = TK_GT;
        return 1;
    case CC_BANG:
        if (z[1] != '=') { *type = TK_ILLEGAL; return 1; }
        *type = TK_NE;
        return 2;
    case CC_PIPE:
        if (z[1] != '|') { *type = TK_BITOR; return 1; }
        *type = TK_CONCAT;
        return 2;
    default:
        *type = TK_ILLEGAL;
        return 1;
    }
}

static size_t scan_comment_or_minus(const unsigned char *z, int *type)
{
    size_t i;

    if (z[0] == '-') {
        if (z[1] == '-') {
            for (i = 2; z[i] != 0 && z[i] != '\n'; i++) {
            }
            *type = TK_COMMENT;
            return i;
        }
        if (z[1] == '>') {
            *type = TK_PTR;
            return 2 + (z[2] == '>');
        }
        *type = TK_MINUS;
        return 1;
    }
    /* '/' */
    if (z[1] != '*' || z[2] == 0) {
        *type = TK_SLASH;
        return 1;
    }
    unsigned char c = z[2];
    for (i = 3; (c != '*' || z[i] != '/') && (c = z[i]) != 0; i++) {
    }
    if (c)
        i++;
    *type = TK_COMMENT;
    return i;
}

/* An identifier or keyword starting at z (class KYWD0, KYWD, X or ID). */
static size_t scan_word(const unsigned char *z, int *type)
{
    size_t i;

    if (char_class[z[0]] == CC_KYWD0 && char_class[z[1]] <= CC_KYWD) {
        for (i = 2; char_class[z[i]] <= CC_KYWD; i++) {
        }
        if (!idb_sql_id_char(z[i])) {
            *type = idb_sql_keyword_code((const char *)z, i);
            return i;
        }
        i++;
    } else {
        i = 1;
    }
    while (idb_sql_id_char(z[i]))
        i++;
    *type = TK_ID;
    return i;
}

size_t idb_sql_get_token(const unsigned char *z, int *type)
{
    size_t i;

    switch (char_class[z[0]]) {
    case CC_SPACE:
        for (i = 1; is_space(z[i]); i++) {
        }
        *type = TK_SPACE;
        return i;
    case CC_MINUS:
    case CC_SLASH:
        return scan_comment_or_minus(z, type);
    case CC_QUOTE:
        return scan_quoted(z, type);
    case CC_DOT:
        if (!is_digit(z[1])) {
            *type = TK_DOT;
            return 1;
        }
        return scan_number(z, type);
    case CC_DIGIT:
        return scan_number(z, type);
    case CC_QUOTE2: {
        unsigned char c = z[0];
        for (i = 1; c != ']' && (c = z[i]) != 0; i++) {
        }
        *type = c == ']' ? TK_ID : TK_ILLEGAL;
        return i;
    }
    case CC_VARNUM:
        *type = TK_VARIABLE;
        for (i = 1; is_digit(z[i]); i++) {
        }
        return i;
    case CC_DOLLAR:
    case CC_VARALPHA:
        return scan_named_variable(z, type);
    case CC_X:
        if (z[1] == '\'') {
            *type = TK_BLOB;
            for (i = 2; is_xdigit(z[i]); i++) {
            }
            if (z[i] != '\'' || i % 2) {
                *type = TK_ILLEGAL;
                while (z[i] && z[i] != '\'')
                    i++;
            }
            if (z[i])
                i++;
            return i;
        }
        return scan_word(z, type);
    case CC_KYWD0:
    case CC_KYWD:
    case CC_ID:
        return scan_word(z, type);
    case CC_BOM:
        if (z[1] == 0xbb && z[2] == 0xbf) {
            *type = TK_SPACE;
            return 3;
        }
        return scan_word(z, type);
    case CC_NUL:
        *type = TK_ILLEGAL;
        return 0;
    default:
        return scan_operator(z, type);
    }
}

/* The next token after z, skipping space and comments, with SQLite's getToken() folding of
 * identifier-like tokens (ID, STRING, JOIN_KW, WINDOW, OVER and fallback keywords) into TK_ID. */
static int next_token_folded(const unsigned char **pz)
{
    const unsigned char *z = *pz;
    int t;

    do {
        size_t n = idb_sql_get_token(z, &t);
        z += n;
        if (n == 0)
            break;
    } while (t == TK_SPACE || t == TK_COMMENT);
    if (t == TK_ID || t == TK_STRING || t == TK_JOIN_KW || t == TK_WINDOW || t == TK_OVER ||
        idb_sql_token_fallback(t))
        t = TK_ID;
    *pz = z;
    return t;
}

int idb_sql_window_keyword(int type, const unsigned char *z, int prev)
{
    switch (type) {
    case TK_WINDOW:
        if (next_token_folded(&z) != TK_ID)
            return TK_ID;
        return next_token_folded(&z) == TK_AS ? TK_WINDOW : TK_ID;
    case TK_OVER:
        if (prev == TK_RP) {
            int t = next_token_folded(&z);
            if (t == TK_LP || t == TK_ID)
                return TK_OVER;
        }
        return TK_ID;
    case TK_FILTER:
        return prev == TK_RP && next_token_folded(&z) == TK_LP ? TK_FILTER : TK_ID;
    default:
        return type;
    }
}
