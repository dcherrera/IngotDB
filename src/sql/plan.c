/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file plan.c
 * @brief Access paths (spec v2 §23.3, codegen.h): for one FROM item, the WHERE / ON terms split
 *        on AND, classified, and ranked rowid = > unique index all = > index with the longest =
 *        prefix then one range > rowid range > full scan (ties: the index made first); the
 *        loop that path opens (forward, or reverse for an ORDER BY ... DESC the index gives);
 *        and whether that order satisfies an ORDER BY.
 *
 * @status Complete for Phase 15.
 * @issues None
 * @todo IN (...) as an access path (it is tested in the loop body today).
 *
 * A term is usable for item s when one side is a column of s and the other side reads only
 * constants, parameters, outer scopes and the FROM items already open in outer loops (no
 * non-deterministic calls, no aggregates), and the comparison's affinity is the column's (or
 * both are numeric, or neither converts): then the key, given that affinity, orders in the
 * index exactly as the comparison does. Seeks are conservative (vdbe_cursor.c) and the loop
 * body still tests every term, so the plan changes speed, and which seek key expressions run
 * before the first row (as in SQLite), never which rows match.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

typedef struct {
    int col;                /* declared column, or -1 the rowid */
    int op;                 /* IDB_SQL_CMP_EQ / LT / LE / GT / GE */
    const idb_sql_bx *val;
    int aff;                /* the comparison's affinity */
} term;

#define MAX_TERMS 64

typedef struct {
    idb_cg *g;
    const idb_cg_src *s;
    uint64_t avail;
    term t[MAX_TERMS];
    int n;
} terms;

static int flip(int op)
{
    switch (op) {
    case IDB_SQL_CMP_LT: return IDB_SQL_CMP_GT;
    case IDB_SQL_CMP_LE: return IDB_SQL_CMP_GE;
    case IDB_SQL_CMP_GT: return IDB_SQL_CMP_LT;
    case IDB_SQL_CMP_GE: return IDB_SQL_CMP_LE;
    default: return op;
    }
}

/* The column of s a bound node reads directly, or -2 (-1 = the rowid; the IPK is the rowid). */
static int column_of(const idb_cg_src *s, const idb_sql_bx *e)
{
    if (!e || e->kind != IDB_SQL_BX_COLUMN || e->opaque || e->cur != s->cur || e->index >= IDB_CG_ALIAS_SLOT)
        return -2;
    if (e->index == IDB_CG_ROWID_SLOT || e->index == s->ti->ipk)
        return -1;
    return e->index >= 0 && e->index < s->ti->ncols ? e->index : -2;
}

static int col_aff(const idb_cg_src *s, int col)
{
    return col < 0 ? IDB_SQL_AFF_INTEGER : s->ti->cols[col].aff;
}

/* The comparison orders like the column's stored keys (see the file comment). A comparison that
 * converts nothing (BLOB: two TEXT columns, say) compares the stored values as the index orders
 * them, whatever the column's affinity. */
static int aff_ok(int col_aff, int cmp_aff)
{
    if (cmp_aff == col_aff)
        return 1;
    if (idb_sql_aff_is_numeric(col_aff) && idb_sql_aff_is_numeric(cmp_aff))
        return 1;
    return cmp_aff <= IDB_SQL_AFF_BLOB;
}

static void add(terms *ts, int col, int op, const idb_sql_bx *val, int aff)
{
    int ok = 1;
    uint64_t d;

    if (ts->n >= MAX_TERMS || !aff_ok(col_aff(ts->s, col), aff))
        return;
    d = idb_cg_deps(ts->g, val, &ok);
    if (!ok || (d & ~ts->avail))
        return;
    ts->t[ts->n++] = (term){col, op, val, aff};
}

static void collect(terms *ts, const idb_sql_bx *e)
{
    int c;

    if (!e || e->opaque)
        return;
    if (e->kind == IDB_SQL_BX_AND) {
        if (e->c && e->c != e) {
            collect(ts, e->c);
        } else {
            collect(ts, e->a);
            collect(ts, e->b);
        }
        return;
    }
    if (e->kind == IDB_SQL_BX_COMPARE && !e->nulleq && e->sub != IDB_SQL_CMP_NE) {
        if ((c = column_of(ts->s, e->a)) >= -1)
            add(ts, c, e->sub, e->b, e->cmp_aff);
        else if ((c = column_of(ts->s, e->b)) >= -1)
            add(ts, c, flip(e->sub), e->a, e->cmp_aff);
        return;
    }
    if (e->kind == IDB_SQL_BX_BETWEEN && (c = column_of(ts->s, e->a)) >= -1) {
        add(ts, c, IDB_SQL_CMP_GE, e->b, e->cmp_aff);
        add(ts, c, IDB_SQL_CMP_LE, e->c, e->cmp_aff2);
    }
}

static const term *find(const terms *ts, int col, int eq)
{
    for (int i = 0; i < ts->n; i++) {
        if (ts->t[i].col == col && (ts->t[i].op == IDB_SQL_CMP_EQ) == eq)
            return &ts->t[i];
    }
    return NULL;
}

/* The range bounds on col: lo (>, >=) and hi (<, <=). */
static void range_of(const terms *ts, int col, const term **lo, const term **hi)
{
    *lo = *hi = NULL;
    for (int i = 0; i < ts->n; i++) {
        const term *t = &ts->t[i];
        if (t->col != col)
            continue;
        if ((t->op == IDB_SQL_CMP_GT || t->op == IDB_SQL_CMP_GE) && !*lo)
            *lo = t;
        if ((t->op == IDB_SQL_CMP_LT || t->op == IDB_SQL_CMP_LE) && !*hi)
            *hi = t;
    }
}

static int idx_col(const idb_sql_idxinfo *ix, int k)
{
    return ix->scols[k] == 0 ? -1 : ix->scols[k] - 1;
}

void idb_plan_choose(idb_cg *g, const idb_cg_src *s, const idb_sql_bx *const *conj, int nterm, uint64_t avail,
                     idb_plan *pl)
{
    terms *ts;
    const term *lo, *hi, *x;
    int best = -1, best_eq = -1, best_range = 0, best_unique_all = 0;

    if (s->kind == IDB_CG_SRC_TABLE && s->ti->fts) {
        idb_plan_fts_choose(g, s, conj, nterm, avail, pl);
        return;
    }
    memset(pl, 0, sizeof *pl);
    pl->kind = s->kind == IDB_CG_SRC_ROWS ? IDB_PLAN_ROWS : IDB_PLAN_SCAN;
    if (!nterm || (g->flags & IDB_SQL_PLAN_SCAN) || s->kind != IDB_CG_SRC_TABLE)
        return;
    ts = malloc(sizeof *ts);
    if (!ts) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return;
    }
    ts->g = g;
    ts->s = s;
    ts->avail = avail;
    ts->n = 0;
    for (int i = 0; i < nterm; i++)
        collect(ts, conj[i]);
    if ((x = find(ts, -1, 1)) != NULL) {
        pl->kind = IDB_PLAN_ROWID_EQ;
        pl->eq[0] = x->val;
        free(ts);
        return;
    }
    for (int i = 0; i < s->ti->nidx; i++) {
        const idb_sql_idxinfo *ix = &s->ti->idx[i];
        int neq = 0, range = 0, unique_all;
        while (neq < ix->ncols && find(ts, idx_col(ix, neq), 1))
            neq++;
        if (neq < ix->ncols) {
            range_of(ts, idx_col(ix, neq), &lo, &hi);
            range = lo || hi;
        }
        unique_all = ix->unique && neq == ix->ncols;
        if (!neq && !range)
            continue;
        if (best < 0 || (unique_all && !best_unique_all) ||
            (unique_all == best_unique_all && (neq > best_eq || (neq == best_eq && range > best_range)))) {
            best = i;
            best_eq = neq;
            best_range = range;
            best_unique_all = unique_all;
        }
    }
    if (best >= 0) {
        const idb_sql_idxinfo *ix = &s->ti->idx[best];
        pl->kind = IDB_PLAN_INDEX;
        pl->index = ix;
        pl->neq = best_eq;
        for (int k = 0; k < best_eq; k++) {
            x = find(ts, idx_col(ix, k), 1);
            pl->eq[k] = x->val;
            pl->key_aff[k] = x->aff;
        }
        if (best_range) {
            range_of(ts, idx_col(ix, best_eq), &lo, &hi);
            if (lo)
                pl->lo = lo->val, pl->lo_aff = lo->aff, pl->range |= 1;
            if (hi)
                pl->hi = hi->val, pl->hi_aff = hi->aff, pl->range |= 2, pl->hi_incl = hi->op == IDB_SQL_CMP_LE;
        }
        free(ts);
        return;
    }
    range_of(ts, -1, &lo, &hi);
    if (lo || hi) {
        pl->kind = IDB_PLAN_ROWID_RANGE;
        if (lo)
            pl->lo = lo->val, pl->lo_aff = IDB_SQL_AFF_INTEGER, pl->range |= 1;
        if (hi)
            pl->hi = hi->val, pl->hi_aff = IDB_SQL_AFF_INTEGER, pl->range |= 2, pl->hi_incl = hi->op == IDB_SQL_CMP_LE;
    }
    free(ts);
}

int idb_plan_rank(const idb_plan *pl)
{
    switch (pl->kind) {
    case IDB_PLAN_FTS:
        return idb_plan_fts_rank(pl);
    case IDB_PLAN_ROWID_EQ:
        return 6 << 8;
    case IDB_PLAN_INDEX:
        if (pl->index->unique && pl->neq == pl->index->ncols)
            return 5 << 8;
        return (3 << 8) + pl->neq * 4 + (pl->range != 0);
    case IDB_PLAN_ROWID_RANGE:
        return 2 << 8;
    default:
        return 1 << 8;
    }
}

/* r[reg] = v with affinity aff applied (the key a seek compares with). */
static void key(idb_cg *g, const idb_sql_bx *v, int reg, int aff)
{
    uint8_t a = (uint8_t)aff;

    idb_cg_expr(g, v, reg);
    if (aff > IDB_SQL_AFF_BLOB) /* the comparison's affinity: REAL does not round an INTEGER key */
        idb_cg_affinity(g, reg, 1, &a, 1);
}

void idb_plan_begin(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, int done, int *next, int *body)
{
    idb_vcursor_def *c = &g->p->curs[s->cur];
    int hi = 0, nhi = 0;

    if (pl->kind == IDB_PLAN_FTS) {
        idb_plan_fts_begin(g, s, pl, done, next, body);
        return;
    }
    *next = idb_cg_label(g);
    *body = idb_cg_label(g);
    if (pl->kind == IDB_PLAN_ROWS) {
        if (s->mat_body) { /* materialize it now, once per run of its query (codegen_from.c) */
            int made = idb_cg_label(g);
            idb_cg_op(g, IDB_OP_If, s->mat_flag, made, 0);
            idb_cg_op(g, IDB_OP_Integer, 1, s->mat_flag, 0);
            idb_cg_op(g, IDB_OP_Gosub, s->mat_ret, s->mat_body, 0);
            idb_cg_here(g, made);
        }
        idb_cg_op(g, IDB_OP_SorterSort, s->cur, done, 0);
        idb_cg_here(g, *body);
        idb_cg_op(g, IDB_OP_SorterData, s->cur, s->reg, 0);
        return;
    }
    c->index = NULL;
    c->reverse = pl->reverse;
    if (pl->kind == IDB_PLAN_INDEX) {
        c->index = pl->index->name;
        c->nidx = pl->index->ncols;
        c->idx_cols = pl->index->scols;
    }
    if (pl->reverse) {
        /* the = prefix as storage's prefix range, highest key first; range bounds are left to
         * the body's test (a superset) */
        int neq = pl->kind == IDB_PLAN_INDEX ? pl->neq : 0;
        int r = idb_cg_reg(g, neq + 1);
        for (int k = 0; k < neq; k++)
            key(g, pl->eq[k], r + k, pl->key_aff[k]);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SeekRev, s->cur, done, r))->p4.i = neq;
        idb_cg_here(g, *body);
        return;
    }
    switch (pl->kind) {
    case IDB_PLAN_ROWID_EQ: {
        int r = idb_cg_reg(g, 1);
        idb_cg_expr(g, pl->eq[0], r);
        idb_cg_op(g, IDB_OP_SeekRowid, s->cur, done, r);
        idb_cg_here(g, *body);
        return; /* one row: no loop */
    }
    case IDB_PLAN_ROWID_RANGE:
    case IDB_PLAN_INDEX: {
        int neq = pl->kind == IDB_PLAN_INDEX ? pl->neq : 0;
        int r = idb_cg_reg(g, neq + 1);
        for (int k = 0; k < neq; k++)
            key(g, pl->eq[k], r + k, pl->key_aff[k]);
        if (pl->range & 1)
            key(g, pl->lo, r + neq, pl->lo_aff);
        if (pl->range & 2) {
            hi = idb_cg_reg(g, neq + 1);
            if (neq)
                idb_cg_op(g, IDB_OP_Copy, r, hi, neq);
            key(g, pl->hi, hi + neq, pl->hi_aff);
            nhi = neq + 1;
        } else if (neq) {
            hi = r;
            nhi = neq;
        }
        int nlo = neq + ((pl->range & 1) != 0);
        if (nlo)
            idb_cg_at(g, idb_cg_op(g, IDB_OP_SeekGE, s->cur, done, r))->p4.i = nlo;
        else
            idb_cg_op(g, IDB_OP_Rewind, s->cur, done, 0);
        break;
    }
    default:
        idb_cg_op(g, IDB_OP_Rewind, s->cur, done, 0);
        break;
    }
    idb_cg_here(g, *body);
    if (nhi) {
        int a = idb_cg_op(g, IDB_OP_IdxEnd, s->cur, done, hi);
        idb_vop *o = idb_cg_at(g, a);
        o->p4.i = nhi;
        o->p5 = (pl->range & 2) ? !pl->hi_incl : 0;
    }
}

void idb_plan_end(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, int next, int body)
{
    idb_cg_here(g, next);
    if (pl->kind == IDB_PLAN_ROWS)
        idb_cg_op(g, IDB_OP_SorterNext, s->cur, body, 0);
    else if (pl->kind != IDB_PLAN_ROWID_EQ || pl->reverse)
        idb_cg_op(g, IDB_OP_Next, s->cur, body, 0);
}

/* ---- ORDER BY by the access path's order ---- */

/* The column of s an ORDER BY key reads (-1 the rowid), -2 another expression. */
static int key_col(const idb_cg_src *s, const idb_sql_bx *k)
{
    if (!k || s->kind != IDB_CG_SRC_TABLE)
        return -2;
    return column_of(s, k);
}

int idb_plan_orders(idb_cg *g, const idb_cg_src *s, idb_plan *pl, const idb_sql_bx *const *keyx, int n,
                    const char *desc)
{
    int dir = -1, pos;
    const idb_sql_idxinfo *ix = pl->kind == IDB_PLAN_INDEX ? pl->index : NULL;

    if (pl->kind == IDB_PLAN_FTS)
        return n > 0 && idb_plan_fts_orders(g, s, pl, keyx, n, desc);
    if (n <= 0 || (g->flags & IDB_SQL_PLAN_SCAN) || s->kind != IDB_CG_SRC_TABLE)
        return 0;
    for (int i = 0; i < n; i++) {
        if (key_col(s, keyx[i]) == -2)
            return 0; /* every key must be a column of the outermost loop's item */
    }
    if (pl->kind == IDB_PLAN_ROWID_EQ)
        return 1; /* one row of it: every key is the same on every row */
    pos = ix ? pl->neq : 0;
    for (int i = 0; i < n; i++) {
        int c = key_col(s, keyx[i]), d = desc[i] == 'D';
        if (c == -2)
            return 0;
        if (ix) {
            int bound = 0;
            for (int k = 0; k < pl->neq; k++)
                bound |= idx_col(ix, k) == c;
            if (bound)
                continue; /* a column bound by = is the same on every row */
            if (pos < ix->ncols) {
                if (idx_col(ix, pos) != c)
                    return 0;
                pos++;
            } else if (pos == ix->ncols && c == -1) {
                pos++; /* the rowid ends every index entry */
            } else {
                return 0;
            }
        } else {
            if (c != -1 || pos)
                return 0;
            pos = 1;
        }
        if (dir < 0)
            dir = d;
        else if (dir != d)
            return 0;
    }
    if (dir == 1) {
        /* a reverse scan reads the = prefix (or the whole table) backwards */
        if (pl->range && pl->kind == IDB_PLAN_ROWID_RANGE)
            pl->kind = IDB_PLAN_SCAN, pl->range = 0;
        pl->reverse = 1;
    }
    return 1;
}

/* ---- the plan text ---- */

void idb_plan_describe(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, const char *extra, int indent)
{
    char line[600];
    size_t n = 0, old = g->p->plan ? strlen(g->p->plan) : 0;
    const char *t = s ? s->name : "";

    for (int i = 0; i < indent && i < 16; i++)
        n += (size_t)snprintf(line + n, sizeof line - n, "  ");
    if (!extra) {
        const char *tn = s && s->kind == IDB_CG_SRC_TABLE ? s->ti->name : t;
        char as[300] = "";
        if (s && s->kind == IDB_CG_SRC_TABLE && strcmp(tn, t) != 0)
            snprintf(as, sizeof as, " AS %s", t);
        switch (pl->kind) {
        case IDB_PLAN_FTS:
            idb_plan_fts_describe(s, pl, line + n, sizeof line - n);
            n += strlen(line + n);
            break;
        case IDB_PLAN_ROWID_EQ:
            n += (size_t)snprintf(line + n, sizeof line - n, "SEARCH %s%s USING INTEGER PRIMARY KEY (rowid=?)", tn, as);
            break;
        case IDB_PLAN_ROWID_RANGE:
            n += (size_t)snprintf(line + n, sizeof line - n, "SEARCH %s%s USING INTEGER PRIMARY KEY (%s%s%s)", tn, as,
                                  pl->range & 1 ? "rowid>?" : "", pl->range == 3 ? " AND " : "",
                                  pl->range & 2 ? "rowid<?" : "");
            break;
        case IDB_PLAN_INDEX:
            if (!pl->neq && !pl->range) {
                n += (size_t)snprintf(line + n, sizeof line - n, "SCAN %s%s USING INDEX %s", tn, as, pl->index->name);
                break;
            }
            n += (size_t)snprintf(line + n, sizeof line - n, "SEARCH %s%s USING INDEX %s (", tn, as, pl->index->name);
            for (int k = 0; k < pl->neq + (pl->range != 0) && n < sizeof line; k++) {
                int sc = pl->index->scols[k];
                const char *cn = sc == 0 ? "rowid" : s->ti->cols[sc - 1].name;
                const char *op = k < pl->neq ? "=?" : pl->range == 1 ? ">?" : pl->range == 2 ? "<?" : ">? AND <?";
                n += (size_t)snprintf(line + n, sizeof line - n, "%s%s%s", k ? " AND " : "", cn, op);
            }
            if (n < sizeof line)
                n += (size_t)snprintf(line + n, sizeof line - n, ")");
            break;
        case IDB_PLAN_ROWS:
            n += (size_t)snprintf(line + n, sizeof line - n, "SCAN %s", t);
            break;
        default:
            n += (size_t)snprintf(line + n, sizeof line - n, "SCAN %s%s", tn, as);
            break;
        }
        if (pl->reverse && n < sizeof line)
            n += (size_t)snprintf(line + n, sizeof line - n, " REVERSE");
    } else {
        n += (size_t)snprintf(line + n, sizeof line - n, "%s", extra);
    }
    if (n >= sizeof line)
        n = sizeof line - 1;
    char *p = realloc(g->p->plan, old + n + 2);
    if (!p) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return;
    }
    memcpy(p + old, line, n);
    p[old + n] = '\n';
    p[old + n + 1] = 0;
    g->p->plan = p;
}
