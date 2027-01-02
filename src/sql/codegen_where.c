/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_where.c
 * @brief The loop nest over a scope's FROM items (codegen.h, spec v2 §23.3): WHERE and inner ON
 *        terms split on AND, the join order, one access path per item, each term tested at the
 *        outermost loop where everything it reads is there, and LEFT JOIN's NULL rows.
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo None
 *
 * Join order: with no LEFT JOIN, greedy, outermost first: the item whose best access path
 * (using constants, outer scopes and the items already placed) ranks highest goes next; ties
 * keep the written order. With a LEFT JOIN, or with the planner off, the written order. A
 * term that reads no FROM item of this scope (constants, parameters, outer columns, an
 * uncorrelated subquery) is tested once before the loops, as SQLite does.
 *
 * A LEFT JOIN item k (SQLite's iLeftJoin):
 *
 *       match = 0; nullrow = 0
 *       <seek>                         -> nomatch when nothing is found
 *   body: ON terms                     -> next
 *       match = 1
 *   after_on: terms of this level, inner levels, the row
 *   next: if nullrow -> done
 *       <step>                         -> body
 *   nomatch: if match -> done
 *       NULL row; match = 1; nullrow = 1; goto after_on
 *   done:
 */
#include <string.h>

#include "sql/codegen.h"

static void add_term(idb_cg *g, idb_cg_where *w, const idb_sql_bx *e, int *cap)
{
    if (w->nterms == *cap) {
        int ncap = *cap ? *cap * 2 : 16;
        const idb_sql_bx **n = idb_cg_alloc(g, sizeof *n * (size_t)ncap);
        if (!n)
            return;
        if (w->nterms)
            memcpy(n, w->terms, sizeof *n * (size_t)w->nterms);
        w->terms = n;
        *cap = ncap;
    }
    w->terms[w->nterms++] = e;
}

/* Conjuncts of e (an AND with a simplified form is that form). */
static void split(idb_cg *g, idb_cg_where *w, const idb_sql_bx *e, int *cap)
{
    if (!e)
        return;
    if (e->kind == IDB_SQL_BX_AND && !e->opaque) {
        if (e->c && e->c != e) {
            split(g, w, e->c, cap);
        } else {
            split(g, w, e->a, cap);
            split(g, w, e->b, cap);
        }
        return;
    }
    add_term(g, w, e, cap);
}

static int is_left(const idb_cg_src *s)
{
    return (s->join & IDB_SQL_JOIN_LEFT) != 0;
}

/* The conjuncts of a LEFT item's ON. */
static int on_terms(idb_cg *g, const idb_cg_src *s, const idb_sql_bx ***out)
{
    idb_cg_where tmp;
    int cap = 0;

    memset(&tmp, 0, sizeof tmp);
    split(g, &tmp, s->on_bx, &cap);
    *out = tmp.terms;
    return tmp.nterms;
}

int idb_cg_where_begin(idb_cg *g, idb_cg_where *w, const idb_sql_bx *where, const idb_sql_bx *const *order_key,
                       int norder, const char *desc, int *ordered)
{
    idb_cg_scope *sc = g->sc;
    int cap = 0, any_left = 0, n = sc->nsrc;
    uint64_t placed = 0;
    const idb_sql_bx **lterm[IDB_CG_MAX_SRC];
    int nlterm[IDB_CG_MAX_SRC];

    memset(w, 0, sizeof *w);
    if (ordered)
        *ordered = 0;
    w->end = idb_cg_label(g);
    split(g, w, where, &cap);
    for (int i = 0; i < n; i++) {
        const idb_cg_src *s = &sc->src[i];
        lterm[i] = NULL;
        nlterm[i] = 0;
        if (is_left(s)) {
            any_left = 1;
            nlterm[i] = on_terms(g, s, &lterm[i]);
        } else {
            split(g, w, s->on_bx, &cap); /* an inner join's ON is a WHERE term */
        }
    }
    if (g->rc)
        return g->rc;
    w->term_level = idb_cg_alloc(g, sizeof *w->term_level * (size_t)(w->nterms + 1));
    if (!w->term_level)
        return g->rc;
    /* the order */
    w->n = n;
    for (int k = 0; k < n; k++) {
        int best = -1, best_rank = -1;
        idb_plan pl, best_pl;
        for (int i = 0; i < n; i++) {
            const idb_cg_src *s = &sc->src[i];
            if (placed & ((uint64_t)1 << i))
                continue;
            if (is_left(s))
                idb_plan_choose(g, s, lterm[i], nlterm[i], placed, &pl);
            else
                idb_plan_choose(g, s, w->terms, w->nterms, placed, &pl);
            if (any_left || (g->flags & IDB_SQL_PLAN_SCAN)) { /* the written order */
                best = i;
                best_pl = pl;
                break;
            }
            int r = idb_plan_rank(&pl);
            if (r > best_rank) {
                best = i;
                best_rank = r;
                best_pl = pl;
            }
        }
        w->order[k] = best;
        w->plan[k] = best_pl;
        placed |= (uint64_t)1 << best;
    }
    if (order_key && norder && n > 0 && ordered)
        *ordered = idb_plan_orders(g, &sc->src[w->order[0]], &w->plan[0], order_key, norder, desc);
    /* where each term is tested: -1 before the loops, else the outermost level that has it all */
    for (int t = 0; t < w->nterms; t++) {
        int ok = 1;
        uint64_t d = idb_cg_deps(g, w->terms[t], &ok), have = 0;
        int lvl = n - 1;
        if (ok && d == 0) {
            /* with a FROM, a term that holds a subquery is tested in the outermost loop, not before
             * it (SQLite's exprIsDeterministic fails on a subquery): a loop that never runs never
             * evaluates it (an uncorrelated one still runs at most once, OP_Once) */
            lvl = n > 0 && idb_cg_any_subquery((idb_sql_bx *const *)&w->terms[t], 1) ? 0 : -1;
        } else if (ok) {
            for (int k = 0; k < n; k++) {
                have |= (uint64_t)1 << w->order[k];
                if (!(d & ~have)) {
                    lvl = k;
                    break;
                }
            }
        }
        w->term_level[t] = lvl;
    }
    for (int t = 0; t < w->nterms; t++) {
        if (w->term_level[t] < 0)
            idb_cg_if_false(g, w->terms[t], w->end, 1);
    }
    /* the loops */
    for (int k = 0; k < n && !g->rc; k++) {
        const idb_cg_src *s = &sc->src[w->order[k]];
        int left = is_left(s);
        w->done[k] = idb_cg_label(g);
        idb_plan_describe(g, s, &w->plan[k], NULL, g->depth);
        if (left) {
            w->match[k] = idb_cg_reg(g, 1);
            w->nullrow[k] = idb_cg_reg(g, 1);
            w->nomatch[k] = idb_cg_label(g);
            w->after_on[k] = idb_cg_label(g);
            idb_cg_op(g, IDB_OP_Integer, 0, w->match[k], 0);
            idb_cg_op(g, IDB_OP_Integer, 0, w->nullrow[k], 0);
        }
        idb_plan_begin(g, s, &w->plan[k], left ? w->nomatch[k] : w->done[k], &w->next[k], &w->body[k]);
        if (left) {
            for (int t = 0; t < nlterm[w->order[k]]; t++)
                idb_cg_if_false(g, lterm[w->order[k]][t], w->next[k], 1);
            idb_cg_op(g, IDB_OP_Integer, 1, w->match[k], 0);
            idb_cg_here(g, w->after_on[k]);
        }
        for (int t = 0; t < w->nterms; t++) {
            if (w->term_level[t] == k)
                idb_cg_if_false(g, w->terms[t], w->next[k], 1);
        }
    }
    w->skip = n ? w->next[n - 1] : idb_cg_label(g);
    return g->rc;
}

void idb_cg_where_end(idb_cg *g, idb_cg_where *w)
{
    idb_cg_scope *sc = g->sc;

    if (!w->n)
        idb_cg_here(g, w->skip);
    for (int k = w->n - 1; k >= 0 && !g->rc; k--) {
        const idb_cg_src *s = &sc->src[w->order[k]];
        if (!is_left(s)) {
            idb_plan_end(g, s, &w->plan[k], w->next[k], w->body[k]);
            idb_cg_here(g, w->done[k]);
            continue;
        }
        int step = idb_cg_label(g);
        idb_cg_here(g, w->next[k]);
        idb_cg_op(g, IDB_OP_If, w->nullrow[k], w->done[k], 0);
        idb_plan_end(g, s, &w->plan[k], step, w->body[k]);
        idb_cg_here(g, w->nomatch[k]);
        idb_cg_op(g, IDB_OP_If, w->match[k], w->done[k], 0);
        if (s->kind == IDB_CG_SRC_ROWS)
            idb_cg_op(g, IDB_OP_Null, 0, s->reg, s->reg + (s->ncols ? s->ncols - 1 : 0));
        else
            idb_cg_op(g, IDB_OP_NullRow, s->cur, 0, 0);
        idb_cg_op(g, IDB_OP_Integer, 1, w->match[k], 0);
        idb_cg_op(g, IDB_OP_Integer, 1, w->nullrow[k], 0);
        idb_cg_op(g, IDB_OP_Goto, 0, w->after_on[k], 0);
        idb_cg_here(g, w->done[k]);
    }
    idb_cg_here(g, w->end);
}
