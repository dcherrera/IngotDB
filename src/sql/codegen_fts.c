/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_fts.c
 * @brief fts5 tables in the code generator (codegen.h): the access path FTS5's xBestIndex
 *        would choose, the loop's start, ORDER BY rowid, bm25() calls, INSERT.
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo Phase 40: DELETE / UPDATE of an fts5 table, rank MATCH, ORDER BY rank inside FTS5.
 *
 * The constraints offered are SQLite's for a virtual table: a WHERE / inner ON conjunct
 * `col MATCH v` or `f MATCH v` (f's hidden column), `f = v`, and rowid comparisons, where v reads
 * only tables already placed. SQLite hands them to FTS5 last conjunct first (found by the
 * oracle: of two MATCH terms the later one is parsed first). FTS5 consumes MATCH and the first
 * rowid '=' (those terms are not tested again, which is SQLite's omit), then, without '=', the
 * first rowid upper and lower bound (tested again). A MATCH whose value is not yet available
 * makes the whole plan unusable here (SQLITE_CONSTRAINT): the join order places the table later.
 *
 * Ranks (what the join order compares) follow FTS5's costs against SQLite's defaults: rowid
 * '=' like a rowid lookup; MATCH above a range-only index and below an index equality; a plain
 * fts scan below a table scan.
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"
#include "sql/fts_sql.h"

#define MAX_CONS 32

struct idb_fts_plan {
    char kinds[MAX_CONS * 16 + 1];  /* FTS5's idxStr: "M<col>", "=", "<", ">" */
    const idb_sql_bx *val[MAX_CONS];
    int nval;
    idb_sql_bx *omit[MAX_CONS];     /* MATCH and '=' terms FTS5 consumes */
    int nomit;
    int rank;
    int unusable;                   /* a MATCH whose value is not available yet */
    int desc;                       /* ORDER BY rowid DESC consumed */
    int ordered;                    /* ORDER BY rowid consumed (idxNum flags) */
};

typedef struct {
    int op;                         /* 'M' (MATCH or f = v), '=', '<', '>' (rowid) */
    int col;                        /* M: the column (ncol = the table, ncol + 1 = rank) */
    const idb_sql_bx *val;
    idb_sql_bx *term;
    int usable;
} cons;

static int is_col(const idb_sql_bx *e, const idb_cg_src *s)
{
    return e && e->kind == IDB_SQL_BX_COLUMN && !e->opaque && e->cur == s->cur;
}

static int is_match(const idb_sql_bx *e)
{
    return e->kind == IDB_SQL_BX_FUNCTION && e->func && idb_sql_ieq(e->func->name, "match") && e->nargs == 2;
}

/* Whether v can be evaluated before s's loop (it reads only what avail has, and not s). */
static int usable(const idb_cg *g, const idb_cg_src *s, const idb_sql_bx *v, uint64_t avail)
{
    int ok = 1, si = idb_cg_src_index(g, s->cur);
    uint64_t d = idb_cg_deps(g, v, &ok);

    if (!ok)
        return 0;
    if (si >= 0 && (d & ((uint64_t)1 << si)))
        return 0;
    return (d & ~avail) == 0;
}

static int flip(int op)
{
    return op == IDB_SQL_CMP_LT ? IDB_SQL_CMP_GT : op == IDB_SQL_CMP_LE ? IDB_SQL_CMP_GE
         : op == IDB_SQL_CMP_GT ? IDB_SQL_CMP_LT : op == IDB_SQL_CMP_GE ? IDB_SQL_CMP_LE : op;
}

/* The constraint conjunct e offers on s (0 = none). */
static int classify(const idb_cg *g, const idb_cg_src *s, idb_sql_bx *e, uint64_t avail, cons *c)
{
    int ncol = s->ti->ncols;

    memset(c, 0, sizeof *c);
    c->term = e;
    if (is_match(e)) {
        const idb_sql_bx *col = e->args[1];
        if (!is_col(col, s))
            return 0;
        c->op = 'M';
        c->col = col->index == IDB_CG_ROWID_SLOT ? -1 : col->index;
        c->val = e->args[0];
        c->usable = usable(g, s, c->val, avail);
        return 1;
    }
    if (e->kind != IDB_SQL_BX_COMPARE || e->nulleq)
        return 0;
    int op = e->sub;
    const idb_sql_bx *a = e->a, *b = e->b;
    if (is_col(b, s) && !is_col(a, s)) {
        a = e->b;
        b = e->a;
        op = flip(op);
    }
    if (!is_col(a, s) || is_col(b, s))
        return 0;
    if (op == IDB_SQL_CMP_EQ && a->index != IDB_CG_ROWID_SLOT && a->index >= ncol) {
        c->op = 'M'; /* f = v (and rank = v) is a MATCH */
        c->col = a->index;
    } else if (a->index == IDB_CG_ROWID_SLOT) {
        switch (op) {
        case IDB_SQL_CMP_EQ: c->op = '='; break;
        case IDB_SQL_CMP_LT: case IDB_SQL_CMP_LE: c->op = '<'; break;
        case IDB_SQL_CMP_GT: case IDB_SQL_CMP_GE: c->op = '>'; break;
        default: return 0;
        }
    } else {
        return 0;
    }
    c->val = b;
    c->usable = usable(g, s, b, avail);
    return 1;
}

static void add_val(struct idb_fts_plan *f, const cons *c, const char *kind)
{
    if (f->nval >= MAX_CONS || strlen(f->kinds) + strlen(kind) >= sizeof f->kinds)
        return;
    f->val[f->nval++] = c->val;
    strcat(f->kinds, kind);
}

void idb_plan_fts_choose(idb_cg *g, const idb_cg_src *s, const idb_sql_bx *const *conj, int nterm, uint64_t avail,
                         idb_plan *pl)
{
    struct idb_fts_plan *f = idb_cg_alloc(g, sizeof *f);
    cons c[MAX_CONS];
    int n = 0, ncol = s->ti->ncols, seen_eq = 0, seen_lt = 0, seen_gt = 0, nmatch = 0, seen_rank = 0;

    memset(pl, 0, sizeof *pl);
    pl->kind = IDB_PLAN_FTS;
    pl->fts = f;
    if (!f)
        return;
    for (int i = nterm - 1; i >= 0 && n < MAX_CONS; i--) { /* last conjunct first */
        if (classify(g, s, (idb_sql_bx *)conj[i], avail, &c[n]))
            n++;
    }
    for (int i = 0; i < n; i++) { /* fts5BestIndexMethod */
        if (c[i].op == 'M') {
            if (!c[i].usable || c[i].col < 0) {
                f->unusable = 1;
                continue;
            }
            if (c[i].col == ncol + 1) {
                if (seen_rank)
                    continue;
                seen_rank = 1;
                f->unusable = 2; /* rank MATCH: Phase 40 */
                continue;
            }
            char k[16];
            snprintf(k, sizeof k, "M%d", c[i].col);
            add_val(f, &c[i], k);
            nmatch++;
            if (f->nomit < MAX_CONS)
                f->omit[f->nomit++] = c[i].term;
        } else if (c[i].usable && !seen_eq && c[i].op == '=') {
            add_val(f, &c[i], "=");
            seen_eq = 1;
            if (f->nomit < MAX_CONS)
                f->omit[f->nomit++] = c[i].term;
        }
    }
    if (!seen_eq) {
        for (int i = 0; i < n; i++) {
            if (!c[i].usable)
                continue;
            if (c[i].op == '<' && !seen_lt)
                add_val(f, &c[i], "<"), seen_lt = 1;
            else if (c[i].op == '>' && !seen_gt)
                add_val(f, &c[i], ">"), seen_gt = 1;
        }
    }
    if (f->unusable)
        f->rank = -1;
    else if (seen_eq)
        f->rank = 6 << 8;
    else if (nmatch)
        f->rank = (3 << 8) + 2;
    else if (seen_lt && seen_gt)
        f->rank = (1 << 8) + 1;
    else
        f->rank = (1 << 8) - 1;
    (void)g;
}

int idb_plan_fts_rank(const idb_plan *pl)
{
    return pl->fts ? pl->fts->rank : 0;
}

void idb_plan_fts_begin(idb_cg *g, const idb_cg_src *s, const idb_plan *pl, int done, int *next, int *body)
{
    struct idb_fts_plan *f = pl->fts;
    int base;

    *next = idb_cg_label(g);
    *body = idb_cg_label(g);
    if (!f)
        return;
    if (f->unusable == 2) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: rank MATCH");
        return;
    }
    if (f->unusable) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "unable to use function MATCH in the requested context");
        return;
    }
    base = idb_cg_reg(g, f->nval ? f->nval : 1);
    for (int i = 0; i < f->nval; i++)
        idb_cg_expr(g, f->val[i], base + i);
    /* the consumed terms are not tested again (SQLite's omit) */
    for (int i = 0; i < f->nomit; i++) {
        idb_sql_bx *t = f->omit[i];
        memset(t, 0, sizeof *t);
        t->kind = IDB_SQL_BX_LITERAL;
        t->constant = 1;
        t->always = 1;
        idb_sql_value_set_int(&t->lit, 1);
    }
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_FtsFilter, s->cur, done, base));
    o->p4.z = idb_cg_str(g, f->kinds, strlen(f->kinds));
    o->p5 = (uint16_t)f->desc;
    idb_cg_here(g, *body);
}

int idb_plan_fts_orders(idb_cg *g, const idb_cg_src *s, idb_plan *pl, const idb_sql_bx *const *key, int n,
                        const char *desc)
{
    (void)g;
    /* FTS5 consumes ORDER BY rowid [DESC] (one term) */
    if (!pl->fts || n != 1 || !is_col(key[0], s) || key[0]->index != IDB_CG_ROWID_SLOT)
        return 0;
    pl->fts->ordered = 1;
    pl->fts->desc = desc[0] == 'D';
    return 1;
}

void idb_plan_fts_describe(const idb_cg_src *s, const idb_plan *pl, char *line, size_t cap)
{
    const struct idb_fts_plan *f = pl->fts;
    int idx = f && f->ordered ? (f->desc ? 0x0002 | 0x0080 : 0x0002) : 0;

    snprintf(line, cap, "SCAN %s VIRTUAL TABLE INDEX %d:%s", s->name, idx, f ? f->kinds : "");
}

/* ---- bm25() ---- */

int idb_cg_fts_call(idb_cg *g, const idb_sql_bx *e, int target)
{
    const idb_sql_bx *a;
    const idb_vcursor_def *d;
    int r;

    if (!e->func || !idb_sql_ieq(e->func->name, "bm25") || e->nargs < 1)
        return 0;
    a = e->args[0];
    if (a->kind != IDB_SQL_BX_COLUMN || a->cur < 0 || a->cur >= g->p->ncurs)
        return 0;
    d = &g->p->curs[a->cur];
    if (d->kind != IDB_VC_FTS || a->index != d->fts->ncol)
        return 0; /* not f itself: the overload does not apply (FTS5: "no such cursor") */
    r = idb_cg_reg(g, e->nargs);
    for (int i = 1; i < e->nargs; i++)
        idb_cg_expr(g, e->args[i], r + i - 1);
    idb_cg_at(g, idb_cg_op(g, IDB_OP_FtsBm25, a->cur, r, target))->p4.i = e->nargs - 1;
    return 1;
}

/* ---- INSERT ---- */

int idb_cg_fts_target(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name)
{
    idb_sql_tabinfo ti;
    int fts;

    if (schema && schema->z && !idb_sql_ieq(schema->z, "main"))
        return 0;
    memset(&ti, 0, sizeof ti);
    if (idb_sql_tabinfo_load(g->txn, &g->p->arena, name->z, &ti))
        return 0;
    fts = ti.fts != NULL;
    idb_sql_tabinfo_free(&ti);
    return fts;
}

int idb_cg_fts_insert(idb_cg *g, const idb_sql_insert *ins)
{
    const idb_sql_tabinfo *ti = &g->ti;
    const idb_sql_select *src = ins->select;
    int ncol = ti->ncols, nv, map[IDB_FTS_MAX_COLS + 2], rowid_pos = -1, cur, base;
    int written = ins->replace_into || ins->conflict == IDB_SQL_CONFLICT_REPLACE;
    int replace = g->orconf ? g->orconf == IDB_SQL_CONFLICT_REPLACE : written; /* a trigger's caller decides */
    idb_sql_bx **vals;

    if ((ins->conflict && !written) || ins->upsert || ins->returning || ins->with)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this INSERT form on an fts5 table");
    if (!ins->default_values &&
        (!src || !src->is_values || src->prior || src->order_by || src->limit || src->with))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: INSERT ... SELECT into an fts5 table");
    for (int j = 0; j < ncol + 2; j++)
        map[j] = -1;
    nv = ins->default_values ? 0 : src->rows[0]->n;
    for (int r = 1; !ins->default_values && r < src->nrows; r++) {
        if (src->rows[r]->n != nv)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "all VALUES must have the same number of terms");
    }
    if (ins->has_columns) {
        for (int i = 0; i < ins->ncolumns; i++) {
            int j = idb_sql_tabinfo_column(ti, ins->columns[i].z);
            if (j >= 0) {
                if (map[j] < 0)
                    map[j] = i;
            } else if (j == -1) {
                rowid_pos = i;
            } else {
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s has no column named %s", ti->name,
                                    ins->columns[i].z);
            }
        }
    } else if (!ins->default_values) {
        for (int j = 0; j < ncol; j++) /* the hidden columns are not in the default list */
            map[j] = j;
    }
    g->sc->nsrc = 0; /* the values see no table */
    int nrows = ins->default_values ? 1 : src->nrows;
    vals = idb_cg_alloc(g, sizeof *vals * (size_t)(nrows * (nv ? nv : 1) + 1));
    for (int r = 0; vals && !ins->default_values && r < nrows && !g->rc; r++) {
        for (int i = 0; i < nv && !g->rc; i++)
            idb_cg_bind(g, src->rows[r]->items[i].expr, 0, &vals[r * nv + i]);
    }
    g->sc->nsrc = 1;
    if (g->rc)
        return g->rc;
    if (!ins->default_values && !ins->has_columns && nv != ncol)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s has %d columns but %d values were supplied", ti->name, ncol,
                            nv);
    if (ins->has_columns && nv != ins->ncolumns)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "%d values for %d columns", nv, ins->ncolumns);
    g->p->readonly = 0;
    g->p->counts_changes = 1;
    cur = idb_cg_cursor(g, IDB_VC_FTS);
    g->p->curs[cur].fts = ti->fts;
    g->p->curs[cur].table = ti->name;
    g->p->curs[cur].ncols = ncol + 1;
    idb_cg_op(g, IDB_OP_OpenWrite, cur, 0, 0);
    base = idb_cg_reg(g, ncol + 3);
    int tmp = nrows > 1 ? idb_cg_reg(g, nv ? nv : 1) : 0;
    /* a row reads a table: every row is made before the first write (codegen_dml.c) */
    int all = nrows > 1 && idb_cg_any_subquery(vals, nrows * nv) ? idb_cg_reg(g, nrows * (nv ? nv : 1)) : 0;
    for (int r = 0; all && r < nrows; r++) {
        for (int i = 0; i < nv; i++)
            idb_cg_expr(g, vals[r * nv + i], all + r * nv + i);
    }
    for (int r = 0; r < nrows && !g->rc; r++) {
        idb_sql_bx **row = vals + r * nv;
        if (all) {
            tmp = all + r * nv;
        } else if (tmp) { /* multi-row VALUES: the row as written, then into place */
            for (int i = 0; i < nv; i++)
                idb_cg_expr(g, row[i], tmp + i);
        }
        for (int j = 0; j < ncol + 2; j++) {
            if (map[j] < 0)
                idb_cg_op(g, IDB_OP_Null, 0, base + 1 + j, base + 1 + j);
            else if (tmp)
                idb_cg_op(g, IDB_OP_Copy, tmp + map[j], base + 1 + j, 1);
            else
                idb_cg_expr(g, row[map[j]], base + 1 + j);
        }
        if (rowid_pos < 0) {
            idb_cg_op(g, IDB_OP_Null, 0, base, base);
        } else {
            int skip = idb_cg_label(g);
            if (tmp)
                idb_cg_op(g, IDB_OP_Copy, tmp + rowid_pos, base, 1);
            else
                idb_cg_expr(g, row[rowid_pos], base);
            idb_cg_op(g, IDB_OP_IsNull, base, skip, 0);
            idb_cg_op(g, IDB_OP_MustBeInt, base, 0, 0);
            idb_cg_here(g, skip);
        }
        idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_FtsWrite, cur, base, replace));
        o->p5 = IDB_WR_COUNT | IDB_WR_LASTROWID;
    }
    return g->rc; /* no Halt: the caller ends the program (a trigger runs more steps) */
}
