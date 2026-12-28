/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_cursor.c
 * @brief The VM's cursors over v1 storage (vdbe.h): scans and seeks by rowid or through a
 *        secondary index, column reads, pseudo rows, and the write ops (Insert, Update,
 *        Delete, NewRowid) with SQLite's rowid and UNIQUE checks.
 *
 * @status Complete for Phase 14b.
 * @issues None
 * @todo None
 *
 * Seeks are conservative: the programs always test the whole WHERE clause on every row a seek
 * yields (codegen_select.c), so a seek only has to start at or before the first row that can
 * match and IdxEnd only has to stop after the last one. A bound that does not convert to the
 * key's class (a TEXT bound on a rowid) seeks from the start.
 *
 * A row a cursor stands on is copied into owned values on first use (iterator buffers are only
 * valid until the iterator's next call; idb_get's until the next get on the transaction).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "idb_buf.h"
#include "idb_internal.h"
#include "idb_key.h"
#include "sql/affinity.h"
#include "sql/keyenc.h"
#include "sql/table.h"
#include "sql/vdbe.h"
#include "sql/vdbe_cur.h"


size_t idb_vc_size(void)
{
    return sizeof(idb_vcursor);
}

idb_vcursor *idb_vc_at(idb_vm *vm, int c)
{
    return &vm->cur[c];
}

idb_vtemp **idb_vc_temp(idb_vm *vm, int c)
{
    return &vm->cur[c].vt;
}

void idb_vc_to_val(idb_sql_value *v, idb_val *out)
{
    memset(out, 0, sizeof *out);
    switch (v->type) {
    case IDB_SQL_INTEGER:
        out->type = IDB_INT;
        out->i = v->i;
        break;
    case IDB_SQL_FLOAT:
        out->type = IDB_REAL;
        out->r = v->r;
        break;
    case IDB_SQL_TEXT:
    case IDB_SQL_BLOB:
        out->type = v->type == IDB_SQL_TEXT ? IDB_TEXT : IDB_BLOB;
        out->p = v->n ? v->z : "";
        out->len = (size_t)v->n;
        break;
    default:
        out->type = IDB_NULL;
        break;
    }
}

int idb_vc_from_val(const idb_val *v, idb_sql_value *out)
{
    idb_sql_value_clear(out);
    switch (v->type) {
    case IDB_INT:
        idb_sql_value_set_int(out, v->i);
        return 0;
    case IDB_REAL:
        idb_sql_value_set_real(out, v->r);
        return 0;
    case IDB_TEXT:
        return idb_sql_value_set_text(out, v->p, (int64_t)v->len);
    case IDB_BLOB:
        return idb_sql_value_set_blob(out, v->p, (int64_t)v->len);
    default:
        return 0;
    }
}

static int nomem(idb_vm *vm)
{
    return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
}

/* ---- open / close ---- */

int idb_vc_open(idb_vm *vm, int c)
{
    const idb_vcursor_def *d = &vm->prog->curs[c];
    idb_vcursor *k = &vm->cur[c];

    if (k->open)
        return 0;
    if (d->kind == IDB_VC_TABLE || d->kind == IDB_VC_PSEUDO || d->kind == IDB_VC_FTS) {
        k->ncols = d->ncols;
        k->row = calloc((size_t)d->ncols + 1, sizeof *k->row);
        k->vals = calloc((size_t)d->ncols + 1, sizeof *k->vals);
        if (!k->row || !k->vals)
            return nomem(vm);
    }
    k->open = 1;
    return 0;
}

static void drop_row(idb_vcursor *k)
{
    for (int i = 0; k->vals && i < k->ncols; i++)
        idb_sql_value_clear(&k->vals[i]);
    k->valid = 0;
    k->decoded = 0;
}

void idb_vc_close(idb_vm *vm, int c)
{
    idb_vcursor *k = &vm->cur[c];

    if (k->fts)
        idb_vc_fts_close(vm, c);
    idb_iter_free(k->it);
    k->it = NULL;
    drop_row(k);
    free(k->row);
    free(k->vals);
    idb_vt_free(vm, k->vt);
    memset(k, 0, sizeof *k);
}

/* ---- moving ---- */

static int decode(idb_vm *vm, idb_vcursor *k)
{
    if (k->decoded || !k->valid)
        return 0;
    if (vm->prog->curs[k - vm->cur].kind == IDB_VC_FTS)
        return idb_vc_fts_decode(vm, (int)(k - vm->cur));
    for (int i = 0; i < k->ncols; i++) {
        if (idb_vc_from_val(&k->row[i], &k->vals[i]))
            return nomem(vm);
    }
    k->decoded = 1;
    return 0;
}

/* Step the iterator: 1 a row, 0 the end, < 0 an error (vm->rc set). */
static int advance(idb_vm *vm, idb_vcursor *k)
{
    int r;

    drop_row(k);
    if (!k->it)
        return 0;
    r = idb_iter_next(k->it, k->row, k->ncols);
    if (r < 0)
        return idb_vm_storage_error(vm, r), -1;
    if (r == 1) {
        k->valid = 1;
        k->rowid = k->row[0].i;
    }
    return r;
}

static int start_scan(idb_vm *vm, int c, const idb_val *lo, int nlo, uint32_t flags)
{
    const idb_vcursor_def *d = &vm->prog->curs[c];
    idb_vcursor *k = &vm->cur[c];
    idb_range r = {0};
    int rc;

    idb_iter_free(k->it);
    k->it = NULL;
    drop_row(k);
    r.table = d->table;
    r.index = d->index;
    r.lo = nlo ? lo : NULL;
    r.nlo = nlo;
    r.flags = flags;
    rc = idb_scan(vm->txn, &r, &k->it);
    if (rc)
        return idb_vm_storage_error(vm, rc);
    return 0;
}

int idb_vc_rewind(idb_vm *vm, int c, int *empty)
{
    int r;

    *empty = 1;
    if (start_scan(vm, c, NULL, 0, 0))
        return vm->rc;
    r = advance(vm, &vm->cur[c]);
    if (r < 0)
        return vm->rc;
    *empty = r == 0;
    return 0;
}

int idb_vc_next(idb_vm *vm, int c, int *more)
{
    if (vm->prog->curs[c].kind == IDB_VC_FTS)
        return idb_vc_fts_next(vm, c, more);
    int r = advance(vm, &vm->cur[c]);

    *more = r == 1;
    return r < 0 ? vm->rc : 0;
}

/* A rowid seek key: an INTEGER, or a value numeric affinity makes one, or a REAL that equals one
 * exactly (-2^63 included: the loop's WHERE test then decides, as SQLite's plan does). */
static int rowid_of(const idb_sql_value *v, int64_t *out)
{
    idb_sql_value t;
    int ok;

    if (v->type == IDB_SQL_INTEGER) {
        *out = v->i;
        return 1;
    }
    idb_sql_value_init(&t);
    if (idb_sql_value_copy(&t, v))
        return 0;
    idb_sql_apply_affinity(&t, IDB_SQL_AFF_NUMERIC);
    ok = t.type == IDB_SQL_INTEGER;
    if (ok) {
        *out = t.i;
    } else if (t.type == IDB_SQL_FLOAT && t.r >= -9223372036854775808.0 && t.r < 9223372036854775808.0 &&
               (double)(int64_t)t.r == t.r) {
        *out = (int64_t)t.r;
        ok = 1;
    }
    idb_sql_value_clear(&t);
    return ok;
}

int idb_vc_seek_rowid(idb_vm *vm, int c, const idb_sql_value *key, int *absent)
{
    const idb_vcursor_def *d = &vm->prog->curs[c];
    idb_vcursor *k = &vm->cur[c];
    idb_val kv = {0};
    int64_t rowid;
    int rc;

    *absent = 1;
    idb_iter_free(k->it);
    k->it = NULL;
    drop_row(k);
    if (!rowid_of(key, &rowid))
        return 0;
    kv.type = IDB_INT;
    kv.i = rowid;
    rc = idb_get(vm->txn, d->table, &kv, k->row, k->ncols);
    if (rc == IDB_ENOTFOUND)
        return 0;
    if (rc)
        return idb_vm_storage_error(vm, rc);
    k->valid = 1;
    k->rowid = rowid;
    *absent = 0;
    return decode(vm, k); /* idb_get's values live only until the next get */
}

/* The smallest rowid that can satisfy rowid >= v (a superset: anything else starts at 1). */
static int rowid_lower(const idb_sql_value *v, int64_t *out)
{
    if (v->type == IDB_SQL_INTEGER) {
        *out = v->i;
        return 1;
    }
    if (v->type == IDB_SQL_FLOAT) {
        double c = ceil(v->r);
        if (c <= -9223372036854775808.0)
            return 0;
        *out = c >= 9223372036854775807.0 ? INT64_MAX : (int64_t)c;
        return 1;
    }
    return 0;
}

int idb_vc_seek_ge(idb_vm *vm, int c, const idb_sql_value *keys, int n, int *none)
{
    const idb_vcursor_def *d = &vm->prog->curs[c];
    idb_val lo[IDB_KEY_MAXCOLS];
    int nlo = 0, r;

    *none = 1;
    if (!d->index) {
        int64_t v;
        if (n >= 1 && rowid_lower(&keys[0], &v)) {
            lo[0] = (idb_val){.type = IDB_INT, .i = v};
            nlo = 1;
        }
    } else {
        for (int i = 0; i < n && i < IDB_KEY_MAXCOLS; i++) {
            if (idb_sql_value_expand((idb_sql_value *)&keys[i]))
                return nomem(vm);
            idb_vc_to_val((idb_sql_value *)&keys[i], &lo[i]);
        }
        nlo = n;
    }
    if (start_scan(vm, c, lo, nlo, 0))
        return vm->rc;
    r = advance(vm, &vm->cur[c]);
    if (r < 0)
        return vm->rc;
    *none = r == 0;
    return 0;
}

int idb_vc_seek_rev(idb_vm *vm, int c, const idb_sql_value *keys, int n, int *none)
{
    idb_val lo[IDB_KEY_MAXCOLS];
    int r;

    *none = 1;
    for (int i = 0; i < n && i < IDB_KEY_MAXCOLS; i++) {
        if (idb_sql_value_expand((idb_sql_value *)&keys[i]))
            return nomem(vm);
        idb_vc_to_val((idb_sql_value *)&keys[i], &lo[i]);
    }
    if (start_scan(vm, c, lo, n, IDB_RANGE_REVERSE | (n ? IDB_RANGE_PREFIX : 0)))
        return vm->rc;
    r = advance(vm, &vm->cur[c]);
    if (r < 0)
        return vm->rc;
    *none = r == 0;
    return 0;
}

static int bytes_cmp(const idb_buf *a, const idb_buf *b)
{
    size_t n = a->len < b->len ? a->len : b->len;
    int c = n ? memcmp(a->p, b->p, n) : 0;

    if (c)
        return c;
    return a->len < b->len ? -1 : a->len > b->len;
}

int idb_vc_idx_end(idb_vm *vm, int c, const idb_sql_value *keys, int n, int at_or_past, int *past)
{
    const idb_vcursor_def *d = &vm->prog->curs[c];
    idb_vcursor *k = &vm->cur[c];
    int cmp;

    *past = 0;
    if (!k->valid)
        return 0;
    if (!d->index) {
        idb_sql_value r;
        idb_sql_value_init(&r);
        idb_sql_value_set_int(&r, k->rowid);
        cmp = idb_sql_value_compare(&r, &keys[0], &idb_sql_coll_binary);
    } else {
        idb_buf a = {0}, b = {0};
        int rc = 0;
        for (int i = 0; i < n && i < d->nidx && rc == 0; i++) {
            idb_val kv;
            rc = idb_sql_key_put(&a, &k->row[d->idx_cols[i]]);
            if (rc == 0 && idb_sql_value_expand((idb_sql_value *)&keys[i]))
                rc = IDB_ENOMEM;
            if (rc == 0) {
                idb_vc_to_val((idb_sql_value *)&keys[i], &kv);
                rc = idb_sql_key_put(&b, &kv);
            }
        }
        if (rc || a.failed || b.failed) {
            idb_buf_free(&a);
            idb_buf_free(&b);
            return nomem(vm);
        }
        cmp = bytes_cmp(&a, &b);
        idb_buf_free(&a);
        idb_buf_free(&b);
    }
    *past = at_or_past ? cmp >= 0 : cmp > 0;
    return 0;
}

int idb_vc_column(idb_vm *vm, int c, int col, idb_sql_value *out)
{
    idb_vcursor *k = &vm->cur[c];

    idb_sql_value_set_null(out);
    if (k->valid && col >= k->ncols && vm->prog->curs[c].kind == IDB_VC_FTS)
        return idb_vc_fts_hidden(vm, c, col - 1, out);
    if (!k->valid || col < 0 || col >= k->ncols)
        return 0;
    if (decode(vm, k))
        return vm->rc;
    if (idb_sql_value_copy(out, &k->vals[col]))
        return nomem(vm);
    return 0;
}

int idb_vc_rowid(idb_vm *vm, int c, idb_sql_value *out)
{
    idb_vcursor *k = &vm->cur[c];

    idb_sql_value_set_null(out);
    if (!k->valid)
        return 0;
    if (vm->prog->curs[c].kind == IDB_VC_PSEUDO)
        return idb_sql_value_copy(out, &k->vals[0]) ? nomem(vm) : 0;
    idb_sql_value_set_int(out, k->rowid);
    return 0;
}

int idb_vc_save_row(idb_vm *vm, int from, int to)
{
    idb_vcursor *s = &vm->cur[from], *d = &vm->cur[to];

    if (!d->open && idb_vc_open(vm, to))
        return vm->rc;
    drop_row(d);
    if (!s->valid)
        return 0;
    if (decode(vm, s))
        return vm->rc;
    for (int i = 0; i < d->ncols && i < s->ncols; i++) {
        if (idb_sql_value_copy(&d->vals[i], &s->vals[i]))
            return nomem(vm);
    }
    d->valid = 1;
    d->decoded = 1;
    d->rowid = s->rowid;
    return 0;
}

/* ---- writes ---- */

int idb_vc_new_rowid(idb_vm *vm, int c, idb_sql_value *out)
{
    int64_t r = 0;
    int rc = idb_sql_rowid_new(vm->txn, vm->prog->curs[c].table, &r);

    if (rc)
        return idb_vm_storage_error(vm, rc);
    idb_sql_value_set_int(out, r);
    return 0;
}

/* 1 if a row with this rowid exists, 0 if not, < 0 on error. */
static int rowid_exists(idb_vm *vm, const char *table, int64_t rowid)
{
    idb_val kv = {.type = IDB_INT, .i = rowid}, one;
    int rc = idb_get(vm->txn, table, &kv, &one, 1);

    if (rc == IDB_ENOTFOUND)
        return 0;
    if (rc)
        return idb_vm_storage_error(vm, rc), -1;
    return 1;
}

/* SQLite's UNIQUE checks before the put: the first unique index (in its check order) holding
 * another row with the same non-NULL values fails the statement. */
static int unique_checks(idb_vm *vm, const idb_vtable *w, idb_val *row, int64_t self, int has_self)
{
    for (int u = 0; u < w->nuniq; u++) {
        const idb_vunique *x = &w->uniq[u];
        idb_val vals[IDB_KEY_MAXCOLS], got[1];
        idb_range r = {0};
        idb_iter *it;
        int any_null = 0, n;

        for (int i = 0; i < x->ncols; i++) {
            vals[i] = row[x->cols[i]];
            any_null |= vals[i].type == IDB_NULL;
        }
        if (any_null)
            continue; /* NULLs never conflict */
        r.table = w->name;
        r.index = x->name;
        r.lo = vals;
        r.nlo = x->ncols;
        r.flags = IDB_RANGE_PREFIX;
        r.limit = 2;
        n = idb_scan(vm->txn, &r, &it);
        if (n)
            return idb_vm_storage_error(vm, n);
        while ((n = idb_iter_next(it, got, 1)) == 1) {
            if (!has_self || got[0].i != self)
                break;
        }
        idb_iter_free(it);
        if (n < 0)
            return idb_vm_storage_error(vm, n);
        if (n == 1)
            return idb_vm_error(vm, IDB_VM_CONSTRAINT, x->primary ? 1555 : 2067, "%s", x->msg);
    }
    return 0;
}

/* The storage row of base (rowid, then the declared columns; the IPK column holds NULL). */
static int build_row(idb_vm *vm, const idb_vtable *w, idb_sql_value *base, idb_val *row)
{
    for (int i = 0; i < w->ncols; i++) {
        if (idb_sql_value_expand(&base[i]))
            return nomem(vm);
        idb_vc_to_val(&base[i], &row[i]);
    }
    if (w->ipk > 0)
        row[w->ipk] = (idb_val){.type = IDB_NULL};
    return 0;
}

static int put_error(idb_vm *vm, int rc)
{
    if (rc == IDB_EEXIST)
        return idb_vm_error(vm, IDB_VM_CONSTRAINT, 2067, "UNIQUE constraint failed");
    return idb_vm_storage_error(vm, rc);
}

int idb_vc_insert(idb_vm *vm, int c, idb_sql_value *base, int flags)
{
    const idb_vtable *w = vm->prog->wtab;
    idb_val *row;
    int rc;

    (void)c;
    if (base[0].type != IDB_SQL_INTEGER)
        return idb_vm_error(vm, IDB_VM_MISMATCH, 0, "datatype mismatch");
    rc = rowid_exists(vm, w->name, base[0].i);
    if (rc)
        return rc < 0 ? vm->rc : idb_vm_error(vm, IDB_VM_CONSTRAINT, w->rowid_code, "%s", w->rowid_msg);
    row = calloc((size_t)w->ncols, sizeof *row);
    if (!row)
        return nomem(vm);
    rc = build_row(vm, w, base, row);
    if (!rc)
        rc = unique_checks(vm, w, row, 0, 0);
    if (!rc) {
        int r = idb_put_new(vm->txn, w->name, row, w->ncols);
        rc = r ? put_error(vm, r) : 0;
    }
    free(row);
    if (rc)
        return vm->rc;
    if (flags & IDB_WR_COUNT)
        vm->nchange++;
    if (flags & IDB_WR_LASTROWID)
        vm->env->last_insert_rowid = base[0].i;
    return 0;
}

/* Whether an AUTOINCREMENT table's counter is changed by t, and to what (*id = 0: not one). */
static void counter_mark(idb_txn *t, const char *table, uint64_t *id, int *existed, int64_t *last)
{
    const idb_stable *tab = idb_schema_table(t->schema, table);
    int64_t *p;

    *id = 0;
    *existed = 0;
    *last = 0;
    if (!tab || !(tab->flags & IDB_KEY_AUTO))
        return;
    *id = tab->id;
    if ((p = idb_counter_find(&t->counters, tab->id)) != NULL) {
        *existed = 1;
        *last = *p;
    }
}

int idb_vc_update(idb_vm *vm, int c, const idb_sql_value *old_rowid, idb_sql_value *base, int flags)
{
    const idb_vtable *w = vm->prog->wtab;
    int64_t old = old_rowid->i;
    idb_val *row;
    int rc;

    (void)c;
    if (base[0].type != IDB_SQL_INTEGER)
        return idb_vm_error(vm, IDB_VM_MISMATCH, 0, "datatype mismatch");
    if (base[0].i != old) {
        rc = rowid_exists(vm, w->name, base[0].i);
        if (rc)
            return rc < 0 ? vm->rc : idb_vm_error(vm, IDB_VM_CONSTRAINT, w->rowid_code, "%s", w->rowid_msg);
    }
    row = calloc((size_t)w->ncols, sizeof *row);
    if (!row)
        return nomem(vm);
    rc = build_row(vm, w, base, row);
    if (!rc)
        rc = unique_checks(vm, w, row, old, 1);
    if (!rc) {
        /* SQLite's UPDATE never moves sqlite_sequence (a new or rewritten rowid above it does
         * not raise it); storage's put does, so the counter is put back */
        idb_val kv = {.type = IDB_INT, .i = old};
        uint64_t id;
        int existed, r;
        int64_t last;
        counter_mark(vm->txn, w->name, &id, &existed, &last);
        if (base[0].i != old) {
            r = idb_delete(vm->txn, w->name, &kv);
            if (r >= 0)
                r = idb_put_new(vm->txn, w->name, row, w->ncols);
        } else {
            r = idb_put(vm->txn, w->name, row, w->ncols);
        }
        if (r >= 0 && id)
            r = idb_txn_counter_restore(vm->txn, id, existed, last);
        rc = r < 0 ? put_error(vm, r) : 0;
    }
    free(row);
    if (rc)
        return vm->rc;
    if (flags & IDB_WR_COUNT)
        vm->nchange++;
    return 0;
}

int idb_vc_delete(idb_vm *vm, int c, const idb_sql_value *rowid, int flags)
{
    idb_val kv = {.type = IDB_INT, .i = rowid->i};
    int r;

    (void)c;
    r = idb_delete(vm->txn, vm->prog->wtab->name, &kv);
    if (r < 0)
        return idb_vm_storage_error(vm, r);
    if (r == 1 && (flags & IDB_WR_COUNT))
        vm->nchange++;
    return 0;
}

void idb_vc_null_row(idb_vm *vm, int c)
{
    drop_row(&vm->cur[c]);
}
