/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_upsert.c
 * @brief UPSERT (spec v2 §24.3), as SQLite 3.54.0's upsert.c: each ON CONFLICT target matched
 *        to the rowid or a unique index (sqlite3UpsertAnalyzeTarget), and DO UPDATE as an UPDATE
 *        of the conflicting row that reads the new row as excluded.* (sqlite3UpsertDoUpdate).
 *
 * @status Complete for Phase 16.
 * @issues None
 * @todo None
 *
 * A target matches an index with the same number of columns when every index column is one of
 * the target's columns (COLLATE and partial indexes do not arise: both are refused earlier); the
 * rowid (or the INTEGER PRIMARY KEY) as the one column matches the rowid; a target WHERE is bound
 * and otherwise ignored (it only picks partial indexes). A later clause naming an index an earlier
 * one named is a duplicate and never runs. The DO UPDATE runs with ABORT, fires UPDATE triggers,
 * reads excluded.x from the INSERT's registers (a REAL column's INTEGER made REAL first), counts
 * as the row's one change, and the INSERT of that row is skipped.
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

/* SQLite's %r: 1st, 2nd, 3rd, 4th, ... 11th, 12th, 13th, 21st. */
static void ordinal(char *buf, size_t cap, int n)
{
    static const char *const suf[] = {"th", "st", "nd", "rd"};
    int k = n % 100 >= 11 && n % 100 <= 13 ? 0 : n % 10;

    snprintf(buf, cap, "%d%s ", n, suf[k < 4 ? k : 0]);
}

/* The declared column (or -1 the rowid) a target term names, -2 = not a plain column. */
static int target_column(idb_cg *g, const idb_sql_expr *e, int cur)
{
    idb_sql_bx *x = NULL;

    if (idb_cg_bind(g, e, 0, &x) || !x)
        return -3;
    if (x->kind != IDB_SQL_BX_COLUMN || x->cur != cur)
        return -2;
    return x->index == IDB_CG_ROWID_SLOT ? -1 : x->index;
}

idb_cg_upsert *idb_cg_upsert_analyze(idb_cg *g, const idb_sql_upsert *list, const idb_sql_tabinfo *ti, int cur)
{
    idb_cg_upsert *up = idb_cg_alloc(g, sizeof *up);
    int n = 0, k = 0;

    for (const idb_sql_upsert *u = list; u; u = u->next)
        n++;
    if (!up || !(up->c = idb_cg_alloc(g, sizeof *up->c * (size_t)n)))
        return NULL;
    up->n = n;
    for (const idb_sql_upsert *u = list; u; u = u->next, k++) {
        int cols[IDB_KEY_MAXCOLS + 1], nt = u->target ? u->target->n : 0;
        up->c[k].u = u;
        up->c[k].target = -1;
        if (!u->target)
            continue;
        for (int i = 0; i < nt && i <= IDB_KEY_MAXCOLS; i++) {
            cols[i] = target_column(g, u->target->items[i].expr, cur);
            if (g->rc)
                return NULL;
        }
        if (u->target_where) {
            idb_sql_bx *w = NULL;
            if (idb_cg_bind(g, u->target_where, 0, &w))
                return NULL;
        }
        if (nt == 1 && cols[0] == -1) {
            up->c[k].target = -2; /* the rowid */
            continue;
        }
        for (int x = ti->nidx - 1; x >= 0 && up->c[k].target == -1; x--) { /* pIndex order */
            const idb_sql_idxinfo *ix = &ti->idx[x];
            int ii;
            if (!ix->unique || ix->ncols != nt || nt > IDB_KEY_MAXCOLS)
                continue;
            for (ii = 0; ii < ix->ncols; ii++) {
                int want = ix->scols[ii] == 0 ? -1 : ix->scols[ii] - 1, jj;
                for (jj = 0; jj < nt && cols[jj] != want; jj++)
                    ;
                if (jj == nt)
                    break;
            }
            if (ii < ix->ncols)
                continue;
            up->c[k].target = x;
            for (int e = 0; e < k; e++) /* a clause already naming it wins */
                up->c[k].dup |= up->c[e].target == x;
        }
        if (up->c[k].target == -1) {
            char which[16] = "";
            if (k > 0 || u->next)
                ordinal(which, sizeof which, k + 1);
            idb_cg_error(g, IDB_SQL_ERROR, -1, "%sON CONFLICT clause does not match any PRIMARY KEY or UNIQUE constraint",
                         which);
            return NULL;
        }
    }
    return up;
}

void idb_cg_upsert_do_update(idb_cg *g, idb_cg_cons *c, int cl, int x)
{
    const idb_sql_tabinfo *ti = c->ti;
    const idb_sql_upsert *u = c->up->c[cl].u;
    const idb_cg_src *target = idb_cg_src_of(g, c->cur);
    idb_cg_scope sc;
    idb_cg_src *s;
    idb_cg_urow r;
    int *xref = idb_cg_alloc(g, sizeof *xref * (size_t)(ti->ncols + 1));
    idb_sql_bx **set = idb_cg_alloc(g, sizeof *set * (size_t)(u->set ? u->set->n + 1 : 1));
    int n = ti->ncols + 1;

    if (!xref || !set)
        return;
    for (int j = 0; j < ti->ncols; j++) { /* excluded.* of a REAL column is REAL */
        if (ti->cols[j].aff == IDB_SQL_AFF_REAL && j != ti->ipk)
            idb_cg_op(g, IDB_OP_RealAffinity, c->base + 1 + j, 0, 0);
    }
    memset(&r, 0, sizeof r);
    idb_cg_push(g, &sc, NULL);
    s = idb_cg_add_src(g, IDB_CG_SRC_TABLE); /* the conflicting row, through the table's cursor */
    if (s) {
        g->p->ncurs--; /* the source reads the statement's cursor, not a new one */
        s->cur = c->cur;
        s->ti = (idb_sql_tabinfo *)ti;
        s->ncols = ti->ncols;
        s->name = target ? target->name : ti->name;
    }
    s = idb_cg_add_src(g, IDB_CG_SRC_REG);
    if (s) {
        s->name = "excluded";
        s->noaff = 2;
        s->ti = (idb_sql_tabinfo *)ti;
        s->ncols = ti->ncols;
        s->reg = c->base;
        s->qualified = 1;
    }
    for (int j = 0; j < ti->ncols; j++)
        xref[j] = -1;
    for (int i = 0; u->set && i < u->set->n && !g->rc; i++) { /* the value, then the name */
        const idb_sql_item *it = &u->set->items[i];
        int j;
        if (it->set_names) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: SET (columns) = row value");
            break;
        }
        if (idb_cg_bind(g, it->expr, 0, &set[i]))
            break;
        j = idb_sql_tabinfo_column(ti, it->name.z);
        if (j == -2) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "no such column: %s", it->name.z);
            break;
        }
        if (j == -1 || j == ti->ipk) {
            r.rowid_x = set[i];
            r.chng_rowid = 1;
        }
        if (j >= 0)
            xref[j] = i;
    }
    if (!g->rc && u->where)
        idb_cg_bind(g, u->where, 0, (idb_sql_bx **)&r.where);
    if (!g->rc) {
        r.ti = ti;
        r.cur = c->cur;
        r.wt = c->wt;
        r.trigs = c->trigs;
        r.ntrigs = c->ntrigs;
        r.changes = u->set;
        r.set = set;
        r.xref = xref;
        r.oe = IDB_SQL_CONFLICT_ABORT;
        r.has_fk = idb_cg_fk_required(g, ti, xref, r.chng_rowid);
        g->multi_write |= r.has_fk != 0; /* as UPDATE: a parent key it changes is checked (codegen_fk.c) */
        r.old = idb_cg_reg(g, 2 * n);
        r.cont = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_Rowid, c->cur, r.old, 0); /* the conflicting row's rowid */
        (void)x;
        idb_cg_update_row(g, &r);
        idb_cg_here(g, r.cont);
    }
    idb_cg_pop(g, &sc);
}
