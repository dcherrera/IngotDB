/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_index.c
 * @brief The text index tables (fts.h): creating them, indexing and removing rows, the sizes
 *        and totals FTS5 keeps, internal content records.
 *
 * @status Complete for Phase 19b.
 * @issues None
 * @todo None
 *
 * FTS5's index behaves as a map (term, rowid) -> positions in which a write for a rowid
 * replaces that rowid's entry for each term it writes (the newest segment wins) and a delete
 * marker removes it: so an insert puts one posting per distinct term, a delete removes the
 * postings of the terms the given values tokenize to, and terms only an older version of the
 * row had stay (FTS5's stale postings). Totals and row counts move exactly as
 * fts5_storage.c moves them, including the checks that make a bad 'delete' SQLITE_CORRUPT_VTAB.
 *
 * Posting value: for each column with positions, varint column, varint count, then the token
 * offsets as varint deltas (first one absolute).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fts/fts.h"
#include "idb_internal.h"
#include "idb_schema.h"

struct idb_fts {
    idb_txn *txn;
    const idb_fts_config *cfg;
    idb_tok *tok;
    char post[IDB_MAX_NAME + 1];
    char doc[IDB_MAX_NAME + 1];
    char stat[IDB_MAX_NAME + 1];
    char content[IDB_MAX_NAME + 1];
};

void idb_fts_table_name(const char *name, const char *suffix, char *out, size_t cap)
{
    snprintf(out, cap, "%s%s", name, suffix);
}

const idb_fts_config *idb_fts_cfg(const idb_fts *f)
{
    return f->cfg;
}

idb_txn *idb_fts_txn(const idb_fts *f)
{
    return f->txn;
}

/* ---- varints (unsigned LEB128) ---- */

typedef struct {
    unsigned char *p;
    size_t n, cap;
    int oom;
} buf;

static void put_byte(buf *b, unsigned char c)
{
    if (b->oom)
        return;
    if (b->n == b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 64;
        unsigned char *p = realloc(b->p, cap);
        if (!p) {
            b->oom = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    b->p[b->n++] = c;
}

static void put_varint(buf *b, uint64_t v)
{
    while (v >= 0x80) {
        put_byte(b, (unsigned char)(v | 0x80));
        v >>= 7;
    }
    put_byte(b, (unsigned char)v);
}

static void put_bytes(buf *b, const void *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        put_byte(b, ((const unsigned char *)p)[i]);
}

/* Read a varint at *i of a[0..n); 0, or -1 when malformed. */
static int get_varint(const unsigned char *a, size_t n, size_t *i, uint64_t *v)
{
    uint64_t x = 0;
    int shift = 0;

    while (*i < n && shift < 64) {
        unsigned char c = a[(*i)++];
        x |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80)) {
            *v = x;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

/* ---- opening and creating ---- */

int idb_fts_open(idb_txn *t, const idb_fts_config *cfg, idb_fts **out)
{
    idb_fts *f = calloc(1, sizeof *f);
    int rc;

    *out = NULL;
    if (!f)
        return IDB_ENOMEM;
    f->txn = t;
    f->cfg = cfg;
    idb_fts_table_name(cfg->name, "%post", f->post, sizeof f->post);
    idb_fts_table_name(cfg->name, "%doc", f->doc, sizeof f->doc);
    idb_fts_table_name(cfg->name, "%stat", f->stat, sizeof f->stat);
    idb_fts_table_name(cfg->name, "%content", f->content, sizeof f->content);
    rc = idb_tok_unicode61.create((const char *const *)(cfg->ntok ? cfg->tok + 1 : NULL),
                                  cfg->ntok ? cfg->ntok - 1 : 0, &f->tok);
    if (rc) {
        free(f);
        return rc == IDB_ENOMEM ? rc : IDB_ECORRUPT;
    }
    *out = f;
    return 0;
}

void idb_fts_close(idb_fts *f)
{
    if (!f)
        return;
    if (f->tok)
        idb_tok_unicode61.destroy(f->tok);
    free(f);
}

int idb_fts_tokenize(idb_fts *f, int flags, const char *text, int n, void *ctx, idb_tok_cb cb)
{
    return idb_tok_unicode61.tokenize(f->tok, ctx, flags, text ? text : "", text ? n : 0, NULL, 0, cb);
}

static int add_table(idb_schema *s, const char *name, idb_col_def *cols, int ncols, int nkey)
{
    idb_table_def def = {0};

    def.name = name;
    def.cols = cols;
    def.ncols = ncols;
    def.nkey = nkey;
    return idb_schema_add_table(s, &def);
}

int idb_fts_create_tables(idb_txn *t, const idb_fts_config *cfg)
{
    char name[IDB_MAX_NAME + 64];
    idb_col_def post[3], two[2], *many;
    idb_schema *s = NULL;
    int nc = cfg->ncol, rc;

    if (strlen(cfg->name) + 8 > IDB_MAX_NAME)
        return IDB_ESCHEMA;
    many = calloc((size_t)nc + 2, sizeof *many);
    char (*names)[16] = calloc((size_t)nc + 2, sizeof *names);
    if (!many || !names) {
        free(many);
        free(names);
        return IDB_ENOMEM;
    }
    rc = idb_txn_schema_edit(t, &s);
    if (rc) {
        free(many);
        free(names);
        return rc;
    }
    post[0] = (idb_col_def){.name = "term", .type = IDB_BLOB, .flags = IDB_COL_NOT_NULL};
    post[1] = (idb_col_def){.name = "rowid", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
    post[2] = (idb_col_def){.name = "pos", .type = IDB_BLOB};
    idb_fts_table_name(cfg->name, "%post", name, sizeof name);
    rc = add_table(s, name, post, 3, 2);
    /* %doc: rowid, n0..; %stat: id, rows, t0.. */
    many[0] = (idb_col_def){.name = "rowid", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
    for (int i = 0; i < nc; i++) {
        snprintf(names[i], sizeof names[i], "n%d", i);
        many[i + 1] = (idb_col_def){.name = names[i], .type = IDB_INT};
    }
    idb_fts_table_name(cfg->name, "%doc", name, sizeof name);
    if (rc == 0)
        rc = add_table(s, name, many, nc + 1, 1);
    many[0] = (idb_col_def){.name = "id", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
    many[1] = (idb_col_def){.name = "rows", .type = IDB_INT};
    for (int i = 0; i < nc; i++) {
        snprintf(names[i], sizeof names[i], "t%d", i);
        many[i + 2] = (idb_col_def){.name = names[i], .type = IDB_INT};
    }
    idb_fts_table_name(cfg->name, "%stat", name, sizeof name);
    if (rc == 0)
        rc = add_table(s, name, many, nc + 2, 1);
    if (rc == 0 && !cfg->external) {
        two[0] = (idb_col_def){.name = "rowid", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
        two[1] = (idb_col_def){.name = "rec", .type = IDB_BLOB};
        idb_fts_table_name(cfg->name, "%content", name, sizeof name);
        rc = add_table(s, name, two, 2, 1);
    }
    free(many);
    free(names);
    if (rc) {
        idb_schema_free(s);
        return rc;
    }
    return idb_txn_schema_set(t, s);
}

/* ---- totals and sizes ---- */

int idb_fts_totals(idb_fts *f, int64_t *nrow, int64_t *tot)
{
    int nc = f->cfg->ncol, rc;
    idb_val key = {.type = IDB_INT, .i = 0};
    idb_val *row = calloc((size_t)nc + 2, sizeof *row);

    if (!row)
        return IDB_ENOMEM;
    rc = idb_get(f->txn, f->stat, &key, row, nc + 2);
    *nrow = 0;
    for (int i = 0; i < nc; i++)
        tot[i] = 0;
    if (rc == 0) {
        *nrow = row[1].i;
        for (int i = 0; i < nc; i++)
            tot[i] = row[i + 2].i;
    }
    free(row);
    return rc == IDB_ENOTFOUND ? 0 : rc;
}

static int put_totals(idb_fts *f, int64_t nrow, const int64_t *tot)
{
    int nc = f->cfg->ncol, rc;
    idb_val *row = calloc((size_t)nc + 2, sizeof *row);

    if (!row)
        return IDB_ENOMEM;
    row[0] = (idb_val){.type = IDB_INT, .i = 0};
    row[1] = (idb_val){.type = IDB_INT, .i = nrow};
    for (int i = 0; i < nc; i++)
        row[i + 2] = (idb_val){.type = IDB_INT, .i = tot[i]};
    rc = idb_put(f->txn, f->stat, row, nc + 2);
    free(row);
    return rc;
}

int idb_fts_docsize(idb_fts *f, int64_t rowid, int *sz)
{
    int nc = f->cfg->ncol, rc;
    idb_val key = {.type = IDB_INT, .i = rowid};
    idb_val *row = calloc((size_t)nc + 1, sizeof *row);

    if (!row)
        return IDB_ENOMEM;
    rc = idb_get(f->txn, f->doc, &key, row, nc + 1);
    for (int i = 0; i < nc; i++)
        sz[i] = rc == 0 ? (int)row[i + 1].i : 0;
    free(row);
    return rc == IDB_ENOTFOUND ? IDB_ECORRUPT : rc;
}

/* ---- tokenizing a row ---- */

typedef struct {
    char *term;
    int nterm;
    int64_t *pos;
    int npos, cap;
} tterm;

typedef struct {
    tterm *t;
    int n, cap;
    int *slot;       /* open-addressing hash of t[] indexes, -1 empty */
    int nslot;
    int col;
    int sz;          /* tokens in the column so far (FTS5's szCol) */
    int with_pos;    /* collect positions (inserts) */
    int oom;
} tdoc;

static uint32_t hash(const char *p, int n)
{
    uint32_t h = 2166136261u;

    for (int i = 0; i < n; i++)
        h = (h ^ (unsigned char)p[i]) * 16777619u;
    return h;
}

static int grow_slots(tdoc *d)
{
    int ns = d->nslot ? d->nslot * 2 : 64;
    int *s = malloc(sizeof *s * (size_t)ns);

    if (!s)
        return -1;
    for (int i = 0; i < ns; i++)
        s[i] = -1;
    for (int k = 0; k < d->n; k++) {
        uint32_t h = hash(d->t[k].term, d->t[k].nterm) & (uint32_t)(ns - 1);
        while (s[h] >= 0)
            h = (h + 1) & (uint32_t)(ns - 1);
        s[h] = k;
    }
    free(d->slot);
    d->slot = s;
    d->nslot = ns;
    return 0;
}

static tterm *find_term(tdoc *d, const char *p, int n)
{
    uint32_t h;

    if (d->n * 2 >= d->nslot && grow_slots(d))
        return NULL;
    h = hash(p, n) & (uint32_t)(d->nslot - 1);
    while (d->slot[h] >= 0) {
        tterm *t = &d->t[d->slot[h]];
        if (t->nterm == n && memcmp(t->term, p, (size_t)n) == 0)
            return t;
        h = (h + 1) & (uint32_t)(d->nslot - 1);
    }
    if (d->n == d->cap) {
        int cap = d->cap ? d->cap * 2 : 32;
        tterm *nt = realloc(d->t, sizeof *nt * (size_t)cap);
        if (!nt)
            return NULL;
        d->t = nt;
        d->cap = cap;
    }
    tterm *t = &d->t[d->n];
    memset(t, 0, sizeof *t);
    t->term = malloc(n ? (size_t)n : 1);
    if (!t->term)
        return NULL;
    memcpy(t->term, p, (size_t)n);
    t->nterm = n;
    d->slot[h] = d->n++;
    return t;
}

/* fts5StorageInsertCallback: the position is szCol - 1, a colocated token keeps it. */
static int doc_token(void *ctx, int tflags, const char *token, int ntoken, int start, int end)
{
    tdoc *d = ctx;
    tterm *t;

    (void)start;
    (void)end;
    if (ntoken > IDB_FTS_MAX_TOKEN)
        ntoken = IDB_FTS_MAX_TOKEN;
    if (!(tflags & IDB_TOKEN_COLOCATED) || d->sz == 0)
        d->sz++;
    t = find_term(d, token, ntoken);
    if (!t) {
        d->oom = 1;
        return IDB_ENOMEM;
    }
    if (d->with_pos) {
        if (t->npos == t->cap) {
            int cap = t->cap ? t->cap * 2 : 4;
            int64_t *p = realloc(t->pos, sizeof *p * (size_t)cap);
            if (!p) {
                d->oom = 1;
                return IDB_ENOMEM;
            }
            t->pos = p;
            t->cap = cap;
        }
        t->pos[t->npos++] = IDB_FTS_POS(d->col, d->sz - 1);
    }
    return 0;
}

static void tdoc_free(tdoc *d)
{
    for (int i = 0; i < d->n; i++) {
        free(d->t[i].term);
        free(d->t[i].pos);
    }
    free(d->t);
    free(d->slot);
}

/* Tokenize texts into d; sz[c] = column c's token count. */
static int tokenize_row(idb_fts *f, const idb_fts_text *texts, tdoc *d, int *sz)
{
    for (int c = 0; c < f->cfg->ncol; c++) {
        int rc;
        d->col = c;
        d->sz = 0;
        rc = idb_fts_tokenize(f, IDB_TOKENIZE_DOCUMENT, texts[c].p, texts[c].n, d, doc_token);
        if (d->oom)
            return IDB_ENOMEM;
        if (rc)
            return rc;
        sz[c] = d->sz;
    }
    return 0;
}

static int cmp_term(const void *a, const void *b)
{
    const tterm *x = a, *y = b;
    int n = x->nterm < y->nterm ? x->nterm : y->nterm;
    int c = memcmp(x->term, y->term, (size_t)n);

    return c ? c : (x->nterm > y->nterm) - (x->nterm < y->nterm);
}

static void encode_pos(buf *b, const int64_t *pos, int npos)
{
    int i = 0;

    while (i < npos) {
        int col = IDB_FTS_POS_COL(pos[i]), j = i, prev = 0;
        while (j < npos && IDB_FTS_POS_COL(pos[j]) == col)
            j++;
        put_varint(b, (uint64_t)col);
        put_varint(b, (uint64_t)(j - i));
        for (; i < j; i++) {
            int off = IDB_FTS_POS_OFF(pos[i]);
            put_varint(b, (uint64_t)(off - prev));
            prev = off;
        }
    }
}

/* Decode a posting value into *pos (malloc'ed). */
static int decode_pos(const unsigned char *a, size_t n, int64_t **pos, int *npos)
{
    size_t i = 0;
    int cnt = 0, cap = 0;
    int64_t *p = NULL;

    while (i < n) {
        uint64_t col, k, d;
        int64_t off = 0;
        if (get_varint(a, n, &i, &col) || get_varint(a, n, &i, &k) || col > 0x7fffffff)
            goto bad;
        for (uint64_t j = 0; j < k; j++) {
            if (get_varint(a, n, &i, &d))
                goto bad;
            off += (int64_t)d;
            if (cnt == cap) {
                int nc = cap ? cap * 2 : 8;
                int64_t *q = realloc(p, sizeof *q * (size_t)nc);
                if (!q) {
                    free(p);
                    return IDB_ENOMEM;
                }
                p = q;
                cap = nc;
            }
            p[cnt++] = IDB_FTS_POS(col, off);
        }
    }
    *pos = p;
    *npos = cnt;
    return 0;
bad:
    free(p);
    return IDB_ECORRUPT;
}

int idb_fts_insert(idb_fts *f, int64_t rowid, const idb_fts_text *texts)
{
    int nc = f->cfg->ncol, rc;
    tdoc d = {0};
    int *sz = calloc((size_t)nc + 1, sizeof *sz);
    int64_t nrow, *tot = calloc((size_t)nc + 1, sizeof *tot);
    idb_val *row = calloc((size_t)nc + 1, sizeof *row);
    buf b = {0};

    d.with_pos = 1;
    rc = sz && tot && row ? idb_fts_totals(f, &nrow, tot) : IDB_ENOMEM;
    if (rc == 0)
        rc = tokenize_row(f, texts, &d, sz);
    if (rc == 0 && d.n)
        qsort(d.t, (size_t)d.n, sizeof *d.t, cmp_term);
    for (int i = 0; rc == 0 && i < d.n; i++) {
        idb_val v[3];
        b.n = 0;
        encode_pos(&b, d.t[i].pos, d.t[i].npos);
        if (b.oom) {
            rc = IDB_ENOMEM;
            break;
        }
        v[0] = (idb_val){.type = IDB_BLOB, .p = d.t[i].term, .len = (size_t)d.t[i].nterm};
        v[1] = (idb_val){.type = IDB_INT, .i = rowid};
        v[2] = (idb_val){.type = IDB_BLOB, .p = b.p ? (const void *)b.p : "", .len = b.n};
        rc = idb_put(f->txn, f->post, v, 3);
    }
    if (rc == 0) {
        row[0] = (idb_val){.type = IDB_INT, .i = rowid};
        for (int c = 0; c < nc; c++) {
            row[c + 1] = (idb_val){.type = IDB_INT, .i = sz[c]};
            tot[c] += sz[c];
        }
        rc = idb_put(f->txn, f->doc, row, nc + 1);
    }
    if (rc == 0)
        rc = put_totals(f, nrow + 1, tot);
    tdoc_free(&d);
    free(b.p);
    free(sz);
    free(tot);
    free(row);
    return rc;
}

int idb_fts_delete(idb_fts *f, int64_t rowid, const idb_fts_text *texts)
{
    int nc = f->cfg->ncol, rc;
    tdoc d = {0};
    int *sz = calloc((size_t)nc + 1, sizeof *sz);
    int64_t nrow, *tot = calloc((size_t)nc + 1, sizeof *tot);
    idb_val key = {.type = IDB_INT, .i = rowid};

    rc = sz && tot ? idb_fts_totals(f, &nrow, tot) : IDB_ENOMEM;
    if (rc == 0 && texts) {
        /* fts5StorageDeleteFromIndex: column by column, a total below zero stops it */
        for (int c = 0; c < nc && rc == 0; c++) {
            d.col = c;
            d.sz = 0;
            rc = idb_fts_tokenize(f, IDB_TOKENIZE_DOCUMENT, texts[c].p, texts[c].n, &d, doc_token);
            if (d.oom)
                rc = IDB_ENOMEM;
            if (rc == 0) {
                tot[c] -= d.sz;
                if (tot[c] < 0)
                    rc = IDB_ECORRUPT;
            }
        }
        if (rc == 0 && nrow < 1)
            rc = IDB_ECORRUPT;
        nrow--;
        for (int i = 0; rc == 0 && i < d.n; i++) {
            idb_val k[2];
            k[0] = (idb_val){.type = IDB_BLOB, .p = d.t[i].term, .len = (size_t)d.t[i].nterm};
            k[1] = (idb_val){.type = IDB_INT, .i = rowid};
            int r = idb_delete(f->txn, f->post, k);
            if (r < 0)
                rc = r;
        }
        if (rc == 0)
            rc = put_totals(f, nrow, tot);
    }
    if (rc == 0) {
        int r = idb_delete(f->txn, f->doc, &key);
        if (r < 0)
            rc = r;
    }
    tdoc_free(&d);
    free(sz);
    free(tot);
    return rc;
}

static int clear_table(idb_fts *f, const char *table, int nkey)
{
    idb_range r = {0};
    idb_iter *it;
    idb_val row[2];
    int rc, n;

    r.table = table;
    for (;;) {
        /* delete in batches: an iterator must not run across its own deletes */
        int64_t keys_i[256];
        unsigned char *terms[256];
        size_t lens[256];
        int cnt = 0;
        rc = idb_scan(f->txn, &r, &it);
        if (rc)
            return rc;
        while (cnt < 256 && (n = idb_iter_next(it, row, nkey)) == 1) {
            if (nkey == 2) {
                terms[cnt] = malloc(row[0].len ? row[0].len : 1);
                if (!terms[cnt]) {
                    idb_iter_free(it);
                    for (int i = 0; i < cnt; i++)
                        free(terms[i]);
                    return IDB_ENOMEM;
                }
                memcpy(terms[cnt], row[0].p, row[0].len);
                lens[cnt] = row[0].len;
                keys_i[cnt] = row[1].i;
            } else {
                keys_i[cnt] = row[0].i;
            }
            cnt++;
        }
        idb_iter_free(it);
        if (n < 0 && cnt < 256)
            return n;
        for (int i = 0; i < cnt; i++) {
            idb_val k[2];
            int d;
            if (nkey == 2) {
                k[0] = (idb_val){.type = IDB_BLOB, .p = terms[i], .len = lens[i]};
                k[1] = (idb_val){.type = IDB_INT, .i = keys_i[i]};
            } else {
                k[0] = (idb_val){.type = IDB_INT, .i = keys_i[i]};
            }
            d = idb_delete(f->txn, table, k);
            if (nkey == 2)
                free(terms[i]);
            if (d < 0) {
                for (int j = i + 1; nkey == 2 && j < cnt; j++)
                    free(terms[j]);
                return d;
            }
        }
        if (cnt < 256)
            return 0;
    }
}

int idb_fts_delete_all(idb_fts *f)
{
    int rc = clear_table(f, f->post, 2);

    if (rc == 0)
        rc = clear_table(f, f->doc, 1);
    if (rc == 0)
        rc = clear_table(f, f->stat, 1);
    if (rc == 0 && !f->cfg->external)
        rc = clear_table(f, f->content, 1);
    return rc;
}

int idb_fts_postings(idb_fts *f, idb_fts_post_cb cb, void *ctx)
{
    idb_range r = {0};
    idb_iter *it;
    idb_val row[3];
    int rc, n;

    r.table = f->post;
    rc = idb_scan(f->txn, &r, &it);
    if (rc)
        return rc;
    while ((n = idb_iter_next(it, row, 3)) == 1) {
        int64_t *pos = NULL;
        int npos = 0;
        rc = decode_pos(row[2].p, row[2].len, &pos, &npos);
        if (rc == 0)
            rc = cb(ctx, row[0].p, (int)row[0].len, row[1].i, pos, npos);
        free(pos);
        if (rc)
            break;
    }
    idb_iter_free(it);
    return rc ? rc : n < 0 ? n : 0;
}

/* Exported for fts_expr.c: the posting lists of one term, or of every term with a prefix. */
int idb_fts_scan_term(idb_fts *f, const char *term, int nterm, int prefix,
                      int (*cb)(void *ctx, int64_t rowid, const int64_t *pos, int npos), void *ctx);

int idb_fts_scan_term(idb_fts *f, const char *term, int nterm, int prefix,
                      int (*cb)(void *ctx, int64_t rowid, const int64_t *pos, int npos), void *ctx)
{
    idb_range r = {0};
    idb_iter *it;
    idb_val lo = {.type = IDB_BLOB, .p = nterm ? term : "", .len = (size_t)nterm}, hi;
    idb_val row[3];
    unsigned char *succ = NULL;
    int rc, n, nsucc = nterm;

    r.table = f->post;
    r.lo = &lo;
    r.nlo = 1;
    if (!prefix) {
        r.flags = IDB_RANGE_PREFIX;
    } else {
        /* every term starting with term[0..nterm): [term, the next string after the prefix) */
        succ = malloc(nterm ? (size_t)nterm : 1);
        if (!succ)
            return IDB_ENOMEM;
        memcpy(succ, term, (size_t)nterm);
        while (nsucc > 0 && succ[nsucc - 1] == 0xff)
            nsucc--;
        if (nsucc > 0) {
            succ[nsucc - 1]++;
            hi = (idb_val){.type = IDB_BLOB, .p = succ, .len = (size_t)nsucc};
            r.hi = &hi;
            r.nhi = 1;
        }
    }
    rc = idb_scan(f->txn, &r, &it);
    if (rc) {
        free(succ);
        return rc;
    }
    while ((n = idb_iter_next(it, row, 3)) == 1) {
        int64_t *pos = NULL;
        int npos = 0;
        if (prefix && (row[0].len < (size_t)nterm || memcmp(row[0].p, term, (size_t)nterm) != 0))
            continue;
        rc = decode_pos(row[2].p, row[2].len, &pos, &npos);
        if (rc == 0)
            rc = cb(ctx, row[1].i, pos, npos);
        free(pos);
        if (rc)
            break;
    }
    idb_iter_free(it);
    free(succ);
    return rc ? rc : n < 0 ? n : 0;
}

/* ---- internal content ---- */

int idb_fts_content_put(idb_fts *f, int64_t rowid, const idb_val *vals)
{
    buf b = {0};
    idb_val row[2];
    int rc;

    for (int c = 0; c < f->cfg->ncol; c++) {
        const idb_val *v = &vals[c];
        put_byte(&b, (unsigned char)v->type);
        if (v->type == IDB_INT) {
            uint64_t u = (uint64_t)v->i;
            for (int k = 0; k < 8; k++)
                put_byte(&b, (unsigned char)(u >> (8 * k)));
        } else if (v->type == IDB_REAL) {
            uint64_t u;
            memcpy(&u, &v->r, 8);
            for (int k = 0; k < 8; k++)
                put_byte(&b, (unsigned char)(u >> (8 * k)));
        } else if (v->type == IDB_TEXT || v->type == IDB_BLOB) {
            put_varint(&b, v->len);
            put_bytes(&b, v->p, v->len);
        }
    }
    if (b.oom) {
        free(b.p);
        return IDB_ENOMEM;
    }
    row[0] = (idb_val){.type = IDB_INT, .i = rowid};
    row[1] = (idb_val){.type = IDB_BLOB, .p = b.p ? (const void *)b.p : "", .len = b.n};
    rc = idb_put(f->txn, f->content, row, 2);
    free(b.p);
    return rc;
}

int idb_fts_content_get(idb_fts *f, int64_t rowid, idb_val *vals, void **out)
{
    idb_val key = {.type = IDB_INT, .i = rowid}, row[2];
    unsigned char *a;
    size_t i = 0, n;
    int rc = idb_get(f->txn, f->content, &key, row, 2);

    *out = NULL;
    if (rc)
        return rc;
    n = row[1].len;
    a = malloc(n ? n : 1);
    if (!a)
        return IDB_ENOMEM;
    memcpy(a, row[1].p, n);
    for (int c = 0; c < f->cfg->ncol; c++) {
        idb_val *v = &vals[c];
        memset(v, 0, sizeof *v);
        if (i >= n)
            goto bad;
        v->type = a[i++];
        if (v->type == IDB_INT || v->type == IDB_REAL) {
            uint64_t u = 0;
            if (i + 8 > n)
                goto bad;
            for (int k = 0; k < 8; k++)
                u |= (uint64_t)a[i + (size_t)k] << (8 * k);
            i += 8;
            if (v->type == IDB_INT)
                v->i = (int64_t)u;
            else
                memcpy(&v->r, &u, 8);
        } else if (v->type == IDB_TEXT || v->type == IDB_BLOB) {
            uint64_t len;
            if (get_varint(a, n, &i, &len) || len > n - i)
                goto bad;
            v->p = a + i;
            v->len = (size_t)len;
            i += (size_t)len;
        } else if (v->type != IDB_NULL) {
            goto bad;
        }
    }
    *out = a;
    return 0;
bad:
    free(a);
    return IDB_ECORRUPT;
}

int idb_fts_content_delete(idb_fts *f, int64_t rowid)
{
    idb_val key = {.type = IDB_INT, .i = rowid};
    int r = idb_delete(f->txn, f->content, &key);

    return r < 0 ? r : 0;
}

int idb_fts_content_max(idb_fts *f, int64_t *rowid)
{
    idb_range r = {0};
    idb_iter *it;
    idb_val v;
    int rc, n;

    *rowid = 0;
    r.table = f->content;
    r.flags = IDB_RANGE_REVERSE;
    r.limit = 1;
    rc = idb_scan(f->txn, &r, &it);
    if (rc)
        return rc;
    n = idb_iter_next(it, &v, 1);
    idb_iter_free(it);
    if (n < 0)
        return n;
    if (n == 1)
        *rowid = v.i;
    return 0;
}
