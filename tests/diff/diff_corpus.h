/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_corpus.h
 * @brief Reading a corpus file (format "sqlrec 1", docs/difftest.md): lines split into TAB
 *        fields, plus the small string-keyed map the replay keeps connections and statements in.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef DIFF_CORPUS_H
#define DIFF_CORPUS_H

#include <stddef.h>
#include <stdint.h>

#define DIFF_MAX_FIELDS 4096

typedef struct {
    char *buf;      /* the whole file, lines NUL-terminated in place */
    size_t len, pos;
    int lineno;
    int nf;
    char *f[DIFF_MAX_FIELDS]; /* fields of the current line (still escaped) */
    size_t fl[DIFF_MAX_FIELDS];
    unsigned char done[DIFF_MAX_FIELDS]; /* field already unescaped */
} diff_corpus;

int diff_corpus_open(diff_corpus *c, const char *path);
/* Next non-comment, non-blank line split into fields; 0 at the end. */
int diff_corpus_next(diff_corpus *c);
void diff_corpus_close(diff_corpus *c);

/* Unescape field i in place (once) and return it; its length goes to *n. */
char *diff_corpus_field(diff_corpus *c, int i, size_t *n);
/* Field i as an integer; `def` when absent or "-". */
int64_t diff_corpus_int(diff_corpus *c, int i, int64_t def);
/* Field i is present and not "-". */
int diff_corpus_has(diff_corpus *c, int i);

typedef struct {
    char **key;
    void **val;
    size_t cap, n;
} diff_map;

void *diff_map_get(diff_map *m, const char *key);
void diff_map_put(diff_map *m, const char *key, void *val);
void diff_map_free(diff_map *m);

#endif /* DIFF_CORPUS_H */
