/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_tok.h
 * @brief The text-index tokenizer interface (shaped like FTS5's fts5_tokenizer_v2) and the
 *        unicode61 tokenizer, plus its table lookups.
 *
 * @status unicode61 complete (every option); ascii, porter and trigram not built yet.
 * @issues None
 * @todo The text index (DDL tokenize= parsing, postings, queries) uses this interface; not built yet.
 *
 * A tokenizer is created from its option words (the words after the tokenizer name in an FTS5
 * tokenize= string, e.g. {"remove_diacritics", "2"}), then called on UTF-8 text. For each token it
 * calls cb(ctx, tflags, token, ntoken, start, end): token is the folded text (not NUL-terminated,
 * valid only during the call), [start, end) its byte range in the input. The callback returns
 * IDB_OK to go on, IDB_TOK_DONE to stop early (tokenize then returns IDB_OK), or an error code,
 * which tokenize returns at once.
 */
#ifndef IDB_FTS_TOK_H
#define IDB_FTS_TOK_H

#include <stdint.h>

#include "ingotdb.h"

/* tokenize() flags: why the text is tokenized (FTS5_TOKENIZE_* values). unicode61 ignores them. */
enum {
    IDB_TOKENIZE_QUERY = 0x0001,
    IDB_TOKENIZE_PREFIX = 0x0002,
    IDB_TOKENIZE_DOCUMENT = 0x0004,
    IDB_TOKENIZE_AUX = 0x0008
};

/* Token flags passed to the callback (FTS5_TOKEN_COLOCATED). */
enum { IDB_TOKEN_COLOCATED = 0x0001 };

/* A callback's "stop, no error" return. Positive, so it never collides with an IDB_E* code. */
enum { IDB_TOK_DONE = 1 };

typedef int (*idb_tok_cb)(void *ctx, int tflags, const char *token, int ntoken, int start,
                          int end);

typedef struct idb_tok idb_tok;

typedef struct idb_tokenizer {
    const char *name;
    /** @return IDB_OK, IDB_EARG (an option FTS5 refuses) or IDB_ENOMEM; *out is NULL on error. */
    int (*create)(const char *const *argv, int argc, idb_tok **out);
    void (*destroy)(idb_tok *tok);
    /** locale/nlocale are accepted for the interface's shape; unicode61 ignores them. */
    int (*tokenize)(idb_tok *tok, void *ctx, int flags, const char *text, int ntext,
                    const char *locale, int nlocale, idb_tok_cb cb);
} idb_tokenizer;

/**
 * unicode61, as SQLite 3.54.0's (Unicode 6.1.0 tables). Options: categories "<list>" (default
 * "L* N* Co"), tokenchars "<chars>", separators "<chars>", remove_diacritics 0|1|2 (default 1).
 * Option names are case-insensitive; an odd word count, an unknown option or a bad value is IDB_EARG.
 */
extern const idb_tokenizer idb_tok_unicode61;

/* ---- unicode61 table lookups (SQLite's sqlite3Fts5Unicode* functions, same arguments) ---- */

/** Category number of cp: 0 = no entry (unassigned, inside a UnicodeData range, or >= U+100000),
 *  else 1..31 in the order Cc Cf Cn Cs Ll Lm Lo Lt Lu Mc Me Mn Nd Nl No Pc Pd Pe Pf Pi Po Ps Sc Sk
 *  Sm So Zl Zp Zs LC Co. */
int idb_u61_category(uint32_t cp);

/** Lower-case fold of c; with remove_diacritics 1 or 2 also strip diacritics (0 = drop c). */
int idb_u61_fold(int c, int remove_diacritics);

/** Nonzero if c is a combining mark the diacritic table drops. */
int idb_u61_isdiacritic(int c);

/** Parse one category name ("Lu", "L*", "Co", ...) into flags[0..31]; also sets flags[0].
 *  @return 0, or 1 for a name SQLite refuses. */
int idb_u61_cat_parse(const char *name, unsigned char flags[32]);

#endif /* IDB_FTS_TOK_H */
