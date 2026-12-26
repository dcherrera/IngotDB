/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_parse.c
 * @brief The MATCH query language (fts.h idb_fts_expr_parse): FTS5's tokenizer of query text, its
 *        LALR(1) grammar and the tree-building steps of fts5_expr.c, so that every query SQLite
 *        3.54.0 accepts builds the same tree (phrase numbering included) and every query it
 *        refuses fails with the same message.
 *
 * @status Complete: the whole FTS5 query syntax (barewords, "phrases", +, *, ^, implicit AND,
 *         AND / OR / NOT, parentheses, NEAR(... , N), col: / {a b}: / -col: / -{a b}:).
 * @issues None
 * @todo None
 *
 * Errors surface in the order FTS5 raises them, which depends on when the parser reduces: a
 * reduction runs only once the next token has been read, so a lexer error in that token wins
 * over a semantic error the reduction would raise ("no such column", "expected integer"), and
 * the first error is the one reported. The grammar is fts5parse.y; its parse tables below are
 * the ones Lemon generated for SQLite 3.54.0 (sqlite3.c, "fts5parse.c"), driven by the same
 * algorithm (shift, reduce, shift-reduce, default reductions, a 100-entry stack).
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fts/fts_expr_int.h"

/* ---- the parse ---- */

/* Terminals (fts5parse.h). */
enum {
    T_EOF = 0, T_OR = 1, T_AND = 2, T_NOT = 3, T_TERM = 4, T_COLON = 5, T_MINUS = 6, T_LCP = 7,
    T_RCP = 8, T_STRING = 9, T_LP = 10, T_RP = 11, T_CARET = 12, T_COMMA = 13, T_PLUS = 14,
    T_STAR = 15
};

typedef struct {
    const char *p;
    int n;
} fx_tok;

typedef union {
    fx_tok tok;
    int i;
    fx_colset *cs;
    fx_node *node;
    fx_near *near;
    fx_phrase *ph;
} fx_minor;

typedef struct {
    idb_fts *f;
    const idb_fts_config *cfg;
    fx_arena *arena;
    int rc;
    char *msg;
    size_t cap;
    fx_phrase **ph;
    int nphrase, capphrase;
    fx_node *expr;
} fx_parse;

__attribute__((format(printf, 2, 3))) static void parse_error(fx_parse *p, const char *fmt, ...)
{
    va_list ap;

    if (p->rc)
        return;
    if (p->msg && p->cap) {
        va_start(ap, fmt);
        vsnprintf(p->msg, p->cap, fmt, ap);
        va_end(ap);
    }
    p->rc = IDB_EARG;
}

static void *alloc(fx_parse *p, size_t n)
{
    void *x;

    if (p->rc)
        return NULL;
    x = idb_fx_alloc(&p->arena, n);
    if (!x) {
        if (p->msg && p->cap)
            snprintf(p->msg, p->cap, "out of memory");
        p->rc = IDB_ENOMEM;
    }
    return x;
}

static int isspace_(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int bareword(char t)
{
    unsigned char c = (unsigned char)t;

    return (c & 0x80) || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_' || c == 0x1a;
}

/* fts5ExprGetToken */
static int get_token(fx_parse *p, const char **pz, fx_tok *t)
{
    const char *z = *pz;
    int tok;

    while (isspace_(*z))
        z++;
    t->p = z;
    t->n = 1;
    switch (*z) {
    case '(': tok = T_LP; break;
    case ')': tok = T_RP; break;
    case '{': tok = T_LCP; break;
    case '}': tok = T_RCP; break;
    case ':': tok = T_COLON; break;
    case ',': tok = T_COMMA; break;
    case '+': tok = T_PLUS; break;
    case '*': tok = T_STAR; break;
    case '-': tok = T_MINUS; break;
    case '^': tok = T_CARET; break;
    case '\0': tok = T_EOF; break;
    case '"': {
        const char *z2;
        tok = T_STRING;
        for (z2 = z + 1;; z2++) {
            if (z2[0] == '"') {
                z2++;
                if (z2[0] != '"')
                    break;
            }
            if (z2[0] == '\0') {
                parse_error(p, "unterminated string");
                return T_EOF;
            }
        }
        t->n = (int)(z2 - z);
        break;
    }
    default: {
        const char *z2;
        if (!bareword(z[0])) {
            parse_error(p, "fts5: syntax error near \"%.1s\"", z);
            return T_EOF;
        }
        tok = T_STRING;
        for (z2 = z + 1; bareword(*z2); z2++)
            ;
        t->n = (int)(z2 - z);
        if (t->n == 2 && memcmp(t->p, "OR", 2) == 0)
            tok = T_OR;
        if (t->n == 3 && memcmp(t->p, "NOT", 3) == 0)
            tok = T_NOT;
        if (t->n == 3 && memcmp(t->p, "AND", 3) == 0)
            tok = T_AND;
        break;
    }
    }
    *pz = t->p + t->n;
    return tok;
}

/* A NUL-terminated, dequoted copy of a STRING token (sqlite3Fts5Dequote: quotes " ' ` [). */
static char *token_text(fx_parse *p, const fx_tok *t)
{
    char *z = malloc((size_t)t->n + 1);
    char q;
    int in = 1, out = 0;

    if (!z) {
        if (!p->rc) {
            if (p->msg && p->cap)
                snprintf(p->msg, p->cap, "out of memory");
            p->rc = IDB_ENOMEM;
        }
        return NULL;
    }
    memcpy(z, t->p, (size_t)t->n);
    z[t->n] = '\0';
    q = z[0];
    if (q != '[' && q != '\'' && q != '"' && q != '`')
        return z;
    if (q == '[')
        q = ']';
    while (z[in]) {
        if (z[in] == q) {
            if (z[in + 1] != q)
                break;
            in += 2;
            z[out++] = q;
        } else {
            z[out++] = z[in++];
        }
    }
    z[out] = '\0';
    return z;
}

/* ---- tree building (fts5_expr.c's sqlite3Fts5Parse* functions) ---- */

static fx_colset *colset_new(fx_parse *p, int n)
{
    return alloc(p, sizeof(fx_colset) + sizeof(int) * (size_t)(n + 1));
}

/* fts5ParseColset: cs plus column icol (sorted, no duplicates). */
static fx_colset *colset_add(fx_parse *p, fx_colset *cs, int icol)
{
    int n = cs ? cs->n : 0, i, j;
    fx_colset *r = colset_new(p, n + 1);

    if (!r)
        return NULL;
    for (i = 0; i < n; i++)
        r->col[i] = cs->col[i];
    r->n = n;
    for (i = 0; i < n; i++) {
        if (r->col[i] == icol)
            return r;
        if (r->col[i] > icol)
            break;
    }
    for (j = n; j > i; j--)
        r->col[j] = r->col[j - 1];
    r->col[i] = icol;
    r->n = n + 1;
    return r;
}

static fx_colset *parse_colset(fx_parse *p, fx_colset *cs, const fx_tok *t)
{
    char *z;
    int icol;
    fx_colset *r = NULL;

    if (p->rc)
        return NULL;
    z = token_text(p, t);
    if (!z)
        return NULL;
    icol = idb_fts_config_column(p->cfg, z);
    if (icol < 0)
        parse_error(p, "no such column: %s", z);
    else
        r = colset_add(p, cs, icol);
    free(z);
    return r;
}

static fx_colset *colset_invert(fx_parse *p, fx_colset *cs)
{
    int nc = p->cfg->ncol, old = 0;
    fx_colset *r = colset_new(p, nc + 1);

    if (!r)
        return NULL;
    for (int i = 0; i < nc; i++) {
        if (old >= cs->n || cs->col[old] != i)
            r->col[r->n++] = i;
        else
            old++;
    }
    return r;
}

static fx_colset *colset_clone(fx_parse *p, const fx_colset *cs)
{
    fx_colset *r = colset_new(p, cs->n);

    if (r) {
        r->n = cs->n;
        memcpy(r->col, cs->col, sizeof(int) * (size_t)cs->n);
    }
    return r;
}

/* fts5MergeColset: keep the columns of cs that are also in m. */
static void colset_merge(fx_colset *cs, const fx_colset *m)
{
    int in = 0, im = 0, out = 0;

    while (in < cs->n && im < m->n) {
        int d = cs->col[in] - m->col[im];
        if (d == 0) {
            cs->col[out++] = m->col[im];
            im++;
            in++;
        } else if (d > 0) {
            im++;
        } else {
            in++;
        }
    }
    cs->n = out;
}

static void set_colset_rec(fx_parse *p, fx_node *n, fx_colset *cs, int *spare)
{
    if (p->rc)
        return;
    if (n->type == FX_STRING || n->type == FX_TERM) {
        fx_near *near = n->near;
        if (near->colset) {
            colset_merge(near->colset, cs);
            if (near->colset->n == 0) {
                n->type = FX_EOF;
                n->has_next = 0;
            }
        } else if (*spare) {
            near->colset = cs;
            *spare = 0;
        } else {
            near->colset = colset_clone(p, cs);
        }
    } else {
        for (int i = 0; i < n->nchild; i++)
            set_colset_rec(p, n->child[i], cs, spare);
    }
}

/* sqlite3Fts5ParseSetColset (detail=full: no refusal) */
static void set_colset(fx_parse *p, fx_node *n, fx_colset *cs)
{
    int spare = 1;

    if (!p->rc && n && cs)
        set_colset_rec(p, n, cs, &spare);
}

void idb_fx_assign_next(fx_node *n)
{
    n->has_next = 1;
    if (n->type == FX_STRING) {
        fx_near *near = n->near;
        if (near->nphrase == 1 && near->ph[0]->nterm == 1 && !near->ph[0]->terms[0].first)
            n->type = FX_TERM;
    }
}

static int add_child(fx_parse *p, fx_node *n, fx_node *c)
{
    if (n->nchild == n->cap) {
        int cap = n->cap ? n->cap * 2 : 4;
        fx_node **a = alloc(p, sizeof *a * (size_t)cap);
        if (!a)
            return -1;
        if (n->nchild)
            memcpy(a, n->child, sizeof *a * (size_t)n->nchild);
        n->child = a;
        n->cap = cap;
    }
    n->child[n->nchild++] = c;
    return 0;
}

/* fts5ExprAddChildren */
static void add_children(fx_parse *p, fx_node *n, fx_node *sub)
{
    int first = n->nchild;

    if (n->type != FX_NOT && sub->type == n->type) {
        for (int i = 0; i < sub->nchild; i++)
            if (add_child(p, n, sub->child[i]))
                return;
    } else if (add_child(p, n, sub)) {
        return;
    }
    for (int i = first; i < n->nchild; i++) {
        if (n->child[i]->height + 1 > n->height)
            n->height = n->child[i]->height + 1;
    }
}

static fx_node *parse_node(fx_parse *p, int type, fx_node *left, fx_node *right, fx_near *near)
{
    fx_node *r;

    if (p->rc)
        return NULL;
    if (type == FX_STRING && !near)
        return NULL;
    if (type != FX_STRING && !left)
        return right;
    if (type != FX_STRING && !right)
        return left;
    r = alloc(p, sizeof *r);
    if (!r)
        return NULL;
    r->type = type;
    r->near = near;
    if (type == FX_STRING) {
        idb_fx_assign_next(r);
        for (int i = 0; i < near->nphrase; i++) {
            near->ph[i]->node = r;
            if (near->ph[i]->nterm == 0) {
                r->has_next = 0;
                r->type = FX_EOF;
            }
        }
    } else {
        r->has_next = 1;
        add_children(p, r, left);
        add_children(p, r, right);
        if (!p->rc && r->height > IDB_FTS_MAX_DEPTH) {
            parse_error(p, "fts5 expression tree is too large (maximum depth %d)", IDB_FTS_MAX_DEPTH);
            return NULL;
        }
    }
    return p->rc ? NULL : r;
}

static fx_node *implicit_and(fx_parse *p, fx_node *left, fx_node *right)
{
    fx_node *prev;

    if (p->rc)
        return NULL;
    prev = left->type == FX_AND ? left->child[left->nchild - 1] : left;
    if (right->type == FX_EOF) {
        p->nphrase--;
        return left;
    }
    if (prev->type == FX_EOF) {
        fx_node *r;
        fx_phrase **ap;
        int nr = right->near->nphrase;
        if (prev == left) {
            r = right;
        } else {
            left->child[left->nchild - 1] = right;
            r = left;
        }
        ap = &p->ph[p->nphrase - 1 - nr];
        memmove(ap, &ap[1], sizeof *ap * (size_t)nr);
        p->nphrase--;
        return r;
    }
    return parse_node(p, FX_AND, left, right, NULL);
}

static fx_near *parse_nearset(fx_parse *p, fx_near *near, fx_phrase *ph)
{
    fx_near *r;

    if (p->rc)
        return NULL;
    r = near;
    if (!r) {
        r = alloc(p, sizeof *r);
        if (!r)
            return NULL;
    }
    if (r->nphrase == r->cap) {
        int cap = r->cap ? r->cap * 2 : 8;
        fx_phrase **a = alloc(p, sizeof *a * (size_t)cap);
        if (!a)
            return NULL;
        if (r->nphrase)
            memcpy(a, r->ph, sizeof *a * (size_t)r->nphrase);
        r->ph = a;
        r->cap = cap;
    }
    if (r->nphrase > 0) {
        fx_phrase *last = r->ph[r->nphrase - 1];
        if (ph->nterm == 0) {
            r->nphrase--;
            p->nphrase--;
            ph = last;
        } else if (last->nterm == 0) {
            p->ph[p->nphrase - 2] = ph;
            p->nphrase--;
            r->nphrase--;
        }
    }
    r->ph[r->nphrase++] = ph;
    return r;
}

typedef struct {
    fx_parse *p;
    fx_phrase *ph;
} term_ctx;

/* fts5ParseTokenize */
static int query_token(void *ctx, int tflags, const char *token, int ntoken, int start, int end)
{
    term_ctx *c = ctx;
    fx_parse *p = c->p;
    fx_phrase *ph = c->ph;
    fx_term *t;

    (void)tflags;
    (void)start;
    (void)end;
    if (p->rc)
        return p->rc;
    if (ntoken > IDB_FTS_MAX_TOKEN)
        ntoken = IDB_FTS_MAX_TOKEN;
    if (!ph) {
        ph = c->ph = alloc(p, sizeof *ph);
        if (!ph)
            return p->rc;
    }
    if (ph->nterm == ph->capterm) {
        int cap = ph->capterm ? ph->capterm * 2 : 8;
        fx_term *a = alloc(p, sizeof *a * (size_t)cap);
        if (!a)
            return p->rc;
        if (ph->nterm)
            memcpy(a, ph->terms, sizeof *a * (size_t)ph->nterm);
        ph->terms = a;
        ph->capterm = cap;
    }
    t = &ph->terms[ph->nterm];
    memset(t, 0, sizeof *t);
    t->z = alloc(p, (size_t)ntoken + 1);
    if (!t->z)
        return p->rc;
    memcpy(t->z, token, (size_t)ntoken);
    t->n = ntoken;
    ph->nterm++;
    return 0;
}

static fx_phrase *parse_term(fx_parse *p, fx_phrase *append, const fx_tok *tok, int prefix)
{
    term_ctx c = {p, append};
    char *z;
    int rc;

    if (p->rc)
        return NULL;
    z = token_text(p, tok);
    if (!z)
        return NULL;
    rc = idb_fts_tokenize(p->f, IDB_TOKENIZE_QUERY | (prefix ? IDB_TOKENIZE_PREFIX : 0), z, (int)strlen(z), &c,
                          query_token);
    free(z);
    if (rc && !p->rc) {
        if (p->msg && p->cap)
            snprintf(p->msg, p->cap, "out of memory");
        p->rc = rc;
    }
    if (p->rc)
        return NULL;
    if (!append) {
        if (p->nphrase == p->capphrase) {
            int cap = p->capphrase ? p->capphrase * 2 : 8;
            fx_phrase **a = alloc(p, sizeof *a * (size_t)cap);
            if (!a)
                return NULL;
            if (p->nphrase)
                memcpy(a, p->ph, sizeof *a * (size_t)p->nphrase);
            p->ph = a;
            p->capphrase = cap;
        }
        p->nphrase++;
    }
    if (!c.ph) {
        c.ph = alloc(p, sizeof *c.ph);
        if (!c.ph)
            return NULL;
    } else if (c.ph->nterm) {
        c.ph->terms[c.ph->nterm - 1].prefix = prefix;
    }
    p->ph[p->nphrase - 1] = c.ph;
    return c.ph;
}

static void parse_near_keyword(fx_parse *p, const fx_tok *t)
{
    if (t->n != 4 || memcmp("NEAR", t->p, 4) != 0)
        parse_error(p, "fts5: syntax error near \"%.*s\"", t->n, t->p);
}

static void set_distance(fx_parse *p, fx_near *near, const fx_tok *t)
{
    int n = 0;

    if (!near)
        return;
    if (t->n) {
        for (int i = 0; i < t->n; i++) {
            char c = t->p[i];
            if (c < '0' || c > '9') {
                parse_error(p, "expected integer, got \"%.*s\"", t->n, t->p);
                return;
            }
            if (n < 214748363)
                n = n * 10 + (c - '0');
        }
    } else {
        n = IDB_FTS_NEAR_DEFAULT;
    }
    near->nnear = n;
}

/* ---- the LALR(1) driver (Lemon's, with fts5parse.c's tables) ---- */

#define NSTATE 35
#define MAX_SHIFT 34
#define MIN_SHIFTREDUCE 52
#define MAX_SHIFTREDUCE 79
#define ERROR_ACTION 80
#define ACCEPT_ACTION 81
#define MIN_REDUCE 83
#define STACK_DEPTH 100

static const unsigned char yy_action[] = {
    81, 20, 96, 6,  28, 99, 98, 26, 26, 18, 96, 6,  28, 17, 98, 56, 26, 19, 96, 6,  28,
    14, 98, 14, 26, 31, 92, 96, 6,  28, 108, 98, 25, 26, 21, 96, 6,  28, 78, 98, 58, 26,
    29, 96, 6,  28, 107, 98, 22, 26, 24, 16, 12, 11, 1,  13, 13, 24, 16, 23, 11, 33, 34,
    13, 97, 8,  27, 32, 98, 7,  26, 3,  4,  5,  3,  4,  5,  3,  83, 4,  5,  3,  63, 5,
    3,  62, 12, 2,  86, 13, 9,  30, 10, 10, 54, 57, 75, 78, 78, 53, 57, 15, 82, 82, 71,
};
static const unsigned char yy_lookahead[] = {
    16, 17, 18, 19, 20, 22, 22, 24, 24, 17, 18, 19, 20, 7,  22, 9,  24, 17, 18, 19, 20,
    9,  22, 9,  24, 13, 17, 18, 19, 20, 26, 22, 24, 24, 17, 18, 19, 20, 15, 22, 9,  24,
    17, 18, 19, 20, 26, 22, 21, 24, 6,  7,  9,  9,  10, 12, 12, 6,  7,  21, 9,  24, 25,
    12, 18, 5,  20, 14, 22, 5,  24, 3,  1,  2,  3,  1,  2,  3,  0,  1,  2,  3,  11, 2,
    3,  11, 9,  10, 5,  12, 23, 24, 10, 10, 8,  9,  9,  15, 15, 8,  9,  9,  27, 27, 11,
    27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
};
static const unsigned char yy_shift_ofst[] = {
    44, 44, 44, 44, 44, 44, 51, 77, 43, 12, 14, 83, 82, 14, 23, 23, 31, 31,
    71, 74, 78, 81, 86, 91, 6,  53, 53, 60, 64, 68, 53, 87, 92, 53, 93,
};
static const signed char yy_reduce_ofst[] = {
    -16, -8, 0, 9, 17, 25, 46, -17, -17, 37, 67, 4, 4, 8, 4, 20, 27, 38,
};
static const unsigned char yy_default[] = {
    80, 80, 80, 80, 80, 80, 95, 80, 80, 105, 80, 110, 110, 80, 110, 110, 80, 80,
    80, 80, 80, 91, 80, 80, 80, 101, 100, 80, 80, 90,  103, 80, 80, 104, 80,
};
static const unsigned char rule_lhs[] = {
    16, 20, 20, 20, 20, 21, 21, 17, 17, 17, 17, 17, 17, 19,
    19, 18, 18, 22, 22, 22, 23, 23, 25, 25, 24, 24, 26, 26,
};
static const signed char rule_nrhs[] = {
    -1, -4, -3, -1, -2, -2, -1, -3, -3, -3, -5, -3, -1, -1,
    -2, -1, -3, -1, -2, -5, -1, -2, 0,  -2, -4, -2, -1, 0,
};

typedef struct {
    unsigned char state, major;
    fx_minor minor;
} yy_entry;

typedef struct {
    yy_entry *tos;
    int errcnt;
    yy_entry stack[STACK_DEPTH];
} yy_parser;

static int find_shift(int major, int state)
{
    int i;

    if (state > MAX_SHIFT)
        return state;
    i = yy_shift_ofst[state] + major;
    if (yy_lookahead[i] != major)
        return yy_default[state];
    return yy_action[i];
}

static int find_reduce(int state, int sym)
{
    return yy_action[yy_reduce_ofst[state] + sym];
}

static void stack_overflow(fx_parse *p, yy_parser *y)
{
    y->tos = y->stack;
    parse_error(p, "fts5: parser stack overflow");
}

/* Run rule r's action; returns the action that follows (fts5yy_reduce). */
static int reduce(fx_parse *p, yy_parser *y, int r)
{
    yy_entry *m = y->tos;
    fx_minor res;
    int size, act;

    memset(&res, 0, sizeof res);
    switch (r) {
    case 0: /* input ::= expr */
        p->expr = m[0].minor.node;
        break;
    case 1: /* colset ::= MINUS LCP colsetlist RCP */
        res.cs = p->rc ? NULL : colset_invert(p, m[-1].minor.cs);
        break;
    case 2: /* colset ::= LCP colsetlist RCP */
        res.cs = m[-1].minor.cs;
        break;
    case 3: /* colset ::= STRING */
        res.cs = parse_colset(p, NULL, &m[0].minor.tok);
        break;
    case 4: /* colset ::= MINUS STRING */
        res.cs = parse_colset(p, NULL, &m[0].minor.tok);
        res.cs = p->rc ? NULL : colset_invert(p, res.cs);
        break;
    case 5: /* colsetlist ::= colsetlist STRING */
        res.cs = parse_colset(p, m[-1].minor.cs, &m[0].minor.tok);
        break;
    case 6: /* colsetlist ::= STRING */
        res.cs = parse_colset(p, NULL, &m[0].minor.tok);
        break;
    case 7: /* expr ::= expr AND expr */
        res.node = parse_node(p, FX_AND, m[-2].minor.node, m[0].minor.node, NULL);
        break;
    case 8: /* expr ::= expr OR expr */
        res.node = parse_node(p, FX_OR, m[-2].minor.node, m[0].minor.node, NULL);
        break;
    case 9: /* expr ::= expr NOT expr */
        res.node = parse_node(p, FX_NOT, m[-2].minor.node, m[0].minor.node, NULL);
        break;
    case 10: /* expr ::= colset COLON LP expr RP */
        set_colset(p, m[-1].minor.node, m[-4].minor.cs);
        res.node = m[-1].minor.node;
        break;
    case 11: /* expr ::= LP expr RP */
        res.node = m[-1].minor.node;
        break;
    case 12: /* expr ::= exprlist */
    case 13: /* exprlist ::= cnearset */
        res.node = m[0].minor.node;
        break;
    case 14: /* exprlist ::= exprlist cnearset */
        res.node = implicit_and(p, m[-1].minor.node, m[0].minor.node);
        break;
    case 15: /* cnearset ::= nearset */
        res.node = parse_node(p, FX_STRING, NULL, NULL, m[0].minor.near);
        break;
    case 16: /* cnearset ::= colset COLON nearset */
        res.node = parse_node(p, FX_STRING, NULL, NULL, m[0].minor.near);
        set_colset(p, res.node, m[-2].minor.cs);
        break;
    case 17: /* nearset ::= phrase */
        res.near = parse_nearset(p, NULL, m[0].minor.ph);
        break;
    case 18: /* nearset ::= CARET phrase */
        if (m[0].minor.ph && m[0].minor.ph->nterm)
            m[0].minor.ph->terms[0].first = 1;
        res.near = parse_nearset(p, NULL, m[0].minor.ph);
        break;
    case 19: /* nearset ::= STRING LP nearphrases neardist_opt RP */
        parse_near_keyword(p, &m[-4].minor.tok);
        set_distance(p, m[-2].minor.near, &m[-1].minor.tok);
        res.near = m[-2].minor.near;
        break;
    case 20: /* nearphrases ::= phrase */
        res.near = parse_nearset(p, NULL, m[0].minor.ph);
        break;
    case 21: /* nearphrases ::= nearphrases phrase */
        res.near = parse_nearset(p, m[-1].minor.near, m[0].minor.ph);
        break;
    case 22: /* neardist_opt ::= */
        res.tok.p = NULL;
        res.tok.n = 0;
        break;
    case 23: /* neardist_opt ::= COMMA STRING */
        res.tok = m[0].minor.tok;
        break;
    case 24: /* phrase ::= phrase PLUS STRING star_opt */
        res.ph = parse_term(p, m[-3].minor.ph, &m[-1].minor.tok, m[0].minor.i);
        break;
    case 25: /* phrase ::= STRING star_opt */
        res.ph = parse_term(p, NULL, &m[-1].minor.tok, m[0].minor.i);
        break;
    case 26: /* star_opt ::= STAR */
        res.i = 1;
        break;
    default: /* 27: star_opt ::= */
        res.i = 0;
        break;
    }
    size = rule_nrhs[r];
    act = find_reduce(m[size].state, rule_lhs[r]);
    m += size + 1;
    y->tos = m;
    m->state = (unsigned char)act;
    m->major = rule_lhs[r];
    m->minor = res;
    return act;
}

/* sqlite3Fts5Parser: feed one token. */
static void parser_feed(fx_parse *p, yy_parser *y, int major, fx_tok tok)
{
    int act = y->tos->state;
    int end = major == T_EOF;

    for (;;) {
        act = find_shift(major, act);
        if (act >= MIN_REDUCE) {
            int r = act - MIN_REDUCE;
            if (rule_nrhs[r] == 0 && y->tos >= &y->stack[STACK_DEPTH - 1]) {
                stack_overflow(p, y);
                break;
            }
            act = reduce(p, y, r);
        } else if (act <= MAX_SHIFTREDUCE) {
            y->tos++;
            if (y->tos > &y->stack[STACK_DEPTH - 1]) {
                y->tos--;
                stack_overflow(p, y);
            } else {
                if (act > MAX_SHIFT)
                    act += MIN_REDUCE - MIN_SHIFTREDUCE;
                y->tos->state = (unsigned char)act;
                y->tos->major = (unsigned char)major;
                memset(&y->tos->minor, 0, sizeof y->tos->minor);
                y->tos->minor.tok = tok;
            }
            y->errcnt--;
            break;
        } else if (act == ACCEPT_ACTION) {
            y->tos--;
            y->errcnt = -1;
            return;
        } else {
            if (y->errcnt <= 0)
                parse_error(p, "fts5: syntax error near \"%.*s\"", tok.n, tok.p);
            y->errcnt = 3;
            if (end) {
                y->tos = y->stack;
                y->errcnt = -1;
            }
            break;
        }
    }
}

/* 1 if a[0..n) equals b[0..n) ignoring ASCII case. */
static int strncasecmp_ascii(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        int x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
    }
    return 1;
}

int idb_fts_expr_parse(idb_fts *f, const char *q, int icol, idb_fts_expr **out, char *msg, size_t cap)
{
    fx_parse p;
    yy_parser *y = calloc(1, sizeof *y);
    const char *z = q ? q : "";
    fx_tok tok;
    int t;
    idb_fts_expr *e;

    *out = NULL;
    if (msg && cap)
        msg[0] = '\0';
    if (z[0] == '*') { /* fts5SpecialMatch: "*reads", "*id" or an error */
        const char *w = z + 1;
        int n = 0;
        free(y);
        while (w[0] == ' ')
            w++;
        while (w[n] && w[n] != ' ')
            n++;
        if ((n == 5 && strncasecmp_ascii(w, "reads", 5)) || (n == 2 && strncasecmp_ascii(w, "id", 2))) {
            if (msg && cap)
                snprintf(msg, cap, "unsupported: fts5 special queries");
            return IDB_ENOTIMPL;
        }
        if (msg && cap)
            snprintf(msg, cap, "unknown special query: %.*s", n, w);
        return IDB_EARG;
    }
    if (!y)
        return IDB_ENOMEM;
    memset(&p, 0, sizeof p);
    p.f = f;
    p.cfg = idb_fts_cfg(f);
    p.msg = msg;
    p.cap = cap;
    y->tos = y->stack;
    y->errcnt = -1;
    do {
        t = get_token(&p, &z, &tok);
        parser_feed(&p, y, t, tok);
    } while (!p.rc && t != T_EOF);
    free(y);
    if (!p.rc && icol < p.cfg->ncol) {
        fx_colset *cs = colset_new(&p, 1);
        if (cs) {
            cs->n = 1;
            cs->col[0] = icol;
            set_colset(&p, p.expr, cs);
        }
    }
    if (!p.rc && !p.expr)
        parse_error(&p, "fts5: syntax error near \"\"");
    e = p.rc ? NULL : idb_fx_alloc(&p.arena, sizeof *e);
    if (!e) {
        idb_fx_arena_free(p.arena);
        if (!p.rc) {
            if (msg && cap)
                snprintf(msg, cap, "out of memory");
            return IDB_ENOMEM;
        }
        return p.rc;
    }
    e->arena = p.arena;
    e->root = p.expr;
    e->ph = p.ph;
    e->nphrase = p.nphrase;
    e->f = f;
    e->ncol = p.cfg->ncol;
    *out = e;
    return 0;
}

int idb_fts_expr_and(idb_fts_expr **a, idb_fts_expr *b)
{
    idb_fts_expr *x = *a;
    fx_parse p;
    fx_phrase **ph;
    int n;

    if (!x) {
        *a = b;
        return 0;
    }
    if (!b)
        return 0;
    memset(&p, 0, sizeof p);
    p.arena = x->arena;
    n = x->nphrase + b->nphrase;
    x->root = parse_node(&p, FX_AND, x->root, b->root, NULL);
    ph = p.rc ? NULL : alloc(&p, sizeof *ph * (size_t)(n ? n : 1));
    x->arena = p.arena;
    if (!ph) {
        idb_fts_expr_free(b);
        return p.rc ? p.rc : IDB_ENOMEM;
    }
    /* sqlite3Fts5ExprAnd: the second expression's phrases first */
    for (int i = 0; i < b->nphrase; i++)
        ph[i] = b->ph[i];
    for (int i = 0; i < x->nphrase; i++)
        ph[b->nphrase + i] = x->ph[i];
    x->ph = ph;
    x->nphrase = n;
    /* b (and its tree) live in b's arena, which x now owns */
    idb_fx_arena_join(&x->arena, &b->arena);
    return 0;
}
