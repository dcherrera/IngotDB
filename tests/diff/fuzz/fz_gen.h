/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_gen.h
 * @brief Internal to the generator (fz_gen.c: values, expressions, FROM items, subqueries;
 *        fz_gen_stmt.c: statements, data, text-index queries).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * Limits (spec v2 §26.4): expressions to depth 4, FROM up to 4 items, subqueries to depth 2.
 * What the generator leaves out on purpose, because SQLite's own answer depends on its plan
 * (spec v2 §22.7): bare columns beside aggregates, group_concat, LIMIT without a total ORDER BY,
 * a scalar subquery that can return several rows, INSERT ... SELECT without ORDER BY, multi-row
 * UPDATE of a unique column or with OR IGNORE / REPLACE, random() and 'now'.
 */
#ifndef IDB_FZ_GEN_H
#define IDB_FZ_GEN_H

#include "fz.h"

#define FZ_MAX_ITEMS 4
#define FZ_MAX_DCOLS 4
#define FZ_EXPR_DEPTH 4
#define FZ_SUB_DEPTH 2

typedef struct {
    char alias[24];
    const fz_tab *t;             /* NULL: a derived item (subquery or CTE) */
    int ncol;
    char dcol[FZ_MAX_DCOLS][16]; /* a derived item's columns */
    int rowid;
} fz_item;

typedef struct fz_scope {
    fz_item it[FZ_MAX_ITEMS];
    int n;
    const struct fz_scope *outer; /* a correlated subquery's enclosing query */
} fz_scope;

struct fz_gen {
    fz_rng r;
    const fz_schema *s;
    int seq;       /* alias numbers */
    int sub;       /* subquery depth now */
    int txn;       /* 0 none, 1 BEGIN open; savepoints below */
    int savepoints;
};

/* fz_gen.c */
void fz_lit(fz_gen *g, dbuf *b);
void fz_lit_for(fz_gen *g, dbuf *b, const fz_col *c);
void fz_text_words(fz_gen *g, dbuf *b); /* a quoted text of index-friendly words */
void fz_expr(fz_gen *g, dbuf *b, const fz_scope *sc, int depth);
void fz_cond(fz_gen *g, dbuf *b, const fz_scope *sc, int depth);
void fz_colref(fz_gen *g, dbuf *b, const fz_scope *sc);
const char *fz_item_col(const fz_item *it, int j);
void fz_qname(dbuf *b, const char *name); /* "name", quotes doubled */
/* Pick a random table of kind (0 = any kind but views when write). NULL when none. */
const fz_tab *fz_pick(fz_gen *g, int kind, int write);
/* FROM with n items into b; the items go to sc. */
void fz_from(fz_gen *g, dbuf *b, fz_scope *sc, int n);
/* (SELECT ...) text: one column; scalar = at most one row. */
void fz_subquery(fz_gen *g, dbuf *b, const fz_scope *outer, int scalar);
/* An aggregate call over sc. */
void fz_agg(fz_gen *g, dbuf *b, const fz_scope *sc);

#endif /* IDB_FZ_GEN_H */
