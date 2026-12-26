/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_expr.c
 * @brief MATCH evaluation (fts.h): the rows a query matches, in rowid order, and each phrase's
 *        positions in the current row; also the arena parse objects live in.
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo Posting lists are read whole when a query starts; a seekable reader over f%post would
 *       bound the memory of a query on a very common term.
 *
 * This is FTS5's iterator machinery (fts5_expr.c) step for step, not a set evaluation: FTS5
 * decides which phrase instances bm25 sees by where each node's iterator stands when the root
 * reaches a row (a phrase counts only if its node stands on that row; an AND that fails zeroes
 * its phrases' lists; OR prefers a matching child; NOT leaves its right side on a later row), and
 * NEAR keeps the positions its greedy scan picks. Porting the steps keeps those choices. The
 * NextFrom of an iterator always moves at least one row first, as FTS5's does.
 *
 * Prefix terms merge the lists of every term with the prefix; rows whose filtered list is empty
 * are dropped for them only (prefixIterSetupCb), as in FTS5. A column filter with no columns
 * (-c0: on a one-column table) leaves the term's iterator at EOF from the start
 * (fts5IterSetOutputs_ZeroColset), which decides what a NOT around it leaves visible.
 */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "fts/fts_expr_int.h"

int idb_fts_scan_term(idb_fts *f, const char *term, int nterm, int prefix,
                      int (*cb)(void *ctx, int64_t rowid, const int64_t *pos, int npos), void *ctx);

/* ---- arena ---- */

struct fx_arena {
    fx_arena *next;
    size_t used, cap;
    max_align_t data[];
};

void *idb_fx_alloc(fx_arena **a, size_t n)
{
    size_t need = (n + sizeof(max_align_t) - 1) / sizeof(max_align_t) * sizeof(max_align_t);
    fx_arena *c = *a;
    void *p;

    if (!need)
        need = sizeof(max_align_t);
    if (!c || c->cap - c->used < need) {
        size_t cap = need > 4000 ? need : 4000;
        c = malloc(sizeof *c + cap);
        if (!c)
            return NULL;
        c->next = *a;
        c->used = 0;
        c->cap = cap;
        *a = c;
    }
    p = (char *)c->data + c->used;
    c->used += need;
    memset(p, 0, n);
    return p;
}

void idb_fx_arena_free(fx_arena *a)
{
    while (a) {
        fx_arena *n = a->next;
        free(a);
        a = n;
    }
}

void idb_fx_arena_join(fx_arena **to, fx_arena **from)
{
    fx_arena *last = *from;

    if (!last)
        return;
    while (last->next)
        last = last->next;
    last->next = *to;
    *to = *from;
    *from = NULL;
}

/* ---- term iterators ---- */

typedef struct {
    int64_t rowid;
    size_t first;    /* index into the position pool */
    int n;
} raw_row;

typedef struct {
    const fx_colset *cs;
    int prefix;
    raw_row *rows;
    int nrows, caprows;
    int64_t *pos;
    size_t npos, cappos;
    int oom;
} collect;

static int in_colset(const fx_colset *cs, int col)
{
    for (int i = 0; i < cs->n; i++) {
        if (cs->col[i] == col)
            return 1;
    }
    return 0;
}

static int collect_row(void *ctx, int64_t rowid, const int64_t *pos, int npos)
{
    collect *c = ctx;
    size_t start = c->npos;

    for (int i = 0; i < npos; i++) {
        if (c->cs && !in_colset(c->cs, IDB_FTS_POS_COL(pos[i])))
            continue;
        if (c->npos == c->cappos) {
            size_t cap = c->cappos ? c->cappos * 2 : 64;
            int64_t *p = realloc(c->pos, sizeof *p * cap);
            if (!p)
                return IDB_ENOMEM;
            c->pos = p;
            c->cappos = cap;
        }
        c->pos[c->npos++] = pos[i];
    }
    if (c->prefix && c->npos == start)
        return 0; /* prefixIterSetupCb: nData > 0 only */
    if (c->nrows == c->caprows) {
        int cap = c->caprows ? c->caprows * 2 : 32;
        raw_row *r = realloc(c->rows, sizeof *r * (size_t)cap);
        if (!r)
            return IDB_ENOMEM;
        c->rows = r;
        c->caprows = cap;
    }
    c->rows[c->nrows++] = (raw_row){rowid, start, (int)(c->npos - start)};
    return 0;
}

static int cmp_raw(const void *a, const void *b)
{
    const raw_row *x = a, *y = b;

    if (x->rowid != y->rowid)
        return x->rowid < y->rowid ? -1 : 1;
    return x->first < y->first ? -1 : x->first > y->first;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;

    return (x > y) - (x < y);
}

static void iter_free(fx_iter *it)
{
    if (!it)
        return;
    free(it->rowid);
    free(it->off);
    free(it->pos);
    free(it);
}

static void iter_set(fx_iter *it)
{
    int k = it->k;

    if (k < 0 || k >= it->n) {
        it->eof = 1;
        it->data = NULL;
        it->ndata = 0;
        return;
    }
    it->eof = 0;
    it->cur = it->rowid[k];
    it->data = it->pos + it->off[k];
    it->ndata = (int)(it->off[k + 1] - it->off[k]);
}

/* sqlite3Fts5IndexQuery: every row of term (or of every term with the prefix), columns
 * filtered by cs. */
static int iter_open(idb_fts *f, const fx_term *t, int desc, const fx_colset *cs, fx_iter **out)
{
    collect c = {0};
    fx_iter *it = calloc(1, sizeof *it);
    int rc;

    *out = NULL;
    if (!it)
        return IDB_ENOMEM;
    c.cs = cs;
    c.prefix = t->prefix;
    /* fts5IterSetOutputs_ZeroColset: a filter with no columns is at EOF from the start */
    rc = cs && cs->n == 0 ? 0 : idb_fts_scan_term(f, t->z, t->n, t->prefix, collect_row, &c);
    if (rc)
        goto fail;
    if (t->prefix && c.nrows > 1)
        qsort(c.rows, (size_t)c.nrows, sizeof *c.rows, cmp_raw);
    it->rowid = malloc(sizeof *it->rowid * (size_t)(c.nrows + 1));
    it->off = malloc(sizeof *it->off * (size_t)(c.nrows + 1));
    it->pos = malloc(sizeof *it->pos * (c.npos + 1));
    if (!it->rowid || !it->off || !it->pos) {
        rc = IDB_ENOMEM;
        goto fail;
    }
    size_t np = 0;
    int nr = 0;
    for (int i = 0; i < c.nrows;) {
        int j = i;
        size_t start = np;
        while (j < c.nrows && c.rows[j].rowid == c.rows[i].rowid) {
            if (c.rows[j].n) /* c.pos is NULL when every row's filtered list is empty */
                memcpy(it->pos + np, c.pos + c.rows[j].first, sizeof *it->pos * (size_t)c.rows[j].n);
            np += (size_t)c.rows[j].n;
            j++;
        }
        if (j - i > 1) { /* a prefix: merge the terms' lists (distinct positions) */
            qsort(it->pos + start, np - start, sizeof *it->pos, cmp_i64);
            size_t w = start;
            for (size_t q = start; q < np; q++) {
                if (w == start || it->pos[w - 1] != it->pos[q])
                    it->pos[w++] = it->pos[q];
            }
            np = w;
        }
        it->rowid[nr] = c.rows[i].rowid;
        it->off[nr] = start;
        nr++;
        i = j;
    }
    it->off[nr] = np;
    it->n = nr;
    it->desc = desc;
    it->k = desc ? nr - 1 : 0;
    iter_set(it);
    free(c.rows);
    free(c.pos);
    *out = it;
    return 0;
fail:
    free(c.rows);
    free(c.pos);
    iter_free(it);
    return rc;
}

static void iter_next(fx_iter *it)
{
    it->k += it->desc ? -1 : 1;
    iter_set(it);
}

/* fts5MultiIterNextFrom: step at least once, then until at or past from. */
static void iter_next_from(fx_iter *it, int64_t from)
{
    do {
        iter_next(it);
    } while (!it->eof && (it->desc ? it->cur > from : it->cur < from));
}

/* ---- releasing ---- */

static void release_near(fx_near *near)
{
    for (int i = 0; near && i < near->nphrase; i++) {
        fx_phrase *ph = near->ph[i];
        for (int j = 0; j < ph->nterm; j++) {
            iter_free(ph->terms[j].it);
            ph->terms[j].it = NULL;
        }
        free(ph->own);
        ph->own = NULL;
        ph->cap = 0;
        ph->pl = NULL;
        ph->npl = 0;
    }
}

void idb_fx_release(fx_node *n)
{
    if (!n)
        return;
    if (n->near)
        release_near(n->near);
    for (int i = 0; i < n->nchild; i++)
        idb_fx_release(n->child[i]);
}

void idb_fts_expr_free(idb_fts_expr *e)
{
    if (!e)
        return;
    idb_fx_release(e->root);
    idb_fx_arena_free(e->arena); /* e lives in it */
}

int idb_fts_expr_nphrase(const idb_fts_expr *e)
{
    return e ? e->nphrase : 0;
}

/* ---- position lists ---- */

typedef struct {
    const int64_t *a;
    int n, i;
    int eof;
    int64_t pos;
} rd;

static void rd_init(rd *r, const int64_t *a, int n)
{
    r->a = a;
    r->n = n;
    r->i = 0;
    r->eof = n == 0;
    r->pos = n ? a[0] : 0;
}

/* sqlite3Fts5PoslistReaderNext: 1 at the end */
static int rd_next(rd *r)
{
    if (++r->i >= r->n) {
        r->eof = 1;
        return 1;
    }
    r->pos = r->a[r->i];
    return 0;
}

static int ph_reserve(fx_phrase *ph, int n)
{
    if (n <= ph->cap)
        return 0;
    int cap = ph->cap ? ph->cap : 8;
    while (cap < n)
        cap *= 2;
    int64_t *p = realloc(ph->own, sizeof *p * (size_t)cap);
    if (!p)
        return IDB_ENOMEM;
    ph->own = p;
    ph->cap = cap;
    return 0;
}

static int ph_append(fx_phrase *ph, int64_t pos)
{
    if (ph_reserve(ph, ph->npl + 1))
        return IDB_ENOMEM;
    ph->own[ph->npl++] = pos;
    ph->pl = ph->own;
    return 0;
}

static void ph_zero(fx_phrase *ph)
{
    ph->pl = ph->own;
    ph->npl = 0;
}

/* fts5ExprPhraseIsMatch */
static int phrase_is_match(fx_phrase *ph, int *match)
{
    rd stat[4], *it = stat;
    int first = ph->terms[0].first, rc = 0;

    ph_zero(ph);
    if (ph->nterm > 4) {
        it = malloc(sizeof *it * (size_t)ph->nterm);
        if (!it)
            return IDB_ENOMEM;
    }
    for (int i = 0; i < ph->nterm; i++) {
        rd_init(&it[i], ph->terms[i].it->data, ph->terms[i].it->ndata);
        if (it[i].eof)
            goto out;
    }
    for (;;) {
        int64_t pos = it[0].pos;
        int ok;
        do {
            ok = 1;
            for (int i = 0; i < ph->nterm; i++) {
                rd *p = &it[i];
                int64_t adj = pos + i;
                if (p->pos != adj) {
                    ok = 0;
                    while (p->pos < adj) {
                        if (rd_next(p))
                            goto out;
                    }
                    if (p->pos > adj)
                        pos = p->pos - i;
                }
            }
        } while (!ok);
        if (!first || IDB_FTS_POS_OFF(pos) == 0) {
            rc = ph_append(ph, pos);
            if (rc)
                goto out;
        }
        for (int i = 0; i < ph->nterm; i++) {
            if (rd_next(&it[i]))
                goto out;
        }
    }
out:
    *match = ph->npl > 0;
    if (it != stat)
        free(it);
    return rc;
}

#define LOOKAHEAD_EOF (((int64_t)1) << 62)

typedef struct {
    const int64_t *a;
    int n, i;
    int64_t pos, look;
} la_rd;

static int la_next(la_rd *r)
{
    r->pos = r->look;
    r->look = r->i < r->n ? r->a[r->i++] : LOOKAHEAD_EOF;
    return r->pos == LOOKAHEAD_EOF;
}

static int la_init(la_rd *r, const int64_t *a, int n)
{
    memset(r, 0, sizeof *r);
    r->a = a;
    r->n = n;
    la_next(r);
    return la_next(r);
}

/* fts5ExprNearIsMatch: keep only the entries that take part in a match (a copy is read, the
 * phrase lists are rewritten). */
static int near_is_match(int *prc, fx_near *near)
{
    int np = near->nphrase, match = 0;
    la_rd *r = calloc((size_t)np, sizeof *r);
    int64_t **copy = calloc((size_t)np, sizeof *copy);

    if (!r || !copy) {
        free(r);
        free(copy);
        *prc = IDB_ENOMEM;
        return 0;
    }
    for (int i = 0; i < np; i++) {
        fx_phrase *ph = near->ph[i];
        copy[i] = malloc(sizeof **copy * (size_t)(ph->npl + 1));
        if (!copy[i]) {
            *prc = IDB_ENOMEM;
            goto out;
        }
        memcpy(copy[i], ph->pl, sizeof **copy * (size_t)ph->npl);
        la_init(&r[i], copy[i], ph->npl);
        ph_zero(ph);
    }
    for (;;) {
        int adv = 0, ok;
        int64_t lo, hi = r[0].pos;
        do {
            ok = 1;
            for (int i = 0; i < np; i++) {
                la_rd *p = &r[i];
                lo = hi - near->ph[i]->nterm - near->nnear;
                if (p->pos < lo || p->pos > hi) {
                    ok = 0;
                    while (p->pos < lo) {
                        if (la_next(p))
                            goto out;
                    }
                    if (p->pos > hi)
                        hi = p->pos;
                }
            }
        } while (!ok);
        for (int i = 0; i < np; i++) {
            fx_phrase *ph = near->ph[i];
            int64_t pos = r[i].pos;
            if (ph->npl == 0 || pos != ph->pl[ph->npl - 1]) {
                if (ph_append(ph, pos)) {
                    *prc = IDB_ENOMEM;
                    goto out;
                }
            }
        }
        lo = r[0].look;
        for (int i = 0; i < np; i++) {
            if (r[i].look < lo) {
                lo = r[i].look;
                adv = i;
            }
        }
        if (la_next(&r[adv]))
            goto out;
    }
out:
    match = near->ph[0]->npl > 0;
    for (int i = 0; i < np; i++)
        free(copy[i]);
    free(copy);
    free(r);
    return match;
}

/* fts5ExprNearTest (detail=full) */
static int near_test(int *prc, fx_node *n)
{
    fx_near *near = n->near;
    int i;

    for (i = 0; *prc == 0 && i < near->nphrase; i++) {
        fx_phrase *ph = near->ph[i];
        if (ph->nterm > 1 || near->colset || ph->terms[0].first) {
            int match = 0;
            *prc = phrase_is_match(ph, &match);
            if (!match)
                break;
        } else {
            fx_iter *it = ph->terms[0].it;
            ph_zero(ph);
            if (ph_reserve(ph, it->ndata)) {
                *prc = IDB_ENOMEM;
                break;
            }
            memcpy(ph->own, it->data, sizeof *ph->own * (size_t)it->ndata);
            ph->pl = ph->own;
            ph->npl = it->ndata;
        }
    }
    if (*prc)
        return 0;
    return i == near->nphrase && (i == 1 || near_is_match(prc, near));
}

/* ---- nodes ---- */

static int rowid_cmp(const idb_fts_expr *e, int64_t a, int64_t b)
{
    if (!e->desc)
        return a < b ? -1 : a > b;
    return a > b ? -1 : a < b;
}

static void set_eof(fx_node *n)
{
    n->eof = 1;
    n->nomatch = 0;
    for (int i = 0; i < n->nchild; i++)
        set_eof(n->child[i]);
}

static void zero_poslist(fx_node *n)
{
    if (n->type == FX_STRING || n->type == FX_TERM) {
        for (int i = 0; i < n->near->nphrase; i++)
            n->near->ph[i]->npl = 0;
    } else {
        for (int i = 0; i < n->nchild; i++)
            zero_poslist(n->child[i]);
    }
}

static int node_compare(const idb_fts_expr *e, const fx_node *a, const fx_node *b)
{
    if (b->eof)
        return -1;
    if (a->eof)
        return 1;
    return rowid_cmp(e, a->rowid, b->rowid);
}

static int node_next(idb_fts_expr *e, fx_node *n, int from_valid, int64_t from);

/* fts5ExprAdvanceto */
static int advance_to(fx_iter *it, int desc, int64_t *last, int *eof)
{
    int64_t r = it->cur;

    if ((!desc && *last > r) || (desc && *last < r)) {
        iter_next_from(it, *last);
        if (it->eof) {
            *eof = 1;
            return 1;
        }
        r = it->cur;
    }
    *last = r;
    return 0;
}

static int test_string(idb_fts_expr *e, fx_node *n)
{
    fx_near *near = n->near;
    int64_t last = near->ph[0]->terms[0].it->cur;
    int ok, rc = 0;

    do {
        ok = 1;
        for (int i = 0; i < near->nphrase; i++) {
            fx_phrase *ph = near->ph[i];
            for (int j = 0; j < ph->nterm; j++) {
                fx_iter *it = ph->terms[j].it;
                if (it->cur == last)
                    continue;
                ok = 0;
                if (advance_to(it, e->desc, &last, &n->eof))
                    return 0;
            }
        }
    } while (!ok);
    n->rowid = last;
    n->nomatch = !near_test(&rc, n) && rc == 0;
    return rc;
}

static int next_string(idb_fts_expr *e, fx_node *n, int from_valid, int64_t from)
{
    fx_iter *it = n->near->ph[0]->terms[0].it;

    n->nomatch = 0;
    if (from_valid)
        iter_next_from(it, from);
    else
        iter_next(it);
    n->eof = it->eof;
    return n->eof ? 0 : test_string(e, n);
}

static void test_term(fx_node *n)
{
    fx_phrase *ph = n->near->ph[0];
    fx_iter *it = ph->terms[0].it;

    ph->pl = it->data;
    ph->npl = it->ndata;
    n->rowid = it->cur;
    n->nomatch = ph->npl == 0;
}

static int next_term(fx_node *n, int from_valid, int64_t from)
{
    fx_iter *it = n->near->ph[0]->terms[0].it;

    if (from_valid)
        iter_next_from(it, from);
    else
        iter_next(it);
    if (!it->eof) {
        test_term(n);
    } else {
        n->eof = 1;
        n->nomatch = 0;
    }
    return 0;
}

static void test_or(idb_fts_expr *e, fx_node *n)
{
    fx_node *next = n->child[0];

    for (int i = 1; i < n->nchild; i++) {
        fx_node *c = n->child[i];
        int cmp = node_compare(e, next, c);
        if (cmp > 0 || (cmp == 0 && !c->nomatch))
            next = c;
    }
    n->rowid = next->rowid;
    n->eof = next->eof;
    n->nomatch = next->nomatch;
}

static int next_or(idb_fts_expr *e, fx_node *n, int from_valid, int64_t from)
{
    int64_t last = n->rowid;

    for (int i = 0; i < n->nchild; i++) {
        fx_node *c = n->child[i];
        if (!c->eof && (c->rowid == last || (from_valid && rowid_cmp(e, c->rowid, from) < 0))) {
            int rc = node_next(e, c, from_valid, from);
            if (rc) {
                n->nomatch = 0;
                return rc;
            }
        }
    }
    test_or(e, n);
    return 0;
}

static int test_and(idb_fts_expr *e, fx_node *n)
{
    int64_t last = n->rowid;
    int ok;

    do {
        n->nomatch = 0;
        ok = 1;
        for (int i = 0; i < n->nchild; i++) {
            fx_node *c = n->child[i];
            if (rowid_cmp(e, last, c->rowid) > 0) {
                int rc = node_next(e, c, 1, last);
                if (rc) {
                    n->nomatch = 0;
                    return rc;
                }
            }
            if (c->eof) {
                set_eof(n);
                ok = 1;
                break;
            } else if (last != c->rowid) {
                ok = 0;
                last = c->rowid;
            }
            if (c->nomatch)
                n->nomatch = 1;
        }
    } while (!ok);
    if (n->nomatch && n != e->root)
        zero_poslist(n);
    n->rowid = last;
    return 0;
}

static int next_and(idb_fts_expr *e, fx_node *n, int from_valid, int64_t from)
{
    int rc = node_next(e, n->child[0], from_valid, from);

    if (rc == 0)
        rc = test_and(e, n);
    else
        n->nomatch = 0;
    return rc;
}

static int test_not(idb_fts_expr *e, fx_node *n)
{
    fx_node *a = n->child[0], *b = n->child[1];
    int rc = 0;

    while (rc == 0 && !a->eof) {
        int cmp = node_compare(e, a, b);
        if (cmp > 0) {
            rc = node_next(e, b, 1, a->rowid);
            cmp = node_compare(e, a, b);
        }
        if (cmp || b->nomatch)
            break;
        rc = node_next(e, a, 0, 0);
    }
    n->eof = a->eof;
    n->nomatch = a->nomatch;
    n->rowid = a->rowid;
    if (a->eof)
        zero_poslist(b);
    return rc;
}

static int next_not(idb_fts_expr *e, fx_node *n, int from_valid, int64_t from)
{
    int rc = node_next(e, n->child[0], from_valid, from);

    if (rc == 0)
        rc = test_not(e, n);
    if (rc)
        n->nomatch = 0;
    return rc;
}

/* fts5ExprNodeNext: the node's xNext */
static int node_next(idb_fts_expr *e, fx_node *n, int from_valid, int64_t from)
{
    switch (n->type) {
    case FX_STRING: return next_string(e, n, from_valid, from);
    case FX_TERM: return next_term(n, from_valid, from);
    case FX_AND: return next_and(e, n, from_valid, from);
    case FX_OR: return next_or(e, n, from_valid, from);
    case FX_NOT: return next_not(e, n, from_valid, from);
    default: return 0; /* an EOF node is never stepped (FTS5 has no xNext for it) */
    }
}

static int node_test(idb_fts_expr *e, fx_node *n)
{
    if (n->eof)
        return 0;
    switch (n->type) {
    case FX_STRING: return test_string(e, n);
    case FX_TERM: test_term(n); return 0;
    case FX_AND: return test_and(e, n);
    case FX_OR: test_or(e, n); return 0;
    default: return test_not(e, n);
    }
}

/* fts5ExprNearInitAll */
static int near_init(idb_fts_expr *e, fx_node *n)
{
    fx_near *near = n->near;

    for (int i = 0; i < near->nphrase; i++) {
        fx_phrase *ph = near->ph[i];
        if (ph->nterm == 0) {
            n->eof = 1;
            return 0;
        }
        for (int j = 0; j < ph->nterm; j++) {
            fx_term *t = &ph->terms[j];
            int rc;
            iter_free(t->it);
            t->it = NULL;
            rc = iter_open(e->f, t, e->desc, near->colset, &t->it);
            if (rc)
                return rc;
            if (t->it->eof) {
                n->eof = 1;
                return 0;
            }
        }
    }
    n->eof = 0;
    return 0;
}

static int node_first(idb_fts_expr *e, fx_node *n)
{
    int rc = 0;

    n->eof = 0;
    n->nomatch = 0;
    if (n->type == FX_STRING || n->type == FX_TERM) {
        rc = near_init(e, n);
    } else if (!n->has_next) {
        n->eof = 1;
    } else {
        int neof = 0;
        for (int i = 0; i < n->nchild && rc == 0; i++) {
            rc = node_first(e, n->child[i]);
            neof += n->child[i]->eof;
        }
        n->rowid = n->child[0]->rowid;
        if (n->type == FX_AND) {
            if (neof > 0)
                set_eof(n);
        } else if (n->type == FX_OR) {
            if (n->nchild == neof)
                set_eof(n);
        } else {
            n->eof = n->child[0]->eof;
        }
    }
    if (rc == 0)
        rc = node_test(e, n);
    return rc;
}

int idb_fts_expr_first(idb_fts_expr *e, idb_fts *f, int desc, int64_t first, int64_t last)
{
    fx_node *root = e->root;
    int rc;

    e->f = f;
    e->desc = desc;
    rc = node_first(e, root);
    if (rc == 0 && !root->eof && rowid_cmp(e, root->rowid, first) < 0)
        rc = node_next(e, root, 1, first);
    while (root->nomatch && rc == 0)
        rc = node_next(e, root, 0, 0);
    if (rowid_cmp(e, root->rowid, last) > 0)
        root->eof = 1;
    e->last = last;
    return rc;
}

int idb_fts_expr_next(idb_fts_expr *e)
{
    fx_node *root = e->root;
    int rc;

    do {
        rc = node_next(e, root, 0, 0);
    } while (root->nomatch && rc == 0);
    if (rowid_cmp(e, root->rowid, e->last) > 0)
        root->eof = 1;
    return rc;
}

int idb_fts_expr_eof(const idb_fts_expr *e)
{
    return e->root->eof;
}

int64_t idb_fts_expr_rowid(const idb_fts_expr *e)
{
    return e->root->rowid;
}

int idb_fts_expr_poslist(const idb_fts_expr *e, int i, const int64_t **pos)
{
    const fx_phrase *ph = e->ph[i];
    const fx_node *n = ph->node;

    if (n && !n->eof && n->rowid == e->root->rowid) {
        *pos = ph->pl;
        return ph->npl;
    }
    *pos = NULL;
    return 0;
}
