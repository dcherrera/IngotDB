/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen.c
 * @brief The code generator's shared parts (codegen.h): ops, registers, labels, the
 *        single-table name resolver, the statement dispatch, CREATE TABLE / INDEX and the
 *        SAVEPOINT statements, and the root compile that adds trigger programs.
 *
 * @status Complete for Phase 17.
 * @issues None
 * @todo None
 */
#include "sql/codegen.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/features.h"
#include "sql/table.h"
#include "sql/view.h"

#define BUILT_PHASE 17

/* Features the expression binder refuses itself, with the node's offset (12a's behaviour). */
static const char *const feature_tags[] = {
#define X(tag, what, phase) #tag,
#include "sql/features.def"
#undef X
};

/* The first unsupported feature that is not an expression's (the binder names those). */
static int first_unsupported(const idb_sql_features *used)
{
    for (int f = 0; f < IDB_SQL_FEAT_COUNT; f++) {
        if (idb_sql_features_has(used, f) && idb_sql_feature_phase(f) > BUILT_PHASE &&
            strncmp(feature_tags[f], "EXPR_", 5) != 0 && f != IDB_SQL_FEAT_STMT_CREATE_VTAB /* 19b */)
            return f;
    }
    return -1;
}

int idb_cg_error(idb_cg *g, int rc, int off, const char *fmt, ...)
{
    va_list ap;

    if (g->rc)
        return g->rc;
    g->rc = rc;
    g->off = off;
    va_start(ap, fmt);
    vsnprintf(g->msg, sizeof g->msg, fmt, ap);
    va_end(ap);
    return rc;
}

static idb_vop scratch_op;

int idb_cg_op(idb_cg *g, int op, int p1, int p2, int p3)
{
    int a = idb_vprog_add(g->p, op, p1, p2, p3);

    if (a < 0)
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    return a;
}

idb_vop *idb_cg_at(idb_cg *g, int addr)
{
    if (addr < 0 || addr >= g->p->nops) {
        memset(&scratch_op, 0, sizeof scratch_op);
        return &scratch_op;
    }
    return &g->p->ops[addr];
}

int idb_cg_reg(idb_cg *g, int n)
{
    int first = g->p->nmem + 1;

    g->p->nmem += n > 0 ? n : 1;
    return first;
}

int idb_cg_label(idb_cg *g)
{
    if (g->nlabels == g->caplabels) {
        int cap = g->caplabels ? g->caplabels * 2 : 32;
        int *l = realloc(g->labels, sizeof *l * (size_t)cap);
        if (!l) {
            idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
            return -1;
        }
        g->labels = l;
        g->caplabels = cap;
    }
    g->labels[g->nlabels] = -1;
    return -1 - g->nlabels++;
}

void idb_cg_here(idb_cg *g, int label)
{
    int k = -1 - label;

    if (k >= 0 && k < g->nlabels)
        g->labels[k] = g->p->nops;
}

int idb_cg_cursor(idb_cg *g, int kind)
{
    idb_vprog *p = g->p;
    idb_vcursor_def *c = idb_sql_arena_alloc(&p->arena, sizeof *c * (size_t)(p->ncurs + 1));

    if (!c) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return 0;
    }
    if (p->ncurs)
        memcpy(c, p->curs, sizeof *c * (size_t)p->ncurs);
    memset(&c[p->ncurs], 0, sizeof *c);
    c[p->ncurs].kind = kind;
    p->curs = c;
    return p->ncurs++;
}

const char *idb_cg_str(idb_cg *g, const char *s, size_t n)
{
    char *z = idb_sql_arena_strndup(&g->p->arena, s ? s : "", s ? n : 0);

    if (!z)
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    return z ? z : "";
}

void idb_cg_value(idb_cg *g, const idb_sql_value *v, int target)
{
    idb_sql_value *c = idb_sql_arena_alloc(&g->p->arena, sizeof *c);

    if (!c) {
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
        return;
    }
    *c = *v; /* literal bytes live in the arena or the parsed text, both as long as the program */
    c->own = 0;
    c->numtext = 0;
    if (v->type == IDB_SQL_INTEGER && v->i >= INT32_MIN && v->i <= INT32_MAX) {
        idb_cg_op(g, IDB_OP_Integer, (int)v->i, target, 0);
        return;
    }
    if (v->type == IDB_SQL_NULL) {
        idb_cg_op(g, IDB_OP_Null, 0, target, target);
        return;
    }
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Value, 0, target, 0))->p4.val = c;
}

static int is_jump(const idb_vop *o)
{
    switch (o->op) {
    case IDB_OP_Goto: case IDB_OP_Gosub: case IDB_OP_Once: case IDB_OP_TriJump: case IDB_OP_If:
    case IDB_OP_IfNot: case IDB_OP_IsNull: case IDB_OP_NotNull: case IDB_OP_BetweenSkip:
    case IDB_OP_MustBeInt: case IDB_OP_IfZero: case IDB_OP_IfPosDecr: case IDB_OP_DecrJumpZero:
    case IDB_OP_Rewind: case IDB_OP_Next: case IDB_OP_SeekRowid: case IDB_OP_SeekGE: case IDB_OP_SeekRev:
    case IDB_OP_IdxEnd: case IDB_OP_SorterSort: case IDB_OP_SorterNext: case IDB_OP_Found:
    case IDB_OP_FtsFilter:
    case IDB_OP_RowSetRead:
    case IDB_OP_NoConflict: case IDB_OP_FkIfZero: case IDB_OP_FkParent: case IDB_OP_Program:
        return 1;
    default:
        return 0;
    }
}

static int fix(idb_cg *g, int v)
{
    int k = -1 - v;

    if (v >= 0)
        return v;
    if (k >= g->nlabels || g->labels[k] < 0) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "internal error: unplaced label");
        return 0;
    }
    return g->labels[k];
}

/* An op SQLite's code generator calls sqlite3MayAbort for: a function call
 * (sqlite3VdbeAddFunctionCall), RAISE(ABORT), a constraint that ABORTs (sqlite3HaltConstraint, NOT
 * NULL), an immediate foreign key's counter (fkLookupParent), OP_MustBeInt (an INSERT's given
 * rowid, an UPDATE's new one) and a virtual table write (OP_VUpdate); LIMIT / OFFSET: idb_cg_limit. */
static int may_abort(const idb_vop *o)
{
    switch (o->op) {
    case IDB_OP_Function: case IDB_OP_MustBeInt: case IDB_OP_FtsWrite:
        return 1;
    case IDB_OP_Raise:
        return o->p1 == IDB_SQL_RAISE_ABORT;
    case IDB_OP_Halt:
    case IDB_OP_HaltIfNull:
        return (o->op == IDB_OP_HaltIfNull || o->p1 == IDB_VM_CONSTRAINT) &&
               (o->p3 == 0 || o->p3 == IDB_SQL_CONFLICT_ABORT);
    case IDB_OP_FkCounter:
        return o->p2 > 0;
    default:
        return 0;
    }
}

/* The statement or one of its trigger programs (all on the top program's list) may abort. */
static int any_may_abort(const idb_vprog *p)
{
    int any = p->may_abort;

    for (int i = 0; i < p->nsubs && !any; i++)
        any = p->subs[i] && p->subs[i]->may_abort;
    return any;
}

int idb_cg_finish(idb_cg *g)
{
    idb_vprog *p = g->p;

    p->may_abort |= g->may_abort;
    for (int i = 0; i < p->nops && !g->rc; i++) {
        idb_vop *o = &p->ops[i];
        p->may_abort |= may_abort(o);
        if (is_jump(o))
            o->p2 = fix(g, o->p2);
        else if (o->op >= IDB_OP_Eq && o->op <= IDB_OP_Ge && !(o->p5 & IDB_CMP_STORE))
            o->p3 = fix(g, o->p3);
        else if (o->op == IDB_OP_InCmp)
            o->p4.i = fix(g, (int)o->p4.i);
    }
    return g->rc;
}

/* ---- scopes and names ---- */

void idb_cg_push(idb_cg *g, idb_cg_scope *s, const idb_sql_with *with)
{
    memset(s, 0, sizeof *s);
    s->outer = g->sc;
    s->with = with;
    idb_sql_binder_init(&s->b, &g->p->arena, g->sql, idb_cg_resolve, g, 0);
    s->b.subquery = idb_cg_subquery;
    s->b.subquery_user = g;
    g->sc = s;
}

int idb_cg_pop(idb_cg *g, idb_cg_scope *s)
{
    if (!g->rc && idb_sql_bind_finish(&s->b))
        idb_cg_error(g, s->b.err.code ? s->b.err.code : IDB_SQL_ERROR, s->b.err.offset, "%s",
                     s->b.msg[0] ? s->b.msg : s->b.err.msg ? s->b.err.msg : "error");
    g->sc = s->outer;
    return g->rc;
}

void *idb_cg_alloc(idb_cg *g, size_t n)
{
    void *p = idb_sql_arena_alloc(&g->p->arena, n ? n : 1);

    if (!p)
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    else
        memset(p, 0, n ? n : 1);
    return p;
}

idb_cg_src *idb_cg_add_src(idb_cg *g, int kind)
{
    idb_cg_scope *s = g->sc;
    idb_cg_src *n;

    if (s->nsrc >= IDB_CG_MAX_SRC) {
        idb_cg_error(g, IDB_SQL_ERROR, -1, "at most %d tables in a join", IDB_CG_MAX_SRC);
        return NULL;
    }
    n = idb_cg_alloc(g, sizeof *n * (size_t)(s->nsrc + 1));
    if (!n)
        return NULL;
    if (s->nsrc)
        memcpy(n, s->src, sizeof *n * (size_t)s->nsrc);
    s->src = n;
    n = &s->src[s->nsrc++];
    n->kind = kind;
    n->cur = idb_cg_cursor(g, kind == IDB_CG_SRC_TABLE ? IDB_VC_TABLE : IDB_VC_SORTER);
    return n;
}

int idb_cg_src_index(const idb_cg *g, int cur)
{
    for (int i = 0; i < g->sc->nsrc; i++) {
        if (g->sc->src[i].cur == cur)
            return i;
    }
    return -1;
}

idb_cg_src *idb_cg_src_of(idb_cg *g, int cur)
{
    int i = idb_cg_src_index(g, cur);

    return i < 0 ? NULL : &g->sc->src[i];
}

const char *idb_cg_src_colname(const idb_cg_src *s, int slot)
{
    if (s->kind == IDB_CG_SRC_ROWS)
        return slot >= 0 && slot < s->ncols ? s->colnames[slot] : "?";
    if (slot == IDB_CG_ROWID_SLOT)
        return s->ti->ipk >= 0 ? s->ti->cols[s->ti->ipk].name : "rowid";
    return slot >= 0 && slot < s->ti->ncols ? s->ti->cols[slot].name : "?";
}

/* The column of FROM item x named col: >= 0 a column, -1 the rowid, -2 none. */
static int src_column(const idb_cg_src *x, const char *col)
{
    if (x->kind == IDB_CG_SRC_TABLE || x->kind == IDB_CG_SRC_REG)
        return idb_sql_tabinfo_column(x->ti, col);
    for (int j = 0; j < x->ncols; j++) {
        if (idb_sql_ieq(x->colnames[j], col))
            return j;
    }
    return -2;
}

static int in_using(const idb_cg_src *x, const char *col)
{
    for (int k = 0; k < x->nusing; k++) {
        if (idb_sql_ieq(x->using_names[k].z, col))
            return 1;
    }
    return 0;
}

/* The scopes from the current one out to (not including) owner read (cur, slot) as a parameter. */
static void add_param(idb_cg *g, idb_cg_scope *owner, int cur, int slot)
{
    for (idb_cg_scope *s = g->sc; s && s != owner; s = s->outer) {
        int k;
        if (!s->boundary)
            continue;
        for (k = 0; k < s->nparams; k++) {
            if (s->params[k].cur == cur && s->params[k].slot == slot)
                break;
        }
        if (k < s->nparams)
            continue;
        if (s->nparams == s->capparams) {
            int cap = s->capparams ? s->capparams * 2 : 8;
            idb_cg_ref *n = idb_cg_alloc(g, sizeof *n * (size_t)cap);
            if (!n)
                return;
            if (s->nparams)
                memcpy(n, s->params, sizeof *n * (size_t)s->nparams);
            s->params = n;
            s->capparams = cap;
        }
        s->params[s->nparams++] = (idb_cg_ref){cur, slot, idb_cg_reg(g, 1)};
    }
}

int idb_cg_resolve(void *user, const idb_sql_expr *id, int *slot, int *aff, int *cur)
{
    idb_cg *g = user;
    const char *col = id->names[id->nnames - 1].z;
    const char *tq = id->nnames >= 2 ? id->names[id->nnames - 2].z : NULL;

    if (id->nnames == 3 && !idb_sql_ieq(id->names[0].z, "main"))
        return 0;
    for (idb_cg_scope *s = g->sc; s; s = s->outer) {
        int found = 0, rowid_src = -1, ntab = 0;
        const idb_cg_src *m = NULL;
        int mj = -2;

        for (int i = 0; i < s->nsrc; i++) {
            const idb_cg_src *x = &s->src[i];
            int j;
            if (tq && !idb_sql_ieq(tq, x->name))
                continue;
            if (!tq && x->qualified)
                continue; /* new.x, old.x, excluded.x: never a bare name */
            ntab++;
            j = src_column(x, col);
            if (j == -1) {
                rowid_src = i;
                continue;
            }
            if (j < 0)
                continue;
            if (found && !tq && in_using(x, col))
                continue; /* the left side's column (a USING column is one column) */
            if (found++ == 0) {
                m = x;
                mj = j;
            }
        }
        if (found > 1) {
            if (tq)
                idb_cg_error(g, IDB_SQL_ERROR, (int)id->off, "ambiguous column name: %s.%s", tq, col);
            else
                idb_cg_error(g, IDB_SQL_ERROR, (int)id->off, "ambiguous column name: %s", col);
            return 0;
        }
        if (!found && rowid_src >= 0 && ntab == 1) { /* rowid: only when one table is named */
            m = &s->src[rowid_src];
            mj = IDB_CG_ROWID_SLOT;
            found = 1;
        }
        if (found) {
            *cur = m->cur;
            if (mj >= 0 && mj != IDB_CG_ROWID_SLOT && m->kind != IDB_CG_SRC_ROWS && mj == m->ti->ipk)
                mj = IDB_CG_ROWID_SLOT; /* the INTEGER PRIMARY KEY is the rowid */
            *slot = mj;
            if (mj == IDB_CG_ROWID_SLOT)
                *aff = m->noaff == 2 ? 0 : IDB_SQL_AFF_INTEGER; /* 0: none, as SQLite's TK_REGISTER / TK_TRIGGER */
            else
                *aff = m->kind == IDB_CG_SRC_ROWS ? m->colaff[mj] : m->noaff ? 0 : m->ti->cols[mj].aff;
            if (s != g->sc)
                add_param(g, s, m->cur, mj);
            return 1;
        }
        if (s == g->sc && s->alias_ok && id->nnames == 1 && s->result) { /* aliases (NC_UEList) */
            for (int k = 0; k < s->nres; k++) {
                const idb_sql_item *it = &s->result->items[k];
                if (it->name.z && idb_sql_ieq(it->name.z, col) && s->res[k]) {
                    if (!s->b.allow_agg && idb_cg_has_agg(s->res[k]))
                        idb_cg_error(g, IDB_SQL_ERROR, (int)id->off, "misuse of aliased aggregate %s", col);
                    *slot = IDB_CG_ALIAS_SLOT + k;
                    *aff = s->res[k]->aff;
                    *cur = -1;
                    return 1;
                }
            }
        }
    }
    return 0;
}

typedef struct {
    const idb_cg *g;
    int local, outer;
} agg_refs;

static void agg_col(void *user, int cur, int slot)
{
    agg_refs *r = user;

    (void)slot;
    if (idb_cg_src_index(r->g, cur) >= 0)
        r->local = 1;
    else
        r->outer = 1;
}

/* 1 when e holds an aggregate that reads only outer queries' columns: SQLite gives it to the
 * outer query (resolve.c, sqlite3ReferencesSrcList), which is not built. */
static int outer_agg(const idb_cg *g, const idb_sql_bx *e)
{
    if (!e || e->kind == IDB_SQL_BX_COLUMN)
        return 0;
    if (e->kind == IDB_SQL_BX_AGG) {
        agg_refs r = {g, 0, 0};
        idb_cg_walk_columns(e, 1, agg_col, &r);
        return r.outer && !r.local;
    }
    if (outer_agg(g, e->a) || outer_agg(g, e->b) || (e->c != e && outer_agg(g, e->c)))
        return 1;
    for (int i = 0; i < e->nargs; i++) {
        if (outer_agg(g, e->args[i]))
            return 1;
    }
    return 0;
}

int idb_cg_bind(idb_cg *g, const idb_sql_expr *e, int allow_agg, idb_sql_bx **out)
{
    idb_sql_binder *b = &g->sc->b;
    int rc;

    *out = NULL;
    if (g->rc)
        return g->rc;
    b->allow_agg = allow_agg;
    rc = idb_sql_bind_expr(b, e, out);
    if (g->rc)
        return g->rc;
    if (rc)
        return idb_cg_error(g, rc, b->err.offset, "%s", b->msg[0] ? b->msg : b->err.msg ? b->err.msg : "error");
    if (allow_agg && g->sc->outer && outer_agg(g, *out))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: an aggregate of an outer query's columns");
    return 0;
}

int idb_cg_load_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name, int writing,
                      idb_sql_tabinfo *ti)
{
    int rc;

    if (schema && schema->z && !idb_sql_ieq(schema->z, "main")) {
        if (idb_sql_ieq(schema->z, "temp"))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s.%s", schema->z, name->z);
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unknown database %s", schema->z);
    }
    if (writing && (idb_sql_ieq(name->z, "sqlite_schema") || idb_sql_ieq(name->z, "sqlite_master")))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "table sqlite_master may not be modified");
    if (idb_sql_ieq(name->z, "sqlite_schema") || idb_sql_ieq(name->z, "sqlite_master") ||
        idb_sql_ieq(name->z, "sqlite_sequence"))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: %s", name->z);
    if (writing && idb_cg_view_write(g, schema, name))
        return g->rc;
    rc = idb_sql_tabinfo_load(g->txn, &g->p->arena, name->z, ti);
    if (rc == IDB_ENOTFOUND || rc == IDB_EARG) {
        if ((schema && schema->z) || g->in_view) /* a view's tables are fixed to main (sqlite3FixSrcList) */
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s.%s", schema && schema->z ? schema->z : "main",
                                name->z);
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s", name->z);
    }
    if (rc == IDB_ENOMEM)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    if (rc)
        return idb_cg_error(g, IDB_VM_CORRUPT, -1, "malformed database schema (%s)", name->z);
    /* the program keeps the parsed CREATE text: DEFAULT expressions are bound from it */
    idb_sql_parsed **keep = idb_sql_arena_alloc(&g->p->arena, sizeof *keep * (size_t)(g->p->nkeep + 1));
    if (!keep) {
        idb_sql_tabinfo_free(ti);
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    }
    if (g->p->nkeep)
        memcpy(keep, g->p->keep, sizeof *keep * (size_t)g->p->nkeep);
    keep[g->p->nkeep++] = ti->parsed;
    g->p->keep = keep;
    ti->parsed = NULL;
    return 0;
}

void idb_cg_reset_stmt(idb_cg *g)
{
    idb_sql_tabinfo_free(&g->ti);
    memset(&g->ti, 0, sizeof g->ti);
    g->have_table = 0;
    g->cur = -1;
    g->ti_keep = 0;
    g->nbound = 0;
    g->nbusy = 0;
    g->depth = 0;
}

int idb_cg_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name,
                 const idb_sql_name *alias, int writing)
{
    idb_cg_src *s;

    if (idb_cg_load_table(g, schema, name, writing, &g->ti))
        return g->rc;
    g->have_table = 1;
    g->ti_keep = g->p->nkeep - 1;
    s = idb_cg_add_src(g, IDB_CG_SRC_TABLE);
    if (!s)
        return g->rc;
    s->ti = &g->ti;
    s->ncols = g->ti.ncols;
    s->name = alias && alias->z ? idb_cg_str(g, alias->z, strlen(alias->z)) : g->ti.name;
    g->cur = s->cur;
    g->p->curs[g->cur].table = g->ti.name;
    g->p->curs[g->cur].ncols = g->ti.ncols + 1;
    return 0;
}

/* ---- statements without a loop ---- */

typedef struct {
    const char *name;
    int kind; /* 1 table, 2 index, 3 view */
} obj_find;

static int find_obj(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    obj_find *f = arg;

    (void)tbl;
    (void)sql;
    if (strcmp(type, "trigger") == 0 || !idb_sql_ieq(name, f->name))
        return 0; /* triggers have names of their own */
    f->kind = strcmp(type, "table") == 0 ? 1 : strcmp(type, "view") == 0 ? 3 : 2;
    return 1;
}

/* SQLite settles a CREATE of a name already taken while it parses: IF NOT EXISTS compiles to
 * nothing (no write lock taken), else prepare fails. A CREATE INDEX named as a table or view
 * fails either way (sqlite3CreateIndex looks for a table of the name first). */
static int ddl_exists(idb_cg *g, const idb_sql_stmt *s)
{
    int vtab = s->kind == IDB_SQL_STMT_CREATE_VTAB, table = vtab || s->kind == IDB_SQL_STMT_CREATE_TABLE;
    const char *name = vtab ? s->u.create_vtab.name.z : table ? s->u.create_table.name.z : s->u.create_index.name.z;
    int ine = vtab ? s->u.create_vtab.if_not_exists
                   : table ? s->u.create_table.if_not_exists : s->u.create_index.if_not_exists;
    int temp = !vtab && table && s->u.create_table.temp;
    const idb_sql_name *schema = vtab    ? &s->u.create_vtab.schema
                                 : table ? &s->u.create_table.schema : &s->u.create_index.schema;
    obj_find f = {name, 0};

    if (temp || (schema->z && !idb_sql_ieq(schema->z, "main")))
        return 0; /* refused by table.c */
    idb_sql_schema_rows(g->txn, find_obj, &f);
    if (!f.kind)
        return 0;
    if (ine && (table ? f.kind != 2 : f.kind == 2)) {
        idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
        return 1;
    }
    if (table && f.kind == 2)
        idb_cg_error(g, IDB_SQL_ERROR, -1, "there is already an index named %s", name);
    else if (table)
        idb_cg_error(g, IDB_SQL_ERROR, -1, "%s %s already exists", f.kind == 3 ? "view" : "table", name);
    else
        idb_cg_error(g, IDB_SQL_ERROR, -1, f.kind == 2 ? "index %s already exists" : "there is already a table named %s",
                     name);
    return 1;
}

static int compile_ddl(idb_cg *g, const idb_sql_parsed *parsed)
{
    const idb_sql_stmt *s = parsed->stmt;
    const char *sql = idb_cg_str(g, parsed->sql + s->text.off, s->text.len);

    if (s->kind == IDB_SQL_STMT_CREATE_INDEX) { /* sqlite3CreateIndex: the table first, IF NOT EXISTS or not */
        const idb_sql_create_index *ci = &s->u.create_index;
        int main_db = !ci->schema.z || idb_sql_ieq(ci->schema.z, "main");
        if (main_db && idb_sql_view_name(g->txn, ci->table.z))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "views may not be indexed");
        if (main_db && !idb_sql_table_name(g->txn, ci->table.z))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: main.%s", ci->table.z);
    }
    if (ddl_exists(g, s))
        return g->rc;
    if (s->kind == IDB_SQL_STMT_CREATE_TABLE && idb_cg_validate_table(g, &s->u.create_table))
        return g->rc;
    g->p->readonly = 0;
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, s->kind == IDB_SQL_STMT_CREATE_TABLE ? 1 : s->kind == IDB_SQL_STMT_CREATE_VTAB ? 3 : 2, 0,
                           0))->p4.z = sql;
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

static int compile_savepoint(idb_cg *g, const idb_sql_stmt *s)
{
    int what = s->kind == IDB_SQL_STMT_SAVEPOINT ? 0 : s->kind == IDB_SQL_STMT_RELEASE ? 1 : 2;
    const char *name = s->u.txn.savepoint.z;

    g->p->notxn = 1;
    g->p->readonly = 0;
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Savepoint, what, 0, 0))->p4.z = idb_cg_str(g, name, strlen(name));
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

/* INSTEAD OF on a table or nothing: SQLite refuses it with its own messages (trigger.c gives
 * them); on a view it stays unsupported (not catalogued). */
static void built_parts(const idb_txn *t, const idb_sql_stmt *s, idb_sql_features *used)
{
    int f = -1;

    if (s->kind == IDB_SQL_STMT_CREATE_TRIGGER && s->u.create_trigger.time == IDB_SQL_TRIG_INSTEAD_OF &&
        !((!s->u.create_trigger.table_schema.z || idb_sql_ieq(s->u.create_trigger.table_schema.z, "main")) &&
          idb_sql_view_name(t, s->u.create_trigger.table.z)))
        f = IDB_SQL_FEAT_DDL_TRIGGER_INSTEAD_OF;
    if (f >= 0)
        used->bits[f / 64] &= ~((uint64_t)1 << (f % 64));
}

int idb_sql_compile(idb_txn *t, const idb_sql_parsed *parsed, unsigned flags, idb_vprog *out,
                    char *msg, size_t cap, int *off)
{
    idb_cg g;
    idb_cg_root root;
    const idb_sql_stmt *s = parsed->stmt;
    idb_sql_features used;
    int rc = 0, f;

    memset(&g, 0, sizeof g);
    memset(&root, 0, sizeof root);
    root.txn = t;
    root.flags = flags;
    root.top = out;
    g.p = out;
    g.txn = t;
    g.sql = parsed->sql;
    g.flags = flags;
    g.root = &root;
    g.cur = -1;
    out->readonly = 1;
    out->fk_on = (flags & IDB_SQL_FK_ON) != 0;
    out->trig_off = (flags & IDB_SQL_NO_TRIGGERS) != 0;
    /* the binder keeps its own built phase: expression features land with their phases (12b,
     * 13, ...), not with the VM; subqueries come through its hook */
    idb_cg_push(&g, &g.top, NULL);
    if (msg && cap)
        msg[0] = 0;
    if (off)
        *off = -1;
    if (!s) {
        idb_cg_op(&g, IDB_OP_Halt, 0, 0, 0);
    } else {
        out->kind = s->kind;
        idb_sql_features_scan(s, &used);
        /* INSERT OR REPLACE into an fts5 table is FTS5's own conflict rule (codegen_fts.c) */
        if (s->kind == IDB_SQL_STMT_INSERT && idb_sql_features_has(&used, IDB_SQL_FEAT_DML_OR_CONFLICT) &&
            idb_cg_fts_target(&g, &s->u.insert.target.schema, &s->u.insert.target.table))
            used.bits[IDB_SQL_FEAT_DML_OR_CONFLICT / 64] &= ~((uint64_t)1 << (IDB_SQL_FEAT_DML_OR_CONFLICT % 64));
        built_parts(t, s, &used);
        f = first_unsupported(&used);
        if (f >= 0) {
            char m[200];
            idb_sql_unsupported_message(f, m, sizeof m);
            idb_cg_error(&g, IDB_SQL_ERROR, -1, "%s", m);
        } else {
            switch (s->kind) {
            case IDB_SQL_STMT_SELECT:
                idb_cg_select(&g, s->u.select);
                break;
            case IDB_SQL_STMT_INSERT:
            case IDB_SQL_STMT_UPDATE:
            case IDB_SQL_STMT_DELETE:
                if (s->kind == IDB_SQL_STMT_INSERT)
                    idb_cg_insert(&g, &s->u.insert);
                else if (s->kind == IDB_SQL_STMT_UPDATE)
                    idb_cg_update(&g, &s->u.update);
                else
                    idb_cg_delete(&g, &s->u.del);
                idb_cg_op(&g, IDB_OP_Halt, 0, 0, 0);
                break;
            case IDB_SQL_STMT_CREATE_TABLE:
            case IDB_SQL_STMT_CREATE_INDEX:
            case IDB_SQL_STMT_CREATE_VTAB:
                compile_ddl(&g, parsed);
                break;
            case IDB_SQL_STMT_CREATE_TRIGGER:
                idb_cg_create_trigger(&g, parsed);
                break;
            case IDB_SQL_STMT_DROP:
                idb_cg_drop(&g, s);
                break;
            case IDB_SQL_STMT_ALTER:
                idb_cg_alter(&g, parsed);
                break;
            case IDB_SQL_STMT_BEGIN:
            case IDB_SQL_STMT_COMMIT:
                idb_cg_txn(&g, s);
                break;
            case IDB_SQL_STMT_PRAGMA:
                idb_cg_pragma(&g, s);
                break;
            case IDB_SQL_STMT_CREATE_VIEW:
                idb_cg_create_view(&g, parsed);
                break;
            case IDB_SQL_STMT_ROLLBACK: /* ROLLBACK, or ROLLBACK TO a savepoint */
                if (!s->u.txn.savepoint.z)
                    idb_cg_txn(&g, s);
                else
                    compile_savepoint(&g, s);
                break;
            case IDB_SQL_STMT_SAVEPOINT:
            case IDB_SQL_STMT_RELEASE:
                compile_savepoint(&g, s);
                break;
            default:
                idb_cg_error(&g, IDB_SQL_ERROR, -1, "unsupported: this statement");
                break;
            }
        }
        idb_cg_pop(&g, &g.top);
    }
    if (!g.rc)
        idb_cg_finish(&g);
    if (!g.rc && out->arena.oom)
        idb_cg_error(&g, IDB_SQL_NOMEM, -1, "out of memory");
    rc = g.rc;
    if (rc) {
        if (msg && cap)
            snprintf(msg, cap, "%s", g.msg);
        if (off)
            *off = g.off;
    } else if (root.nsubs) { /* the trigger programs it calls (and the ones they call) */
        rc = idb_cg_compile_subs(&root, msg, cap, off);
    }
    if (!rc) /* SQLite's mayAbort is the top-level statement's: its trigger programs' count */
        out->stmt_journal = g.multi_write && any_may_abort(out);
    idb_sql_tabinfo_free(&g.ti);
    free(g.labels);
    free(root.subs);
    free(root.fks);
    return rc;
}

void idb_cg_affinity(idb_cg *g, int reg, int n, const uint8_t *aff, int compare)
{
    char *a;
    int any = 0;

    for (int i = 0; i < n; i++)
        any |= aff[i] > IDB_SQL_AFF_BLOB;
    if (!any || n <= 0)
        return;
    a = idb_cg_alloc(g, (size_t)n + 1);
    if (!a)
        return;
    for (int i = 0; i < n; i++)
        a[i] = (char)(aff[i] ? aff[i] : IDB_SQL_AFF_BLOB);
    idb_vop *o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Affinity, reg, n, 0));
    o->p4.z = a;
    o->p5 = (uint16_t)compare;
}

int idb_cg_keep(idb_vprog *p, idb_sql_parsed *x)
{
    idb_sql_parsed **keep = idb_sql_arena_alloc(&p->arena, sizeof *keep * (size_t)(p->nkeep + 1));

    if (!keep)
        return IDB_SQL_NOMEM;
    if (p->nkeep)
        memcpy(keep, p->keep, sizeof *keep * (size_t)p->nkeep);
    keep[p->nkeep++] = x;
    p->keep = keep;
    return 0;
}
