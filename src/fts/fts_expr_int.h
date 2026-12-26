/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_expr_int.h
 * @brief The MATCH expression tree shared by the parser (fts_parse.c) and the evaluator
 *        (fts_expr.c). Internal to src/fts.
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo None
 *
 * The shapes are FTS5's (Fts5ExprNode, Fts5ExprNearset, Fts5ExprPhrase, Fts5ExprTerm,
 * Fts5Colset) because the evaluation order and the phrase numbering decide which rows match and
 * which instances bm25 counts. unicode61 never emits colocated tokens, so there are no synonyms.
 */
#ifndef IDB_FTS_EXPR_INT_H
#define IDB_FTS_EXPR_INT_H

#include <stdint.h>

#include "fts/fts.h"

/* Node types: FTS5's numbers (fts5parse.h tokens). */
enum { FX_EOF = 0, FX_OR = 1, FX_AND = 2, FX_NOT = 3, FX_TERM = 4, FX_STRING = 9 };

typedef struct {
    int n;
    int col[];           /* ascending, no duplicates */
} fx_colset;

/** One term's posting list, read once when the query starts (Fts5IndexIter). */
typedef struct {
    int64_t *rowid;      /* ascending */
    size_t *off;         /* row k's positions: pos[off[k] .. off[k + 1]) */
    int64_t *pos;
    int n;
    int k;               /* current row (iteration order) */
    int desc, eof;
    int64_t cur;         /* rowid */
    const int64_t *data; /* positions in the current row (column filter applied) */
    int ndata;
} fx_iter;

typedef struct {
    char *z;
    int n;
    int prefix;          /* trailing * */
    int first;           /* ^ (first term of its phrase only) */
    fx_iter *it;
} fx_term;

typedef struct fx_node fx_node;

typedef struct {
    fx_node *node;       /* the STRING / TERM node holding the phrase */
    const int64_t *pl;   /* the phrase's position list for the node's row */
    int npl;
    int64_t *own;        /* pl's buffer when it is not the iterator's */
    int cap;
    int nterm, capterm;
    fx_term *terms;
} fx_phrase;

typedef struct {
    int nnear;
    fx_colset *colset;   /* NULL = every column */
    int nphrase, cap;
    fx_phrase **ph;
} fx_near;

struct fx_node {
    int type;            /* FX_* */
    int has_next;        /* FTS5's xNext != 0 (an EOF node has none) */
    int eof, nomatch;
    int64_t rowid;
    int height;
    fx_near *near;       /* STRING / TERM (and an EOF made from one) */
    int nchild, cap;
    fx_node **child;
};

/** Parse objects live in an arena owned by their expression (freed with it). */
typedef struct fx_arena fx_arena;

struct idb_fts_expr {
    fx_arena *arena;
    fx_node *root;
    fx_phrase **ph;      /* every phrase, in FTS5's apExprPhrase order */
    int nphrase;
    int desc;
    int64_t last;        /* the iteration's last rowid (idb_fts_expr_first) */
    idb_fts *f;
    int ncol;
};

/** n zeroed bytes from *a (NULL = out of memory). */
void *idb_fx_alloc(fx_arena **a, size_t n);
void idb_fx_arena_free(fx_arena *a);
/** Move every chunk of *from into *to. */
void idb_fx_arena_join(fx_arena **to, fx_arena **from);
/** The STRING / TERM choice for a leaf (fts5ExprAssignXNext). */
void idb_fx_assign_next(fx_node *n);
/** Free the evaluation state (iterators, position buffers) of every leaf under n. */
void idb_fx_release(fx_node *n);

#endif /* IDB_FTS_EXPR_INT_H */
