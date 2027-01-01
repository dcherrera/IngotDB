/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_cons.c
 * @brief Constraint checks and row deletes (spec v2 §24.1-§24.2), in SQLite 3.54.0's order:
 *        sqlite3GenerateConstraintChecks (insert.c) and sqlite3GenerateRowDelete (delete.c).
 *
 * @status Complete for Phase 16.
 * @issues None
 * @todo None
 *
 * Order for a new row: NOT NULL in column order (REPLACE: the column's DEFAULT, then a second
 * pass that fails on NULL), the table's affinities, each CHECK (false fails, NULL passes; an
 * UPDATE skips one that reads no changed column), the rowid, then each UNIQUE index newest first
 * (an UPSERT's targets first, in clause order). The conflict action is the statement's OR clause,
 * else the constraint's own ON CONFLICT, else ABORT; CHECK ignores its own clause and REPLACE
 * means ABORT for it. REPLACE deletes the conflicting row (FK actions run when foreign keys are
 * enforced; delete triggers do not, recursive triggers being off) and, when FK programs may have
 * run, every unique constraint is checked again with ABORT afterwards.
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

idb_vtable *idb_cg_write_table(idb_cg *g, const idb_sql_tabinfo *ti)
{
    idb_vtable *w = idb_cg_alloc(g, sizeof *w);
    char *aff = idb_cg_alloc(g, (size_t)ti->ncols + 2);
    char buf[1024];

    if (!w || !aff)
        return NULL;
    w->name = ti->name;
    w->ncols = ti->ncols + 1;
    w->ipk = ti->ipk >= 0 ? ti->ipk + 1 : 0;
    aff[0] = (char)IDB_SQL_AFF_INTEGER;
    for (int j = 0; j < ti->ncols; j++)
        aff[j + 1] = (char)ti->cols[j].aff;
    w->aff = aff;
    snprintf(buf, sizeof buf, "UNIQUE constraint failed: %s.%s", ti->name,
             ti->ipk >= 0 ? ti->cols[ti->ipk].name : "rowid");
    w->rowid_msg = idb_cg_str(g, buf, strlen(buf));
    w->rowid_code = ti->ipk >= 0 ? 1555 : 2579;
    w->uniq = idb_cg_alloc(g, sizeof *w->uniq * (size_t)(ti->nidx + 1));
    if (!w->uniq)
        return NULL;
    for (int x = 0; x < ti->nidx; x++) { /* indexed as ti->idx (the check order is the caller's) */
        const idb_sql_idxinfo *ix = &ti->idx[x];
        idb_vunique *u = &w->uniq[x];
        size_t n;

        u->table = ti->name;
        u->name = ix->name;
        u->ncols = ix->ncols;
        u->cols = ix->scols;
        u->primary = ix->primary;
        u->onerror = ix->onerror;
        n = (size_t)snprintf(buf, sizeof buf, "UNIQUE constraint failed: ");
        for (int c = 0; c < ix->ncols && n < sizeof buf; c++) {
            int s = ix->scols[c];
            n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%s.%s", c ? ", " : "", ti->name,
                                  s == 0 ? (ti->ipk >= 0 ? ti->cols[ti->ipk].name : "rowid") : ti->cols[s - 1].name);
        }
        u->msg = idb_cg_str(g, buf, strlen(buf));
    }
    w->nuniq = ti->nidx;
    g->p->readonly = 0;
    return g->rc ? NULL : w;
}

/* Jump to label when r[a] = r[b] (rowids: no NULL, no affinity). */
static void jump_eq(idb_cg *g, int a, int b, int label)
{
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Eq, a, b, label))->p5 = IDB_CMP_ONTRUE;
}

static void halt(idb_cg *g, int ext, int action, const char *msg)
{
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Halt, IDB_VM_CONSTRAINT, ext, action));
    o->p4.z = idb_cg_str(g, msg, strlen(msg));
}

/* A column's DEFAULT bound from ti's CREATE text (kept by the program), or NULL. */
void idb_cg_default(idb_cg *g, const idb_sql_tabinfo *ti, int j, int target)
{
    const idb_sql_expr *d = ti->cols[j].dflt;
    idb_sql_binder b;
    idb_sql_bx *x = NULL;
    const char *sql = g->p->keep[g->ti_keep]->sql;

    if (!d) {
        idb_cg_op(g, IDB_OP_Null, 0, target, target);
        return;
    }
    if (ti->cols[j].dflt_name) { /* DEFAULT word: the string 'word' */
        idb_sql_value v;
        idb_sql_value_init(&v);
        v.type = IDB_SQL_TEXT;
        v.z = (char *)idb_cg_str(g, d->names[0].z, strlen(d->names[0].z));
        v.n = (int)strlen(d->names[0].z);
        idb_cg_value(g, &v, target);
        return;
    }
    idb_sql_binder_init(&b, &g->p->arena, sql, NULL, NULL, 0);
    if (idb_sql_bind_expr(&b, d, &x) || idb_sql_bind_finish(&b)) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "%s", b.msg[0] ? b.msg : b.err.msg ? b.err.msg : "bad DEFAULT");
        return;
    }
    idb_cg_expr(g, x, target);
}

/* The table's affinities on the new row's columns (SQLite's OP_Affinity: an INTEGER stays one in
 * a REAL column; the Insert / Update ops store it REAL). */
static void affinity(idb_cg *g, idb_cg_cons *c)
{
    const idb_sql_tabinfo *ti = c->ti;
    char *aff;

    if (c->affinity_done || !ti->ncols)
        return;
    c->affinity_done = 1;
    aff = idb_cg_alloc(g, (size_t)ti->ncols + 1);
    if (!aff)
        return;
    for (int j = 0; j < ti->ncols; j++)
        aff[j] = (char)(j == ti->ipk ? IDB_SQL_AFF_BLOB : ti->cols[j].aff);
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Affinity, c->base + 1, ti->ncols, 0));
    o->p4.z = aff;
    o->p5 = 1;
}

static int action_of(int own, int oe)
{
    return oe ? oe : own ? own : IDB_SQL_CONFLICT_ABORT;
}

/* ---- NOT NULL ---- */

static void not_null(idb_cg *g, idb_cg_cons *c)
{
    const idb_sql_tabinfo *ti = c->ti;
    char buf[600];
    int replaced = 0;

    for (int pass = 0; pass < 2; pass++) { /* the 2nd pass only after a REPLACE */
        for (int j = 0; j < ti->ncols; j++) {
            int reg = c->base + 1 + j, onerror;
            if (!ti->cols[j].notnull || j == ti->ipk)
                continue;
            if (c->xref && c->xref[j] < 0)
                continue; /* an UPDATE does not check a column it does not change */
            onerror = action_of(ti->cols[j].notnull_conf, c->oe == IDB_CG_UPSERT_UPDATE ? 0 : c->oe);
            if (onerror == IDB_SQL_CONFLICT_REPLACE) {
                if (pass || !ti->cols[j].dflt)
                    onerror = IDB_SQL_CONFLICT_ABORT;
            } else if (pass) {
                continue;
            }
            if (onerror == IDB_SQL_CONFLICT_REPLACE) {
                int ok = idb_cg_label(g);
                idb_cg_op(g, IDB_OP_NotNull, reg, ok, 0);
                idb_cg_default(g, ti, j, reg);
                idb_cg_here(g, ok);
                replaced++;
            } else if (onerror == IDB_SQL_CONFLICT_IGNORE) {
                idb_cg_op(g, IDB_OP_IsNull, reg, c->ignore, 0);
            } else {
                snprintf(buf, sizeof buf, "NOT NULL constraint failed: %s.%s", ti->name, ti->cols[j].name);
                idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_HaltIfNull, reg, 1299, onerror));
                o->p4.z = idb_cg_str(g, buf, strlen(buf));
            }
        }
        if (!replaced)
            break;
    }
}

/* ---- CHECK ---- */

typedef struct {
    const int *xref;
    int chng_rowid;
    int cur;
    int hit;
} check_refs;

static void check_ref(void *user, int cur, int slot)
{
    check_refs *r = user;

    if (cur != r->cur)
        return;
    if (slot == IDB_CG_ROWID_SLOT)
        r->hit |= r->chng_rowid;
    else if (slot >= 0 && r->xref[slot] >= 0)
        r->hit = 1;
}

static void checks(idb_cg *g, idb_cg_cons *c)
{
    const idb_sql_tabinfo *ti = c->ti;
    const char *sql = g->sql;
    idb_cg_scope sc;
    idb_cg_src *row;
    int onerror = c->oe == IDB_CG_UPSERT_UPDATE ? IDB_SQL_CONFLICT_ABORT : action_of(0, c->oe);

    if (!ti->nchecks)
        return;
    if (onerror == IDB_SQL_CONFLICT_REPLACE)
        onerror = IDB_SQL_CONFLICT_ABORT;
    g->sql = g->p->keep[g->ti_keep]->sql; /* the expressions live in the CREATE text */
    idb_cg_push(g, &sc, NULL);
    row = idb_cg_add_src(g, IDB_CG_SRC_REG); /* the new row, under the table's name */
    if (row) {
        row->name = ti->name;
        row->ti = (idb_sql_tabinfo *)ti;
        row->ncols = ti->ncols;
        row->reg = c->base;
    }
    for (int i = 0; i < ti->nchecks && !g->rc; i++) {
        idb_sql_bx *e = NULL;
        int ok;
        char buf[600];
        if (idb_cg_bind(g, ti->checks[i].expr, 0, &e))
            break;
        if (c->xref) {
            check_refs r = {c->xref, c->chng_rowid, row ? row->cur : -1, 0};
            idb_cg_walk_columns(e, 1, check_ref, &r);
            if (!r.hit)
                continue; /* reads no column the UPDATE changes */
        }
        affinity(g, c);
        ok = idb_cg_label(g);
        idb_cg_if_true(g, e, ok, 1);
        if (onerror == IDB_SQL_CONFLICT_IGNORE) {
            idb_cg_op(g, IDB_OP_Goto, 0, c->ignore, 0);
        } else {
            snprintf(buf, sizeof buf, "CHECK constraint failed: %s", ti->checks[i].name);
            halt(g, 275, onerror, buf);
        }
        idb_cg_here(g, ok);
    }
    idb_cg_pop(g, &sc);
    g->sql = sql;
}

/* ---- the rowid and the unique indexes ---- */

/* sqlite3UpsertOfIndex: the clause for target t (index, or -2 the rowid), else the catch-all. */
static int clause_of(const idb_cg_upsert *up, int t)
{
    for (int i = 0; up && i < up->n; i++) {
        if (up->c[i].target == -1 || up->c[i].target == t)
            return i;
    }
    return -1;
}

/* sqlite3UpsertNextIsIPK */
static int next_is_ipk(const idb_cg_upsert *up, int k)
{
    for (int i = k + 1; i < up->n; i++) {
        if (up->c[i].target == -1 || up->c[i].target == -2)
            return 1;
        if (!up->c[i].dup)
            return 0;
    }
    return 1;
}

static int rowid_check(idb_cg *g, idb_cg_cons *c, int reg_trig)
{
    const idb_sql_tabinfo *ti = c->ti;
    int ok = idb_cg_label(g), cl = -1, onerror;

    onerror = c->oe == IDB_CG_UPSERT_UPDATE ? IDB_CG_UPSERT_UPDATE : action_of(ti->keyconf, c->oe);
    if (c->up && (cl = clause_of(c->up, -2)) >= 0)
        onerror = c->up->c[cl].u->do_nothing ? IDB_SQL_CONFLICT_IGNORE : IDB_CG_UPSERT_UPDATE;
    if (c->oe == IDB_CG_UPSERT_UPDATE)
        cl = 0;
    if (c->old)
        jump_eq(g, c->base, c->old, ok);
    idb_cg_op(g, IDB_OP_SeekRowid, c->cur, ok, c->base);
    switch (onerror) {
    case IDB_SQL_CONFLICT_REPLACE:
        if (reg_trig) {
            g->multi_write = 1;
            idb_cg_row_delete(g, ti, c->cur, c->wt, NULL, 0, c->base, 0, IDB_SQL_CONFLICT_REPLACE, 0);
            idb_cg_op(g, IDB_OP_Integer, 1, reg_trig, 0);
            c->replace_trig++;
        } else {
            if (ti->nidx)
                g->multi_write = 1;
            idb_cg_at(g, idb_cg_op(g, IDB_OP_Delete, c->cur, c->base, 0))->p4.wt = c->wt;
        }
        c->replaced = 1;
        break;
    case IDB_CG_UPSERT_UPDATE:
        idb_cg_upsert_do_update(g, c, cl, -1);
        /* fall through */
    case IDB_SQL_CONFLICT_IGNORE:
        idb_cg_op(g, IDB_OP_Goto, 0, c->ignore, 0);
        break;
    default:
        halt(g, c->wt->rowid_code, onerror, c->wt->rowid_msg);
        break;
    }
    idb_cg_here(g, ok);
    return 0;
}

/* Whether an UPDATE changes index x (else it is not checked: aRegIdx[] 0). */
static int index_changes(const idb_cg_cons *c, int x)
{
    const idb_sql_idxinfo *ix = &c->ti->idx[x];

    if (!c->xref || c->pk_chng || c->has_fk > 1)
        return 1;
    for (int i = 0; i < ix->ncols; i++) {
        int s = ix->scols[i];
        if (s == 0 ? c->pk_chng : c->xref[s - 1] >= 0)
            return 1;
    }
    return 0;
}

static void index_check(idb_cg *g, idb_cg_cons *c, int x, int reg_trig, int *rechecks, int *nre)
{
    const idb_vunique *u = &c->wt->uniq[x];
    int ok, cl = -1, onerror, conflict;

    if (!index_changes(c, x))
        return;
    affinity(g, c);
    if (!c->ti->idx[x].unique)
        return;
    onerror = c->oe == IDB_CG_UPSERT_UPDATE ? IDB_CG_UPSERT_UPDATE : action_of(u->onerror, c->oe);
    if (c->up && (cl = clause_of(c->up, x)) >= 0)
        onerror = c->up->c[cl].u->do_nothing ? IDB_SQL_CONFLICT_IGNORE : IDB_CG_UPSERT_UPDATE;
    if (c->oe == IDB_CG_UPSERT_UPDATE)
        cl = 0;
    ok = idb_cg_label(g);
    conflict = idb_cg_reg(g, 1);
    idb_cg_at(g, idb_cg_op(g, IDB_OP_NoConflict, conflict, ok, c->base))->p4.uq = u;
    if (c->old)
        jump_eq(g, conflict, c->old, ok);
    switch (onerror) {
    case IDB_CG_UPSERT_UPDATE:
        idb_cg_op(g, IDB_OP_SeekRowid, c->cur, ok, conflict);
        idb_cg_upsert_do_update(g, c, cl, x);
        /* fall through */
    case IDB_SQL_CONFLICT_IGNORE:
        idb_cg_op(g, IDB_OP_Goto, 0, c->ignore, 0);
        break;
    case IDB_SQL_CONFLICT_REPLACE:
        if (reg_trig) {
            g->multi_write = 1;
            c->replace_trig++;
        }
        idb_cg_row_delete(g, c->ti, c->cur, c->wt, NULL, 0, conflict, 0, IDB_SQL_CONFLICT_REPLACE, 1);
        if (reg_trig) {
            idb_cg_op(g, IDB_OP_Integer, 1, reg_trig, 0);
            rechecks[(*nre)++] = x;
        }
        c->replaced = 1;
        break;
    default:
        halt(g, u->primary ? 1555 : 2067, onerror, u->msg);
        break;
    }
    idb_cg_here(g, ok);
}

/* After FK programs a REPLACE ran: every replaced constraint again, with ABORT. */
static void recheck(idb_cg *g, idb_cg_cons *c, int reg_trig, const int *rechecks, int nre)
{
    int done = idb_cg_label(g), next = idb_cg_label(g);

    idb_cg_op(g, IDB_OP_IfNot, reg_trig, done, 1);
    if (c->old)
        jump_eq(g, c->base, c->old, next);
    idb_cg_op(g, IDB_OP_SeekRowid, c->cur, next, c->base);
    halt(g, c->wt->rowid_code, IDB_SQL_CONFLICT_ABORT, c->wt->rowid_msg);
    idb_cg_here(g, next);
    for (int i = 0; i < nre; i++) {
        const idb_vunique *u = &c->wt->uniq[rechecks[i]];
        int ok = idb_cg_label(g), r = idb_cg_reg(g, 1);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_NoConflict, r, ok, c->base))->p4.uq = u;
        if (c->old)
            jump_eq(g, r, c->old, ok);
        halt(g, u->primary ? 1555 : 2067, IDB_SQL_CONFLICT_ABORT, u->msg);
        idb_cg_here(g, ok);
    }
    idb_cg_here(g, done);
}

void idb_cg_constraints(idb_cg *g, idb_cg_cons *c)
{
    const idb_sql_tabinfo *ti = c->ti;
    int order[IDB_CG_MAX_INDEX + 1], n = 0, used[IDB_CG_MAX_INDEX] = {0}, reg_trig = 0, ipk_last = 0;
    int delay = 0, rechecks[IDB_CG_MAX_INDEX], nre = 0;
    idb_cg_upsert *up = c->up;

    if (ti->nidx > IDB_CG_MAX_INDEX) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: more than %d indexes on a table", IDB_CG_MAX_INDEX);
        return;
    }
    not_null(g, c);
    checks(g, c);
    if (up && up->n == 1 && up->c[0].target == -1) { /* one ON CONFLICT without a target */
        if (up->c[0].u->do_nothing) {
            c->oe = IDB_SQL_CONFLICT_IGNORE;
            c->up = up = NULL;
        } else {
            c->oe = IDB_CG_UPSERT_UPDATE;
        }
    }
    /* the index order: an UPSERT's targets first (clause order), then the others newest first */
    if (up && c->oe != IDB_CG_UPSERT_UPDATE) {
        for (int i = 0; i < up->n; i++) {
            int t = up->c[i].target;
            if (t >= 0 && !used[t]) {
                used[t] = 1;
                order[n++] = t;
            }
        }
    }
    for (int x = ti->nidx - 1; x >= 0; x--) {
        if (!used[x])
            order[n++] = x;
    }
    if ((g->flags & IDB_SQL_FK_ON) && idb_cg_fk_required(g, ti, NULL, 0)) { /* replace programs may run */
        int r = 1;
        if (c->oe != IDB_SQL_CONFLICT_REPLACE) {
            if (c->oe) {
                r = 0;
            } else if (!c->pk_chng || ti->keyconf != IDB_SQL_CONFLICT_REPLACE) {
                r = 0;
                for (int x = 0; x < ti->nidx; x++)
                    r |= ti->idx[x].onerror == IDB_SQL_CONFLICT_REPLACE;
            }
        }
        if (r) {
            reg_trig = idb_cg_reg(g, 1);
            idb_cg_op(g, IDB_OP_Integer, 0, reg_trig, 0);
        }
    }
    if (c->pk_chng) {
        int onerror = c->oe == IDB_CG_UPSERT_UPDATE ? IDB_CG_UPSERT_UPDATE : action_of(ti->keyconf, c->oe);
        if (up && c->oe != IDB_CG_UPSERT_UPDATE && clause_of(up, -2) >= 0) /* the UPSERT clause decides first */
            onerror = up->c[clause_of(up, -2)].u->do_nothing ? IDB_SQL_CONFLICT_IGNORE : IDB_CG_UPSERT_UPDATE;
        if (up && c->oe != IDB_CG_UPSERT_UPDATE && clause_of(up, -2) != 0)
            delay = 1; /* the first clause targets an index: the rowid waits for its turn */
        if (onerror == IDB_SQL_CONFLICT_REPLACE && c->oe != IDB_SQL_CONFLICT_REPLACE && ti->nidx)
            ipk_last = 1, delay = 0; /* REPLACE for the rowid only: after the indexes */
        if (!delay && !ipk_last)
            rowid_check(g, c, reg_trig);
    }
    for (int i = 0; i < n && !g->rc; i++) {
        index_check(g, c, order[i], reg_trig, rechecks, &nre);
        if (delay) {
            int cl = clause_of(up, order[i]);
            if (cl >= 0 && next_is_ipk(up, cl)) {
                rowid_check(g, c, reg_trig);
                delay = 0;
            }
        }
    }
    if (delay || ipk_last)
        rowid_check(g, c, reg_trig);
    if (c->replace_trig)
        recheck(g, c, reg_trig, rechecks, nre);
    affinity(g, c);
}

/* ---- deleting a row (sqlite3GenerateRowDelete) ---- */

void idb_cg_row_delete(idb_cg *g, const idb_sql_tabinfo *ti, int cur, const idb_vtable *wt, const idb_cg_trig *trigs,
                       int ntrigs, int key, int count, int onconf, int seek)
{
    int done = idb_cg_label(g), old = 0;
    int tmask = idb_cg_trig_mask(trigs, ntrigs, IDB_SQL_TRIG_DELETE, NULL);

    if (seek)
        idb_cg_op(g, IDB_OP_SeekRowid, cur, done, key);
    if (tmask || idb_cg_fk_required(g, ti, NULL, 0)) {
        int before;
        old = idb_cg_reg(g, ti->ncols + 1);
        idb_cg_op(g, IDB_OP_Copy, key, old, 1);
        for (int j = 0; j < ti->ncols; j++) {
            if (j == ti->ipk)
                idb_cg_op(g, IDB_OP_Rowid, cur, old + 1 + j, 0);
            else
                idb_cg_op(g, IDB_OP_Column, cur, j + 1, old + 1 + j);
        }
        before = g->p->nops;
        idb_cg_fire(g, trigs, ntrigs, IDB_SQL_TRIG_DELETE, NULL, IDB_SQL_TRIG_BEFORE, ti, old, 0, onconf, done);
        if (g->p->nops > before) /* a BEFORE trigger may have deleted it */
            idb_cg_op(g, IDB_OP_SeekRowid, cur, done, key);
        idb_cg_fk_check(g, ti, old, 0, NULL, 0);
    }
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Delete, cur, key, 0));
    o->p4.wt = wt;
    o->p5 = count ? IDB_WR_COUNT : 0;
    if (old)
        idb_cg_fk_actions(g, ti, 0, old, NULL, 0);
    if (tmask)
        idb_cg_fire(g, trigs, ntrigs, IDB_SQL_TRIG_DELETE, NULL, IDB_SQL_TRIG_AFTER, ti, old, 0, onconf, done);
    idb_cg_here(g, done);
}
