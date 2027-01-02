/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen_trig.c
 * @brief Triggers in the code generator (codegen.h): which triggers a write fires and in what
 *        order, the Program ops that call them, and the trigger programs themselves, as SQLite
 *        3.54.0's trigger.c (sqlite3TriggersExist, sqlite3CodeRowTrigger, codeRowTrigger,
 *        codeTriggerProgram).
 *
 * @status Complete for Phase 16.
 * @issues None
 * @todo None
 *
 * Order: a table's triggers fire newest first (SQLite prepends each to pTab->pTrigger as the
 * schema loads in creation order; measured against the oracle, spec v2 §24.5). A trigger program
 * is made once per (trigger, conflict policy) for the whole statement; a program needed while
 * another is compiled is queued, and the root compiles the queue after the statement (no C
 * recursion; SQLite's limit of 1000 nested programs gives "triggers nested too deep").
 *
 * A trigger program's registers 1.. hold OLD (rowid, columns) then NEW: the Program op copies
 * them from the caller. Its steps see new.x / old.x (qualified only), the WHEN clause runs first
 * (false or NULL: nothing happens), each INSERT / UPDATE / DELETE step ends with ResetCount, a
 * SELECT step's rows are discarded. The firing statement's OR conflict, when it has one, replaces
 * each step's own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/codegen.h"

#define IDB_MAX_TRIGGER_DEPTH 1000 /* SQLITE_MAX_TRIGGER_DEPTH */

int idb_cg_triggers(idb_cg *g, const char *table, idb_cg_trig **out, int *n)
{
    const idb_schema *s = g->txn->schema;
    idb_cg_trig *t = NULL;
    int k = 0;

    *out = NULL;
    *n = 0;
    if (g->flags & IDB_SQL_NO_TRIGGERS)
        return 0;
    for (int i = 0; i < s->nobjs; i++)
        k += s->objs[i].type == IDB_SOBJ_TRIGGER && idb_sql_ieq(s->objs[i].tbl, table);
    if (!k)
        return 0;
    t = idb_cg_alloc(g, sizeof *t * (size_t)k);
    if (!t)
        return g->rc;
    k = 0;
    for (int i = s->nobjs - 1; i >= 0; i--) { /* newest first */
        const idb_sobj *o = &s->objs[i];
        idb_sql_parsed p = {0};
        idb_sql_error e = {0};
        idb_sql_parse_opts po = {.legacy_schema = 1};
        const idb_sql_create_trigger *ct;

        if (o->type != IDB_SOBJ_TRIGGER || !idb_sql_ieq(o->tbl, table))
            continue;
        if (idb_sql_parse(o->sql, -1, &po, &p, &e) != IDB_SQL_OK || !p.stmt ||
            p.stmt->kind != IDB_SQL_STMT_CREATE_TRIGGER) {
            idb_sql_parsed_free(&p);
            return idb_cg_error(g, IDB_VM_CORRUPT, -1, "malformed database schema (%s)", o->name);
        }
        ct = &p.stmt->u.create_trigger;
        t[k].name = o->name;
        t[k].time = ct->time == IDB_SQL_TRIG_AFTER ? IDB_SQL_TRIG_AFTER : IDB_SQL_TRIG_BEFORE;
        t[k].event = ct->event;
        t[k].nof = ct->nof_columns;
        t[k].of = ct->nof_columns ? idb_cg_alloc(g, sizeof *t[k].of * (size_t)ct->nof_columns) : NULL;
        for (int c = 0; t[k].of && c < ct->nof_columns; c++)
            t[k].of[c] = idb_cg_str(g, ct->of_columns[c].z, strlen(ct->of_columns[c].z));
        idb_sql_parsed_free(&p);
        k++;
    }
    *out = t;
    *n = k;
    return g->rc;
}

/* checkColumnOverlap: an UPDATE OF trigger fires when the SET list names one of its columns. */
static int overlap(const idb_cg_trig *t, const idb_sql_list *changes)
{
    if (!t->nof || !changes)
        return 1;
    for (int e = 0; e < changes->n; e++) {
        for (int c = 0; c < t->nof; c++) {
            if (changes->items[e].name.z && idb_sql_ieq(t->of[c], changes->items[e].name.z))
                return 1;
        }
    }
    return 0;
}

int idb_cg_trig_mask(const idb_cg_trig *t, int n, int event, const idb_sql_list *changes)
{
    int mask = 0;

    for (int i = 0; i < n; i++) {
        if (t[i].event == event && overlap(&t[i], changes))
            mask |= t[i].time == IDB_SQL_TRIG_BEFORE ? 1 : 2;
    }
    return mask;
}

/* ---- the root's queue ---- */

int idb_cg_sub_add(idb_cg *g, const char *name, int orconf, const idb_sql_tabinfo *ti, int fk, int which)
{
    idb_cg_root *r = g->root;
    idb_cg_pending *q;
    idb_vprog **subs;
    const char *token = NULL;

    for (int k = 0; name && k < r->nsubs; k++) { /* one program per (trigger, policy) */
        if (r->subs[k].name && strcmp(r->subs[k].name, name) == 0) {
            token = r->subs[k].prog->token;
            if (r->subs[k].orconf == orconf)
                return k;
        }
    }
    if (r->nsubs == r->capsubs) {
        int cap = r->capsubs ? r->capsubs * 2 : 8;
        idb_cg_pending *n = realloc(r->subs, sizeof *n * (size_t)cap);
        if (!n)
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory"), -1;
        r->subs = n;
        r->capsubs = cap;
    }
    subs = realloc(r->top->subs, sizeof *subs * (size_t)(r->top->nsubs + 1));
    if (!subs)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory"), -1;
    r->top->subs = subs;
    subs[r->top->nsubs] = calloc(1, sizeof **subs);
    if (!subs[r->top->nsubs])
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory"), -1;
    idb_vprog_init(subs[r->top->nsubs]);
    q = &r->subs[r->nsubs];
    memset(q, 0, sizeof *q);
    q->prog = subs[r->top->nsubs++];
    q->name = name ? idb_sql_arena_strndup(&r->top->arena, name, strlen(name)) : NULL;
    q->orconf = orconf;
    q->ti = NULL; /* a copy: the caller's tabinfo is reused by its next statement */
    {
        idb_sql_tabinfo *copy = idb_sql_arena_alloc(&r->top->arena, sizeof *copy);
        if (!copy)
            return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory"), -1;
        *copy = *ti;
        copy->parsed = NULL;
        q->ti = copy;
    }
    q->fk = fk;
    q->which = which;
    q->depth = r->depth + 1;
    q->prog->token = name ? (token ? token : q->name) : NULL; /* the trigger: recursion check */
    q->prog->nold = ti->ncols + 1;
    q->prog->readonly = 0;
    if (name && !q->name)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory"), -1;
    return r->nsubs++;
}

void idb_cg_program(idb_cg *g, int k, int old, int new_row, int ignore, int recursive)
{
    idb_vop *o;

    if (k < 0 || g->rc)
        return;
    o = idb_cg_at(g, idb_cg_op(g, IDB_OP_Program, old, ignore, new_row));
    o->p4.sub = g->root->subs[k].prog;
    o->p5 = (uint16_t)(recursive != 0);
}

void idb_cg_fire(idb_cg *g, const idb_cg_trig *t, int n, int event, const idb_sql_list *changes, int time,
                 const idb_sql_tabinfo *ti, int old, int new_row, int orconf, int ignore)
{
    for (int i = 0; i < n && !g->rc; i++) {
        if (t[i].event != event || t[i].time != time || !overlap(&t[i], changes))
            continue;
        idb_cg_program(g, idb_cg_sub_add(g, t[i].name, orconf, ti, -1, 0), old, new_row, ignore, 1);
    }
}

/* ---- compiling one trigger program ---- */

/* One step, in a scope of its own inside the trigger's. */
static void step(idb_cg *g, const idb_sql_stmt *s)
{
    idb_cg_scope sc;
    idb_cg_dest d;

    idb_cg_reset_stmt(g);
    idb_cg_push(g, &sc, NULL);
    switch (s->kind) {
    case IDB_SQL_STMT_INSERT:
        idb_cg_insert(g, &s->u.insert);
        break;
    case IDB_SQL_STMT_UPDATE:
        idb_cg_update(g, &s->u.update);
        break;
    case IDB_SQL_STMT_DELETE:
        idb_cg_delete(g, &s->u.del);
        break;
    default:
        memset(&d, 0, sizeof d);
        d.kind = IDB_CG_DEST_DISCARD;
        idb_cg_select_to(g, s->u.select, &d);
        break;
    }
    idb_cg_pop(g, &sc);
    if (s->kind != IDB_SQL_STMT_SELECT)
        idb_cg_op(g, IDB_OP_ResetCount, 0, 0, 0);
}

/* NEW / OLD: a row of the trigger's table in registers. */
static void row_src(idb_cg *g, const char *name, int reg, const idb_sql_tabinfo *ti)
{
    idb_cg_src *x = idb_cg_add_src(g, IDB_CG_SRC_REG);

    if (!x)
        return;
    x->name = name;
    x->ti = (idb_sql_tabinfo *)ti;
    x->ncols = ti->ncols;
    x->reg = reg;
    x->qualified = 1;
    x->noaff = 1;
}

static int compile_one(idb_cg_root *r, idb_cg_pending *q, const char *sql, char *msg, size_t cap, int *off)
{
    idb_cg *g = calloc(1, sizeof *g);
    idb_sql_parsed *p = calloc(1, sizeof *p);
    idb_sql_parse_opts po = {.legacy_schema = 1};
    idb_sql_error e = {0};
    const idb_sql_create_trigger *ct;
    int rc, end, n = q->ti->ncols + 1;

    if (!g || !p) {
        free(g);
        free(p);
        return IDB_SQL_NOMEM;
    }
    rc = idb_sql_parse(sql, -1, &po, p, &e);
    if (rc != IDB_SQL_OK || !p->stmt || p->stmt->kind != IDB_SQL_STMT_CREATE_TRIGGER) {
        snprintf(msg, cap, "malformed database schema (%s)", q->name ? q->name : "foreign key");
        idb_sql_parsed_free(p);
        free(p);
        free(g);
        return rc == IDB_SQL_NOMEM ? IDB_SQL_NOMEM : IDB_VM_CORRUPT;
    }
    if (idb_cg_keep(q->prog, p)) { /* the program's constants point into it */
        idb_sql_parsed_free(p);
        free(p);
        free(g);
        return IDB_SQL_NOMEM;
    }
    ct = &p->stmt->u.create_trigger;
    g->p = q->prog;
    g->txn = r->txn;
    g->sql = p->sql;
    g->flags = r->flags;
    g->root = r;
    g->cur = -1;
    g->trig_ti = q->ti;
    g->orconf = q->orconf;
    g->multi_write = 1;
    idb_cg_reg(g, 2 * n); /* registers 1.. : OLD, then NEW */
    idb_cg_push(g, &g->top, NULL);
    if (ct->event != IDB_SQL_TRIG_INSERT)
        row_src(g, "old", 1, q->ti);
    if (ct->event != IDB_SQL_TRIG_DELETE)
        row_src(g, "new", 1 + n, q->ti);
    end = idb_cg_label(g);
    if (ct->when) {
        idb_sql_bx *w = NULL;
        if (!idb_cg_bind(g, ct->when, 0, &w))
            idb_cg_if_false(g, w, end, 1);
    }
    for (int i = 0; i < ct->nsteps && !g->rc; i++)
        step(g, ct->steps[i]);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    idb_cg_pop(g, &g->top);
    if (!g->rc)
        idb_cg_finish(g);
    if (!g->rc && q->prog->arena.oom)
        idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    rc = g->rc;
    if (rc) {
        snprintf(msg, cap, "%s", g->msg);
        *off = -1; /* the offset is into the trigger's text, not the statement's */
    }
    idb_sql_tabinfo_free(&g->ti);
    free(g->labels);
    free(g);
    return rc;
}

int idb_cg_compile_subs(idb_cg_root *r, char *msg, size_t cap, int *off)
{
    while (r->next < r->nsubs) {
        idb_cg_pending one = r->subs[r->next++], *q = &one; /* compiling may grow r->subs */
        const char *sql = NULL;
        char *made = NULL;
        int rc;

        if (q->depth - 1 >= IDB_MAX_TRIGGER_DEPTH) {
            snprintf(msg, cap, "triggers nested too deep");
            return IDB_SQL_ERROR;
        }
        r->depth = q->depth;
        if (q->name) {
            for (int i = 0; i < r->txn->schema->nobjs; i++) {
                const idb_sobj *o = &r->txn->schema->objs[i];
                if (o->type == IDB_SOBJ_TRIGGER && strcmp(o->name, q->name) == 0)
                    sql = o->sql;
            }
        } else {
            sql = made = idb_cg_fk_action_sql(r, q->fk, q->which);
        }
        if (!sql) {
            snprintf(msg, cap, "out of memory");
            return IDB_SQL_NOMEM;
        }
        rc = compile_one(r, q, sql, msg, cap, off);
        free(made);
        if (rc)
            return rc;
    }
    return IDB_SQL_OK;
}
