/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file vdbe_schema.c
 * @brief The VM's schema and connection ops (vdbe.h): AddColumn, Txn, Pragma, SchemaFill
 *        (the rows of sqlite_schema and of table_info, into a sorter).
 *
 * @status Complete for Phase 17.
 * @issues None
 * @todo None
 */
#include "sql/vdbe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/ast_print_int.h"
#include "sql/codegen.h"
#include "sql/parse.h"
#include "sql/table.h"
#include "sql/tabinfo.h"
#include "sql/view.h"

/* ---- AddColumn ---- */

/* The sentence SQLite's ADD COLUMN runs when the new column has a CHECK: every row against
 * every CHECK of the table (pragma_quick_check), as "SELECT 1 FROM t WHERE NOT (c1) OR ..." on
 * a VM of its own in the same transaction. 1 = a row fails, 0 = none, < 0 = an error (set). */
static int checks_fail(idb_vm *vm, const char *table)
{
    idb_sql_tabinfo ti;
    idb_sql_arena a;
    idb_sql_parsed p = {0};
    idb_sql_error e = {0};
    idb_sql_sbuf b;
    idb_vprog prog;
    idb_vm sub;
    char *sql = NULL, msg[sizeof vm->errmsg + 64];
    size_t need = 0;
    int rc, off = -1, bad = 0;

    idb_sql_arena_init(&a);
    memset(&ti, 0, sizeof ti);
    rc = idb_sql_tabinfo_load(vm->txn, &a, table, &ti);
    for (int pass = 0; rc == 0 && pass < 2; pass++) { /* measure, then write */
        sb_init(&b, sql, sql ? need : 0);
        sb_puts(&b, "SELECT 1 FROM ");
        sb_quoted(&b, table, '"');
        for (int k = 0; k < ti.nchecks; k++) {
            sb_puts(&b, k ? " OR NOT (" : " WHERE NOT (");
            p_expr(&b, ti.checks[k].expr);
            sb_puts(&b, ")");
        }
        sb_puts(&b, " LIMIT 1");
        need = b.len + 1;
        if (!sql && !(sql = malloc(need)))
            rc = IDB_ENOMEM;
    }
    idb_sql_tabinfo_free(&ti);
    idb_sql_arena_free(&a);
    if (rc == 0 && idb_sql_parse(sql, -1, NULL, &p, &e) != IDB_SQL_OK)
        rc = IDB_ECORRUPT;
    free(sql);
    if (rc) {
        idb_sql_parsed_free(&p);
        return rc == IDB_ENOMEM ? idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory") : idb_vm_storage_error(vm, rc);
    }
    idb_vprog_init(&prog);
    rc = idb_sql_compile(vm->txn, &p, 0, &prog, msg, sizeof msg, &off);
    if (rc == 0 && (rc = idb_vm_init(&sub, &prog, vm->txn, NULL, 0, vm->env, &vm->spill)) == IDB_VM_OK) {
        rc = idb_vm_step(&sub);
        bad = rc == IDB_VM_ROW;
        if (rc != IDB_VM_ROW && rc != IDB_VM_DONE)
            snprintf(msg, sizeof msg, "%s", sub.errmsg);
        else
            rc = 0;
        idb_vm_free(&sub);
    }
    idb_vprog_free(&prog);
    idb_sql_parsed_free(&p);
    if (rc)
        return idb_vm_error(vm, rc == IDB_SQL_NOMEM ? IDB_VM_NOMEM : IDB_VM_ERROR, 0, "%s", msg);
    return bad;
}

static int add_column(idb_vm *vm, const idb_vop *o)
{
    const char *table = o->p4.z, *col = table + strlen(table) + 1, *def = col + strlen(col) + 1;
    idb_val dflt = {.type = IDB_NULL};
    int r;

    if (o->p1)
        idb_vc_to_val(&vm->mem[o->p1], &dflt);
    r = idb_sql_column_add(vm->txn, table, def, col, o->p1 ? &dflt : NULL, vm->errmsg, sizeof vm->errmsg);
    if (r == IDB_ESCHEMA)
        return vm->rc = vm->ext = IDB_VM_ERROR;
    if (r) {
        vm->errmsg[0] = 0;
        return idb_vm_storage_error(vm, r);
    }
    if (o->p2 && (r = checks_fail(vm, table)) != 0)
        return r < 0 ? vm->rc : idb_vm_error(vm, IDB_VM_ERROR, 0, "CHECK constraint failed");
    return 0;
}

/* ---- Pragma ---- */

static int pragma(idb_vm *vm, const idb_vop *o)
{
    idb_sql_value *out = o->p2 ? &vm->mem[o->p2] : NULL, t;
    const idb_sql_value *set = o->p3 ? &vm->mem[o->p3] : NULL;
    int r;

    if (o->p1 != IDB_PRAGMA_USER_VERSION) {
        if (!vm->pragma_fn)
            return idb_vm_error(vm, IDB_VM_ERROR, 0, "this PRAGMA is not available here");
        idb_sql_value_init(&t);
        r = vm->pragma_fn(vm, o->p1, set, out ? &t : NULL);
        if (r == 0 && out) {
            idb_sql_value_clear(out);
            idb_sql_value_move(out, &t);
        }
        idb_sql_value_clear(&t);
        return r;
    }
    if (set) { /* sqlite3Atoi of the value, as a 32-bit cookie */
        r = idb_sql_set_user_version(vm->txn, (int32_t)set->i);
        if (r)
            return idb_vm_storage_error(vm, r);
    }
    if (out) {
        idb_sql_value_clear(out);
        idb_sql_value_set_int(out, idb_sql_user_version(vm->txn));
    }
    return 0;
}

/* ---- SchemaFill ---- */

typedef struct {
    idb_vm *vm;
    idb_vtemp *t;
    int64_t n;
    int rc;
} fill_t;

static int add_row(fill_t *f, idb_sql_value *cols, int ncols)
{
    idb_sql_value key;
    int rc;

    idb_sql_value_init(&key);
    idb_sql_value_set_int(&key, f->n++);
    rc = idb_vt_sort_add(f->vm, f->t, &key, cols, ncols);
    for (int i = 0; i < ncols; i++)
        idb_sql_value_clear(&cols[i]);
    return rc;
}

static void set_text(idb_sql_value *v, const char *z)
{
    idb_sql_value_init(v);
    if (z)
        idb_sql_value_set_text(v, z, (int64_t)strlen(z));
}

static int schema_row(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    fill_t *f = arg;
    idb_sql_value c[5];

    set_text(&c[0], type);
    set_text(&c[1], name);
    set_text(&c[2], tbl);
    idb_sql_value_init(&c[3]);
    idb_sql_value_set_int(&c[3], 0); /* rootpage: IngotDB has no pages */
    set_text(&c[4], sql);
    f->rc = add_row(f, c, 5);
    return f->rc != 0;
}

/* table_info's pk: the column's place in the PRIMARY KEY (1-based), 0 = not in it. */
static int pk_place(const idb_sql_tabinfo *ti, int j)
{
    if (j == ti->ipk)
        return 1;
    for (int x = 0; x < ti->nidx; x++) {
        if (!ti->idx[x].primary)
            continue;
        for (int k = 0; k < ti->idx[x].ncols; k++) {
            if (ti->idx[x].scols[k] == j + 1)
                return k + 1;
        }
    }
    return 0;
}

static int table_info(fill_t *f, const idb_sql_value *arg)
{
    idb_vm *vm = f->vm;
    idb_sql_tabinfo ti;
    idb_sql_arena a;
    char name[600];
    int rc;

    if (!arg || arg->type == IDB_SQL_NULL)
        return 0;
    { /* sqlite3_value_text of the argument, as a C string (the pragma module's %Q) */
        idb_sql_value t;
        const char *z;
        int trc = 0;
        idb_sql_value_init(&t);
        if (idb_sql_value_copy(&t, arg) != 0)
            return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
        z = idb_sql_value_text(&t, &trc);
        snprintf(name, sizeof name, "%s", z ? z : "");
        idb_sql_value_clear(&t);
        if (trc)
            return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    }
    if (idb_sql_view_name(vm->txn, name)) /* SQLite lists a view's result columns: not built */
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "unsupported: table_info of a view");
    idb_sql_arena_init(&a);
    memset(&ti, 0, sizeof ti);
    rc = idb_sql_tabinfo_load(vm->txn, &a, name, &ti);
    if (rc == IDB_ENOTFOUND || rc == IDB_EARG) {
        idb_sql_arena_free(&a);
        return 0; /* no such table: no rows */
    }
    if (rc) {
        idb_sql_arena_free(&a);
        return rc == IDB_ENOMEM ? idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory") : idb_vm_storage_error(vm, rc);
    }
    for (int j = 0; j < ti.ncols && rc == 0; j++) {
        const idb_sql_colinfo *ci = &ti.cols[j];
        idb_sql_value c[6];

        idb_sql_value_init(&c[0]);
        idb_sql_value_set_int(&c[0], j);
        set_text(&c[1], ci->name);
        set_text(&c[2], ci->type ? ci->type : "");
        idb_sql_value_init(&c[3]);
        idb_sql_value_set_int(&c[3], ci->notnull != 0);
        set_text(&c[4], ci->dflt_text);
        idb_sql_value_init(&c[5]);
        idb_sql_value_set_int(&c[5], ti.fts ? 0 : pk_place(&ti, j));
        rc = add_row(f, c, 6);
    }
    idb_sql_tabinfo_free(&ti);
    idb_sql_arena_free(&a);
    return rc;
}

static int schema_fill(idb_vm *vm, const idb_vop *o)
{
    fill_t f = {vm, *idb_vc_temp(vm, o->p1), 0, 0};

    if (o->p2 == 1) {
        int rc = idb_sql_schema_rows(vm->txn, schema_row, &f);
        return f.rc ? f.rc : rc ? idb_vm_storage_error(vm, rc) : 0;
    }
    return table_info(&f, o->p3 ? &vm->mem[o->p3] : NULL);
}

int idb_vx_schema_op(idb_vm *vm, const idb_vop *o)
{
    switch (o->op) {
    case IDB_OP_AddColumn:
        return add_column(vm, o);
    case IDB_OP_Txn:
        if (!vm->txn_fn)
            return idb_vm_error(vm, IDB_VM_ERROR, 0, "transactions are not available here");
        return vm->txn_fn(vm, o->p1, o->p2);
    case IDB_OP_Pragma:
        return pragma(vm, o);
    case IDB_OP_SchemaFill:
        return schema_fill(vm, o);
    default:
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "bad opcode %d", o->op);
    }
}
