/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_dml.c
 * @brief INSERT ... VALUES (one row or many), UPDATE and DELETE to VM code (codegen.h), in
 *        SQLite 3.54.0's order (insert.c, update.c, delete.c): which expression is evaluated
 *        first, when the rowid is made, which check fails first.
 *
 * @status Complete for Phase 14b (ABORT conflict handling, no triggers, no CHECK).
 * @issues None
 * @todo Phase 16: OR IGNORE / REPLACE / FAIL / ROLLBACK, UPSERT, CHECK, triggers, FK actions.
 *
 * INSERT: names (table, column list, then the values' names), then the counts; for each row the
 * declared columns in table order (a column the list leaves out takes its DEFAULT), then the
 * rowid (the INTEGER PRIMARY KEY's value, NULL = a new one, else MustBeInt); a multi-row VALUES
 * evaluates each row as written (SQLite runs it as a co-routine). Then affinity, NOT NULL in
 * column order, then the rowid and the UNIQUE checks (vdbe_cursor.c), then the put.
 * UPDATE / DELETE: the matching rowids are collected first (a rowid list), then each row is
 * read again and changed, so a row is never visited twice. UPDATE computes the new rowid first
 * (MustBeInt), then the columns in table order (an unchanged column copies the old value).
 */
#include <stdio.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

/* The write descriptor: the table, its storage layout and its UNIQUE checks. */
static int write_table(idb_cg *g)
{
    const idb_sql_tabinfo *ti = &g->ti;
    idb_vtable *w = idb_sql_arena_alloc(&g->p->arena, sizeof *w);
    char buf[1024];

    if (!w)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    memset(w, 0, sizeof *w);
    w->name = ti->name;
    w->ncols = ti->ncols + 1;
    w->ipk = ti->ipk >= 0 ? ti->ipk + 1 : 0;
    snprintf(buf, sizeof buf, "UNIQUE constraint failed: %s.%s", ti->name,
             ti->ipk >= 0 ? ti->cols[ti->ipk].name : "rowid");
    w->rowid_msg = idb_cg_str(g, buf, strlen(buf));
    w->rowid_code = ti->ipk >= 0 ? 1555 : 2579;
    w->uniq = idb_sql_arena_alloc(&g->p->arena, sizeof *w->uniq * (size_t)(ti->nidx + 1));
    if (!w->uniq)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    for (int x = ti->nidx - 1; x >= 0; x--) { /* SQLite's pIndex list: newest first */
        const idb_sql_idxinfo *ix = &ti->idx[x];
        idb_vunique *u;
        size_t n = 0;

        if (!ix->unique)
            continue;
        u = &w->uniq[w->nuniq++];
        u->name = ix->name;
        u->ncols = ix->ncols;
        u->cols = ix->scols;
        u->primary = ix->primary;
        n = (size_t)snprintf(buf, sizeof buf, "UNIQUE constraint failed: ");
        for (int c = 0; c < ix->ncols && n < sizeof buf; c++) {
            int s = ix->scols[c];
            n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%s.%s", c ? ", " : "", ti->name,
                                  s == 0 ? (ti->ipk >= 0 ? ti->cols[ti->ipk].name : "rowid") : ti->cols[s - 1].name);
        }
        u->msg = idb_cg_str(g, buf, strlen(buf));
    }
    g->p->wtab = w;
    g->p->readonly = 0;
    g->p->counts_changes = 1;
    return g->rc;
}

/* Affinity, NOT NULL (column order) for the row in base (rowid, then the declared columns). */
static void checks(idb_cg *g, int base)
{
    const idb_sql_tabinfo *ti = &g->ti;
    char *aff = idb_sql_arena_alloc(&g->p->arena, (size_t)ti->ncols + 1);
    char buf[600];

    if (!aff) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return;
    }
    for (int j = 0; j < ti->ncols; j++)
        aff[j] = (char)(j == ti->ipk ? IDB_SQL_AFF_BLOB : ti->cols[j].aff);
    aff[ti->ncols] = 0;
    if (ti->ncols)
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Affinity, base + 1, ti->ncols, 0))->p4.z = aff;
    for (int j = 0; j < ti->ncols; j++) {
        if (!ti->cols[j].notnull || j == ti->ipk)
            continue;
        snprintf(buf, sizeof buf, "NOT NULL constraint failed: %s.%s", ti->name, ti->cols[j].name);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_HaltIfNull, base + 1 + j, 1299, 0))->p4.z = idb_cg_str(g, buf, strlen(buf));
    }
}

/* A column's DEFAULT (bound from the table's CREATE text), or NULL. */
static void code_default(idb_cg *g, int j, int target)
{
    const idb_sql_expr *d = g->ti.cols[j].dflt;
    idb_sql_binder b;
    idb_sql_bx *x = NULL;
    const char *sql = g->p->keep[g->ti_keep]->sql;

    if (!d) {
        idb_cg_op(g, IDB_OP_Null, 0, target, target);
        return;
    }
    idb_sql_binder_init(&b, &g->p->arena, sql, NULL, NULL, 0);
    if (idb_sql_bind_expr(&b, d, &x) || idb_sql_bind_finish(&b)) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "%s", b.msg[0] ? b.msg : b.err.msg ? b.err.msg : "bad DEFAULT");
        return;
    }
    idb_cg_expr(g, x, target);
}

int idb_cg_insert(idb_cg *g, const idb_sql_insert *ins)
{
    const idb_sql_select *src = ins->select;
    const idb_sql_tabinfo *ti;
    int map[IDB_MAX_COLS_SQL], ipk_pos = -1, ncol, nrows, cur, base, end, from_select;
    idb_sql_bx **vals = NULL;
    idb_cg_dest d;

    if (idb_cg_fts_target(g, &ins->target.schema, &ins->target.table)) /* codegen_fts.c */
        return idb_cg_table(g, &ins->target.schema, &ins->target.table, &ins->target.alias, 1)
                   ? g->rc
                   : idb_cg_fts_insert(g, ins);
    if (ins->conflict || ins->replace_into || ins->upsert || ins->returning || ins->default_values || ins->with)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this INSERT form");
    if (!src)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this INSERT form");
    /* VALUES is bound in place; anything else (a SELECT, a compound, VALUES with ORDER BY /
     * LIMIT) is run first into a sorter, then inserted row by row (SQLite: a temp table when
     * the SELECT reads the target; the rows are the same) */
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
    }
    g->sc->nsrc = 1;
    if (g->rc)
        return g->rc;
    if (!ins->has_columns && ncol != ti->ncols)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "table %s has %d columns but %d values were supplied",
                            ti->name, ti->ncols, ncol);
    if (ins->has_columns && ncol != ins->ncolumns)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "%d values for %d columns", ncol, ins->ncolumns);
    if (write_table(g))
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
        int have_rowid = 0, copy = tmp != 0;
        if (vals && nrows > 1) { /* the co-routine: the row as written, then copied into place */
            for (int i = 0; i < ncol; i++)
                idb_cg_expr(g, row[i], tmp + i);
        }
        for (int j = 0; j < ti->ncols; j++) {
            if (j == ti->ipk) {
                idb_cg_op(g, IDB_OP_Null, 0, base + 1 + j, base + 1 + j);
            } else if (map[j] < 0) {
                code_default(g, j, base + 1 + j);
            } else if (copy) {
                idb_cg_op(g, IDB_OP_Copy, tmp + map[j], base + 1 + j, 1);
            } else {
                idb_cg_expr(g, row[map[j]], base + 1 + j);
            }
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
            have_rowid = 1;
        }
        if (!have_rowid)
            idb_cg_op(g, IDB_OP_NewRowid, cur, base, 0);
        checks(g, base);
        idb_cg_at(g, idb_cg_op(g, IDB_OP_Insert, cur, base, 0))->p5 = IDB_WR_COUNT | IDB_WR_LASTROWID;
    }
    if (from_select) {
        idb_cg_here(g, next);
        idb_cg_op(g, IDB_OP_SorterNext, d.cur, top, 0);
    }
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

/* The first pass of UPDATE / DELETE: the rowids WHERE matches, into a rowid list. */
static int collect(idb_cg *g, const idb_sql_bx *where, int *list)
{
    idb_cg_where w;
    int r = idb_cg_reg(g, 1);

    *list = idb_cg_cursor(g, IDB_VC_ROWSET);
    idb_cg_op(g, IDB_OP_EphemOpen, *list, 0, 0);
    if (idb_cg_where_begin(g, &w, where, NULL, 0, NULL, NULL))
        return g->rc;
    idb_cg_op(g, IDB_OP_Rowid, g->cur, r, 0);
    idb_cg_op(g, IDB_OP_RowSetAdd, *list, r, 0);
    idb_cg_where_end(g, &w);
    return g->rc;
}

static int open_target(idb_cg *g, const idb_sql_qualified *t, const idb_sql_name *indexed_by, int not_indexed)
{
    if (indexed_by->z || not_indexed)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: INDEXED BY / NOT INDEXED");
    return idb_cg_table(g, &t->schema, &t->table, &t->alias, 1);
}

int idb_cg_update(idb_cg *g, const idb_sql_update *up)
{
    const idb_sql_tabinfo *ti;
    idb_sql_bx *where = NULL, *rowid_x = NULL, **set;
    int xref[IDB_MAX_COLS_SQL], list, top, end, old, base;

    if (up->conflict || up->from || up->returning || up->with)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this UPDATE form");
    if (idb_cg_fts_target(g, &up->target.schema, &up->target.table))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: UPDATE of an fts5 table");
    if (open_target(g, &up->target, &up->indexed_by, up->not_indexed))
        return g->rc;
    ti = &g->ti;
    if (ti->ncols > IDB_MAX_COLS_SQL)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: too many columns");
    set = idb_sql_arena_alloc(&g->p->arena, sizeof *set * (size_t)(up->set->n + 1));
    if (!set)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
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
        if (j == -1 || j == ti->ipk)
            rowid_x = set[i];
        if (j >= 0)
            xref[j] = i;
    }
    if (up->where && idb_cg_bind(g, up->where, 0, &where))
        return g->rc;
    if (write_table(g))
        return g->rc;
    end = idb_cg_label(g);
    idb_cg_op(g, IDB_OP_OpenWrite, g->cur, 0, 0);
    collect(g, where, &list);
    old = idb_cg_reg(g, 1);
    base = idb_cg_reg(g, ti->ncols + 1);
    top = idb_cg_label(g);
    idb_cg_here(g, top);
    idb_cg_op(g, IDB_OP_RowSetRead, list, end, old);
    idb_cg_op(g, IDB_OP_SeekRowid, g->cur, top, old);
    if (rowid_x) {
        idb_cg_expr(g, rowid_x, base);
        idb_cg_op(g, IDB_OP_MustBeInt, base, 0, 0);
    } else {
        idb_cg_op(g, IDB_OP_Copy, old, base, 1);
    }
    for (int j = 0; j < ti->ncols; j++) {
        if (j == ti->ipk)
            idb_cg_op(g, IDB_OP_Null, 0, base + 1 + j, base + 1 + j);
        else if (xref[j] >= 0)
            idb_cg_expr(g, set[xref[j]], base + 1 + j);
        else
            idb_cg_op(g, IDB_OP_Column, g->cur, j + 1, base + 1 + j);
    }
    checks(g, base);
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Update, g->cur, old, base))->p5 = IDB_WR_COUNT;
    idb_cg_op(g, IDB_OP_Goto, 0, top, 0);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_delete(idb_cg *g, const idb_sql_delete *del)
{
    idb_sql_bx *where = NULL;
    int list, top, end, r;

    if (del->returning || del->with)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: this DELETE form");
    if (idb_cg_fts_target(g, &del->target.schema, &del->target.table))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: DELETE from an fts5 table");
    if (open_target(g, &del->target, &del->indexed_by, del->not_indexed))
        return g->rc;
    if (del->where && idb_cg_bind(g, del->where, 0, &where))
        return g->rc;
    if (write_table(g))
        return g->rc;
    end = idb_cg_label(g);
    idb_cg_op(g, IDB_OP_OpenWrite, g->cur, 0, 0);
    collect(g, where, &list);
    r = idb_cg_reg(g, 1);
    top = idb_cg_label(g);
    idb_cg_here(g, top);
    idb_cg_op(g, IDB_OP_RowSetRead, list, end, r);
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Delete, g->cur, r, 0))->p5 = IDB_WR_COUNT;
    idb_cg_op(g, IDB_OP_Goto, 0, top, 0);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}
