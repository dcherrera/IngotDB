/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_fts.c
 * @brief The VM's fts cursor (vdbe_cur.h): FtsFilter (FTS5's xFilter), stepping, column reads
 *        from the content, the hidden columns, bm25, and FtsWrite (FTS5's xUpdate for INSERT
 *        and the commands).
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo None
 *
 * FtsFilter reads its constraints in FTS5's order: kinds in p4 ('M' + column, '=', '<', '>')
 * with their values in r[p3..]. Several MATCH terms are ANDed with idb_fts_expr_and as
 * fts5FilterMethod does; '=' sets both rowid limits; a limit that is not an integer after
 * numeric affinity is ignored (fts5GetRowidLimit). With no MATCH, '=' looks one content row up
 * and anything else scans the content in rowid order (FTS5_PLAN_ROWID / FTS5_PLAN_SCAN).
 *
 * Errors use SQLite's codes: SQLITE_CORRUPT_VTAB (267) for a bad 'delete', a missing content row
 * or a bm25 on a table without rows; SQLITE_ERROR with FTS5's message for query errors.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "idb_schema.h"
#include "sql/affinity.h"
#include "sql/fts_sql.h"
#include "sql/vdbe_cur.h"

#define CORRUPT_VTAB 267

enum { PLAN_NONE = 0, PLAN_MATCH, PLAN_LIST };

typedef struct {
    idb_fts *f;
    idb_fts_src *src;
    idb_fts_expr *expr;
    idb_fts_bm25_cache bm;
    int plan;
    int64_t *list;       /* PLAN_LIST: the rowids, in order */
    size_t nlist, cap, at;
} fts_state;

static const idb_fts_config *cfg_of(idb_vm *vm, int c)
{
    return vm->prog->curs[c].fts;
}

static int corrupt(idb_vm *vm, const char *msg)
{
    return idb_vm_error(vm, IDB_VM_CORRUPT, CORRUPT_VTAB, "%s", msg ? msg : "database disk image is malformed");
}

/* An IDB_E* from the text index as SQLite's error. */
static int fts_error(idb_vm *vm, int rc, const char *msg)
{
    if (rc == IDB_ECORRUPT)
        return corrupt(vm, msg && msg[0] ? msg : NULL);
    if (rc == IDB_ENOMEM)
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    if (rc == IDB_EARG || rc == IDB_ENOTIMPL)
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "%s", msg && msg[0] ? msg : "SQL logic error");
    return idb_vm_storage_error(vm, rc);
}

static fts_state *state(idb_vm *vm, int c)
{
    idb_vcursor *k = idb_vc_at(vm, c);

    if (!k->fts) {
        fts_state *s = calloc(1, sizeof *s);
        if (!s)
            return NULL;
        if (idb_fts_open(vm->txn, cfg_of(vm, c), &s->f)) {
            free(s);
            return NULL;
        }
        k->fts = s;
    }
    return k->fts;
}

static void reset(fts_state *s)
{
    idb_fts_expr_free(s->expr);
    s->expr = NULL;
    idb_fts_bm25_cache_free(&s->bm);
    s->plan = PLAN_NONE;
    s->nlist = s->at = 0;
}

void idb_vc_fts_close(idb_vm *vm, int c)
{
    idb_vcursor *k = idb_vc_at(vm, c);
    fts_state *s = k->fts;

    if (!s)
        return;
    reset(s);
    free(s->list);
    idb_fts_src_close(s->src);
    idb_fts_close(s->f);
    free(s);
    k->fts = NULL;
}

/* fts5GetRowidLimit */
static int64_t rowid_limit(const idb_sql_value *v, int64_t dflt)
{
    idb_sql_value t;
    int64_t r = dflt;

    if (!v)
        return dflt;
    idb_sql_value_init(&t);
    if (idb_sql_value_copy(&t, v))
        return dflt;
    if (idb_sql_value_numeric_type(&t) == IDB_SQL_INTEGER)
        r = t.i;
    idb_sql_value_clear(&t);
    return r;
}

static void stand(idb_vcursor *k, int64_t rowid)
{
    for (int i = 0; k->vals && i < k->ncols; i++)
        idb_sql_value_clear(&k->vals[i]);
    k->valid = 1;
    k->decoded = 0;
    k->rowid = rowid;
}

static void leave(idb_vcursor *k)
{
    for (int i = 0; k->vals && i < k->ncols; i++)
        idb_sql_value_clear(&k->vals[i]);
    k->valid = 0;
    k->decoded = 0;
}

static int list_add(void *ctx, int64_t rowid, idb_sql_value *vals)
{
    fts_state *s = ctx;

    (void)vals;
    if (s->nlist == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 64;
        int64_t *l = realloc(s->list, sizeof *l * cap);
        if (!l)
            return IDB_ENOMEM;
        s->list = l;
        s->cap = cap;
    }
    s->list[s->nlist++] = rowid;
    return 0;
}

static int open_src(idb_vm *vm, fts_state *s)
{
    int rc;

    char msg[512] = "";

    if (s->src)
        return 0;
    rc = idb_fts_src_open(vm->txn, s->f, &s->src, msg, sizeof msg);
    return rc ? fts_error(vm, rc, msg) : 0;
}

int idb_vc_fts_filter(idb_vm *vm, const idb_vop *o, int *empty)
{
    int c = o->p1, desc = o->p5 & 1, rc = 0, reg = o->p3;
    idb_vcursor *k = idb_vc_at(vm, c);
    fts_state *s = state(vm, c);
    const idb_sql_value *eq = NULL, *le = NULL, *ge = NULL;
    const char *z = o->p4.z;
    char msg[512];

    *empty = 1;
    leave(k);
    if (!s)
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    reset(s);
    while (*z) {
        const idb_sql_value *v = &vm->mem[reg++];
        char kind = *z++;
        if (kind == 'M') {
            int icol = 0;
            idb_sql_value t;
            idb_fts_text q;
            idb_fts_expr *e = NULL;
            while (*z >= '0' && *z <= '9')
                icol = icol * 10 + (*z++ - '0');
            idb_sql_value_init(&t);
            rc = idb_fts_value_text(v, &t, &q);
            if (rc == 0) {
                /* the text up to its first NUL (FTS5 reads a C string; NULL is "") */
                char *zq = malloc((size_t)q.n + 1);
                if (!zq) {
                    rc = IDB_ENOMEM;
                } else {
                    if (q.n)
                        memcpy(zq, q.p, (size_t)q.n);
                    zq[q.n] = 0;
                    msg[0] = 0;
                    rc = idb_fts_expr_parse(s->f, zq, icol, &e, msg, sizeof msg);
                    free(zq);
                }
            }
            idb_sql_value_clear(&t);
            if (rc == 0)
                rc = idb_fts_expr_and(&s->expr, e);
            if (rc)
                return fts_error(vm, rc, msg);
        } else if (kind == '=') {
            eq = v;
        } else if (kind == '<') {
            le = v;
        } else {
            ge = v;
        }
    }
    if (eq)
        le = ge = eq;
    int64_t first, last;
    if (desc) {
        first = rowid_limit(le, INT64_MAX);
        last = rowid_limit(ge, INT64_MIN);
    } else {
        last = rowid_limit(le, INT64_MAX);
        first = rowid_limit(ge, INT64_MIN);
    }
    if (s->expr) {
        s->plan = PLAN_MATCH;
        rc = idb_fts_expr_first(s->expr, s->f, desc, first, last);
        if (rc)
            return fts_error(vm, rc, NULL);
        if (!idb_fts_expr_eof(s->expr)) {
            stand(k, idb_fts_expr_rowid(s->expr));
            *empty = 0;
        }
        return 0;
    }
    if (open_src(vm, s))
        return vm->rc;
    s->plan = PLAN_LIST;
    if (eq) { /* FTS5_PLAN_ROWID: "... WHERE rowid = ?" with the value as given */
        int64_t id;
        idb_sql_value t;
        int ok = 0;
        idb_sql_value_init(&t);
        if (idb_sql_value_copy(&t, eq) == 0) {
            idb_sql_apply_affinity(&t, IDB_SQL_AFF_NUMERIC);
            if (t.type == IDB_SQL_INTEGER)
                id = t.i, ok = 1;
            else if (t.type == IDB_SQL_FLOAT && t.r >= -9223372036854775808.0 && t.r < 9223372036854775808.0 &&
                     (double)(int64_t)t.r == t.r)
                id = (int64_t)t.r, ok = 1;
        }
        idb_sql_value_clear(&t);
        if (ok) {
            idb_sql_value *tmp = calloc((size_t)cfg_of(vm, c)->ncol + 1, sizeof *tmp);
            if (!tmp)
                return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
            rc = idb_fts_src_row(s->src, id, tmp);
            for (int i = 0; i < cfg_of(vm, c)->ncol; i++)
                idb_sql_value_clear(&tmp[i]);
            free(tmp);
            if (rc == 0)
                rc = list_add(s, id, NULL);
            else if (rc == IDB_ENOTFOUND)
                rc = 0;
        }
    } else {
        rc = idb_fts_src_scan(s->src, desc ? last : first, desc ? first : last, desc, list_add, s);
    }
    if (rc)
        return fts_error(vm, rc, NULL);
    if (s->nlist) {
        stand(k, s->list[0]);
        s->at = 1;
        *empty = 0;
    }
    return 0;
}

int idb_vc_fts_next(idb_vm *vm, int c, int *more)
{
    idb_vcursor *k = idb_vc_at(vm, c);
    fts_state *s = k->fts;
    int rc;

    *more = 0;
    if (!s || !k->valid) {
        leave(k);
        return 0;
    }
    if (s->plan == PLAN_MATCH) {
        rc = idb_fts_expr_next(s->expr);
        if (rc)
            return fts_error(vm, rc, NULL);
        if (idb_fts_expr_eof(s->expr)) {
            leave(k);
            return 0;
        }
        stand(k, idb_fts_expr_rowid(s->expr));
        *more = 1;
        return 0;
    }
    if (s->at < s->nlist) {
        stand(k, s->list[s->at++]);
        *more = 1;
        return 0;
    }
    leave(k);
    return 0;
}

int idb_vc_fts_decode(idb_vm *vm, int c)
{
    idb_vcursor *k = idb_vc_at(vm, c);
    fts_state *s = k->fts;
    const idb_fts_config *cfg = cfg_of(vm, c);
    int rc;

    if (!s || !k->valid || k->decoded)
        return 0;
    if (open_src(vm, s))
        return vm->rc;
    idb_sql_value_set_int(&k->vals[0], k->rowid);
    rc = idb_fts_src_row(s->src, k->rowid, &k->vals[1]);
    if (rc == IDB_ENOTFOUND) {
        if (!cfg->external)
            return corrupt(vm, NULL);
        return idb_vm_error(vm, IDB_VM_CORRUPT, CORRUPT_VTAB, "fts5: missing row %lld from content table 'main'.'%s'",
                            (long long)k->rowid, cfg->content);
    }
    if (rc)
        return fts_error(vm, rc, NULL);
    k->decoded = 1;
    return 0;
}

static int put_score(idb_vm *vm, int rc, double score, idb_sql_value *out)
{
    if (rc)
        return fts_error(vm, rc, NULL);
    if (isnan(score)) /* sqlite3_result_double: a NaN is NULL */
        idb_sql_value_set_null(out);
    else
        idb_sql_value_set_real(out, score);
    return 0;
}

int idb_vc_fts_hidden(idb_vm *vm, int c, int col, idb_sql_value *out)
{
    idb_vcursor *k = idb_vc_at(vm, c);
    fts_state *s = k->fts;
    double score = 0;
    int rc;

    idb_sql_value_set_null(out);
    if (!s || col != cfg_of(vm, c)->ncol + 1 || s->plan != PLAN_MATCH)
        return 0; /* the table's own column: FTS5's cursor number (not kept); rank: NULL on a scan */
    /* its own statement: argument order is unspecified, and gcc on x86-64 read score first */
    rc = idb_fts_bm25(s->f, s->expr, k->rowid, NULL, 0, &s->bm, &score);
    return put_score(vm, rc, score, out);
}

int idb_vc_fts_bm25(idb_vm *vm, int c, const idb_sql_value *w, int nw, idb_sql_value *out)
{
    idb_vcursor *k = idb_vc_at(vm, c);
    fts_state *s = k->fts;
    double score = 0, wv[IDB_FTS_MAX_COLS];
    int n = nw < IDB_FTS_MAX_COLS ? nw : IDB_FTS_MAX_COLS, rc;

    idb_sql_value_set_null(out);
    if (!s || !k->valid)
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "no such cursor: 0");
    for (int i = 0; i < n; i++)
        wv[i] = idb_sql_value_double(&w[i]);
    rc = idb_fts_bm25(s->f, s->plan == PLAN_MATCH ? s->expr : NULL, k->rowid, wv, n, &s->bm, &score);
    return put_score(vm, rc, score, out); /* rc first, as in idb_vc_fts_hidden */
}

/* ---- writes (fts5UpdateMethod for INSERT) ---- */

static int ieq(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
        if (!x)
            return 1;
    }
}

/* The texts of r[0..n) (tmp keeps the converted copies). */
static int texts_of(const idb_sql_value *r, int n, idb_sql_value *tmp, idb_fts_text *t)
{
    for (int i = 0; i < n; i++) {
        if (idb_fts_value_text(&r[i], &tmp[i], &t[i]))
            return IDB_ENOMEM;
    }
    return 0;
}

static int command(idb_vm *vm, fts_state *s, const idb_fts_config *cfg, const idb_sql_value *base, int flags)
{
    idb_sql_value t;
    int rc = 0;
    const char *z;
    int n = cfg->ncol;
    char msg[512] = "";

    idb_sql_value_init(&t);
    if (idb_sql_value_copy(&t, &base[n + 1]))
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    z = idb_sql_value_text(&t, &rc);
    if (!z || rc) {
        idb_sql_value_clear(&t);
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    }
    if (cfg->external && ieq(z, "delete")) {
        if (base[0].type == IDB_SQL_INTEGER) { /* fts5SpecialDelete: an INTEGER rowid only */
            idb_sql_value *tmp = calloc((size_t)n + 1, sizeof *tmp);
            idb_fts_text *tx = calloc((size_t)n + 1, sizeof *tx);
            rc = tmp && tx ? texts_of(&base[1], n, tmp, tx) : IDB_ENOMEM;
            if (rc == 0)
                rc = idb_fts_delete(s->f, base[0].i, tx);
            for (int i = 0; tmp && i < n; i++)
                idb_sql_value_clear(&tmp[i]);
            free(tmp);
            free(tx);
        }
    } else if (ieq(z, "delete-all")) {
        if (!cfg->external) {
            idb_sql_value_clear(&t);
            return idb_vm_error(vm, IDB_VM_ERROR, 0,
                                "'delete-all' may only be used with a contentless or external content fts5 table");
        }
        rc = idb_fts_delete_all(s->f);
    } else if (ieq(z, "rebuild")) {
        rc = idb_fts_rebuild(vm->txn, s->f, msg, sizeof msg);
    } else if (ieq(z, "integrity-check")) {
        idb_sql_value a;
        int64_t arg = 0;
        idb_sql_value_init(&a);
        if (idb_sql_value_copy(&a, &base[n + 2]) == 0)
            arg = idb_sql_value_int64(&a); /* sqlite3_value_int */
        idb_sql_value_clear(&a);
        rc = idb_fts_integrity(vm->txn, s->f, (int32_t)arg, msg, sizeof msg);
    } else {
        static const char *const later[] = {"optimize", "merge", "flush", "automerge", "crisismerge", "usermerge",
                                            "deletemerge", "pgsz", "hashsize", "rank", "secure-delete",
                                            "insttoken"};
        for (size_t i = 0; i < sizeof later / sizeof later[0]; i++) {
            if (ieq(z, later[i])) {
                rc = idb_vm_error(vm, IDB_VM_ERROR, 0, "unsupported: the fts5 '%s' command", later[i]);
                idb_sql_value_clear(&t);
                return rc;
            }
        }
        idb_sql_value_clear(&t);
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "SQL logic error"); /* FTS5: no message */
    }
    idb_sql_value_clear(&t);
    if (rc)
        return fts_error(vm, rc, msg);
    /* OP_VUpdate: a command is one change, and the rowid FTS5 did not set (0) is the last one */
    if (flags & IDB_WR_COUNT)
        vm->nchange++;
    if (flags & IDB_WR_LASTROWID)
        vm->env->last_insert_rowid = 0;
    return 0;
}

/* The largest rowid of table (FTS5's new rowid: max + 1 of %_content or %_docsize). */
static int max_rowid(idb_vm *vm, const char *table, int64_t *out)
{
    idb_range r = {0};
    idb_iter *it;
    idb_val v;
    int rc, n;

    *out = 0;
    r.table = table;
    r.flags = IDB_RANGE_REVERSE;
    r.limit = 1;
    rc = idb_scan(vm->txn, &r, &it);
    if (rc)
        return rc;
    n = idb_iter_next(it, &v, 1);
    idb_iter_free(it);
    if (n < 0)
        return n;
    if (n == 1)
        *out = v.i;
    return 0;
}

int idb_vc_fts_write(idb_vm *vm, const idb_vop *o)
{
    int c = o->p1;
    const idb_fts_config *cfg = cfg_of(vm, c);
    fts_state *s = state(vm, c);
    idb_sql_value *base = &vm->mem[o->p2];
    int n = cfg->ncol, rc = 0;
    int64_t rowid;
    char name[IDB_MAX_NAME + 64];

    if (!s)
        return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
    reset(s); /* a write moves this statement's own cursors (fts5TripCursors) */
    if (base[n + 1].type != IDB_SQL_NULL)
        return command(vm, s, cfg, base, o->p5);
    if (base[0].type == IDB_SQL_INTEGER) {
        rowid = base[0].i;
    } else {
        idb_fts_table_name(cfg->name, cfg->external ? "%doc" : "%content", name, sizeof name);
        rc = max_rowid(vm, name, &rowid);
        if (rc)
            return fts_error(vm, rc, NULL);
        if (rowid == INT64_MAX)
            return idb_vm_error(vm, IDB_VM_FULL, 0, "database or disk is full");
        rowid++;
    }
    idb_sql_value *tmp = calloc((size_t)n + 1, sizeof *tmp);
    idb_fts_text *tx = calloc((size_t)n + 1, sizeof *tx);
    idb_val *vals = calloc((size_t)n + 1, sizeof *vals);
    if (!tmp || !tx || !vals) {
        rc = IDB_ENOMEM;
        goto out;
    }
    if (!cfg->external) {
        void *buf = NULL;
        idb_val old[IDB_FTS_MAX_COLS];
        rc = idb_fts_content_get(s->f, rowid, old, &buf);
        if (rc == 0 && o->p3) { /* OR REPLACE: the old row goes first */
            idb_sql_value *ov = calloc((size_t)n + 1, sizeof *ov);
            idb_fts_text *ot = calloc((size_t)n + 1, sizeof *ot);
            rc = ov && ot ? 0 : IDB_ENOMEM;
            for (int i = 0; rc == 0 && i < n; i++)
                rc = idb_vc_from_val(&old[i], &ov[i]) ? IDB_ENOMEM : 0;
            if (rc == 0)
                rc = texts_of(ov, n, tmp, ot);
            if (rc == 0)
                rc = idb_fts_delete(s->f, rowid, ot);
            for (int i = 0; ov && i < n; i++)
                idb_sql_value_clear(&ov[i]);
            free(ov);
            free(ot);
        } else if (rc == 0) {
            free(buf);
            rc = idb_vm_error(vm, IDB_VM_CONSTRAINT, IDB_VM_CONSTRAINT, "constraint failed");
            goto out;
        } else if (rc == IDB_ENOTFOUND) {
            rc = 0;
        }
        free(buf);
        for (int i = 0; rc == 0 && i < n; i++) { /* a zeroblob as its bytes, as build_row does */
            if (idb_sql_value_expand(&base[1 + i]))
                rc = IDB_ENOMEM;
            else
                idb_vc_to_val(&base[1 + i], &vals[i]);
        }
        if (rc == 0)
            rc = idb_fts_content_put(s->f, rowid, vals);
    }
    if (rc == 0)
        rc = texts_of(&base[1], n, tmp, tx);
    if (rc == 0)
        rc = idb_fts_insert(s->f, rowid, tx);
    if (rc == 0) {
        if (o->p5 & IDB_WR_COUNT)
            vm->nchange++;
        if (o->p5 & IDB_WR_LASTROWID)
            vm->env->last_insert_rowid = rowid;
    }
out:
    for (int i = 0; tmp && i < n; i++)
        idb_sql_value_clear(&tmp[i]);
    free(tmp);
    free(tx);
    free(vals);
    if (rc && !vm->rc)
        return fts_error(vm, rc, NULL);
    return vm->rc ? vm->rc : 0;
}
