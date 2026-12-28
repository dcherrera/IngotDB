/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vtab_fts.c
 * @brief fts5 tables in SQL (fts_sql.h): CREATE VIRTUAL TABLE, their tabinfo, the content they
 *        read columns from, 'rebuild' and 'integrity-check'.
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo None
 *
 * SQLite's rules followed: the stored text is "CREATE VIRTUAL TABLE " and the statement from the
 * name token on (sqlite3VtabFinishParse); the module name is case-insensitive; external content
 * is read as FTS5's statements read it, "SELECT T.<col>... FROM <content> AS T WHERE
 * T.<content_rowid> = ?", so a missing table or column is SQLite's prepare error at first use,
 * and a missing row is "fts5: missing row N from content table 'main'.'t'" (SQLITE_CORRUPT_VTAB).
 * content_rowid must be the content table's rowid or its INTEGER PRIMARY KEY (both stores'
 * tables): any other column is refused as unsupported.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "sql/affinity.h"
#include "sql/fts_sql.h"
#include "sql/table.h"
#include "sql/tok.h"
#include "sql/vdbe.h"

__attribute__((format(printf, 4, 5))) static int fail(char *msg, size_t cap, int rc, const char *fmt, ...)
{
    va_list ap;

    if (msg && cap) {
        va_start(ap, fmt);
        vsnprintf(msg, cap, fmt, ap);
        va_end(ap);
    }
    return rc;
}

static int reserved(const char *name)
{
    static const char p[] = "sqlite_";

    for (size_t i = 0; i < sizeof p - 1; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 32);
        if (c != p[i])
            return 0;
    }
    return 1;
}

/* ---- CREATE VIRTUAL TABLE ---- */

static int install(idb_txn *t, const idb_sql_create_vtab *cv, const char *text, char *msg, size_t cap)
{
    idb_fts_config cfg;
    idb_col_def col = {.name = "rowid", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
    idb_table_def def = {0};
    idb_schema *s = NULL;
    int rc = idb_fts_config_parse(cv->name.z, cv->nargs, cv->arg_text, &cfg, msg, cap);

    if (rc)
        return rc;
    rc = idb_txn_schema_edit(t, &s);
    if (rc == 0) {
        def.name = cv->name.z;
        def.cols = &col;
        def.ncols = 1;
        def.nkey = 1;
        def.flags = IDB_TABLE_SQL;
        rc = idb_schema_add_table(s, &def);
        if (rc == 0)
            rc = idb_schema_set_sql(s, cv->name.z, NULL, text, strlen(text));
        if (rc == 0)
            rc = idb_txn_schema_set(t, s);
        else
            idb_schema_free(s);
    }
    if (rc == 0)
        rc = idb_fts_create_tables(t, &cfg);
    if (rc == IDB_ESCHEMA)
        rc = fail(msg, cap, IDB_ESCHEMA, "unsupported: an fts5 table name this long");
    idb_fts_config_free(&cfg);
    return rc;
}

int idb_sql_vtab_create(idb_txn *t, const char *sql, char *msg, size_t cap)
{
    idb_sql_parsed p = {0};
    idb_sql_error e = {0};
    const idb_sql_create_vtab *cv;
    char *text = NULL;
    size_t mark;
    int rc;

    if (msg && cap)
        msg[0] = '\0';
    if (!t || !sql)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    rc = idb_sql_parse(sql, -1, NULL, &p, &e);
    if (rc != IDB_SQL_OK) {
        rc = fail(msg, cap, rc == IDB_SQL_NOMEM ? IDB_ENOMEM : IDB_EARG, "%s", e.msg ? e.msg : "");
        goto out;
    }
    if (!p.stmt || p.stmt->kind != IDB_SQL_STMT_CREATE_VTAB) {
        rc = fail(msg, cap, IDB_EARG, "not a CREATE VIRTUAL TABLE statement");
        goto out;
    }
    cv = &p.stmt->u.create_vtab;
    if (cv->schema.z && !idb_sql_ieq(cv->schema.z, "main")) {
        rc = fail(msg, cap, IDB_ESCHEMA, "unsupported: attached databases");
        goto out;
    }
    if (idb_sql_table_name(t, cv->name.z)) {
        rc = cv->if_not_exists ? 0 : fail(msg, cap, IDB_EEXIST, "table %s already exists", cv->name.z);
        goto out;
    }
    if (reserved(cv->name.z)) {
        rc = fail(msg, cap, IDB_ESCHEMA, "object name reserved for internal use: %s", cv->name.z);
        goto out;
    }
    if (!idb_sql_ieq(cv->module.z, "fts5")) {
        rc = fail(msg, cap, IDB_EARG, "no such module: %s", cv->module.z);
        goto out;
    }
    text = idb_sql_stored_text(p.sql, p.stmt->text, TK_TABLE, "CREATE VIRTUAL TABLE ");
    if (!text) {
        rc = IDB_ENOMEM;
        goto out;
    }
    mark = idb_undo_call_begin(t);
    rc = idb_undo_call_end(t, mark, install(t, cv, text, msg, cap));
out:
    free(text);
    idb_sql_parsed_free(&p);
    return rc;
}

/* ---- tabinfo ---- */

static char *adup(idb_sql_arena *a, const char *s)
{
    return idb_sql_arena_strndup(a, s ? s : "", strlen(s ? s : ""));
}

int idb_sql_fts_tabinfo(idb_sql_arena *a, const idb_sql_parsed *p, const char *name, idb_sql_tabinfo *out)
{
    const idb_sql_create_vtab *cv = &p->stmt->u.create_vtab;
    idb_fts_config c;
    idb_fts_config *k = idb_sql_arena_alloc(a, sizeof *k);
    int rc;

    if (!k)
        return IDB_ENOMEM;
    if (!idb_sql_ieq(cv->module.z, "fts5"))
        return IDB_ECORRUPT;
    rc = idb_fts_config_parse(name, cv->nargs, cv->arg_text, &c, NULL, 0);
    if (rc)
        return rc == IDB_ENOMEM ? rc : IDB_ECORRUPT;
    memset(k, 0, sizeof *k);
    k->name = adup(a, name);
    k->ncol = c.ncol;
    k->cols = idb_sql_arena_alloc(a, sizeof *k->cols * (size_t)(c.ncol + 1));
    k->external = c.external;
    k->content = c.content ? adup(a, c.content) : NULL;
    k->content_rowid = adup(a, c.content_rowid);
    k->ntok = c.ntok;
    k->tok = idb_sql_arena_alloc(a, sizeof *k->tok * (size_t)(c.ntok + 1));
    out->name = k->name;
    out->ncols = c.ncol;
    out->ipk = -1;
    out->cols = idb_sql_arena_alloc(a, sizeof *out->cols * (size_t)(c.ncol + 2));
    if (!k->name || !k->cols || !k->content_rowid || !k->tok || !out->cols) {
        idb_fts_config_free(&c);
        return IDB_ENOMEM;
    }
    for (int i = 0; i < c.ntok; i++)
        k->tok[i] = adup(a, c.tok[i]);
    for (int j = 0; j < c.ncol + 2; j++) { /* declared, then f and rank (HIDDEN, no type) */
        idb_sql_colinfo *ci = &out->cols[j];
        memset(ci, 0, sizeof *ci);
        if (j < c.ncol)
            k->cols[j] = adup(a, c.cols[j]);
        ci->name = j < c.ncol ? k->cols[j] : j == c.ncol ? k->name : "rank";
        ci->type = "";
        ci->aff = idb_sql_column_affinity("");
    }
    idb_fts_config_free(&c);
    out->fts = k;
    return 0;
}

/* ---- content ---- */

struct idb_fts_src {
    idb_txn *txn;
    idb_fts *f;
    const idb_fts_config *cfg;
    char content[IDB_MAX_NAME + 1]; /* internal: f%content; external: the content table */
    int ncols;                      /* external: storage columns of the content table */
    int *map;                       /* external: fts column -> storage column (0 = the rowid) */
};

int idb_fts_src_open(idb_txn *t, idb_fts *f, idb_fts_src **out, char *msg, size_t cap)
{
    const idb_fts_config *cfg = idb_fts_cfg(f);
    idb_fts_src *s = calloc(1, sizeof *s);
    idb_sql_arena a;
    idb_sql_tabinfo ti;
    int rc = 0, j;

    *out = NULL;
    if (!s)
        return IDB_ENOMEM;
    s->txn = t;
    s->f = f;
    s->cfg = cfg;
    if (!cfg->external) {
        idb_fts_table_name(cfg->name, "%content", s->content, sizeof s->content);
        *out = s;
        return 0;
    }
    idb_sql_arena_init(&a);
    memset(&ti, 0, sizeof ti);
    rc = idb_sql_tabinfo_load(t, &a, cfg->content, &ti);
    if (rc == IDB_ENOTFOUND || rc == IDB_EARG || (rc == 0 && ti.fts)) {
        rc = fail(msg, cap, IDB_EARG, "no such table: main.%s", cfg->content);
        goto out;
    }
    if (rc)
        goto out;
    snprintf(s->content, sizeof s->content, "%s", ti.name);
    s->ncols = ti.ncols + 1;
    s->map = calloc((size_t)cfg->ncol + 1, sizeof *s->map);
    if (!s->map) {
        rc = IDB_ENOMEM;
        goto out;
    }
    j = idb_sql_tabinfo_column(&ti, cfg->content_rowid);
    if (j == -2) {
        rc = fail(msg, cap, IDB_EARG, "no such column: T.%s", cfg->content_rowid);
        goto out;
    }
    if (j >= 0 && j != ti.ipk) {
        rc = fail(msg, cap, IDB_ENOTIMPL, "unsupported: fts5 content_rowid that is not the rowid of %s", cfg->content);
        goto out;
    }
    for (int c = 0; c < cfg->ncol; c++) {
        j = idb_sql_tabinfo_column(&ti, cfg->cols[c]);
        if (j == -2) {
            rc = fail(msg, cap, IDB_EARG, "no such column: T.%s", cfg->cols[c]);
            goto out;
        }
        s->map[c] = j < 0 || j == ti.ipk ? 0 : j + 1;
    }
out:
    idb_sql_tabinfo_free(&ti);
    idb_sql_arena_free(&a);
    if (rc) {
        idb_fts_src_close(s);
        return rc;
    }
    *out = s;
    return 0;
}

void idb_fts_src_close(idb_fts_src *s)
{
    if (!s)
        return;
    free(s->map);
    free(s);
}

/* The values of an external row r (storage values) into vals. */
static int ext_values(idb_fts_src *s, const idb_val *r, idb_sql_value *vals)
{
    for (int c = 0; c < s->cfg->ncol; c++) {
        idb_sql_value_clear(&vals[c]);
        if (idb_vc_from_val(&r[s->map[c]], &vals[c]))
            return IDB_ENOMEM;
    }
    return 0;
}

static int int_values(const idb_val *in, int n, idb_sql_value *vals)
{
    for (int c = 0; c < n; c++) {
        idb_sql_value_clear(&vals[c]);
        if (idb_vc_from_val(&in[c], &vals[c]))
            return IDB_ENOMEM;
    }
    return 0;
}

int idb_fts_src_row(idb_fts_src *s, int64_t rowid, idb_sql_value *vals)
{
    int rc;

    if (!s->cfg->external) {
        idb_val v[IDB_FTS_MAX_COLS];
        void *buf;
        rc = idb_fts_content_get(s->f, rowid, v, &buf);
        if (rc)
            return rc;
        rc = int_values(v, s->cfg->ncol, vals);
        free(buf);
        return rc;
    }
    idb_val key = {.type = IDB_INT, .i = rowid};
    idb_val *r = calloc((size_t)s->ncols + 1, sizeof *r);
    if (!r)
        return IDB_ENOMEM;
    rc = idb_get(s->txn, s->content, &key, r, s->ncols);
    if (rc == 0)
        rc = ext_values(s, r, vals);
    free(r);
    return rc;
}

int idb_fts_src_scan(idb_fts_src *s, int64_t lo, int64_t hi, int desc, idb_fts_src_cb cb, void *ctx)
{
    int n = s->cfg->external ? s->ncols : 2, rc, more;
    idb_val vlo = {.type = IDB_INT, .i = lo}, vhi = {.type = IDB_INT, .i = hi == INT64_MAX ? hi : hi + 1};
    idb_range r = {0};
    idb_iter *it;
    idb_val *row = calloc((size_t)n + 1, sizeof *row);
    idb_sql_value *vals = calloc((size_t)s->cfg->ncol + 1, sizeof *vals);

    if (!row || !vals) {
        free(row);
        free(vals);
        return IDB_ENOMEM;
    }
    if (lo > hi) {
        free(row);
        free(vals);
        return 0;
    }
    r.table = s->content;
    r.lo = lo == INT64_MIN ? NULL : &vlo;
    r.nlo = r.lo ? 1 : 0;
    r.hi = hi == INT64_MAX ? NULL : &vhi;
    r.nhi = r.hi ? 1 : 0;
    r.flags = desc ? IDB_RANGE_REVERSE : 0;
    rc = idb_scan(s->txn, &r, &it);
    while (rc == 0 && (more = idb_iter_next(it, row, n)) == 1) {
        int64_t id = row[0].i;
        if (s->cfg->external) {
            rc = ext_values(s, row, vals);
        } else {
            idb_val v[IDB_FTS_MAX_COLS];
            void *buf;
            rc = idb_fts_content_get(s->f, id, v, &buf);
            if (rc == 0) {
                rc = int_values(v, s->cfg->ncol, vals);
                free(buf);
            }
        }
        if (rc == 0)
            rc = cb(ctx, id, vals);
    }
    if (rc == 0 && more < 0)
        rc = more;
    if (it)
        idb_iter_free(it);
    for (int c = 0; c < s->cfg->ncol; c++)
        idb_sql_value_clear(&vals[c]);
    free(vals);
    free(row);
    return rc;
}

int idb_fts_value_text(const idb_sql_value *v, idb_sql_value *tmp, idb_fts_text *out)
{
    int rc = 0;
    const char *z;

    idb_sql_value_clear(tmp);
    out->p = NULL;
    out->n = 0;
    if (v->type == IDB_SQL_NULL)
        return 0;
    if (idb_sql_value_copy(tmp, v))
        return IDB_ENOMEM;
    z = idb_sql_value_text(tmp, &rc);
    if (rc)
        return IDB_ENOMEM;
    out->p = z;
    out->n = idb_sql_value_bytes(tmp);
    return 0;
}

/* ---- rebuild and integrity-check ---- */

typedef struct {
    idb_fts *f;
    int ncol;
    idb_sql_value *tmp;
    idb_fts_text *texts;
} reindex;

static int reindex_row(void *ctx, int64_t rowid, idb_sql_value *vals)
{
    reindex *x = ctx;

    for (int c = 0; c < x->ncol; c++) {
        if (idb_fts_value_text(&vals[c], &x->tmp[c], &x->texts[c]))
            return IDB_ENOMEM;
    }
    return idb_fts_insert(x->f, rowid, x->texts);
}

static int each_row(idb_txn *t, idb_fts *f, idb_fts_src_cb cb, void *ctx, char *msg, size_t cap)
{
    idb_fts_src *s;
    int rc = idb_fts_src_open(t, f, &s, msg, cap);

    if (rc)
        return rc;
    rc = idb_fts_src_scan(s, INT64_MIN, INT64_MAX, 0, cb, ctx);
    idb_fts_src_close(s);
    return rc;
}

static int texts_new(reindex *x, idb_fts *f)
{
    x->f = f;
    x->ncol = idb_fts_cfg(f)->ncol;
    x->tmp = calloc((size_t)x->ncol + 1, sizeof *x->tmp);
    x->texts = calloc((size_t)x->ncol + 1, sizeof *x->texts);
    return x->tmp && x->texts ? 0 : IDB_ENOMEM;
}

static void texts_free(reindex *x)
{
    for (int c = 0; x->tmp && c < x->ncol; c++)
        idb_sql_value_clear(&x->tmp[c]);
    free(x->tmp);
    free(x->texts);
}

int idb_fts_rebuild(idb_txn *t, idb_fts *f, char *msg, size_t cap)
{
    reindex x;
    int rc = texts_new(&x, f);

    if (rc == 0)
        rc = idb_fts_delete_all(f);
    if (rc == 0)
        rc = each_row(t, f, reindex_row, &x, msg, cap);
    texts_free(&x);
    return rc;
}

/* integrity-check: the index the content gives, compared with the stored one */
typedef struct {
    reindex rx;
    char *buf;      /* (term, rowid, positions) records, then sorted */
    size_t n, cap;
    int64_t rows;
    int64_t *tot;
    int bad;
} icheck;

typedef struct {
    icheck *ic;
    int64_t rowid;
    int col, sz;
} icol;

static int put_rec(icheck *ic, const char *term, int nterm, int64_t rowid, int64_t pos)
{
    size_t need = sizeof(int) + (size_t)nterm + 2 * sizeof(int64_t);

    if (ic->n + need > ic->cap) {
        size_t cap = ic->cap ? ic->cap * 2 : 4096;
        while (cap < ic->n + need)
            cap *= 2;
        char *b = realloc(ic->buf, cap);
        if (!b)
            return IDB_ENOMEM;
        ic->buf = b;
        ic->cap = cap;
    }
    memcpy(ic->buf + ic->n, &nterm, sizeof nterm);
    memcpy(ic->buf + ic->n + sizeof nterm, term, (size_t)nterm);
    memcpy(ic->buf + ic->n + sizeof nterm + (size_t)nterm, &rowid, sizeof rowid);
    memcpy(ic->buf + ic->n + sizeof nterm + (size_t)nterm + sizeof rowid, &pos, sizeof pos);
    ic->n += need;
    return 0;
}

static int icheck_token(void *ctx, int tflags, const char *token, int ntoken, int start, int end)
{
    icol *c = ctx;

    (void)start;
    (void)end;
    if (ntoken > IDB_FTS_MAX_TOKEN)
        ntoken = IDB_FTS_MAX_TOKEN;
    if (!(tflags & IDB_TOKEN_COLOCATED) || c->sz == 0)
        c->sz++;
    return put_rec(c->ic, token, ntoken, c->rowid, IDB_FTS_POS(c->col, c->sz - 1));
}

static int icheck_row(void *ctx, int64_t rowid, idb_sql_value *vals)
{
    icheck *ic = ctx;
    int ncol = ic->rx.ncol, rc;
    int sz[IDB_FTS_MAX_COLS];

    rc = idb_fts_docsize(ic->rx.f, rowid, sz);
    if (rc)
        return rc;
    for (int c = 0; c < ncol; c++) {
        icol k = {ic, rowid, c, 0};
        if (idb_fts_value_text(&vals[c], &ic->rx.tmp[c], &ic->rx.texts[c]))
            return IDB_ENOMEM;
        rc = idb_fts_tokenize(ic->rx.f, IDB_TOKENIZE_DOCUMENT, ic->rx.texts[c].p, ic->rx.texts[c].n, &k,
                              icheck_token);
        if (rc)
            return rc;
        if (k.sz != sz[c])
            return IDB_ECORRUPT;
        ic->tot[c] += k.sz;
    }
    ic->rows++;
    return 0;
}

static int stored_rec(void *ctx, const char *term, int nterm, int64_t rowid, const int64_t *pos, int npos)
{
    icheck *ic = ctx;

    for (int i = 0; i < npos; i++) {
        if (put_rec(ic, term, nterm, rowid, pos[i]))
            return IDB_ENOMEM;
    }
    return 0;
}

/* Records of b[0..n): offsets of each, for sorting. */
static size_t *rec_index(const char *b, size_t n, size_t *count)
{
    size_t k = 0, cap = 64, *off = malloc(sizeof *off * cap);

    for (size_t i = 0; off && i < n;) {
        int nt;
        if (k == cap) {
            size_t *o = realloc(off, sizeof *o * (cap *= 2));
            if (!o) {
                free(off);
                return NULL;
            }
            off = o;
        }
        off[k++] = i;
        memcpy(&nt, b + i, sizeof nt);
        i += sizeof nt + (size_t)nt + 2 * sizeof(int64_t);
    }
    *count = k;
    return off;
}

static int cmp_rec(const char *base, size_t ia, size_t ib)
{
    const char *a = base + ia, *b = base + ib;
    int na, nb;
    int64_t x, y;

    memcpy(&na, a, sizeof na);
    memcpy(&nb, b, sizeof nb);
    int c = memcmp(a + sizeof na, b + sizeof nb, (size_t)(na < nb ? na : nb));
    if (c || na != nb)
        return c ? c : na < nb ? -1 : 1;
    for (int k = 0; k < 2; k++) {
        memcpy(&x, a + sizeof na + (size_t)na + (size_t)k * 8, 8);
        memcpy(&y, b + sizeof nb + (size_t)nb + (size_t)k * 8, 8);
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

/* Merge sort of record offsets (no global comparator state). */
static void sort_recs(const char *base, size_t *o, size_t *tmp, size_t n)
{
    size_t m = n / 2, i = 0, j = m, k = 0;

    if (n < 2)
        return;
    sort_recs(base, o, tmp, m);
    sort_recs(base, o + m, tmp, n - m);
    while (i < m && j < n)
        tmp[k++] = cmp_rec(base, o[i], o[j]) <= 0 ? o[i++] : o[j++];
    while (i < m)
        tmp[k++] = o[i++];
    while (j < n)
        tmp[k++] = o[j++];
    memcpy(o, tmp, sizeof *o * n);
}

static int same_recs(icheck *a, icheck *b)
{
    size_t na, nb, *oa, *ob;
    int same;

    if (a->n != b->n)
        return 0;
    oa = rec_index(a->buf, a->n, &na);
    ob = rec_index(b->buf, b->n, &nb);
    size_t *tmp = malloc(sizeof *tmp * (na + 1));
    same = oa && ob && tmp && na == nb;
    if (same) {
        sort_recs(a->buf, oa, tmp, na);
        sort_recs(b->buf, ob, tmp, nb);
        for (size_t i = 0; same && i < na; i++) {
            const char *x = a->buf + oa[i], *y = b->buf + ob[i];
            int nx;
            memcpy(&nx, x, sizeof nx);
            same = memcmp(x, y, sizeof nx + (size_t)nx + 16) == 0;
        }
    }
    free(tmp);
    free(oa);
    free(ob);
    return same;
}

int idb_fts_integrity(idb_txn *t, idb_fts *f, int64_t arg, char *msg, size_t cap)
{
    const idb_fts_config *cfg = idb_fts_cfg(f);
    icheck want, have;
    int64_t nrow, tot[IDB_FTS_MAX_COLS], ctot[IDB_FTS_MAX_COLS] = {0};
    char doc[IDB_MAX_NAME + 64];
    idb_range r = {0};
    uint64_t ndoc = 0;
    int rc;

    if (cfg->external && arg == 0)
        return 0; /* FTS5 compares nothing for external content without an argument */
    memset(&want, 0, sizeof want);
    memset(&have, 0, sizeof have);
    want.tot = ctot;
    rc = texts_new(&want.rx, f);
    if (rc == 0)
        rc = each_row(t, f, icheck_row, &want, msg, cap);
    if (rc == 0)
        rc = idb_fts_totals(f, &nrow, tot);
    for (int c = 0; rc == 0 && c < cfg->ncol; c++) {
        if (tot[c] != ctot[c])
            rc = IDB_ECORRUPT;
    }
    if (rc == 0 && !cfg->external && want.rows != nrow)
        rc = IDB_ECORRUPT;
    if (rc == 0) {
        idb_fts_table_name(cfg->name, "%doc", doc, sizeof doc);
        r.table = doc;
        rc = idb_count(t, &r, &ndoc);
        if (rc == 0 && (int64_t)ndoc != nrow)
            rc = IDB_ECORRUPT;
    }
    if (rc == 0)
        rc = idb_fts_postings(f, stored_rec, &have);
    if (rc == 0 && !same_recs(&want, &have))
        rc = fail(msg, cap, IDB_ECORRUPT, "fts5: checksum mismatch for table \"%s\"", cfg->name);
    texts_free(&want.rx);
    free(want.buf);
    free(have.buf);
    return rc;
}
