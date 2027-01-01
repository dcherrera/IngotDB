/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_frame.c
 * @brief Trigger programs at run time (vdbe.h): the Program op starts one in a frame of its
 *        own (registers, cursors, aggregates), its Halt goes back to the caller, as SQLite's
 *        OP_Program / VdbeFrame (3.54.0 vdbe.c). No C recursion: the interpreter loop switches
 *        programs.
 *
 * @status Complete for Phase 16.
 * @issues None
 * @todo None
 *
 * SQLite's rules kept: with recursive triggers off (always) a trigger program that is already
 * running is skipped (FK action programs have no token and may nest); at 1000 frames the
 * statement fails with "triggers nested too deep"; the caller's changes() and
 * last_insert_rowid() come back when the program ends (a trigger's inserts set them only while
 * it runs), and total_changes() keeps what the program's statements changed (ResetCount).
 */
#include <stdlib.h>
#include <string.h>

#include "sql/vdbe.h"

#define IDB_MAX_TRIGGER_DEPTH 1000 /* SQLITE_MAX_TRIGGER_DEPTH */

struct idb_vframe {
    idb_vframe *parent;     /* the frame below (NULL: the statement's program is the caller) */
    idb_vstate st;          /* the caller's state */
    int pc;                 /* the caller's Program op */
    int64_t nchange;        /* the caller's row count */
    int64_t changes;        /* changes() and last_insert_rowid() before the call */
    int64_t last_rowid;
    const void *token;      /* the called program's trigger */
};

int idb_vstate_alloc(const idb_vprog *prog, idb_sql_env *env, idb_vstate *st)
{
    memset(st, 0, sizeof *st);
    st->prog = prog;
    st->mem = calloc((size_t)prog->nmem + 1, sizeof *st->mem);
    st->cur = calloc((size_t)prog->ncurs + 1, idb_vc_size());
    st->agg = calloc((size_t)prog->naggs + 1, sizeof *st->agg);
    st->agg_seen = calloc((size_t)prog->naggs + 1, sizeof *st->agg_seen);
    st->agg_best = calloc((size_t)prog->naggs + 1, sizeof *st->agg_best);
    st->agg_best_set = calloc((size_t)prog->naggs + 1, 1);
    if (!st->mem || !st->cur || !st->agg || !st->agg_seen || !st->agg_best || !st->agg_best_set) {
        free(st->mem);
        free(st->cur);
        free(st->agg);
        free(st->agg_seen);
        free(st->agg_best);
        free(st->agg_best_set);
        memset(st, 0, sizeof *st);
        return IDB_VM_NOMEM;
    }
    for (int i = 0; i < prog->naggs; i++) {
        st->agg[i].def = prog->aggs[i]->func;
        st->agg[i].coll = prog->aggs[i]->coll;
        st->agg[i].env = env;
    }
    return IDB_VM_OK;
}

static void save(const idb_vm *vm, idb_vstate *st)
{
    st->prog = vm->prog;
    st->mem = vm->mem;
    st->cur = vm->cur;
    st->agg = vm->agg;
    st->agg_seen = vm->agg_seen;
    st->agg_best = vm->agg_best;
    st->agg_best_set = vm->agg_best_set;
}

static void load(idb_vm *vm, const idb_vstate *st)
{
    vm->prog = st->prog;
    vm->mem = st->mem;
    vm->cur = st->cur;
    vm->agg = st->agg;
    vm->agg_seen = st->agg_seen;
    vm->agg_best = st->agg_best;
    vm->agg_best_set = st->agg_best_set;
}

void idb_vstate_free(idb_vm *vm, idb_vstate *st)
{
    const idb_vprog *p = st->prog;
    idb_vstate keep;

    if (!p)
        return;
    save(vm, &keep);
    load(vm, st); /* the cursor code reads the running program's state */
    if (st->cur) {
        for (int c = 0; c < p->ncurs; c++)
            idb_vc_close(vm, c);
    }
    if (st->agg) {
        for (int i = 0; i < p->naggs; i++) {
            if (st->agg[i].def) { /* not finalized: release the state */
                idb_sql_value scratch;
                idb_sql_value_init(&scratch);
                st->agg[i].result = &scratch;
                idb_sql_func_agg_finish(&st->agg[i]);
                idb_sql_value_clear(&scratch);
            }
            free(st->agg[i].errfree);
        }
    }
    if (st->agg_seen) {
        for (int i = 0; i < p->naggs; i++)
            idb_vt_free(vm, st->agg_seen[i]);
    }
    if (st->mem) {
        for (int i = 0; i <= p->nmem; i++)
            idb_sql_value_clear(&st->mem[i]);
    }
    for (int i = 0; st->agg_best && i < p->naggs; i++)
        idb_sql_value_clear(&st->agg_best[i]);
    free(st->mem);
    free(st->cur);
    free(st->agg);
    free(st->agg_seen);
    free(st->agg_best);
    free(st->agg_best_set);
    memset(st, 0, sizeof *st);
    load(vm, &keep); /* the caller reloads when st was the running state */
}

/* The Program's OLD / NEW registers of the caller into the trigger program's first ones. */
static int copy_rows(idb_vm *vm, const idb_vop *o, idb_vstate *st)
{
    int n = o->p4.sub->nold;

    for (int i = 0; i < n; i++) {
        if ((o->p1 && idb_sql_value_copy(&st->mem[1 + i], &vm->mem[o->p1 + i])) ||
            (o->p3 && idb_sql_value_copy(&st->mem[1 + n + i], &vm->mem[o->p3 + i])))
            return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    }
    return 0;
}

int idb_vframe_push(idb_vm *vm, const idb_vop *o)
{
    const idb_vprog *sub = o->p4.sub;
    idb_vframe *f;
    idb_vstate st;

    if (o->p5 && sub->token) { /* recursive triggers are off: a running trigger does not fire */
        for (f = vm->frame; f; f = f->parent) {
            if (f->token == sub->token)
                return 0;
        }
    }
    if (vm->nframe >= IDB_MAX_TRIGGER_DEPTH)
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "triggers nested too deep");
    f = calloc(1, sizeof *f);
    if (!f || idb_vstate_alloc(sub, vm->env, &st) != IDB_VM_OK) {
        free(f);
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    }
    if (copy_rows(vm, o, &st)) {
        idb_vstate_free(vm, &st);
        free(f);
        return vm->rc;
    }
    save(vm, &f->st);
    f->pc = vm->pc - 1;
    f->nchange = vm->nchange;
    f->changes = vm->env->changes;
    f->last_rowid = vm->env->last_insert_rowid;
    f->token = sub->token;
    f->parent = vm->frame;
    vm->frame = f;
    vm->nframe++;
    load(vm, &st);
    vm->pc = 0;
    vm->nchange = 0;
    return 0;
}

void idb_vframe_pop(idb_vm *vm, int ignore)
{
    idb_vframe *f = vm->frame;
    idb_vstate done;

    if (!f)
        return;
    vm->env->total_changes += vm->nchange; /* sqlite3VdbeSetChanges at the program's Halt */
    save(vm, &done);
    idb_vstate_free(vm, &done);
    load(vm, &f->st);
    vm->env->changes = f->changes;
    vm->env->last_insert_rowid = f->last_rowid;
    vm->nchange = f->nchange;
    vm->pc = ignore ? vm->prog->ops[f->pc].p2 : f->pc + 1;
    vm->frame = f->parent;
    vm->nframe--;
    free(f);
}

void idb_vframe_free_all(idb_vm *vm)
{
    while (vm->frame) { /* the statement's own count, changes() and last_insert_rowid() come back
                         * (SQLite restores the outermost frame) */
        idb_vframe *f = vm->frame;
        idb_vstate done;

        save(vm, &done);
        idb_vstate_free(vm, &done);
        load(vm, &f->st);
        vm->nchange = f->nchange;
        vm->env->changes = f->changes;
        vm->env->last_insert_rowid = f->last_rowid;
        vm->frame = f->parent;
        vm->nframe--;
        free(f);
    }
}
