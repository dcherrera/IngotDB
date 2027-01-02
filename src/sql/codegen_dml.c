/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_dml.c
 * @brief INSERT, UPDATE and DELETE to VM code (codegen.h), in SQLite 3.54.0's order (insert.c,
 *        update.c, delete.c): which expression is evaluated first, when the rowid is made, when
 *        triggers fire, which check fails first.
 *
 * @status Complete for Phase 16: OR conflict clauses, UPSERT, CHECK, triggers, foreign keys.
 * @issues None
 * @todo None
 *
 * INSERT: names (table, column list, then the values' names), then the counts; for each row the
 * declared columns in table order (a column the list leaves out takes its DEFAULT), the BEFORE
 * triggers (NEW.rowid -1 while the rowid is unknown), then the rowid (the INTEGER PRIMARY KEY's
 * value, NULL = a new one, else MustBeInt), the constraint checks (codegen_cons.c), the foreign
 * keys, the put, the AFTER triggers. A multi-row VALUES evaluates each row as written (SQLite runs
 * it as a co-routine) unless triggers fire: then, as with a SELECT, every row is made first.
 * UPDATE / DELETE: the matching rowids are collected first, then each row is read again and
 * changed once; with triggers, foreign keys or a new rowid the rows go in rowid order (SQLite's
 * RowSet / ephemeral table), else in scan order. UPDATE computes the new rowid first (MustBeInt),
 * then the columns in table order (an unchanged column copies the old value).
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

/* The statement's conflict policy: a trigger program's firing statement's OR clause wins. */
static int conflict_of(const idb_cg *g, int own)
{
    return g->orconf ? g->orconf : own;
}

static void table_affinity(idb_cg *g, const idb_sql_tabinfo *ti, int reg)
{
    char *aff = ti->ncols ? idb_cg_alloc(g, (size_t)ti->ncols + 1) : NULL;

    if (!aff)
        return;
    for (int j = 0; j < ti->ncols; j++)
        aff[j] = (char)(j == ti->ipk ? IDB_SQL_AFF_BLOB : ti->cols[j].aff);
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Affinity, reg, ti->ncols, 0));
    o->p4.z = aff;
    o->p5 = 1;
}

/* ---- INSERT ---- */

int idb_cg_any_subquery(idb_sql_bx *const *v, int n)
{
    for (int i = 0; i < n; i++) {
        if (idb_cg_has_subquery(v[i]))
            return 1;
    }
    return 0;
}

int idb_cg_insert(idb_cg *g, const idb_sql_insert *ins)
{
    const idb_sql_select *src = ins->select;
    idb_sql_tabinfo *ti;
    int *map, ipk_pos = -1, ncol, nrows, cur, base, end, from_select, tmask, ntrigs = 0, oe;
    idb_sql_bx **vals = NULL;
    idb_cg_trig *trigs = NULL;
    idb_cg_upsert *up = NULL;
    const idb_vtable *wt;
    idb_cg_dest d;

    oe = conflict_of(g, ins->replace_into ? IDB_SQL_CONFLICT_REPLACE : ins->conflict);
    if (idb_cg_fts_target(g, &ins->target.schema, &ins->target.table)) /* codegen_fts.c */
        return idb_cg_table(g, &ins->target.schema, &ins->target.table, &ins->target.alias, 1)
                   ? g->rc
                   : idb_cg_fts_insert(g, ins);
    if (ins->returning || ins->default_values || ins->with || !src)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this INSERT form");
    from_select = !src->is_values || src->prior || src->order_by || src->limit || src->with;
    nrows = from_select ? 0 : src->nrows;
    for (int r = 1; r < nrows; r++) {
        if (src->rows[r]->n != src->rows[0]->n)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "all VALUES must have the same number of terms");
    }
    if (idb_cg_table(g, &ins->target.schema, &ins->target.table, &ins->target.alias, 1))
        return g->rc;
    ti = &g->ti;
    cur = g->cur;
    if (ti->ncols > IDB_MAX_COLS_SQL)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: too many columns");
    if (idb_cg_triggers(g, ti->name, &trigs, &ntrigs))
        return g->rc;
    tmask = idb_cg_trig_mask(trigs, ntrigs, IDB_SQL_TRIG_INSERT, NULL);
    if ((tmask || ins->upsert) && nrows > 1) /* one loop body, as SQLite's co-routine: an uncorrelated
                                             * subquery in a trigger or DO UPDATE runs once */
        from_select = 1, nrows = 0; /* every VALUES row is made before the first insert */
    g->multi_write |= from_select || nrows > 1 || tmask;
    map = idb_cg_alloc(g, sizeof *map * (size_t)(ti->ncols + 1));
    if (!map)
        return g->rc;
    for (int j = 0; j < ti->ncols; j++)
        map[j] = -1;
    if (ins->has_columns) {
        for (int i = 0; i < ins->ncolumns; i++) {
            int j = idb_sql_tabinfo_column(ti, ins->columns[i].z);
            if (j >= 0) {
                if (map[j] < 0)
                    map[j] = i;
                if (j == ti->ipk)
                    ipk_pos = i;
            } else if (j == -1) {
                ipk_pos = i;
            } else {
                return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s has no column named %s", ti->name,
                                    ins->columns[i].z);
            }
        }
    } else {
        for (int j = 0; j < ti->ncols; j++)
            map[j] = j;
        ipk_pos = ti->ipk;
    }
    end = idb_cg_label(g);
    g->sc->nsrc = 0; /* the values' names see no table (the target is not in scope) */
    memset(&d, 0, sizeof d);
    if (from_select) {
        d.kind = IDB_CG_DEST_ROWS;
        d.cur = idb_cg_cursor(g, IDB_VC_SORTER);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, d.cur, 0, 0))->p4.z = "";
        idb_cg_select_to(g, src, &d);
        ncol = d.nres;
        g->p->curs[d.cur].npay = ncol;
        g->p->curs[d.cur].desc = "";
    } else {
        ncol = nrows ? src->rows[0]->n : 0;
        /* the values' names (none are in scope) before the counts, as SQLite */
        vals = idb_cg_alloc(g, sizeof *vals * (size_t)(nrows * (ncol ? ncol : 1) + 1));
        for (int r = 0; vals && r < nrows && !g->rc; r++) {
            for (int i = 0; i < ncol && !g->rc; i++)
                idb_cg_bind(g, src->rows[r]->items[i].expr, 0, &vals[r * ncol + i]);
        }
        if (vals && nrows > 1 && !g->rc && idb_cg_any_subquery(vals, nrows * ncol)) {
            /* A row reads a table (SQLite's readsTable: a temp table first), so every row is made
             * before the first insert: a subquery on the target never sees this statement's
             * rows. The rows go into the sorter INSERT ... SELECT reads, in VALUES order. */
            int R = idb_cg_reg(g, ncol ? ncol : 1);
            d.kind = IDB_CG_DEST_ROWS;
            d.cur = idb_cg_cursor(g, IDB_VC_SORTER);
            idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, d.cur, 0, 0))->p4.z = "";
            for (int r = 0; r < nrows; r++) {
                for (int i = 0; i < ncol; i++)
                    idb_cg_expr(g, vals[r * ncol + i], R + i);
                idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterInsert, d.cur, R, R))->p4.i = ncol;
            }
            g->p->curs[d.cur].npay = ncol;
            g->p->curs[d.cur].desc = "";
            from_select = 1, nrows = 0, vals = NULL;
        }
    }
    g->sc->nsrc = 1;
    if (g->rc)
        return g->rc;
    if (!ins->has_columns && ncol != ti->ncols)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s has %d columns but %d values were supplied",
                            ti->name, ti->ncols, ncol);
    if (ins->has_columns && ncol != ins->ncolumns)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "%d values for %d columns", ncol, ins->ncolumns);
    wt = idb_cg_write_table(g, ti);
    if (!wt)
        return g->rc;
    g->p->counts_changes = 1;
    if (ins->upsert && !(up = idb_cg_upsert_analyze(g, ins->upsert, ti, cur)))
        return g->rc;
    idb_cg_op(g, IDB_OP_OpenWrite, cur, 0, 0);
    base = idb_cg_reg(g, ti->ncols + 1);
    int tmp = nrows > 1 || from_select ? idb_cg_reg(g, ncol ? ncol : 1) : 0;
    int top = idb_cg_label(g), next = idb_cg_label(g);
    if (from_select) {
        idb_cg_op(g, IDB_OP_SorterSort, d.cur, end, 0);
        idb_cg_here(g, top);
        idb_cg_op(g, IDB_OP_SorterData, d.cur, tmp, 0);
        nrows = 1;
    }
    for (int r = 0; r < nrows && !g->rc; r++) {
        idb_sql_bx **row = vals ? &vals[r * ncol] : NULL;
        int copy = tmp != 0, done = from_select ? next : idb_cg_label(g);
        idb_cg_cons c;
        if (vals && nrows > 1) { /* the co-routine: the row as written, then copied into place */
            for (int i = 0; i < ncol; i++)
                idb_cg_expr(g, row[i], tmp + i);
        }
        for (int j = 0; j < ti->ncols; j++) {
            if (j == ti->ipk)
                idb_cg_op(g, IDB_OP_Null, 0, base + 1 + j, base + 1 + j);
            else if (map[j] < 0)
                idb_cg_default(g, ti, j, base + 1 + j);
            else if (copy)
                idb_cg_op(g, IDB_OP_Copy, tmp + map[j], base + 1 + j, 1);
            else
                idb_cg_expr(g, row[map[j]], base + 1 + j);
        }
        if (tmask & 1) { /* BEFORE INSERT: NEW.rowid is -1 until the rowid is made */
            int nr = idb_cg_reg(g, ti->ncols + 1);
            if (ipk_pos < 0) {
                idb_cg_op(g, IDB_OP_Integer, -1, nr, 0);
            } else {
                int nn = idb_cg_label(g);
                if (copy)
                    idb_cg_op(g, IDB_OP_Copy, tmp + ipk_pos, nr, 1);
                else
                    idb_cg_expr(g, row[ipk_pos], nr); /* evaluated again for the rowid below */
                idb_cg_op(g, IDB_OP_NotNull, nr, nn, 0);
                idb_cg_op(g, IDB_OP_Integer, -1, nr, 0);
                idb_cg_here(g, nn);
                idb_cg_op(g, IDB_OP_MustBeInt, nr, 0, 0);
            }
            if (ti->ncols)
                idb_cg_op(g, IDB_OP_Copy, base + 1, nr + 1, ti->ncols);
            table_affinity(g, ti, nr + 1);
            idb_cg_fire(g, trigs, ntrigs, IDB_SQL_TRIG_INSERT, NULL, IDB_SQL_TRIG_BEFORE, ti, 0, nr, oe, done);
        }
        if (ipk_pos >= 0) {
            const idb_sql_bx *x = row ? row[ipk_pos] : NULL;
            if (!copy && x->kind == IDB_SQL_BX_LITERAL && x->lit.type == IDB_SQL_NULL) {
                idb_cg_op(g, IDB_OP_NewRowid, cur, base, 0);
            } else {
                int nn = idb_cg_label(g);
                if (copy)
                    idb_cg_op(g, IDB_OP_Copy, tmp + ipk_pos, base, 1);
                else
                    idb_cg_expr(g, x, base);
                idb_cg_op(g, IDB_OP_NotNull, base, nn, 0);
                idb_cg_op(g, IDB_OP_NewRowid, cur, base, 0);
                idb_cg_here(g, nn);
                idb_cg_op(g, IDB_OP_MustBeInt, base, 0, 0);
            }
        } else {
            idb_cg_op(g, IDB_OP_NewRowid, cur, base, 0);
        }
        if (ti->autoinc)
            idb_cg_op(g, IDB_OP_AutoincStep, cur, base, 0); /* autoIncStep: an ignored row keeps its value taken */
        memset(&c, 0, sizeof c);
        c.ti = ti;
        c.cur = cur;
        c.wt = wt;
        c.trigs = trigs;
        c.ntrigs = ntrigs;
        c.base = base;
        c.pk_chng = ipk_pos >= 0;
        c.oe = oe;
        c.ignore = done;
        c.up = up;
        idb_cg_constraints(g, &c);
        idb_cg_fk_check(g, ti, 0, base, NULL, 0);
        idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Insert, cur, base, 0));
        o->p4.wt = wt;
        o->p5 = IDB_WR_COUNT | IDB_WR_LASTROWID;
        if (tmask & 2)
            idb_cg_fire(g, trigs, ntrigs, IDB_SQL_TRIG_INSERT, NULL, IDB_SQL_TRIG_AFTER, ti, 0, base, oe, done);
        if (!from_select)
            idb_cg_here(g, done);
    }
    if (from_select) {
        idb_cg_here(g, next);
        idb_cg_op(g, IDB_OP_SorterNext, d.cur, top, 0);
    }
    idb_cg_here(g, end);
    return g->rc;
}

/* ---- UPDATE and DELETE ---- */

int idb_cg_has_subquery(const idb_sql_bx *e)
{
    if (!e)
        return 0;
    if (e->kind == IDB_SQL_BX_SUBQUERY)
        return 1;
    /* AND / OR: c may be itself */
    if (idb_cg_has_subquery(e->a) || idb_cg_has_subquery(e->b) || (e->c != e && idb_cg_has_subquery(e->c)))
        return 1;
    for (int i = 0; i < e->nargs; i++) {
        if (idb_cg_has_subquery(e->args[i]))
            return 1;
    }
    return 0;
}

/* The first pass of UPDATE / DELETE: the rowids WHERE matches, in scan order (a rowid list) or
 * in rowid order (a sorter) when sorted (SQLite's RowSet / ephemeral table). The loop reading
 * them back starts at rs->top with the rowid in r[rs->rowid], and goes to `end` when done. */
typedef struct {
    int sorted, cur, top, rowid;
} idb_cg_rows;

static int collect(idb_cg *g, const idb_sql_bx *where, idb_cg_rows *rs, int end)
{
    idb_cg_where w;
    int r = idb_cg_reg(g, 1);

    rs->rowid = idb_cg_reg(g, 1);
    rs->top = idb_cg_label(g);
    rs->cur = idb_cg_cursor(g, rs->sorted ? IDB_VC_SORTER : IDB_VC_ROWSET);
    if (rs->sorted) {
        g->p->curs[rs->cur].nkey = 1;
        g->p->curs[rs->cur].npay = 1;
        g->p->curs[rs->cur].desc = "A";
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, rs->cur, 1, 0))->p4.z = "A";
    } else {
        idb_cg_op(g, IDB_OP_EphemOpen, rs->cur, 0, 0);
    }
    if (idb_cg_where_begin(g, &w, where, NULL, 0, NULL, NULL))
        return g->rc;
    idb_cg_op(g, IDB_OP_Rowid, g->cur, r, 0);
    if (rs->sorted)
        idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterInsert, rs->cur, r, r))->p4.i = 1;
    else
        idb_cg_op(g, IDB_OP_RowSetAdd, rs->cur, r, 0);
    idb_cg_where_end(g, &w);
    if (rs->sorted) {
        int first = idb_cg_label(g);
        idb_cg_op(g, IDB_OP_SorterSort, rs->cur, end, 0);
        idb_cg_op(g, IDB_OP_Goto, 0, first, 0);
        idb_cg_here(g, rs->top); /* the next rowid */
        idb_cg_op(g, IDB_OP_SorterNext, rs->cur, first, 0);
        idb_cg_op(g, IDB_OP_Goto, 0, end, 0);
        idb_cg_here(g, first);
        idb_cg_op(g, IDB_OP_SorterData, rs->cur, rs->rowid, 0);
    } else {
        idb_cg_here(g, rs->top);
        idb_cg_op(g, IDB_OP_RowSetRead, rs->cur, end, rs->rowid);
    }
    return g->rc;
}

static int open_target(idb_cg *g, const idb_sql_qualified *t, const idb_sql_name *indexed_by, int not_indexed)
{
    if (indexed_by->z || not_indexed)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: INDEXED BY / NOT INDEXED");
    return idb_cg_table(g, &t->schema, &t->table, &t->alias, 1);
}

void idb_cg_update_row(idb_cg *g, idb_cg_urow *u)
{
    const idb_sql_tabinfo *ti = u->ti;
    int n = ti->ncols + 1, oldr = u->old, newr = u->old + n, cur = u->cur, split;
    int tmask = idb_cg_trig_mask(u->trigs, u->ntrigs, IDB_SQL_TRIG_UPDATE, u->changes);
    idb_cg_cons c;

    if (u->where)
        idb_cg_if_false(g, u->where, u->cont, 1);
    if (u->chng_rowid) {
        idb_cg_expr(g, u->rowid_x, newr);
        idb_cg_op(g, IDB_OP_MustBeInt, newr, 0, 0);
    }
    if (u->has_fk || tmask) { /* OLD */
        for (int j = 0; j < ti->ncols; j++) {
            if (j == ti->ipk)
                idb_cg_op(g, IDB_OP_Rowid, cur, oldr + 1 + j, 0);
            else
                idb_cg_op(g, IDB_OP_Column, cur, j + 1, oldr + 1 + j);
        }
    }
    if (!u->chng_rowid)
        idb_cg_op(g, IDB_OP_Copy, oldr, newr, 1);
    for (int j = 0; j < ti->ncols; j++) { /* NEW, in table order */
        if (j == ti->ipk)
            idb_cg_op(g, IDB_OP_Null, 0, newr + 1 + j, newr + 1 + j);
        else if (u->xref[j] >= 0)
            idb_cg_expr(g, u->set[u->xref[j]], newr + 1 + j);
        else
            idb_cg_op(g, IDB_OP_Column, cur, j + 1, newr + 1 + j);
    }
    if (tmask & 1) { /* BEFORE UPDATE: it may delete the row, or change its other columns */
        table_affinity(g, ti, newr + 1);
        idb_cg_fire(g, u->trigs, u->ntrigs, IDB_SQL_TRIG_UPDATE, u->changes, IDB_SQL_TRIG_BEFORE, ti, oldr, newr, u->oe,
                    u->cont);
        idb_cg_op(g, IDB_OP_SeekRowid, cur, u->cont, oldr);
        for (int j = 0; j < ti->ncols; j++) {
            if (u->xref[j] < 0 && j != ti->ipk)
                idb_cg_op(g, IDB_OP_Column, cur, j + 1, newr + 1 + j);
        }
    }
    memset(&c, 0, sizeof c);
    c.ti = ti;
    c.cur = cur;
    c.wt = u->wt;
    c.trigs = u->trigs;
    c.ntrigs = u->ntrigs;
    c.base = newr;
    c.old = oldr;
    c.pk_chng = u->chng_rowid;
    c.chng_rowid = u->chng_rowid;
    c.oe = u->oe;
    c.ignore = u->cont;
    c.xref = u->xref;
    c.has_fk = u->has_fk;
    idb_cg_constraints(g, &c);
    if (c.replaced || u->chng_rowid) /* a REPLACE may have deleted this row */
        idb_cg_op(g, IDB_OP_SeekRowid, cur, u->cont, oldr);
    if (u->has_fk)
        idb_cg_fk_check(g, ti, oldr, 0, u->xref, u->chng_rowid);
    split = u->has_fk > 1 || u->chng_rowid; /* SQLite deletes the row before the new one's keys */
    if (split)
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Delete, cur, oldr, 0))->p4.wt = u->wt;
    if (u->has_fk)
        idb_cg_fk_check(g, ti, 0, newr, u->xref, u->chng_rowid);
    if (split) {
        idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Insert, cur, newr, 0));
        o->p4.wt = u->wt;
        o->p5 = IDB_WR_COUNT | IDB_WR_KEEPSEQ;
    } else {
        idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Update, cur, oldr, newr));
        o->p4.wt = u->wt;
        o->p5 = IDB_WR_COUNT;
    }
    if (u->has_fk)
        idb_cg_fk_actions(g, ti, 1, oldr, u->xref, u->chng_rowid);
    if (tmask & 2)
        idb_cg_fire(g, u->trigs, u->ntrigs, IDB_SQL_TRIG_UPDATE, u->changes, IDB_SQL_TRIG_AFTER, ti, oldr, newr, u->oe,
                    u->cont);
}

int idb_cg_update(idb_cg *g, const idb_sql_update *up)
{
    idb_sql_tabinfo *ti;
    idb_sql_bx *where = NULL, **set;
    int *xref, end, replace = 0;
    idb_cg_trig *trigs = NULL;
    int ntrigs = 0, tmask;
    idb_cg_urow u;
    idb_cg_rows rs = {0};

    if (up->from || up->returning || up->with)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this UPDATE form");
    if (idb_cg_fts_target(g, &up->target.schema, &up->target.table))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: UPDATE of an fts5 table");
    if (open_target(g, &up->target, &up->indexed_by, up->not_indexed))
        return g->rc;
    ti = &g->ti;
    if (ti->ncols > IDB_MAX_COLS_SQL)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: too many columns");
    if (idb_cg_triggers(g, ti->name, &trigs, &ntrigs))
        return g->rc;
    tmask = idb_cg_trig_mask(trigs, ntrigs, IDB_SQL_TRIG_UPDATE, up->set);
    memset(&u, 0, sizeof u);
    set = idb_cg_alloc(g, sizeof *set * (size_t)(up->set->n + 1));
    xref = idb_cg_alloc(g, sizeof *xref * (size_t)(ti->ncols + 1));
    if (!set || !xref)
        return g->rc;
    for (int j = 0; j < ti->ncols; j++)
        xref[j] = -1;
    for (int i = 0; i < up->set->n; i++) { /* the value, then the name (sqlite3Update) */
        const idb_sql_item *it = &up->set->items[i];
        int j;
        if (it->set_names)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: SET (columns) = row value");
        if (idb_cg_bind(g, it->expr, 0, &set[i]))
            return g->rc;
        j = idb_sql_tabinfo_column(ti, it->name.z);
        if (j == -2)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such column: %s", it->name.z);
        if (j == -1 || j == ti->ipk) {
            u.rowid_x = set[i];
            u.chng_rowid = 1;
        }
        if (j >= 0)
            xref[j] = i;
    }
    if (up->where && idb_cg_bind(g, up->where, 0, &where))
        return g->rc;
    u.oe = conflict_of(g, up->conflict);
    u.has_fk = idb_cg_fk_required(g, ti, xref, u.chng_rowid);
    if (g->rc)
        return g->rc;
    u.wt = idb_cg_write_table(g, ti);
    if (!u.wt)
        return g->rc;
    g->p->counts_changes = 1;
    g->multi_write |= tmask || u.has_fk;
    replace = u.oe == IDB_SQL_CONFLICT_REPLACE;
    for (int x = 0; !u.oe && x < ti->nidx; x++)
        replace |= ti->idx[x].onerror == IDB_SQL_CONFLICT_REPLACE;
    rs.sorted = tmask || u.has_fk || u.chng_rowid || replace || idb_cg_has_subquery(where);
    end = idb_cg_label(g);
    idb_cg_op(g, IDB_OP_OpenWrite, g->cur, 0, 0);
    collect(g, where, &rs, end);
    u.ti = ti;
    u.cur = g->cur;
    u.trigs = trigs;
    u.ntrigs = ntrigs;
    u.changes = up->set;
    u.set = set;
    u.xref = xref;
    u.old = idb_cg_reg(g, 2 * (ti->ncols + 1));
    u.cont = rs.top;
    idb_cg_op(g, IDB_OP_Copy, rs.rowid, u.old, 1);
    idb_cg_op(g, IDB_OP_SeekRowid, g->cur, rs.top, u.old);
    idb_cg_update_row(g, &u);
    idb_cg_op(g, IDB_OP_Goto, 0, rs.top, 0);
    idb_cg_here(g, end);
    return g->rc;
}

int idb_cg_delete(idb_cg *g, const idb_sql_delete *del)
{
    idb_sql_bx *where = NULL;
    idb_cg_trig *trigs = NULL;
    int ntrigs = 0, end;
    const idb_vtable *wt;
    idb_cg_rows rs = {0};

    if (del->returning || del->with)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this DELETE form");
    if (idb_cg_fts_target(g, &del->target.schema, &del->target.table))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: DELETE from an fts5 table");
    if (open_target(g, &del->target, &del->indexed_by, del->not_indexed))
        return g->rc;
    if (idb_cg_triggers(g, g->ti.name, &trigs, &ntrigs))
        return g->rc;
    if (del->where && idb_cg_bind(g, del->where, 0, &where))
        return g->rc;
    wt = idb_cg_write_table(g, &g->ti);
    if (!wt)
        return g->rc;
    g->p->counts_changes = 1;
    rs.sorted = idb_cg_trig_mask(trigs, ntrigs, IDB_SQL_TRIG_DELETE, NULL) ||
                idb_cg_fk_required(g, &g->ti, NULL, 0) || idb_cg_has_subquery(where);
    g->multi_write |= rs.sorted;
    end = idb_cg_label(g);
    idb_cg_op(g, IDB_OP_OpenWrite, g->cur, 0, 0);
    collect(g, where, &rs, end);
    idb_cg_row_delete(g, &g->ti, g->cur, wt, trigs, ntrigs, rs.rowid, 1, 0, 1); /* its triggers: OE_Default */
    idb_cg_op(g, IDB_OP_Goto, 0, rs.top, 0);
    idb_cg_here(g, end);
    return g->rc;
}
