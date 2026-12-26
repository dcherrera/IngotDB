/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_vm.c
 * @brief The expression bench's VM side (expr_run.h): the same statements as er_run_ingot,
 *        but over a real SQL table in an IngotDB store and through the Phase 14b VM (parse,
 *        compile, step), with the same canonical output, so the 12a golden files and the
 *        SQLite-recorded stream digests check compiled code too.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ingotdb.h"
#include "sql/expr_run.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

struct er_vm {
    char dir[480];
    char store[512];
    int gen;
    idb *db;
    idb_sql_conn *c;
};

static int open_store(er_vm *vm)
{
    idb_opts o = {0};
    char err[200];

    if (vm->c)
        idb_sql_conn_close(vm->c);
    if (vm->db)
        idb_close(vm->db);
    vm->c = NULL;
    vm->db = NULL;
    if (vm->store[0])
        idb_vt_rmtree(vm->store);
    snprintf(vm->store, sizeof vm->store, "%s/s%d", vm->dir, vm->gen++);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    if (idb_open(vm->store, &o, &vm->db, err, sizeof err) != 0)
        return -1;
    return idb_sql_conn_open(vm->db, &vm->c) == IDB_VM_OK ? 0 : -1;
}

er_vm *er_vm_new(const char *dir)
{
    er_vm *vm = calloc(1, sizeof *vm);

    if (!vm)
        return NULL;
    snprintf(vm->dir, sizeof vm->dir, "%s", dir);
    if (open_store(vm)) {
        er_vm_free(vm);
        return NULL;
    }
    return vm;
}

void er_vm_free(er_vm *vm)
{
    if (!vm)
        return;
    idb_sql_conn_close(vm->c);
    idb_close(vm->db);
    if (vm->store[0])
        idb_vt_rmtree(vm->store);
    free(vm);
}

int er_vm_load(er_vm *vm, const char *sql, char *err, size_t errcap)
{
    if (idb_sql_conn_exec(vm->c, sql) != IDB_VM_OK) {
        snprintf(err, errcap, "%s", idb_sql_conn_errmsg(vm->c));
        return -1;
    }
    return 0;
}

static void sink_schema(void *user, const er_table *t)
{
    er_vm *vm = user;
    er_buf b = {0};

    if (open_store(vm))
        return;
    er_buf_printf(&b, "CREATE TABLE t(");
    for (int i = 0; i < t->ncols; i++)
        er_buf_printf(&b, "%s\"%s\" %s", i ? ", " : "", t->name[i], t->type[i]);
    er_buf_printf(&b, ")");
    if (idb_sql_conn_exec(vm->c, b.z) != IDB_VM_OK)
        fprintf(stderr, "expr_vm: %s: %s\n", b.z, idb_sql_conn_errmsg(vm->c));
    er_buf_free(&b);
}

static void sink_row(void *user, const er_table *t, const idb_sql_value *raw)
{
    er_vm *vm = user;
    er_buf b = {0};
    idb_sql_prep *s = NULL;

    er_buf_printf(&b, "INSERT INTO t VALUES(");
    for (int i = 0; i < t->ncols; i++)
        er_buf_printf(&b, "%s?", i ? "," : "");
    er_buf_printf(&b, ")");
    if (idb_sql_prepare(vm->c, b.z, -1, &s, NULL) == IDB_VM_OK && s) {
        for (int i = 0; i < t->ncols; i++)
            idb_sql_bind(s, i + 1, &raw[i]);
        if (idb_sql_prep_step(s) != IDB_VM_DONE)
            fprintf(stderr, "expr_vm: insert: %s\n", idb_sql_conn_errmsg(vm->c));
    }
    idb_sql_prep_finalize(s);
    er_buf_free(&b);
}

er_table_sink er_vm_sink(er_vm *vm)
{
    er_table_sink k = {sink_schema, sink_row, vm};
    return k;
}

void er_vm_env(er_vm *vm, const er_table *t)
{
    idb_sql_env *e = idb_sql_conn_env(vm->c);

    e->last_insert_rowid = t->env.last_insert_rowid;
    e->changes = t->env.changes;
    e->total_changes = t->env.total_changes;
    e->now = er_clock; /* the same pinned clock and zone as er_run_ingot */
    e->localtime = er_fake_zone ? er_localtime : NULL;
    e->max_length = er_max_length;
}

void er_run_vm(er_vm *vm, const char *sql, const idb_sql_value *params, int nparams, er_buf *out)
{
    idb_sql_prep *s = NULL;
    int rc;

    er_buf_reset(out);
    if (idb_sql_prepare(vm->c, sql, -1, &s, NULL) != IDB_VM_OK || !s) {
        er_buf_printf(out, "error@%d: %s", idb_sql_error_offset(vm->c), idb_sql_conn_errmsg(vm->c));
        return;
    }
    for (int i = 0; i < nparams && i < idb_sql_bind_count(s); i++)
        idb_sql_bind(s, i + 1, &params[i]);
    er_buf_add(out, "ok", 2);
    while ((rc = idb_sql_prep_step(s)) == IDB_VM_ROW) {
        er_buf_add(out, "[", 1);
        for (int i = 0; i < idb_sql_prep_column_count(s); i++) {
            if (i)
                er_buf_add(out, ",", 1);
            er_buf_value(out, idb_sql_column_value(s, i));
        }
        er_buf_add(out, "]", 1);
    }
    if (rc != IDB_VM_DONE)
        er_buf_printf(out, " error: %s", idb_sql_conn_errmsg(vm->c));
    idb_sql_prep_finalize(s);
}
