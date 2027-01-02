/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_fk.c
 * @brief Foreign keys in the code generator (spec v2 §24.4), as SQLite 3.54.0's fkey.c:
 *        sqlite3FkLocateIndex, sqlite3FkCheck, sqlite3FkRequired, sqlite3FkActions and the
 *        action triggers (fkActionTrigger).
 *
 * @status Complete for Phase 16 (immediate constraints; DEFERRABLE is refused at prepare).
 * @issues None
 * @todo None
 *
 * Only with IDB_SQL_FK_ON (the connection's PRAGMA foreign_keys). A statement keeps one counter:
 * a child row without its parent adds 1, removing such a row or adding its parent takes 1 away;
 * the statement fails with "FOREIGN KEY constraint failed" when it ends at any count but 0
 * (stmt.c; sqlite3VdbeCheckFkImmediate: a new parent "fixing" older orphans fails too). A
 * single-row INSERT outside a trigger skips the parent side (it cannot cause or fix a
 * violation). Lists run in SQLite's order: a table's own keys last declared first, the keys
 * that point at it newest first. The actions (CASCADE, SET NULL, SET DEFAULT, RESTRICT) are
 * trigger programs made from SQL text, as SQLite makes them from parse trees: they fire from
 * the parent's row with OLD (and NEW), ON UPDATE only when the key changed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/affinity.h"
#include "sql/codegen.h"

/* ---- the schema's foreign keys ---- */

static int load_fks(idb_cg *g)
{
    idb_cg_root *r = g->root;
    const idb_schema *s = g->txn->schema;

    if (r->fks_loaded)
        return 0;
    r->fks_loaded = 1;
    for (int i = 0; i < s->ntables; i++) { /* creation order */
        const idb_stable *st = &s->tables[i];
        idb_sql_tabinfo *ti;
        int rc;

        if (!(st->flags & IDB_TABLE_SQL) || !st->sql || strncmp(st->sql, "CREATE TABLE", 12) != 0)
            continue;
        ti = idb_sql_arena_alloc(&r->top->arena, sizeof *ti);
        if (!ti)
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        rc = idb_sql_tabinfo_load(g->txn, &r->top->arena, st->name, ti);
        if (rc)
            return idb_cg_error(g, rc == IDB_ENOMEM ? IDB_SQL_NOMEM : IDB_VM_CORRUPT, -1,
                                "malformed database schema (%s)", st->name);
        if (idb_cg_keep(r->top, ti->parsed)) {
            idb_sql_tabinfo_free(ti);
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        }
        ti->parsed = NULL;
        for (int k = 0; k < ti->nfks; k++) {
            idb_cg_fkref *n = realloc(r->fks, sizeof *n * (size_t)(r->nfks + 1));
            if (!n)
                return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
            r->fks = n;
            memset(&n[r->nfks], 0, sizeof *n);
            n[r->nfks].child = ti;
            n[r->nfks].fkno = k;
            n[r->nfks].action[0] = n[r->nfks].action[1] = -1;
            r->nfks++;
        }
    }
    return 0;
}

static const idb_sql_fkinfo *fk_of(const idb_cg_fkref *f)
{
    return &f->child->fks[f->fkno];
}

/* A name inside a message's double quotes (SQLite's %w: quotes doubled). */
static void quoted(char *out, size_t cap, const char *z)
{
    size_t n = 0;

    for (; *z && n + 2 < cap; z++) {
        if (*z == '"')
            out[n++] = '"';
        out[n++] = *z;
    }
    out[n] = 0;
}

static int mismatch(idb_cg *g, const idb_cg_fkref *f)
{
    char a[300], b[300];

    quoted(a, sizeof a, f->child->name);
    quoted(b, sizeof b, fk_of(f)->parent);
    return idb_cg_error(g, IDB_SQL_ERROR, -1, "foreign key mismatch - \"%s\" referencing \"%s\"", a, b);
}

/* A declared column of the table's PRIMARY KEY (COLFLAG_PRIMKEY). */
static int pk_column(const idb_sql_tabinfo *ti, int j)
{
    if (j == ti->ipk)
        return 1;
    for (int x = 0; x < ti->nidx; x++) {
        if (!ti->idx[x].primary)
            continue;
        for (int c = 0; c < ti->idx[x].ncols; c++) {
            if (ti->idx[x].scols[c] == j + 1)
                return 1;
        }
    }
    return 0;
}

static int col_aff(const idb_sql_tabinfo *ti, int j)
{
    return j < 0 || j == ti->ipk ? IDB_SQL_AFF_INTEGER : ti->cols[j].aff;
}

/* sqlite3FkLocateIndex, then the op's descriptor. 0, or the error (mismatch / no parent). */
static int resolve(idb_cg *g, idb_cg_fkref *f, int child_side)
{
    const idb_sql_fkinfo *fk = fk_of(f);
    const char *key = fk->pcols ? fk->pcols[0] : NULL;
    idb_sql_tabinfo *p;
    idb_vfkey *vk;
    char *paff, *cmp;
    int n = fk->ncols, x = -2;

    if (f->state == 1)
        return 0;
    if (f->state == 2)
        return child_side && !f->parent ? idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: main.%s", fk->parent)
                                        : mismatch(g, f);
    f->state = 2;
    if (!f->parent) {
        p = idb_sql_arena_alloc(&g->root->top->arena, sizeof *p);
        if (!p)
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        int rc = idb_sql_tabinfo_load(g->txn, &g->root->top->arena, fk->parent, p);
        if (rc == IDB_ENOTFOUND || rc == IDB_EARG)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: main.%s", fk->parent);
        if (rc)
            return idb_cg_error(g, rc == IDB_ENOMEM ? IDB_SQL_NOMEM : IDB_VM_CORRUPT, -1,
                                "malformed database schema (%s)", fk->parent);
        if (idb_cg_keep(g->root->top, p->parsed)) {
            idb_sql_tabinfo_free(p);
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        }
        p->parsed = NULL;
        f->parent = p;
    }
    p = f->parent;
    if (p->fts)
        return mismatch(g, f);
    if (n == 1 && p->ipk >= 0 && (!key || idb_sql_ieq(p->cols[p->ipk].name, key))) {
        x = -1; /* the INTEGER PRIMARY KEY */
        f->aicol[0] = fk->cols[0];
    }
    for (int i = p->nidx - 1; x == -2 && i >= 0; i--) { /* SQLite's pIndex order: newest first */
        const idb_sql_idxinfo *ix = &p->idx[i];
        int c;
        if (!ix->unique || ix->ncols != n)
            continue;
        if (!key) {
            if (ix->primary) {
                for (c = 0; c < n; c++)
                    f->aicol[c] = fk->cols[c];
                x = i;
            }
            continue;
        }
        for (c = 0; c < n; c++) {
            int j = ix->scols[c] == 0 ? p->ipk : ix->scols[c] - 1, k;
            if (j < 0)
                break;
            for (k = 0; k < n && !idb_sql_ieq(fk->pcols[k], p->cols[j].name); k++)
                ;
            if (k == n)
                break;
            f->aicol[c] = fk->cols[k];
        }
        if (c == n)
            x = i;
    }
    if (x == -2)
        return mismatch(g, f);
    vk = idb_cg_alloc(g, sizeof *vk);
    paff = idb_cg_alloc(g, (size_t)n + 1);
    cmp = idb_cg_alloc(g, (size_t)n + 1);
    if (!vk || !paff || !cmp)
        return g->rc;
    vk->parent = p->name;
    vk->pindex = x >= 0 ? p->idx[x].name : NULL;
    vk->child = f->child->name;
    vk->cncols = f->child->ncols + 1;
    vk->ncols = n;
    vk->pcols = idb_cg_alloc(g, sizeof *vk->pcols * (size_t)n);
    vk->ccols = idb_cg_alloc(g, sizeof *vk->ccols * (size_t)n);
    if (!vk->pcols || !vk->ccols)
        return g->rc;
    for (int c = 0; c < n; c++) {
        int pj = x >= 0 ? (p->idx[x].scols[c] == 0 ? p->ipk : p->idx[x].scols[c] - 1) : p->ipk;
        int cj = f->aicol[c], pa = col_aff(p, pj), ca = col_aff(f->child, cj);
        vk->pcols[c] = x >= 0 ? p->idx[x].scols[c] : 0;
        vk->ccols[c] = cj == f->child->ipk ? 0 : cj + 1;
        paff[c] = (char)(pa < IDB_SQL_AFF_BLOB ? IDB_SQL_AFF_BLOB : pa > IDB_SQL_AFF_NUMERIC ? IDB_SQL_AFF_NUMERIC : pa);
        cmp[c] = (char)(idb_sql_aff_is_numeric(pa) || idb_sql_aff_is_numeric(ca) ? IDB_SQL_AFF_NUMERIC : IDB_SQL_AFF_BLOB);
    }
    vk->paff = paff;
    vk->cmpaff = cmp;
    vk->self = idb_sql_ieq(f->child->name, p->name);
    f->pidx = x;
    f->vk = vk;
    f->state = 1;
    return 0;
}

/* fkChildIsModified / fkParentIsModified over the UPDATE's changed columns. */
static int child_modified(const idb_sql_tabinfo *ti, const idb_sql_fkinfo *fk, const int *ch, int chng_rowid)
{
    for (int i = 0; i < fk->ncols; i++) {
        if (ch[fk->cols[i]] >= 0 || (fk->cols[i] == ti->ipk && chng_rowid))
            return 1;
    }
    return 0;
}

static int parent_modified(const idb_sql_tabinfo *ti, const idb_sql_fkinfo *fk, const int *ch, int chng_rowid)
{
    for (int i = 0; i < fk->ncols; i++) {
        const char *key = fk->pcols ? fk->pcols[i] : NULL;
        for (int j = 0; j < ti->ncols; j++) {
            if (ch[j] < 0 && !(j == ti->ipk && chng_rowid))
                continue;
            if (key ? idb_sql_ieq(ti->cols[j].name, key) : pk_column(ti, j))
                return 1;
        }
    }
    return 0;
}

static int is_child(const idb_cg_fkref *f, const idb_sql_tabinfo *ti)
{
    return idb_sql_ieq(f->child->name, ti->name);
}

static int is_parent(const idb_cg_fkref *f, const idb_sql_tabinfo *ti)
{
    return idb_sql_ieq(fk_of(f)->parent, ti->name);
}

int idb_cg_fk_required(idb_cg *g, const idb_sql_tabinfo *ti, const int *ch, int chng_rowid)
{
    int ret = 1, have = 0;

    if (!(g->flags & IDB_SQL_FK_ON) || ti->fts || load_fks(g))
        return 0;
    for (int k = 0; k < g->root->nfks; k++) {
        const idb_cg_fkref *f = &g->root->fks[k];
        if (!ch) {
            if (is_child(f, ti) || is_parent(f, ti))
                return 1;
            continue;
        }
        if (is_child(f, ti) && child_modified(ti, fk_of(f), ch, chng_rowid)) {
            if (idb_sql_ieq(ti->name, fk_of(f)->parent))
                ret = 2;
            have = 1;
        }
    }
    for (int k = ch ? g->root->nfks - 1 : -1; k >= 0; k--) {
        const idb_cg_fkref *f = &g->root->fks[k];
        if (is_parent(f, ti) && parent_modified(ti, fk_of(f), ch, chng_rowid)) {
            if (fk_of(f)->on_update != IDB_SQL_FK_NONE)
                return 2;
            have = 1;
        }
    }
    return have ? ret : 0;
}

int idb_cg_fk_parent(idb_cg *g, const idb_sql_tabinfo *ti)
{
    if (!(g->flags & IDB_SQL_FK_ON) || ti->fts || load_fks(g))
        return 0;
    for (int k = 0; k < g->root->nfks; k++) {
        if (is_parent(&g->root->fks[k], ti))
            return 1;
    }
    return 0;
}

void idb_cg_fk_check(idb_cg *g, const idb_sql_tabinfo *ti, int old, int new_row, const int *ch, int chng_rowid)
{
    if (!(g->flags & IDB_SQL_FK_ON) || ti->fts || load_fks(g))
        return;
    for (int k = g->root->nfks - 1; k >= 0 && !g->rc; k--) { /* ti as the child */
        idb_cg_fkref *f = &g->root->fks[k];
        const idb_sql_fkinfo *fk = fk_of(f);
        int ok;
        if (!is_child(f, ti))
            continue;
        if (ch && !idb_sql_ieq(ti->name, fk->parent) && !child_modified(ti, fk, ch, chng_rowid))
            continue;
        if (resolve(g, f, 1))
            return;
        if (old) { /* a child row goes: it may resolve a violation */
            ok = idb_cg_label(g);
            idb_cg_op(g, IDB_OP_FkIfZero, 0, ok, 0);
            idb_cg_at(g, idb_cg_op(g, IDB_OP_FkParent, 0, ok, old))->p4.fk = f->vk;
            idb_cg_op(g, IDB_OP_FkCounter, 0, -1, 0);
            idb_cg_here(g, ok);
        }
        if (new_row) { /* a child row comes: it needs its parent */
            idb_vop *o;
            ok = idb_cg_label(g);
            o = idb_cg_at(g, idb_cg_op(g, IDB_OP_FkParent, 0, ok, new_row));
            o->p4.fk = f->vk;
            o->p5 = 1;
            if (!g->trig_ti && !g->multi_write) { /* one row, no statement journal: fail now */
                o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Halt, IDB_VM_CONSTRAINT, 787, IDB_SQL_CONFLICT_ABORT));
                o->p4.z = "FOREIGN KEY constraint failed";
            } else {
                idb_cg_op(g, IDB_OP_FkCounter, 0, 1, 0);
            }
            idb_cg_here(g, ok);
        }
    }
    for (int k = g->root->nfks - 1; k >= 0 && !g->rc; k--) { /* ti as the parent */
        idb_cg_fkref *f = &g->root->fks[k];
        if (!is_parent(f, ti))
            continue;
        if (ch && !parent_modified(ti, fk_of(f), ch, chng_rowid))
            continue;
        if (!g->trig_ti && !g->multi_write)
            continue; /* one row into a parent cannot cause or fix an immediate violation */
        if (resolve(g, f, 0))
            return;
        if (new_row) {
            int skip = idb_cg_label(g);
            idb_cg_op(g, IDB_OP_FkIfZero, 0, skip, 0);
            idb_cg_at(g, idb_cg_op(g, IDB_OP_FkChildren, -1, 0, new_row))->p4.fk = f->vk;
            idb_cg_here(g, skip);
        }
        if (old) {
            idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_FkChildren, 1, 0, old));
            int action = ch ? fk_of(f)->on_update : fk_of(f)->on_delete;
            o->p4.fk = f->vk;
            o->p5 = (uint16_t)f->vk->self;
            /* sqlite3FkCheck: a CASCADE / SET NULL action mends what removing the key breaks */
            if (action != IDB_SQL_FK_CASCADE && action != IDB_SQL_FK_SET_NULL)
                g->may_abort = 1;
        }
    }
}

void idb_cg_fk_actions(idb_cg *g, const idb_sql_tabinfo *ti, int update, int old, const int *ch, int chng_rowid)
{
    if (!(g->flags & IDB_SQL_FK_ON) || ti->fts || load_fks(g))
        return;
    for (int k = g->root->nfks - 1; k >= 0 && !g->rc; k--) {
        idb_cg_fkref *f = &g->root->fks[k];
        const idb_sql_fkinfo *fk = fk_of(f);
        int action = update ? fk->on_update : fk->on_delete;
        if (!is_parent(f, ti) || (ch && !parent_modified(ti, fk, ch, chng_rowid)) || action == IDB_SQL_FK_NONE)
            continue;
        if (resolve(g, f, 0))
            return;
        if (f->action[update] < 0)
            f->action[update] = idb_cg_sub_add(g, NULL, IDB_SQL_CONFLICT_ABORT, ti, k, update);
        idb_cg_program(g, f->action[update], old, update ? old + ti->ncols + 1 : 0, 0, 0); /* DELETE: no NEW */
    }
}

/* ---- the action programs' text ---- */

typedef struct {
    char *z;
    size_t n, cap;
    int oom;
} sbuf;

static void put(sbuf *b, const char *s, size_t n)
{
    if (b->oom)
        return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->cap + n + 64) * 2;
        char *z = realloc(b->z, cap);
        if (!z) {
            b->oom = 1;
            return;
        }
        b->z = z;
        b->cap = cap;
    }
    memcpy(b->z + b->n, s, n);
    b->n += n;
    b->z[b->n] = 0;
}

static void puts_(sbuf *b, const char *s)
{
    put(b, s, strlen(s));
}

static void ident(sbuf *b, const char *s)
{
    put(b, "\"", 1);
    for (; *s; s++) {
        put(b, s, 1);
        if (*s == '"')
            put(b, "\"", 1); /* a quote inside a quoted name is doubled */
    }
    put(b, "\"", 1);
}

char *idb_cg_fk_action_sql(idb_cg_root *r, int k, int which)
{
    const idb_cg_fkref *f = &r->fks[k];
    const idb_sql_fkinfo *fk = fk_of(f);
    const idb_sql_tabinfo *p = f->parent, *c = f->child;
    int action = which ? fk->on_update : fk->on_delete;
    sbuf b = {0};

    puts_(&b, "CREATE TRIGGER \"fk\" AFTER ");
    puts_(&b, which ? "UPDATE" : "DELETE");
    puts_(&b, " ON ");
    ident(&b, p->name);
    if (which) { /* ON UPDATE: only when the key changed */
        puts_(&b, " WHEN NOT (");
        for (int i = 0; i < fk->ncols; i++) {
            int pj = f->pidx >= 0 ? (p->idx[f->pidx].scols[i] == 0 ? p->ipk : p->idx[f->pidx].scols[i] - 1) : p->ipk;
            puts_(&b, i ? " AND \"old\"." : "\"old\".");
            ident(&b, p->cols[pj].name);
            puts_(&b, " IS \"new\".");
            ident(&b, p->cols[pj].name);
        }
        puts_(&b, ")");
    }
    puts_(&b, " BEGIN ");
    if (action == IDB_SQL_FK_RESTRICT) {
        puts_(&b, "SELECT RAISE(ABORT, 'FOREIGN KEY constraint failed') FROM ");
        ident(&b, c->name);
    } else if (action == IDB_SQL_FK_CASCADE && !which) {
        puts_(&b, "DELETE FROM ");
        ident(&b, c->name);
    } else {
        puts_(&b, "UPDATE ");
        ident(&b, c->name);
        puts_(&b, " SET ");
        for (int i = 0; i < fk->ncols; i++) {
            int pj = f->pidx >= 0 ? (p->idx[f->pidx].scols[i] == 0 ? p->ipk : p->idx[f->pidx].scols[i] - 1) : p->ipk;
            const char *d = c->cols[f->aicol[i]].dflt_text;
            if (i)
                puts_(&b, ", ");
            ident(&b, c->cols[f->aicol[i]].name);
            if (action == IDB_SQL_FK_CASCADE) {
                puts_(&b, " = \"new\".");
                ident(&b, p->cols[pj].name);
            } else if (action == IDB_SQL_FK_SET_DEFAULT && d) {
                puts_(&b, " = (");
                puts_(&b, d);
                puts_(&b, ")");
            } else {
                puts_(&b, " = NULL");
            }
        }
    }
    puts_(&b, " WHERE ");
    for (int i = 0; i < fk->ncols; i++) { /* OLD.parent_key = child_key */
        int pj = f->pidx >= 0 ? (p->idx[f->pidx].scols[i] == 0 ? p->ipk : p->idx[f->pidx].scols[i] - 1) : p->ipk;
        puts_(&b, i ? " AND \"old\"." : "\"old\".");
        ident(&b, p->cols[pj].name);
        puts_(&b, " = ");
        ident(&b, c->cols[f->aicol[i]].name);
    }
    puts_(&b, "; END");
    if (b.oom) {
        free(b.z);
        return NULL;
    }
    return b.z;
}
