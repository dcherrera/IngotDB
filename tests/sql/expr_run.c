/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file expr_run.c
 * @brief The expression bench's IngotDB side (expr_run.h): buffers, canonical values, the
 *        fixture table, the statement runner, edge values and the random source.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/expr.h"
#include "sql/json.h"
#include "sql/parse.h"

#include "sql/expr_run.h"

/* ---- buffers ---- */

void er_buf_reset(er_buf *b)
{
    b->n = 0;
    if (b->z)
        b->z[0] = 0;
}

void er_buf_free(er_buf *b)
{
    free(b->z);
    memset(b, 0, sizeof *b);
}

void er_buf_add(er_buf *b, const char *z, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *nz = realloc(b->z, cap);
        if (!nz) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        b->z = nz;
        b->cap = cap;
    }
    if (n) /* z may be NULL with n == 0 (an empty buffer's bytes) */
        memcpy(b->z + b->n, z, n);
    b->n += n;
    b->z[b->n] = 0;
}

void er_buf_printf(er_buf *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0)
        er_buf_add(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void add_escaped(er_buf *b, const char *z, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)z[i];
        if (c >= 0x20 && c < 0x7f && c != '\'' && c != '\\')
            er_buf_add(b, (const char *)&c, 1);
        else
            er_buf_printf(b, "\\x%02x", c);
    }
}

void er_buf_value(er_buf *b, const idb_sql_value *v)
{
    uint64_t bits;

    switch (v->type) {
    case IDB_SQL_INTEGER:
        er_buf_printf(b, "i:%lld", (long long)v->i);
        break;
    case IDB_SQL_FLOAT:
        memcpy(&bits, &v->r, 8);
        er_buf_printf(b, "r:%016llx", (unsigned long long)bits);
        break;
    case IDB_SQL_TEXT:
        er_buf_add(b, "t:'", 3);
        add_escaped(b, v->z, v->n);
        er_buf_add(b, "'", 1);
        break;
    case IDB_SQL_BLOB:
        er_buf_add(b, "b:", 2);
        for (int i = 0; i < v->n; i++)
            er_buf_printf(b, "%02x", v->zero ? 0 : (unsigned char)v->z[i]);
        break;
    default:
        er_buf_add(b, "n", 1);
    }
}

uint64_t er_fnv(uint64_t h, const char *z, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)z[i];
        h *= 0x100000001b3u;
    }
    return h;
}

/* ---- the fixture table ---- */

void er_table_init(er_table *t)
{
    memset(t, 0, sizeof *t);
}

void er_table_free(er_table *t)
{
    for (int i = 0; i < t->nrows * t->ncols; i++)
        idb_sql_value_clear(&t->rows[i]);
    free(t->rows);
    memset(t, 0, sizeof *t);
}

int er_table_add_row(er_table *t, const idb_sql_value *vals)
{
    if (t->nrows == t->caprows) {
        int cap = t->caprows ? t->caprows * 2 : 16;
        idb_sql_value *r = realloc(t->rows, sizeof *r * (size_t)cap * (size_t)t->ncols);
        if (!r)
            return -1;
        t->rows = r;
        t->caprows = cap;
    }
    idb_sql_value *row = &t->rows[t->nrows * t->ncols];
    for (int i = 0; i < t->ncols; i++) {
        idb_sql_value_init(&row[i]);
        if (idb_sql_value_copy(&row[i], &vals[i]))
            return -1;
        idb_sql_value_expand(&row[i]);
        idb_sql_store_affinity(&row[i], t->aff[i]);
        idb_sql_value_set_subtype(&row[i], 0); /* a stored value has no subtype */
        if (row[i].type != IDB_SQL_TEXT && row[i].type != IDB_SQL_BLOB) /* own the bytes */
            continue;
        idb_sql_value tmp;
        idb_sql_value_init(&tmp);
        idb_sql_value_set_blob(&tmp, row[i].z, row[i].n);
        tmp.type = row[i].type;
        idb_sql_value_move(&row[i], &tmp);
    }
    t->nrows++;
    t->env.last_insert_rowid = t->nrows;
    t->env.total_changes = t->nrows;
    return 0;
}

static int load_create(er_table *t, const idb_sql_create_table *ct, char *err, size_t errcap)
{
    if (ct->ncolumns > ER_MAX_COLS) {
        snprintf(err, errcap, "too many columns");
        return -1;
    }
    t->ncols = ct->ncolumns;
    for (int i = 0; i < ct->ncolumns; i++) {
        snprintf(t->name[i], sizeof t->name[i], "%s", ct->columns[i].name.z);
        snprintf(t->type[i], sizeof t->type[i], "%s", ct->columns[i].type);
        t->aff[i] = idb_sql_column_affinity(ct->columns[i].type);
    }
    return 0;
}

static int load_insert(er_table *t, const idb_sql_parsed *p, char *err, size_t errcap)
{
    const idb_sql_select *s = p->stmt->u.insert.select;
    idb_sql_value vals[ER_MAX_COLS];
    int rc = 0;

    if (!s || !s->is_values) {
        snprintf(err, errcap, "INSERT must use VALUES");
        return -1;
    }
    for (int r = 0; r < s->nrows && !rc; r++) {
        const idb_sql_list *row = s->rows[r];
        if (row->n != t->ncols) {
            snprintf(err, errcap, "row %d has %d values", r, row->n);
            return -1;
        }
        idb_sql_arena a;
        idb_sql_arena_init(&a);
        for (int c = 0; c < t->ncols; c++)
            idb_sql_value_init(&vals[c]);
        for (int c = 0; c < t->ncols && !rc; c++) {
            idb_sql_binder b;
            idb_sql_bx *x;
            idb_sql_eval ev = {0};
            idb_sql_binder_init(&b, &a, p->sql, NULL, NULL, 0);
            if (idb_sql_bind_expr(&b, row->items[c].expr, &x) || idb_sql_bind_finish(&b) ||
                idb_sql_eval_expr(&ev, x, &vals[c])) {
                snprintf(err, errcap, "value %d of row %d: %s", c, r,
                         b.err.msg ? b.err.msg : ev.errmsg ? ev.errmsg : "?");
                rc = -1;
            }
            idb_sql_eval_free(&ev);
        }
        if (!rc && er_table_add_row(t, vals))
            rc = -1;
        for (int c = 0; c < t->ncols; c++)
            idb_sql_value_clear(&vals[c]);
        idb_sql_arena_free(&a);
    }
    t->env.changes = s->nrows;
    return rc;
}

int er_table_load(er_table *t, const char *sql, char *err, size_t errcap)
{
    long long off = 0, len = (long long)strlen(sql);

    while (off < len) {
        idb_sql_parsed p;
        idb_sql_error e;
        int rc = idb_sql_parse(sql + off, len - off, NULL, &p, &e);
        if (rc) {
            snprintf(err, errcap, "%s", e.msg);
            idb_sql_parsed_free(&p);
            return -1;
        }
        if (!p.stmt) {
            idb_sql_parsed_free(&p);
            break;
        }
        if (p.stmt->kind == IDB_SQL_STMT_CREATE_TABLE)
            rc = load_create(t, &p.stmt->u.create_table, err, errcap);
        else if (p.stmt->kind == IDB_SQL_STMT_INSERT)
            rc = load_insert(t, &p, err, errcap);
        else
            snprintf(err, errcap, "fixture: only CREATE TABLE and INSERT"), rc = -1;
        off += (long long)p.tail;
        idb_sql_parsed_free(&p);
        if (rc)
            return -1;
    }
    return 0;
}

/* ---- the statement runner ---- */

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if ((x >= 'A' && x <= 'Z' ? x + 32 : x) != (y >= 'A' && y <= 'Z' ? y + 32 : y))
            return 0;
    }
    return *a == *b;
}

static int resolve_t(void *user, const idb_sql_expr *id, int *slot, int *aff, int *cur)
{
    const er_table *t = user;
    const char *col = id->names[id->nnames - 1].z;

    (void)cur;
    if (id->nnames >= 2 && !ieq(id->names[id->nnames - 2].z, "t"))
        return 0;
    if (id->nnames == 3 && !ieq(id->names[0].z, "main"))
        return 0;
    for (int i = 0; i < t->ncols; i++) {
        if (ieq(t->name[i], col)) {
            *slot = i;
            *aff = t->aff[i];
            return 1;
        }
    }
    return 0;
}

static void run_select(const idb_sql_parsed *p, const er_table *t, const idb_sql_value *params,
                       int nparams, er_buf *out)
{
    const idb_sql_select *s = p->stmt->u.select;
    int from_t = s->from && s->from->n == 1;
    idb_sql_arena a;
    idb_sql_binder b;
    idb_sql_bx *cols[ER_MAX_COLS];
    idb_sql_env env = {0};
    int n = s->result->n;

    if (t)
        env = t->env;
    env.now = er_clock;
    env.localtime = er_fake_zone ? er_localtime : NULL;
    env.max_length = er_max_length;
    if (n > ER_MAX_COLS || s->where || s->group_by || s->prior || s->order_by || s->limit ||
        (s->from && !from_t) || (from_t && !t)) {
        er_buf_printf(out, "error@-1: bench: unsupported statement shape");
        return;
    }
    idb_sql_arena_init(&a);
    idb_sql_binder_init(&b, &a, p->sql, from_t ? resolve_t : NULL, (void *)t, 1);
    for (int i = 0; i < n; i++) {
        if (idb_sql_bind_expr(&b, s->result->items[i].expr, &cols[i])) {
            er_buf_printf(out, "error@%d: %s", b.err.offset, b.err.msg);
            idb_sql_arena_free(&a);
            return;
        }
    }
    if (idb_sql_bind_finish(&b)) {
        er_buf_printf(out, "error@%d: %s", b.err.offset, b.err.msg);
        idb_sql_arena_free(&a);
        return;
    }
    static const idb_sql_value none[1];
    int nrows = from_t ? t->nrows : 1;
    idb_sql_eval ev = {0};
    idb_sql_value vals[ER_MAX_COLS];
    ev.params = params;
    ev.nparams = nparams;
    ev.env = &env;
    ev.ncols = from_t ? t->ncols : 0;
    er_buf_add(out, "ok", 2);

    idb_sql_agg_run run;
    int agg = b.naggs > 0;
    if (agg) {
        if (idb_sql_agg_begin(&run, &b, &env)) {
            er_buf_printf(out, " error: out of memory");
            idb_sql_arena_free(&a);
            return;
        }
        for (int r = 0; r < nrows && !ev.rc; r++) {
            ev.row = from_t ? &t->rows[r * t->ncols] : none;
            idb_sql_agg_step(&run, &b, &ev);
        }
        if (!ev.rc)
            idb_sql_agg_finish(&run, &ev);
        nrows = 1; /* one result row */
    }
    for (int r = 0; r < nrows && !ev.rc; r++) {
        if (!agg)
            ev.row = from_t ? &t->rows[r * t->ncols] : none;
        int c;
        for (c = 0; c < n; c++) {
            idb_sql_value_init(&vals[c]);
            if (idb_sql_eval_expr(&ev, cols[c], &vals[c])) {
                c++;
                break;
            }
        }
        if (!ev.rc) {
            er_buf_add(out, "[", 1);
            for (int i = 0; i < n; i++) {
                if (i)
                    er_buf_add(out, ",", 1);
                er_buf_value(out, &vals[i]);
            }
            er_buf_add(out, "]", 1);
        }
        while (c-- > 0)
            idb_sql_value_clear(&vals[c]);
    }
    if (ev.rc)
        er_buf_printf(out, " error: %s", ev.errmsg ? ev.errmsg : "?");
    if (agg)
        idb_sql_agg_free(&run);
    idb_sql_eval_free(&ev);
    idb_sql_json_cache_reset(&env);
    idb_sql_arena_free(&a);
}

void er_run_ingot(const char *sql, const er_table *t, const idb_sql_value *params, int nparams,
                  er_buf *out)
{
    idb_sql_parsed p;
    idb_sql_error e;

    er_buf_reset(out);
    if (idb_sql_parse(sql, -1, NULL, &p, &e)) {
        er_buf_printf(out, "error@%d: %s", e.offset, e.msg);
    } else if (!p.stmt || p.stmt->kind != IDB_SQL_STMT_SELECT || p.stmt->u.select->is_values) {
        er_buf_printf(out, "error@-1: bench: not a SELECT");
    } else {
        run_select(&p, t, params, nparams, out);
    }
    idb_sql_parsed_free(&p);
}

/* ---- random source and edge values ---- */

uint64_t er_next(er_rng *r)
{
    uint64_t z = (r->s += 0x9e3779b97f4a7c15u);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}

int er_below(er_rng *r, int n)
{
    return n > 0 ? (int)(er_next(r) % (uint64_t)n) : 0;
}

static const double edge_reals[] = {
    0.0, -0.0, 1.5, -2.5, 0.1, 1e308, -1e308, INFINITY, -INFINITY, 5e-324,
    2.2250738585072014e-308, 1e15 + 0.3, 9223372036854775808.0, 123456789.123, 0.5, 49.47,
    1e16, 1e17, 4503599627370496.5, -9223372036854775808.0, 1.0, 100.0,
};
static const int64_t edge_ints[] = {
    0, 1, -1, INT64_MAX, INT64_MIN, 9007199254740992LL, 9007199254740993LL, 4503599627370496LL,
    2147483647, -2147483648LL, 255, 10, 7, -7, 65, 0x10ffff,
};
static const char *const edge_texts[] = {
    "", " ", "0", "1", "-1", "1.0", "1e3", " 12 ", "12abc", "abc", "ABC", "aBc", "0x10",
    "9223372036854775807", "9223372036854775808", "-9223372036854775809", "\xff\xfe\x80",
    "\xc0\x80", "\xc3\x84", "%_%", "a%", "_b", "1.7976931348623157e309", "   ", "4.5", "+5", ".5",
    "5.", "1e", "-", "\xe2\x82\xac", "a\\b", "x'y", "[a-c]*", "*", "?",
};
static const char *const edge_blobs[] = {"", "\x00", "123", "\xff\x00", "a", "\xc3\x84"};
static const int edge_blob_len[] = {0, 1, 3, 2, 1, 2};

#define N_REALS (int)(sizeof edge_reals / sizeof edge_reals[0])
#define N_INTS (int)(sizeof edge_ints / sizeof edge_ints[0])
#define N_TEXTS (int)(sizeof edge_texts / sizeof edge_texts[0])
#define N_BLOBS (int)(sizeof edge_blobs / sizeof edge_blobs[0])
#define N_SPECIAL 4 /* NULL, text with NUL, long text, zeroblob(4) */

int er_edge_count(void)
{
    return N_SPECIAL + N_REALS + N_INTS + N_TEXTS + N_BLOBS;
}

void er_edge_value(int i, idb_sql_value *out)
{
    char longtext[301];

    if (i == 0) {
        idb_sql_value_set_null(out);
    } else if (i == 1) {
        idb_sql_value_set_text(out, "a\0b", 3);
    } else if (i == 2) {
        for (int k = 0; k < 300; k++)
            longtext[k] = "xyz0123456789"[k % 13];
        idb_sql_value_set_text(out, longtext, 300);
    } else if (i == 3) {
        idb_sql_value_set_zeroblob(out, 4);
    } else if ((i -= N_SPECIAL) < N_REALS) {
        idb_sql_value_set_real(out, edge_reals[i]);
    } else if ((i -= N_REALS) < N_INTS) {
        idb_sql_value_set_int(out, edge_ints[i]);
    } else if ((i -= N_INTS) < N_TEXTS) {
        idb_sql_value_set_text(out, edge_texts[i], (int64_t)strlen(edge_texts[i]));
    } else {
        i -= N_TEXTS;
        idb_sql_value_set_blob(out, edge_blobs[i], edge_blob_len[i]);
    }
}

void er_random_value(er_rng *r, idb_sql_value *out)
{
    static const char alphabet[] = "0123456789.e-+ xaAZ%_\\'\xc3\x84";
    char buf[24];
    int k = er_below(r, 10);

    if (k < 5) {
        er_edge_value(er_below(r, er_edge_count()), out);
    } else if (k == 5) {
        int shift = er_below(r, 64);
        int64_t mag = (int64_t)(er_next(r) >> shift);
        idb_sql_value_set_int(out, er_below(r, 2) ? mag : -mag);
    } else if (k == 6) {
        uint64_t bits = er_next(r);
        double d;
        memcpy(&d, &bits, 8);
        if (isnan(d))
            d = 0.25;
        idb_sql_value_set_real(out, d);
    } else if (k == 7) {
        idb_sql_value_set_real(out, (double)(int64_t)(er_next(r) % 2000001) / 1000.0 - 1000.0);
    } else if (k == 8) {
        int n = er_below(r, 12);
        for (int i = 0; i < n; i++)
            buf[i] = alphabet[er_below(r, (int)sizeof alphabet - 1)];
        idb_sql_value_set_text(out, buf, n);
    } else {
        int n = er_below(r, 6);
        for (int i = 0; i < n; i++)
            buf[i] = (char)er_below(r, 256);
        idb_sql_value_set_blob(out, buf, n);
    }
}
