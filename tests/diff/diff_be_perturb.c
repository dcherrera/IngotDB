/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_be_perturb.c
 * @brief Red-proof wrapper backends (spec §26.5.1): around any inner backend, drop the last row,
 *        swap two rows under ORDER BY, turn a NULL into '', report changes()+1, report another
 *        extended code, flip the last bit of a REAL, or reorder an unordered result.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * Row perturbations need the whole result, so for a read-only statement the first step runs the
 * inner statement to its end and serves the (perturbed) rows from a buffer; writes pass through.
 */
#include "diff_backend.h"
#include "diff_compare.h"
#include "diff_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    diff_backend *inner;
    int kind;
} pw_ctx;

typedef struct {
    diff_conn base;
    diff_conn *in;
    int nstmt, closed; /* as the oracle: freed when closed and its last statement is gone */
} pw_conn;

typedef struct {
    diff_stmt base;
    diff_stmt *in;
    char *sql;
    int buffered;        /* rows below come from the buffer */
    int ncol;
    diff_value **rows;   /* nrows * ncol values */
    size_t nrows, pos;
    int end_rc;          /* what the inner statement ended with */
} pw_stmt;

static pw_ctx *ctx_of(diff_conn *c) { return c->be->ctx; }
static diff_backend *inner_of(diff_conn *c) { return ctx_of(c)->inner; }

static int pw_open(diff_backend *be, const char *path, int flags, diff_conn **out)
{
    pw_ctx *cx = be->ctx;
    pw_conn *c = calloc(1, sizeof *c);

    if (!c)
        return DRC_ERROR;
    c->base.be = be;
    int rc = cx->inner->open(cx->inner, path, flags, &c->in);
    *out = &c->base;
    return rc;
}

static int pw_close(diff_conn *dc, int v2)
{
    pw_conn *c = (pw_conn *)dc;
    int rc = inner_of(dc)->close(c->in, v2);

    if (rc == DRC_OK) {
        c->closed = 1;
        if (c->nstmt == 0)
            free(c);
    }
    return rc;
}

static void drop_buffer(pw_stmt *s)
{
    for (size_t i = 0; i < s->nrows * (size_t)s->ncol; i++)
        free(s->rows[i]);
    free(s->rows);
    s->rows = NULL;
    s->nrows = s->pos = 0;
    s->buffered = 0;
}

static int pw_prepare(diff_conn *dc, const char *sql, size_t n, diff_stmt **out, size_t *used)
{
    pw_conn *c = (pw_conn *)dc;
    diff_stmt *in = NULL;
    int rc = inner_of(dc)->prepare(c->in, sql, n, &in, used);

    *out = NULL;
    if (!in)
        return rc;
    pw_stmt *s = calloc(1, sizeof *s);
    if (!s)
        return DRC_ERROR;
    s->base.conn = dc;
    s->in = in;
    c->nstmt++;
    s->sql = malloc(*used + 1);
    if (s->sql) {
        memcpy(s->sql, sql, *used);
        s->sql[*used] = '\0';
    }
    *out = &s->base;
    return rc;
}

static int pw_bind(diff_stmt *ds, int idx, const diff_value *v)
{
    return inner_of(ds->conn)->bind(((pw_stmt *)ds)->in, idx, v);
}

static int pw_bind_index(diff_stmt *ds, const char *name)
{
    return inner_of(ds->conn)->bind_index(((pw_stmt *)ds)->in, name);
}

static void swap_rows(pw_stmt *s, size_t a, size_t b)
{
    for (int c = 0; c < s->ncol; c++) {
        diff_value *t = s->rows[a * (size_t)s->ncol + (size_t)c];
        s->rows[a * (size_t)s->ncol + (size_t)c] = s->rows[b * (size_t)s->ncol + (size_t)c];
        s->rows[b * (size_t)s->ncol + (size_t)c] = t;
    }
}

static int rows_equal(pw_stmt *s, size_t a, size_t b)
{
    for (int c = 0; c < s->ncol; c++)
        if (!diff_value_eq(s->rows[a * (size_t)s->ncol + (size_t)c],
                           s->rows[b * (size_t)s->ncol + (size_t)c], 0))
            return 0;
    return 1;
}

/* Apply the row perturbation to the buffered result. */
static void perturb_rows(pw_stmt *s, int kind)
{
    int ordered = s->sql && diff_sql_has_order_by(s->sql);

    if (kind == DIFF_P_DROPLAST && s->nrows > 0) {
        s->nrows--;
        for (int c = 0; c < s->ncol; c++)
            free(s->rows[s->nrows * (size_t)s->ncol + (size_t)c]);
    } else if (kind == DIFF_P_SWAP && ordered) {
        for (size_t i = 0; i + 1 < s->nrows; i++) {
            if (!rows_equal(s, i, i + 1)) {
                swap_rows(s, i, i + 1);
                break;
            }
        }
    } else if (kind == DIFF_P_REORDER && !ordered) {
        for (size_t i = 0, j = s->nrows ? s->nrows - 1 : 0; i < j; i++, j--)
            swap_rows(s, i, j);
    }
}

static int fill_buffer(pw_stmt *s, diff_backend *in)
{
    int rc;
    size_t cap = 0;

    s->ncol = in->col_count(s->in);
    while ((rc = in->step(s->in)) == DRC_ROW) {
        if (s->nrows == cap) {
            cap = cap ? cap * 2 : 16;
            diff_value **r = realloc(s->rows, cap * (size_t)s->ncol * sizeof *r);
            if (!r)
                return DRC_ERROR;
            s->rows = r;
        }
        for (int c = 0; c < s->ncol; c++) {
            diff_value v;
            in->col(s->in, c, &v);
            s->rows[s->nrows * (size_t)s->ncol + (size_t)c] = diff_value_dup(&v);
        }
        s->nrows++;
    }
    return rc;
}

static int pw_step(diff_stmt *ds)
{
    pw_stmt *s = (pw_stmt *)ds;
    pw_ctx *cx = ctx_of(ds->conn);
    int rows_kind = cx->kind == DIFF_P_DROPLAST || cx->kind == DIFF_P_SWAP || cx->kind == DIFF_P_REORDER;

    if (!s->buffered && rows_kind && cx->inner->readonly(s->in) && cx->inner->col_count(s->in) > 0) {
        s->end_rc = fill_buffer(s, cx->inner);
        s->buffered = 1;
        s->pos = 0;
        perturb_rows(s, cx->kind);
    }
    if (!s->buffered)
        return cx->inner->step(s->in);
    if (s->pos < s->nrows) {
        s->pos++;
        return DRC_ROW;
    }
    return s->end_rc;
}

static int pw_reset(diff_stmt *ds)
{
    pw_stmt *s = (pw_stmt *)ds;
    drop_buffer(s);
    return inner_of(ds->conn)->reset(s->in);
}

static int pw_clear(diff_stmt *ds)
{
    return inner_of(ds->conn)->clear(((pw_stmt *)ds)->in);
}

static int pw_finalize(diff_stmt *ds)
{
    pw_stmt *s = (pw_stmt *)ds;
    pw_conn *c = (pw_conn *)ds->conn;
    int rc = inner_of(ds->conn)->finalize(s->in);

    drop_buffer(s);
    free(s->sql);
    free(s);
    if (--c->nstmt == 0 && c->closed)
        free(c);
    return rc;
}

static int pw_col_count(diff_stmt *ds)
{
    pw_stmt *s = (pw_stmt *)ds;
    return s->buffered ? s->ncol : inner_of(ds->conn)->col_count(s->in);
}

static int pw_col(diff_stmt *ds, int i, diff_value *v)
{
    pw_stmt *s = (pw_stmt *)ds;
    pw_ctx *cx = ctx_of(ds->conn);

    if (s->buffered) {
        if (s->pos == 0 || s->pos > s->nrows || i < 0 || i >= s->ncol)
            return DRC_MISUSE;
        *v = *s->rows[(s->pos - 1) * (size_t)s->ncol + (size_t)i];
    } else {
        cx->inner->col(s->in, i, v);
    }
    if (cx->kind == DIFF_P_NULL_EMPTY && v->cls == DV_NULL) {
        v->cls = DV_TEXT;
        v->p = "";
        v->n = 0;
    } else if (cx->kind == DIFF_P_REALBIT && v->cls == DV_REAL) {
        uint64_t bits;
        memcpy(&bits, &v->r, sizeof bits);
        bits ^= 1u;
        memcpy(&v->r, &bits, sizeof bits);
    }
    return 0;
}

static const char *pw_col_name(diff_stmt *ds, int i)
{
    return inner_of(ds->conn)->col_name(((pw_stmt *)ds)->in, i);
}

static int pw_readonly(diff_stmt *ds) { return inner_of(ds->conn)->readonly(((pw_stmt *)ds)->in); }
static int pw_exec(diff_conn *dc, const char *sql) { return inner_of(dc)->exec(((pw_conn *)dc)->in, sql); }

static int64_t pw_changes(diff_conn *dc)
{
    int64_t n = inner_of(dc)->changes(((pw_conn *)dc)->in);
    return ctx_of(dc)->kind == DIFF_P_CHANGES ? n + 1 : n;
}

static int64_t pw_last_rowid(diff_conn *dc) { return inner_of(dc)->last_rowid(((pw_conn *)dc)->in); }

static int pw_errcode(diff_conn *dc)
{
    int e = inner_of(dc)->errcode(((pw_conn *)dc)->in);
    int failed = e != 0 && e != DRC_ROW && e != DRC_DONE;
    return ctx_of(dc)->kind == DIFF_P_EXTCODE && failed ? e ^ (1 << 8) : e;
}

static const char *pw_errmsg(diff_conn *dc) { return inner_of(dc)->errmsg(((pw_conn *)dc)->in); }
static int pw_autocommit(diff_conn *dc) { return inner_of(dc)->autocommit(((pw_conn *)dc)->in); }

static int pw_dump(diff_conn *dc, char **out, size_t *len)
{
    return inner_of(dc)->dump(((pw_conn *)dc)->in, out, len);
}

static void pw_destroy(diff_backend *be)
{
    pw_ctx *cx = be->ctx;
    cx->inner->destroy(cx->inner);
    free(cx);
    free(be);
}

diff_backend *diff_be_perturb_new(const char *name, diff_backend *inner, int kind)
{
    diff_backend *be = calloc(1, sizeof *be);
    pw_ctx *cx = calloc(1, sizeof *cx);

    if (!be || !cx || !inner) {
        free(be);
        free(cx);
        if (inner)
            inner->destroy(inner);
        return NULL;
    }
    cx->inner = inner;
    cx->kind = kind;
    *be = (diff_backend){
        .name = name, .ctx = cx, .open = pw_open, .close = pw_close, .prepare = pw_prepare,
        .bind = pw_bind, .bind_index = pw_bind_index, .step = pw_step, .reset = pw_reset,
        .clear = pw_clear, .finalize = pw_finalize, .col_count = pw_col_count, .col = pw_col,
        .col_name = pw_col_name, .readonly = pw_readonly, .exec = pw_exec, .changes = pw_changes,
        .last_rowid = pw_last_rowid, .errcode = pw_errcode, .errmsg = pw_errmsg,
        .autocommit = pw_autocommit, .dump = pw_dump, .destroy = pw_destroy,
    };
    return be;
}

static const struct { const char *name; unsigned sq; int kind; } table[] = {
    {"sqlite", 0, 0},
    {"pert-like", DIFF_SQ_LIKE_CS, 0},
    {"pert-lower", DIFF_SQ_LOWER_ID, 0},
    {"pert-coalesce", DIFF_SQ_COALESCE_FIRST, 0},
    {"pert-droplast", 0, DIFF_P_DROPLAST},
    {"pert-swap", 0, DIFF_P_SWAP},
    {"pert-null-empty", 0, DIFF_P_NULL_EMPTY},
    {"pert-changes", 0, DIFF_P_CHANGES},
    {"pert-extcode", 0, DIFF_P_EXTCODE},
    {"pert-realbit", 0, DIFF_P_REALBIT},
    {"pert-reorder", 0, DIFF_P_REORDER},
};

const char *const *diff_backend_names(void)
{
    static const char *names[sizeof table / sizeof table[0] + 3];
    size_t i;
    for (i = 0; i < sizeof table / sizeof table[0]; i++)
        names[i] = table[i].name;
    names[i++] = "ingotdb";
    names[i++] = "ingotdb-planoff";
    return names;
}

diff_backend *diff_backend_new(const char *name, const diff_env *env)
{
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (strcmp(table[i].name, name) != 0)
            continue;
        diff_backend *sq = diff_be_sqlite_new(table[i].kind ? "sqlite" : name, env, table[i].sq);
        return table[i].kind ? diff_be_perturb_new(name, sq, table[i].kind) : sq;
    }
    if (strcmp(name, "ingotdb") == 0)
        return diff_be_ingotdb_new("ingotdb", env, 0);
    if (strcmp(name, "ingotdb-planoff") == 0)
        return diff_be_ingotdb_new("ingotdb-planoff", env, 1); /* IDB_SQL_PLAN_SCAN */
    fprintf(stderr, "idb_difftest: unknown backend %s\n", name);
    return NULL;
}
