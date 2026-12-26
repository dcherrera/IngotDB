/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file codegen.c
 * @brief The code generator's shared parts (codegen.h): ops, registers, labels, the
 *        single-table name resolver, the statement dispatch, CREATE TABLE / INDEX and the
 *        SAVEPOINT statements.
 *
 * @status Complete for Phase 14b.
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

#define BUILT_PHASE 14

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
            strncmp(feature_tags[f], "EXPR_", 5) != 0)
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
    case IDB_OP_Rewind: case IDB_OP_Next: case IDB_OP_SeekRowid: case IDB_OP_SeekGE:
    case IDB_OP_IdxEnd: case IDB_OP_SorterSort: case IDB_OP_SorterNext: case IDB_OP_Found:
    case IDB_OP_RowSetRead:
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

int idb_cg_finish(idb_cg *g)
{
    idb_vprog *p = g->p;

    for (int i = 0; i < p->nops && !g->rc; i++) {
        idb_vop *o = &p->ops[i];
        if (is_jump(o))
            o->p2 = fix(g, o->p2);
        else if (o->op >= IDB_OP_Eq && o->op <= IDB_OP_Ge && !(o->p5 & IDB_CMP_STORE))
            o->p3 = fix(g, o->p3);
        else if (o->op == IDB_OP_InCmp)
            o->p4.i = fix(g, (int)o->p4.i);
    }
    return g->rc;
}

/* ---- names ---- */

int idb_cg_resolve(void *user, const idb_sql_expr *id, int *slot, int *aff)
{
    idb_cg *g = user;
    const char *col = id->names[id->nnames - 1].z;
    int j;

    if (g->have_table) {
        int ok = 1;
        if (id->nnames >= 2 && !idb_sql_ieq(id->names[id->nnames - 2].z, g->tname))
            ok = 0;
        if (id->nnames == 3 && !idb_sql_ieq(id->names[0].z, "main"))
            ok = 0;
        j = ok ? idb_sql_tabinfo_column(&g->ti, col) : -2;
        if (j >= 0) {
            *slot = j;
            *aff = j == g->ti.ipk ? IDB_SQL_AFF_INTEGER : g->ti.cols[j].aff;
            return 1;
        }
        if (j == -1) {
            *slot = IDB_CG_ROWID_SLOT;
            *aff = IDB_SQL_AFF_INTEGER;
            return 1;
        }
    }
    if (g->alias_ok && id->nnames == 1 && g->result) { /* result-set aliases (NC_UEList) */
        for (int k = 0; k < g->nres; k++) {
            const idb_sql_item *it = &g->result->items[k];
            if (it->name.z && idb_sql_ieq(it->name.z, col) && g->res[k]) {
                if (!g->b.allow_agg && idb_cg_has_agg(g->res[k]))
                    idb_cg_error(g, IDB_SQL_ERROR, (int)id->off, "misuse of aliased aggregate %s", col);
                *slot = IDB_CG_ALIAS_SLOT + k;
                *aff = g->res[k]->aff;
                return 1;
            }
        }
    }
    return 0;
}

int idb_cg_bind(idb_cg *g, const idb_sql_expr *e, int allow_agg, idb_sql_bx **out)
{
    int rc;

    *out = NULL;
    if (g->rc)
        return g->rc;
    g->b.allow_agg = allow_agg;
    rc = idb_sql_bind_expr(&g->b, e, out);
    if (g->rc)
        return g->rc;
    if (rc)
        return idb_cg_error(g, rc, g->b.err.offset, "%s", g->b.msg[0] ? g->b.msg : g->b.err.msg ? g->b.err.msg : "error");
    return 0;
}

int idb_cg_table(idb_cg *g, const idb_sql_name *schema, const idb_sql_name *name,
                 const idb_sql_name *alias, int writing)
{
    int rc;

    if (schema && schema->z && !idb_sql_ieq(schema->z, "main")) {
        if (idb_sql_ieq(schema->z, "temp"))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s.%s", schema->z, name->z);
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unknown database %s", schema->z);
    }
    if (idb_sql_ieq(name->z, "sqlite_schema") || idb_sql_ieq(name->z, "sqlite_master") ||
        idb_sql_ieq(name->z, "sqlite_sequence"))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: %s", name->z);
    rc = idb_sql_tabinfo_load(g->txn, &g->p->arena, name->z, &g->ti);
    if (rc == IDB_ENOTFOUND || rc == IDB_EARG) {
        if (schema && schema->z)
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s.%s", schema->z, name->z);
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "no such table: %s", name->z);
    }
    if (rc == IDB_ENOMEM)
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    if (rc)
        return idb_cg_error(g, IDB_VM_CORRUPT, -1, "malformed database schema (%s)", name->z);
    /* the program keeps the parsed CREATE text: DEFAULT expressions are bound from it */
    idb_sql_parsed **keep = idb_sql_arena_alloc(&g->p->arena, sizeof *keep * (size_t)(g->p->nkeep + 1));
    if (!keep) {
        idb_sql_tabinfo_free(&g->ti);
        return idb_cg_error(g, IDB_SQL_NOMEM, -1, "out of memory");
    }
    if (g->p->nkeep)
        memcpy(keep, g->p->keep, sizeof *keep * (size_t)g->p->nkeep);
    keep[g->p->nkeep++] = g->ti.parsed;
    g->p->keep = keep;
    g->ti.parsed = NULL;
    g->have_table = 1;
    g->tname = alias && alias->z ? idb_cg_str(g, alias->z, strlen(alias->z)) : g->ti.name;
    if (writing && g->ti.has_check)
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: CHECK constraints");
    return 0;
}

/* ---- statements without a loop ---- */

typedef struct {
    const char *name;
    int kind; /* 1 table, 2 index */
} obj_find;

static int find_obj(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    obj_find *f = arg;

    (void)tbl;
    (void)sql;
    if (!idb_sql_ieq(name, f->name))
        return 0;
    f->kind = strcmp(type, "table") == 0 ? 1 : 2;
    return 1;
}

/* SQLite settles a CREATE of a name already taken while it parses: IF NOT EXISTS compiles to
 * nothing (no write lock taken), else prepare fails. */
static int ddl_exists(idb_cg *g, const idb_sql_stmt *s)
{
    int table = s->kind == IDB_SQL_STMT_CREATE_TABLE;
    const char *name = table ? s->u.create_table.name.z : s->u.create_index.name.z;
    int ine = table ? s->u.create_table.if_not_exists : s->u.create_index.if_not_exists;
    int temp = table && s->u.create_table.temp;
    const idb_sql_name *schema = table ? &s->u.create_table.schema : &s->u.create_index.schema;
    obj_find f = {name, 0};

    if (temp || (schema->z && !idb_sql_ieq(schema->z, "main")))
        return 0; /* refused by table.c */
    idb_sql_schema_rows(g->txn, find_obj, &f);
    if (!f.kind)
        return 0;
    if (ine) {
        idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
        return 1;
    }
    if (table)
        idb_cg_error(g, IDB_SQL_ERROR, -1, f.kind == 1 ? "table %s already exists" : "there is already an index named %s",
                     name);
    else
        idb_cg_error(g, IDB_SQL_ERROR, -1, f.kind == 2 ? "index %s already exists" : "there is already a table named %s",
                     name);
    return 1;
}

static int compile_ddl(idb_cg *g, const idb_sql_parsed *parsed)
{
    const idb_sql_stmt *s = parsed->stmt;
    const char *sql = idb_cg_str(g, parsed->sql + s->text.off, s->text.len);

    if (ddl_exists(g, s))
        return g->rc;
    g->p->readonly = 0;
    idb_cg_at(g, idb_cg_op(g, IDB_OP_Ddl, s->kind == IDB_SQL_STMT_CREATE_TABLE ? 1 : 2, 0, 0))->p4.z = sql;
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

int idb_sql_compile(idb_txn *t, const idb_sql_parsed *parsed, unsigned flags, idb_vprog *out,
                    char *msg, size_t cap, int *off)
{
    idb_cg g;
    const idb_sql_stmt *s = parsed->stmt;
    idb_sql_features used;
    int rc = 0, f;

    memset(&g, 0, sizeof g);
    g.p = out;
    g.txn = t;
    g.sql = parsed->sql;
    g.flags = flags;
    g.cur = -1;
    out->readonly = 1;
    /* the binder keeps its own built phase: expression features land with their phases (12b,
     * 13, ...), not with the VM */
    idb_sql_binder_init(&g.b, &out->arena, parsed->sql, idb_cg_resolve, &g, 0);
    if (msg && cap)
        msg[0] = 0;
    if (off)
        *off = -1;
    if (!s) {
        idb_cg_op(&g, IDB_OP_Halt, 0, 0, 0);
    } else {
        out->kind = s->kind;
        idb_sql_features_scan(s, &used);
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
                idb_cg_insert(&g, &s->u.insert);
                break;
            case IDB_SQL_STMT_UPDATE:
                idb_cg_update(&g, &s->u.update);
                break;
            case IDB_SQL_STMT_DELETE:
                idb_cg_delete(&g, &s->u.del);
                break;
            case IDB_SQL_STMT_CREATE_TABLE:
            case IDB_SQL_STMT_CREATE_INDEX:
                compile_ddl(&g, parsed);
                break;
            case IDB_SQL_STMT_SAVEPOINT:
            case IDB_SQL_STMT_RELEASE:
            case IDB_SQL_STMT_ROLLBACK:
                compile_savepoint(&g, s);
                break;
            default:
                idb_cg_error(&g, IDB_SQL_ERROR, -1, "unsupported: this statement");
                break;
            }
        }
        if (!g.rc && idb_sql_bind_finish(&g.b))
            idb_cg_error(&g, g.b.err.code ? g.b.err.code : IDB_SQL_ERROR, g.b.err.offset, "%s",
                         g.b.msg[0] ? g.b.msg : g.b.err.msg ? g.b.err.msg : "error");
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
    }
    idb_sql_tabinfo_free(&g.ti);
    free(g.labels);
    return rc;
}
