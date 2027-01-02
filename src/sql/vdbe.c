/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe.c
 * @brief The VM (vdbe.h): programs, the run state and the interpreter loop. Values, jumps,
 *        functions and aggregates are here; cursors and writes are in vdbe_cursor.c, sorters
 *        and ephemeral tables in vdbe_sort.c.
 *
 * @status Complete for Phase 14b.
 * @issues None
 * @todo None
 *
 * Operator semantics are the 12a value layer's (value_ops.c, compare.c, affinity.c), the same
 * functions the tree evaluator (expr_eval.c) calls, so a compiled expression and an evaluated
 * one agree by construction; tests/test_sql_vdbe.c checks them against each other.
 */
#include "sql/vdbe.h"
#include "sql/vdbe_cur.h"
#include "sql/fts_sql.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/json.h"
#include "sql/parse.h"
#include "sql/table.h"
#include "sql/trigger.h"
#include "sql/value_ops.h"
#include "sql/view.h"

static const char *const opnames[] = {
#define X(name, what) #name,
    IDB_VDBE_OPCODES
#undef X
};

const char *idb_vdbe_opname(int op)
{
    return op >= 0 && op < IDB_OP_COUNT ? opnames[op] : "?";
}

void idb_vprog_init(idb_vprog *p)
{
    memset(p, 0, sizeof *p);
    idb_sql_arena_init(&p->arena);
}

void idb_vprog_free(idb_vprog *p)
{
    for (int i = 0; i < p->nsubs; i++) { /* trigger programs: the statement owns every one */
        idb_vprog_free(p->subs[i]);
        free(p->subs[i]);
    }
    free(p->subs);
    for (int i = 0; i < p->nkeep; i++) {
        idb_sql_parsed_free(p->keep[i]);
        free(p->keep[i]);
    }
    free(p->plan);
    free(p->ops);
    idb_sql_arena_free(&p->arena);
    memset(p, 0, sizeof *p);
}

int idb_vprog_add(idb_vprog *p, int op, int p1, int p2, int p3)
{
    if (p->nops == p->capops) {
        int cap = p->capops ? p->capops * 2 : 64;
        idb_vop *n = realloc(p->ops, sizeof *n * (size_t)cap);
        if (!n)
            return -1;
        p->ops = n;
        p->capops = cap;
    }
    idb_vop *o = &p->ops[p->nops];
    memset(o, 0, sizeof *o);
    o->op = (uint8_t)op;
    o->p1 = p1;
    o->p2 = p2;
    o->p3 = p3;
    return p->nops++;
}

/* ---- errors ---- */

int idb_vm_error(idb_vm *vm, int rc, int ext, const char *fmt, ...)
{
    va_list ap;

    if (vm->rc)
        return vm->rc;
    vm->rc = rc;
    vm->ext = ext ? ext : rc;
    va_start(ap, fmt);
    vsnprintf(vm->errmsg, sizeof vm->errmsg, fmt, ap);
    va_end(ap);
    return rc;
}

int idb_vm_storage_error(idb_vm *vm, int code)
{
    switch (code) {
    case IDB_EBUSY:
        return idb_vm_error(vm, IDB_VM_BUSY, 0, "database is locked");
    case IDB_ENOMEM:
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    case IDB_EIO:
    case IDB_ENOSPC:
    case IDB_EFAILED:
        return idb_vm_error(vm, IDB_VM_IOERR, 0, "disk I/O error");
    case IDB_ECORRUPT:
        return idb_vm_error(vm, IDB_VM_CORRUPT, 0, "database disk image is malformed");
    case IDB_EFULL:
        return idb_vm_error(vm, IDB_VM_FULL, 0, "database or disk is full");
    case IDB_EREADONLY:
        return idb_vm_error(vm, IDB_VM_READONLY, 0, "attempt to write a readonly database");
    default:
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "storage error %s", idb_error_name(code));
    }
}

static int nomem(idb_vm *vm)
{
    return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
}

/* An IDB_SQL_* code from the value layer or a function. */
static int value_error(idb_vm *vm, int rc, const char *msg)
{
    if (rc == IDB_SQL_NOMEM)
        return nomem(vm);
    if (rc == IDB_SQL_TOOBIG)
        return idb_vm_error(vm, rc, 0, "string or blob too big");
    return idb_vm_error(vm, rc ? rc : IDB_VM_ERROR, 0, "%s", msg ? msg : "SQL logic error");
}

/* A function context's error, then its malloc'ed text (idb_sql_func_error_text) is released. */
static int ctx_error(idb_vm *vm, idb_sql_func_ctx *c, int rc)
{
    int r = value_error(vm, rc, c->errmsg);

    free(c->errfree);
    c->errfree = NULL;
    c->errmsg = NULL;
    return r;
}

/* ---- run state ---- */

int idb_vm_init(idb_vm *vm, const idb_vprog *prog, idb_txn *txn, const idb_sql_value *params,
                int nparams, idb_sql_env *env, const idb_vspill *spill)
{
    idb_vstate st;

    memset(vm, 0, sizeof *vm);
    vm->prog = prog;
    vm->txn = txn;
    vm->params = params;
    vm->nparams = nparams;
    vm->env = env;
    if (spill)
        vm->spill = *spill;
    if (!vm->spill.budget)
        vm->spill.budget = (size_t)64 << 20;
    if (idb_vstate_alloc(prog, env, &st) != IDB_VM_OK)
        return IDB_VM_NOMEM;
    vm->mem = st.mem;
    vm->cur = st.cur;
    vm->agg = st.agg;
    vm->agg_seen = st.agg_seen;
    vm->agg_best = st.agg_best;
    vm->agg_best_set = st.agg_best_set;
    return IDB_VM_OK;
}

void idb_vm_free(idb_vm *vm)
{
    idb_vstate st;

    idb_vframe_free_all(vm); /* an error inside a trigger program left its frames open */
    st = (idb_vstate){vm->prog, vm->mem, vm->cur, vm->agg, vm->agg_seen, vm->agg_best, vm->agg_best_set};
    if (st.mem)
        idb_vstate_free(vm, &st);
    free(vm->ainc);
    vm->ainc = NULL;
    vm->nainc = 0;
    idb_vt_spill_drop(vm);
    idb_sql_json_cache_reset(vm->env); /* the JSON parse cache lives one statement */
    vm->mem = NULL;
    vm->cur = NULL;
    vm->agg = NULL;
    vm->agg_seen = NULL;
    vm->agg_best = NULL;
    vm->agg_best_set = NULL;
}

/* ---- helpers ---- */

static int set_copy(idb_vm *vm, idb_sql_value *dst, const idb_sql_value *src)
{
    idb_sql_value t;

    idb_sql_value_init(&t);
    if (idb_sql_value_copy(&t, src))
        return nomem(vm);
    idb_sql_value_clear(dst);
    idb_sql_value_move(dst, &t);
    return 0;
}

/* dst takes the result in t (dst may be an operand of the op that made t). */
static void put(idb_sql_value *dst, idb_sql_value *t)
{
    idb_sql_value_clear(dst);
    idb_sql_value_move(dst, t);
}

static void set_tristate(idb_sql_value *v, int t)
{
    if (t == IDB_SQL_UNKNOWN)
        idb_sql_value_set_null(v);
    else
        idb_sql_value_set_int(v, t);
}

/* The three-valued content of a register set by a compare / And / Or (1, 0 or NULL). */
static int tristate_of(const idb_sql_value *v)
{
    if (v->type == IDB_SQL_NULL)
        return IDB_SQL_UNKNOWN;
    return idb_sql_value_truth(v, 0) ? IDB_SQL_TRUE : IDB_SQL_FALSE;
}

static int jump_on(int t, unsigned p5)
{
    if (t == IDB_SQL_UNKNOWN)
        return (p5 & IDB_CMP_JNULL) != 0;
    return (t == IDB_SQL_TRUE) == ((p5 & IDB_CMP_ONTRUE) != 0);
}

/* MustBeInt: numeric affinity, then an INTEGER or not (SQLite's OP_MustBeInt: a REAL is an
 * INTEGER only strictly inside the i64 range, sqlite3VdbeIntegerAffinity). */
static int must_be_int(idb_sql_value *v)
{
    if (v->type != IDB_SQL_INTEGER)
        idb_sql_apply_affinity(v, IDB_SQL_AFF_NUMERIC);
    return v->type == IDB_SQL_INTEGER;
}

static int do_function(idb_vm *vm, const idb_vop *o)
{
    const idb_sql_bx *e = o->p4.bx;
    idb_sql_value *argvs[16], **argv = o->p2 <= 16 ? argvs : malloc(sizeof *argv * (size_t)o->p2);
    idb_sql_value out;
    idb_sql_func_ctx c = {0};

    if (!argv)
        return nomem(vm);
    for (int i = 0; i < o->p2; i++)
        argv[i] = &vm->mem[o->p1 + i];
    idb_sql_value_init(&out);
    c.def = e->func;
    c.result = &out;
    c.coll = e->coll;
    c.env = vm->env;
    e->func->fn(&c, o->p2, argv);
    if (argv != argvs)
        free(argv);
    if (c.rc) {
        idb_sql_value_clear(&out);
        return ctx_error(vm, &c, c.rc);
    }
    put(&vm->mem[o->p3], &out);
    return 0;
}

static int do_agg_step(idb_vm *vm, const idb_vop *o)
{
    const idb_sql_bx *x = vm->prog->aggs[o->p3];
    idb_sql_func_ctx *c = &vm->agg[o->p3];
    idb_sql_value *argvs[16], **argv = o->p2 <= 16 ? argvs : malloc(sizeof *argv * (size_t)o->p2);
    int rc = 0;

    if (!argv)
        return nomem(vm);
    for (int i = 0; i < o->p2; i++)
        argv[i] = &vm->mem[o->p1 + i];
    if (x->distinct && o->p2 == 1) { /* SQLite's ephemeral index of values already stepped */
        int found = 0;
        if (!vm->agg_seen[o->p3])
            rc = idb_vt_new(vm, IDB_VT_SET, 1, NULL, -1, &vm->agg_seen[o->p3]);
        if (rc == 0)
            rc = idb_vt_set_add(vm, vm->agg_seen[o->p3], argv[0], 1, &found);
        if (rc || found) {
            if (argv != argvs)
                free(argv);
            return rc;
        }
    }
    if (o->p4.i && o->p2 == 1) { /* min() / max(): minmaxStep's sqlite3SkipAccumulatorLoad */
        idb_sql_value *best = &vm->agg_best[o->p3];
        int skip;
        if (argv[0]->type == IDB_SQL_NULL) {
            skip = vm->agg_best_set[o->p3];
        } else if (vm->agg_best_set[o->p3]) {
            int cmp = idb_sql_value_compare(best, argv[0], c->coll);
            int better = c->def->user ? cmp < 0 : cmp > 0;
            skip = !better;
            if (better)
                rc = set_copy(vm, best, argv[0]);
        } else {
            vm->agg_best_set[o->p3] = 1;
            skip = 0;
            rc = set_copy(vm, best, argv[0]);
        }
        idb_sql_value_clear(&vm->mem[o->p4.i]);
        idb_sql_value_set_int(&vm->mem[o->p4.i], skip);
        if (rc) {
            if (argv != argvs)
                free(argv);
            return rc;
        }
    }
    x->func->fn(c, o->p2, argv);
    if (argv != argvs)
        free(argv);
    if (c->rc) {
        int crc = c->rc;
        c->rc = 0;
        return ctx_error(vm, c, crc);
    }
    return 0;
}

static int do_agg_final(idb_vm *vm, const idb_vop *o)
{
    idb_sql_func_ctx *c = &vm->agg[o->p1];
    idb_sql_value out;

    idb_sql_value_init(&out);
    if (c->def) {
        c->result = &out;
        c->rc = 0;
        idb_sql_func_agg_finish(c);
        c->def = NULL;
        if (c->rc) {
            idb_sql_value_clear(&out);
            return ctx_error(vm, c, c->rc);
        }
    }
    put(&vm->mem[o->p2], &out);
    return 0;
}

static void agg_reset(idb_vm *vm, int i)
{
    idb_sql_func_ctx *c = &vm->agg[i];

    if (c->def) { /* not finalized: release the state */
        idb_sql_value scratch;
        idb_sql_value_init(&scratch);
        c->result = &scratch;
        idb_sql_func_agg_finish(c);
        idb_sql_value_clear(&scratch);
    }
    free(c->errfree);
    memset(c, 0, sizeof *c);
    c->def = vm->prog->aggs[i]->func;
    c->coll = vm->prog->aggs[i]->coll;
    c->env = vm->env;
    idb_vt_free(vm, vm->agg_seen[i]);
    vm->agg_seen[i] = NULL;
    idb_sql_value_clear(&vm->agg_best[i]);
    vm->agg_best_set[i] = 0;
}

static int do_compare(idb_vm *vm, const idb_vop *o, int *jump)
{
    static const int sub[] = {IDB_SQL_CMP_EQ, IDB_SQL_CMP_NE, IDB_SQL_CMP_LT, IDB_SQL_CMP_LE,
                              IDB_SQL_CMP_GT, IDB_SQL_CMP_GE};
    int rc = 0;
    int t = idb_sql_compare_op(sub[o->op - IDB_OP_Eq], &vm->mem[o->p1], &vm->mem[o->p2], o->aff,
                               o->coll, (o->p5 & IDB_CMP_NULLEQ) != 0, &rc);

    if (t < 0)
        return nomem(vm);
    if (o->p5 & IDB_CMP_STORE) {
        idb_sql_value_clear(&vm->mem[o->p3]);
        set_tristate(&vm->mem[o->p3], t);
        *jump = 0;
    } else {
        *jump = jump_on(t, o->p5);
    }
    return 0;
}

static int do_savepoint(idb_vm *vm, const idb_vop *o);

/* ---- the loop ---- */

int idb_vm_step(idb_vm *vm)
{
    static const unsigned char and_logic[] = {0, 0, 0, 0, 1, 2, 0, 2, 2};
    static const unsigned char or_logic[] = {0, 1, 2, 1, 1, 1, 2, 1, 2};
    const idb_vprog *p = vm->prog;
    idb_sql_value *m = vm->mem;

    if (vm->halted)
        return vm->rc ? vm->rc : IDB_VM_DONE;
    vm->started = 1;
    vm->row = NULL;
    while (!vm->rc) {
        const idb_vop *o;
        int j = 0, rc = 0;
        idb_sql_value t;

        if (vm->pc < 0 || vm->pc >= p->nops) {
            vm->halted = 1;
            return IDB_VM_DONE;
        }
        o = &p->ops[vm->pc++];
        switch (o->op) {
        case IDB_OP_Goto:
            vm->pc = o->p2;
            break;
        case IDB_OP_Halt:
            if (o->p1) {
                vm->halted = 1;
                vm->action = o->p3;
                return idb_vm_error(vm, o->p1, o->p2, "%s", o->p4.z ? o->p4.z : "");
            }
            if (vm->frame) { /* a trigger program ends: back to its caller */
                idb_vframe_pop(vm, 0);
                p = vm->prog;
                m = vm->mem;
                break;
            }
            vm->halted = 1;
            return IDB_VM_DONE;
        case IDB_OP_Gosub:
            idb_sql_value_set_int(&m[o->p1], vm->pc);
            vm->pc = o->p2;
            break;
        case IDB_OP_Return:
            vm->pc = (int)m[o->p1].i;
            break;
        case IDB_OP_Once:
            if (m[o->p1].type == IDB_SQL_INTEGER)
                vm->pc = o->p2;
            else
                idb_sql_value_set_int(&m[o->p1], 1);
            break;
        case IDB_OP_Null:
            for (int r = o->p2; r <= (o->p3 > o->p2 ? o->p3 : o->p2); r++)
                idb_sql_value_clear(&m[r]);
            break;
        case IDB_OP_Integer:
            idb_sql_value_clear(&m[o->p2]);
            idb_sql_value_set_int(&m[o->p2], o->p1);
            break;
        case IDB_OP_Value:
            rc = set_copy(vm, &m[o->p2], o->p4.val);
            break;
        case IDB_OP_Variable:
            if (o->p1 >= 1 && o->p1 <= vm->nparams)
                rc = set_copy(vm, &m[o->p2], &vm->params[o->p1 - 1]);
            else
                idb_sql_value_clear(&m[o->p2]);
            break;
        case IDB_OP_Copy:
            for (int i = 0; i < o->p3 && !rc; i++)
                rc = set_copy(vm, &m[o->p2 + i], &m[o->p1 + i]);
            break;
        case IDB_OP_Arith:
        case IDB_OP_Bit:
            idb_sql_value_init(&t);
            if (o->op == IDB_OP_Arith)
                idb_sql_op_arith(o->p5, &m[o->p1], &m[o->p2], &t);
            else
                idb_sql_op_bit(o->p5, &m[o->p1], &m[o->p2], &t);
            put(&m[o->p3], &t);
            break;
        case IDB_OP_Concat:
            idb_sql_value_init(&t);
            rc = idb_sql_op_concat(&m[o->p1], &m[o->p2], &t);
            if (rc) {
                idb_sql_value_clear(&t);
                rc = value_error(vm, rc, NULL);
            } else {
                put(&m[o->p3], &t);
            }
            break;
        case IDB_OP_Not:
        case IDB_OP_BitNot:
            idb_sql_value_init(&t);
            if (o->op == IDB_OP_Not)
                idb_sql_op_not(&m[o->p1], &t);
            else
                idb_sql_op_bitnot(&m[o->p1], &t);
            put(&m[o->p2], &t);
            break;
        case IDB_OP_IsNullValue:
            j = m[o->p1].type == IDB_SQL_NULL;
            idb_sql_value_clear(&m[o->p2]);
            idb_sql_value_set_int(&m[o->p2], o->p5 ? !j : j);
            break;
        case IDB_OP_IsTrue: /* OP_IsTrue: truth (NULL -> !is_true), xor (is_true ^ IS) */
            j = idb_sql_value_truth(&m[o->p1], !o->p3) ^ (o->p3 ^ !o->p5);
            idb_sql_value_clear(&m[o->p2]);
            idb_sql_value_set_int(&m[o->p2], j);
            break;
        case IDB_OP_Cast:
            if (idb_sql_cast(&m[o->p1], o->p2))
                rc = nomem(vm);
            break;
        case IDB_OP_Truth:
            j = idb_sql_value_truth(&m[o->p1], 2);
            idb_sql_value_clear(&m[o->p2]);
            set_tristate(&m[o->p2], j);
            break;
        case IDB_OP_And:
        case IDB_OP_Or: {
            int v1 = idb_sql_value_truth(&m[o->p1], 2), v2 = idb_sql_value_truth(&m[o->p2], 2);
            j = (o->op == IDB_OP_And ? and_logic : or_logic)[v1 * 3 + v2];
            idb_sql_value_clear(&m[o->p3]);
            set_tristate(&m[o->p3], j);
            break;
        }
        case IDB_OP_Eq: case IDB_OP_Ne: case IDB_OP_Lt: case IDB_OP_Le: case IDB_OP_Gt:
        case IDB_OP_Ge:
            rc = do_compare(vm, o, &j);
            if (!rc && j)
                vm->pc = o->p3;
            break;
        case IDB_OP_TriJump:
            if (jump_on(tristate_of(&m[o->p1]), o->p5))
                vm->pc = o->p2;
            break;
        case IDB_OP_If:
        case IDB_OP_IfNot:
            if (m[o->p1].type == IDB_SQL_NULL)
                j = o->p3 != 0;
            else
                j = idb_sql_value_truth(&m[o->p1], 0) == (o->op == IDB_OP_If);
            if (j)
                vm->pc = o->p2;
            break;
        case IDB_OP_IsNull:
            if (m[o->p1].type == IDB_SQL_NULL)
                vm->pc = o->p2;
            break;
        case IDB_OP_NotNull:
            if (m[o->p1].type != IDB_SQL_NULL)
                vm->pc = o->p2;
            break;
        case IDB_OP_InCmp: {
            int r2 = 0;
            j = idb_sql_compare_op(IDB_SQL_CMP_EQ, &m[o->p1], &m[o->p2], o->aff, o->coll, 0, &r2);
            if (j < 0) {
                rc = nomem(vm);
            } else if (j == IDB_SQL_TRUE) {
                idb_sql_value_clear(&m[o->p3]);
                idb_sql_value_set_int(&m[o->p3], 1);
                vm->pc = (int)o->p4.i;
            } else if (j == IDB_SQL_UNKNOWN) {
                idb_sql_value_clear(&m[o->p3]);
            }
            break;
        }
        case IDB_OP_InEnd:
            if (m[o->p2].type == IDB_SQL_INTEGER && m[o->p2].i == 0 && m[o->p1].type == IDB_SQL_NULL)
                idb_sql_value_clear(&m[o->p2]);
            break;
        case IDB_OP_BetweenSkip:
            j = tristate_of(&m[o->p1]);
            if (j == IDB_SQL_FALSE || (j == IDB_SQL_UNKNOWN && o->p5))
                vm->pc = o->p2;
            break;
        case IDB_OP_Function:
            rc = do_function(vm, o);
            break;
        case IDB_OP_MustBeInt:
            if (!must_be_int(&m[o->p1])) {
                if (o->p2)
                    vm->pc = o->p2;
                else
                    rc = idb_vm_error(vm, IDB_VM_MISMATCH, 0, "datatype mismatch");
            }
            break;
        case IDB_OP_LimitPrep:
            if (!must_be_int(&m[o->p1])) {
                rc = idb_vm_error(vm, IDB_VM_MISMATCH, 0, "datatype mismatch");
            } else if (m[o->p1].i < 0) {
                m[o->p1].i = o->p5 ? 0 : -1;
            }
            break;
        case IDB_OP_IfZero:
            if (m[o->p1].type == IDB_SQL_INTEGER && m[o->p1].i == 0)
                vm->pc = o->p2;
            break;
        case IDB_OP_IfPosDecr:
            if (m[o->p1].i > 0) {
                m[o->p1].i--;
                vm->pc = o->p2;
            }
            break;
        case IDB_OP_DecrJumpZero:
            if (m[o->p1].i > 0 && --m[o->p1].i == 0)
                vm->pc = o->p2;
            break;
        case IDB_OP_OpenRead:
        case IDB_OP_OpenWrite:
            rc = idb_vc_open(vm, o->p1);
            break;
        case IDB_OP_Rewind:
            rc = idb_vc_rewind(vm, o->p1, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_Next:
            rc = idb_vc_next(vm, o->p1, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_SeekRowid:
            rc = idb_vc_seek_rowid(vm, o->p1, &m[o->p3], &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_SeekGE:
            rc = idb_vc_seek_ge(vm, o->p1, &m[o->p3], (int)o->p4.i, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_SeekRev:
            rc = idb_vc_seek_rev(vm, o->p1, &m[o->p3], (int)o->p4.i, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_IdxEnd:
            rc = idb_vc_idx_end(vm, o->p1, &m[o->p3], (int)o->p4.i, o->p5, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_Column:
            idb_sql_value_init(&t);
            rc = idb_vc_column(vm, o->p1, o->p2, &t);
            put(&m[o->p3], &t);
            break;
        case IDB_OP_Rowid:
            idb_sql_value_init(&t);
            rc = idb_vc_rowid(vm, o->p1, &t);
            put(&m[o->p2], &t);
            break;
        case IDB_OP_SaveRow:
            rc = idb_vc_save_row(vm, o->p1, o->p2);
            break;
        case IDB_OP_NewRowid:
            idb_sql_value_init(&t);
            rc = idb_vc_new_rowid(vm, o->p1, &t);
            put(&m[o->p2], &t);
            break;
        case IDB_OP_Affinity: /* p5 1: a comparison's (a seek key: an INTEGER stays exact), 2: an IN set's key */
            for (int i = 0; i < o->p2; i++) {
                int aff = (unsigned char)o->p4.z[i];
                idb_sql_value *v = &m[o->p1 + i];
                if (aff > IDB_SQL_AFF_BLOB && o->p5)
                    idb_sql_apply_affinity(v, aff);
                /* SQLite's OP_Affinity and OP_MakeRecord under REAL: an INTEGER past +-2^47 becomes REAL
                 * (its set is an ephemeral index), so 2^63 - 1 IN (SELECT 2^63 as REAL) is true */
                if (aff == IDB_SQL_AFF_REAL && o->p5 == 2 && v->type == IDB_SQL_INTEGER &&
                    (v->i > 140737488355327LL || v->i < -140737488355328LL))
                    idb_sql_value_set_real(v, (double)v->i);
                else if (aff > IDB_SQL_AFF_BLOB && !o->p5)
                    idb_sql_store_affinity(&m[o->p1 + i], aff);
            }
            break;
        case IDB_OP_HaltIfNull:
            if (m[o->p1].type == IDB_SQL_NULL) {
                vm->action = o->p3;
                rc = idb_vm_error(vm, IDB_VM_CONSTRAINT, o->p2, "%s", o->p4.z);
            }
            break;
        case IDB_OP_Insert:
            rc = idb_vc_insert(vm, o->p4.wt, &m[o->p2], o->p5);
            break;
        case IDB_OP_Update:
            rc = idb_vc_update(vm, o->p4.wt, &m[o->p2], &m[o->p3], o->p5);
            break;
        case IDB_OP_Delete:
            rc = idb_vc_delete(vm, o->p4.wt, &m[o->p2], o->p5);
            break;
        case IDB_OP_NoConflict: {
            int64_t r = 0;
            rc = idb_vc_no_conflict(vm, o->p4.uq, &m[o->p3], &r, &j);
            if (!rc && !j) {
                vm->pc = o->p2;
            } else if (!rc) {
                idb_sql_value_clear(&m[o->p1]);
                idb_sql_value_set_int(&m[o->p1], r);
            }
            break;
        }
        case IDB_OP_AutoincStep:
            rc = idb_vc_autoinc_step(vm, o->p1, &m[o->p2]);
            break;
        case IDB_OP_RealAffinity:
            if (m[o->p1].type == IDB_SQL_INTEGER)
                idb_sql_value_set_real(&m[o->p1], (double)m[o->p1].i);
            break;
        case IDB_OP_Program:
            rc = idb_vframe_push(vm, o);
            p = vm->prog;
            m = vm->mem;
            break;
        case IDB_OP_ResetCount:
            vm->env->changes = vm->nchange;
            vm->env->total_changes += vm->nchange;
            vm->nchange = 0;
            break;
        case IDB_OP_Raise:
            if (o->p1 == IDB_SQL_RAISE_IGNORE) {
                idb_vframe_pop(vm, 1); /* the statement's row is skipped */
                p = vm->prog;
                m = vm->mem;
            } else {
                const char *z = "";
                if (m[o->p2].type != IDB_SQL_NULL && !idb_sql_value_stringify(&m[o->p2]))
                    z = m[o->p2].z;
                vm->action = o->p1 == IDB_SQL_RAISE_ROLLBACK ? IDB_SQL_CONFLICT_ROLLBACK
                             : o->p1 == IDB_SQL_RAISE_FAIL   ? IDB_SQL_CONFLICT_FAIL
                                                             : IDB_SQL_CONFLICT_ABORT;
                rc = idb_vm_error(vm, IDB_VM_CONSTRAINT, 1811, "%.*s", (int)m[o->p2].n, z);
            }
            break;
        case IDB_OP_FkCounter:
            vm->fk += o->p2;
            break;
        case IDB_OP_FkIfZero:
            if (vm->fk == 0)
                vm->pc = o->p2;
            break;
        case IDB_OP_FkParent:
            rc = idb_vfk_parent(vm, o->p4.fk, &m[o->p3], o->p5, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_FkChildren: {
            int64_t n = 0;
            rc = idb_vfk_children(vm, o->p4.fk, &m[o->p3], o->p5, &n);
            vm->fk += n * o->p1;
            break;
        }
        case IDB_OP_AggStep:
            rc = do_agg_step(vm, o);
            break;
        case IDB_OP_AggFinal:
            rc = do_agg_final(vm, o);
            break;
        case IDB_OP_SorterOpen: {
            idb_vcursor *c = idb_vc_at(vm, o->p1);
            int64_t lim = o->p3 && m[o->p3].i >= 0 ? m[o->p3].i + m[o->p3 + 1].i : -1;
            idb_vtemp **slot = (idb_vtemp **)c;
            rc = idb_vt_new(vm, IDB_VT_SORT, o->p2, o->p4.z, lim, slot);
            break;
        }
        case IDB_OP_SorterInsert: {
            idb_vtemp *s = *idb_vc_temp(vm, o->p1);
            rc = idb_vt_sort_add(vm, s, &m[o->p2], &m[o->p3], (int)o->p4.i);
            break;
        }
        case IDB_OP_SorterSort:
            rc = idb_vt_sort(vm, *idb_vc_temp(vm, o->p1), &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_SorterData: {
            const idb_vcursor_def *d = &p->curs[o->p1];
            rc = idb_vt_sort_payload(vm, *idb_vc_temp(vm, o->p1), &m[o->p2], d->npay);
            break;
        }
        case IDB_OP_SorterNext:
            rc = idb_vt_sort_next(vm, *idb_vc_temp(vm, o->p1), &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_EphemOpen: {
            const idb_vcursor_def *d = &p->curs[o->p1];
            rc = idb_vt_new(vm, d->kind == IDB_VC_ROWSET ? IDB_VT_LIST : IDB_VT_SET, d->nkey,
                            NULL, -1, idb_vc_temp(vm, o->p1));
            break;
        }
        case IDB_OP_Found:
            rc = idb_vt_set_found(vm, *idb_vc_temp(vm, o->p1), &m[o->p3], (int)o->p4.i, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_EphemInsert:
            rc = idb_vt_set_insert(vm, *idb_vc_temp(vm, o->p1), &m[o->p2], o->p3);
            break;
        case IDB_OP_RowSetAdd:
            rc = idb_vt_list_add(vm, *idb_vc_temp(vm, o->p1), m[o->p2].i);
            break;
        case IDB_OP_RowSetRead: {
            int64_t r = 0;
            rc = idb_vt_list_read(vm, *idb_vc_temp(vm, o->p1), &r, &j);
            if (!rc && j) {
                vm->pc = o->p2;
            } else if (!rc) {
                idb_sql_value_clear(&m[o->p3]);
                idb_sql_value_set_int(&m[o->p3], r);
            }
            break;
        }
        case IDB_OP_NullRow:
            idb_vc_null_row(vm, o->p1);
            break;
        case IDB_OP_AggReset:
            agg_reset(vm, o->p1);
            break;
        case IDB_OP_ResultRow:
            for (int i = 0; i < o->p2; i++) /* the text of a number is made on demand later */
                idb_sql_value_expand(&m[o->p1 + i]);
            vm->row = &m[o->p1];
            vm->nrow = o->p2;
            return IDB_VM_ROW;
        case IDB_OP_FtsFilter:
            rc = idb_vc_fts_filter(vm, o, &j);
            if (!rc && j)
                vm->pc = o->p2;
            break;
        case IDB_OP_FtsBm25:
            idb_sql_value_init(&t);
            rc = idb_vc_fts_bm25(vm, o->p1, &m[o->p2], (int)o->p4.i, &t);
            put(&m[o->p3], &t);
            break;
        case IDB_OP_FtsWrite:
            rc = idb_vc_fts_write(vm, o);
            break;
        case IDB_OP_Ddl: {
            int r = o->p1 == 1   ? idb_sql_table_create(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 3 ? idb_sql_vtab_create(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 4 ? idb_sql_trigger_create(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 5 ? idb_sql_trigger_drop(vm->txn, o->p4.z, o->p2, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 6 ? idb_sql_table_drop(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 7 ? idb_sql_index_drop(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 8 ? idb_sql_view_create(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                    : o->p1 == 9 ? idb_sql_view_drop(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg)
                                 : idb_sql_index_create(vm->txn, o->p4.z, vm->errmsg, sizeof vm->errmsg);
            if (r == IDB_EEXIST && strncmp(vm->errmsg, "UNIQUE", 6) == 0)
                rc = vm->rc = IDB_VM_CONSTRAINT, vm->ext = 2067;
            else if (r == IDB_ENOMEM)
                vm->errmsg[0] = 0, rc = nomem(vm);
            else if (r == IDB_EBUSY || r == IDB_EIO || r == IDB_EREADONLY)
                vm->errmsg[0] = 0, rc = idb_vm_storage_error(vm, r);
            else if (r)
                rc = vm->rc = vm->ext = IDB_VM_ERROR;
            else if (o->p1 == 3) {
                /* FTS5's xCreate writes its shadow tables with statements of its own: the last one
                 * leaves changes() 1 and last_insert_rowid() 10 (its %_data structure record) */
                vm->env->changes = 1;
                vm->env->last_insert_rowid = 10;
            }
            break;
        }
        case IDB_OP_Savepoint:
            rc = do_savepoint(vm, o);
            break;
        case IDB_OP_FkPragma:
            if (!vm->fk_fn) {
                rc = idb_vm_error(vm, IDB_VM_ERROR, 0, "PRAGMA foreign_keys is not available here");
            } else {
                int v = vm->fk_fn(vm, o->p1);
                if (o->p1 < 0) {
                    idb_sql_value_clear(&m[o->p2]);
                    idb_sql_value_set_int(&m[o->p2], v);
                }
            }
            break;
        case IDB_OP_AddColumn:
        case IDB_OP_Txn:
        case IDB_OP_Pragma:
        case IDB_OP_SchemaFill:
            rc = idb_vx_schema_op(vm, o);
            break;
        case IDB_OP_Noop:
            break;
        default:
            rc = idb_vm_error(vm, IDB_VM_ERROR, 0, "bad opcode %d", o->op);
            break;
        }
        (void)rc;
    }
    vm->halted = 1;
    return vm->rc;
}

/* SAVEPOINT / RELEASE / ROLLBACK TO: the statement layer owns the names (stmt.c). */
static int do_savepoint(idb_vm *vm, const idb_vop *o)
{
    if (!vm->savepoint_fn)
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "savepoints are not available here");
    return vm->savepoint_fn(vm, o->p1, o->p4.z);
}
