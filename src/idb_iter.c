/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_iter.c
 * @brief Implementation of scans (spec §9.1 "Scan"): a k-way merge over a write transaction's
 *        overlay, the view's memtable and every segment, by key range or prefix, forward or
 *        reverse, with a limit; index scans map each entry to its base row; idb_count.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Every source keeps a cursor on the newest record of its current key. A step picks the
 * smallest (reverse: largest) current key in range, feeds that key's versions to the resolver
 * in age order (overlay, memtable, segments newest first) while moving each source past it,
 * and yields the row if it exists at the snapshot. Segment bytes are copied into the
 * iterator's arena before their block is unpinned. The store's read lock is held only while
 * cursors move, never across calls or during an index scan's base-row lookups.
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "idb_row.h"
#include "sql/keyenc.h"

typedef struct {
    const idb_mem *mem; /* a memtable source, else a segment */
    idb_mem_it it;
    idb_seg_cur c;
    uint64_t vis;       /* versions with seq <= vis are visible */
} src_t;

struct idb_iter {
    idb_txn *t;
    const idb_stable *tab;
    const idb_sidx *ix;   /* NULL = the primary key */
    idb_buf lo, hi;       /* [lo, hi); hi.len == 0 = no upper bound */
    int reverse, count_only, started, done;
    uint64_t limit, n;
    src_t *src;
    int nsrc;
    idb_buf cur;          /* the key being resolved */
    idb_arena a;          /* values of the row handed back (reset per step) */
    idb_resolved res;
    idb_val *row;
    idb_buf kbuf;
};

size_t idb_key_successor(const uint8_t *p, size_t n, uint8_t *out)
{
    while (n && p[n - 1] == 0xFF)
        n--;
    if (n == 0)
        return 0;
    memcpy(out, p, n);
    out[n - 1]++;
    return n;
}

/* ---- sources ---- */

static int src_valid(const src_t *s)
{
    return s->mem ? idb_mem_rec_at(&s->it) != NULL : s->c.b != NULL;
}

static void src_rec(const src_t *s, idb_mem_rec *r)
{
    if (s->mem)
        *r = *idb_mem_rec_at(&s->it);
    else
        idb_seg_cur_rec(&s->c, r);
}

static int src_next(src_t *s)
{
    if (s->mem) {
        idb_mem_next(&s->it);
        return 0;
    }
    return idb_seg_cur_next(&s->c);
}

static int src_seek(src_t *s, const uint8_t *key, size_t klen)
{
    if (s->mem) {
        idb_mem_seek(s->mem, &s->it, key, klen, UINT64_MAX);
        return 0;
    }
    return idb_seg_cur_seek(&s->c, s->c.s, key, klen, UINT64_MAX);
}

/* The newest record of the greatest key below key (key NULL = the greatest key). */
static int src_seek_before(src_t *s, const uint8_t *key, size_t klen)
{
    idb_mem_rec r;
    int rc;

    if (s->mem) {
        idb_mem_seek_before(s->mem, &s->it, key, klen);
        return 0;
    }
    rc = key ? idb_seg_cur_seek(&s->c, s->c.s, key, klen, UINT64_MAX) : 0;
    if (rc == 0)
        rc = key && s->c.b ? idb_seg_cur_prev(&s->c) : idb_seg_cur_last(&s->c, s->c.s);
    if (rc || !s->c.b)
        return rc;
    idb_seg_cur_rec(&s->c, &r); /* the oldest record of that key: go to its newest */
    {
        uint8_t *k = malloc(r.klen);

        if (!k)
            return IDB_ENOMEM;
        memcpy(k, r.key, r.klen);
        rc = idb_seg_cur_seek(&s->c, s->c.s, k, r.klen, UINT64_MAX);
        free(k);
    }
    return rc;
}

/* ---- stepping ---- */

/* Feed key cur's versions from every source at it, moving each past it. */
static int collect(idb_iter *it)
{
    const uint8_t *key = it->cur.p;
    size_t klen = it->cur.len;
    idb_mem_rec r;
    int rc = 0;

    idb_res_reset(&it->res);
    for (int i = 0; i < it->nsrc && rc >= 0; i++) {
        src_t *s = &it->src[i];
        int at_key = 0;

        while (rc >= 0 && src_valid(s)) {
            int e;

            src_rec(s, &r);
            if (idb_key_cmp(r.key, r.klen, key, klen) != 0)
                break;
            at_key = 1;
            if (r.seq <= s->vis && !it->res.state) {
                const uint8_t *v = r.val;

                if (!s->mem && r.vlen && !(v = idb_arena_dup(&it->a, r.val, r.vlen)))
                    return IDB_ENOMEM;
                rc = idb_res_push(&it->res, r.kind, v, r.vlen, &it->a);
            }
            e = src_next(s);
            if (e)
                rc = e;
        }
        if (rc >= 0 && it->reverse && at_key) /* step back to the key before cur */
            rc = src_seek_before(s, key, klen);
    }
    return rc < 0 ? rc : idb_res_end(&it->res);
}

/* The next key in range with a visible row into it->cur. Caller holds db->rw for reading.
 * @return 1 found, 0 end, < 0 */
static int step(idb_iter *it)
{
    for (;;) {
        idb_mem_rec r, best = {0};
        int have = 0, rc;

        for (int i = 0; i < it->nsrc; i++) {
            if (!src_valid(&it->src[i]))
                continue;
            src_rec(&it->src[i], &r);
            if (!have || (it->reverse ? idb_key_cmp(r.key, r.klen, best.key, best.klen) > 0
                                      : idb_key_cmp(r.key, r.klen, best.key, best.klen) < 0)) {
                best = r;
                have = 1;
            }
        }
        if (!have)
            return 0;
        if (it->reverse ? idb_key_cmp(best.key, best.klen, it->lo.p, it->lo.len) < 0
                        : it->hi.len && idb_key_cmp(best.key, best.klen, it->hi.p,
                                                    it->hi.len) >= 0)
            return 0;
        it->cur.len = 0;
        idb_buf_put(&it->cur, best.key, best.klen);
        if (it->cur.failed)
            return IDB_ENOMEM;
        rc = collect(it);
        if (rc)
            return rc;
    }
}

static int start(idb_iter *it)
{
    int rc = 0;

    for (int i = 0; i < it->nsrc && rc == 0; i++) {
        src_t *s = &it->src[i];

        if (it->reverse)
            rc = src_seek_before(s, it->hi.len ? it->hi.p : NULL, it->hi.len);
        else
            rc = src_seek(s, it->lo.p, it->lo.len);
    }
    it->started = 1;
    return rc;
}

/* The next visible key (into it->cur), the read lock held only for the cursors. */
static int advance(idb_iter *it)
{
    idb *db = it->t->db;
    int rc = 0;

    if (it->done || (it->limit && it->n >= it->limit))
        return 0;
    idb_arena_reset(&it->a);
    pthread_rwlock_rdlock(&db->rw);
    if (!it->started)
        rc = start(it);
    if (rc == 0)
        rc = step(it);
    pthread_rwlock_unlock(&db->rw);
    if (rc <= 0) {
        it->done = 1;
        return rc;
    }
    it->n++;
    return 1;
}

/* ---- building an iterator ---- */

static void iter_free(idb_iter *it)
{
    for (int i = 0; i < it->nsrc; i++) {
        if (!it->src[i].mem)
            idb_seg_cur_close(&it->src[i].c);
    }
    free(it->src);
    idb_buf_free(&it->lo);
    idb_buf_free(&it->hi);
    idb_buf_free(&it->cur);
    idb_buf_free(&it->kbuf);
    idb_arena_free(&it->a);
    free(it);
}

/* Sources: the overlay (write transactions), the view's memtable, its segments. */
static idb_iter *iter_new(idb_txn *t)
{
    idb_iter *it = calloc(1, sizeof(*it));
    const idb_view *v = t->view;
    int n = 0;

    if (!it)
        return NULL;
    it->t = t;
    it->a.chunk_size = 16384;
    it->src = calloc((size_t)v->nsegs + 2, sizeof(*it->src));
    if (!it->src) {
        free(it);
        return NULL;
    }
    if (t->overlay)
        it->src[n++] = (src_t){.mem = t->overlay, .vis = UINT64_MAX};
    it->src[n++] = (src_t){.mem = v->mem, .vis = t->snap};
    for (int i = 0; i < v->nsegs; i++) {
        it->src[n].c.s = v->segs[i];
        it->src[n++].vis = t->snap;
    }
    it->nsrc = n;
    return it;
}

int idb_iter_any(idb_txn *t, const uint8_t *lo, size_t nlo, const uint8_t *hi, size_t nhi)
{
    idb_iter *it = iter_new(t);
    int rc;

    if (!it)
        return IDB_ENOMEM;
    idb_buf_put(&it->lo, lo, nlo);
    idb_buf_put(&it->hi, hi, nhi);
    it->limit = 1;
    rc = it->lo.failed || it->hi.failed ? IDB_ENOMEM : advance(it);
    iter_free(it);
    return rc;
}

/* The type of range column i (PK columns, or index columns then PK columns). */
static int range_col_type(const idb_stable *tab, const idb_sidx *ix, int i)
{
    if (!ix)
        return tab->cols[i].type;
    return i < ix->ncols ? tab->cols[ix->cols[i]].type : tab->cols[i - ix->ncols].type;
}

static int encode_bound(idb_iter *it, idb_buf *b, uint64_t id, const idb_val *vals, int n,
                        int maxcols)
{
    int rc = 0, mixed;

    if (n < 0 || n > maxcols || (n > 0 && !vals))
        return IDB_EARG;
    mixed = it->ix && (it->tab->flags & IDB_TABLE_SQL); /* SQL index columns take any class */
    for (int i = 0; i < n; i++) {
        int type = range_col_type(it->tab, it->ix, i);

        if (vals[i].type != IDB_NULL && type && vals[i].type != type &&
            !(mixed && i < it->ix->ncols))
            return IDB_ETYPE;
    }
    b->len = 0;
    if (!mixed)
        return idb_key_encode(b, id, vals, n);
    /* a SQL index: mixed-type index columns, then the rowid */
    idb_key_put_id(b, id);
    for (int i = 0; i < n && rc == 0; i++)
        rc = i < it->ix->ncols ? idb_sql_key_put(b, &vals[i]) : idb_key_put_val(b, &vals[i]);
    if (rc)
        return rc;
    return b->failed ? IDB_ENOMEM : b->len > IDB_KEY_MAX ? IDB_EARG : 0;
}

static int setup(idb_iter *it, const idb_range *r)
{
    uint64_t id;
    int maxcols, rc;

    if (r->reserved[0] || r->reserved[1] ||
        (r->flags & ~(uint32_t)(IDB_RANGE_REVERSE | IDB_RANGE_PREFIX)))
        return IDB_EARG;
    it->tab = idb_schema_table(it->t->schema, r->table);
    if (!it->tab)
        return IDB_ENOTFOUND;
    if (r->index) {
        for (int x = 0; x < it->tab->nidx && !it->ix; x++) {
            if (strcmp(it->tab->idx[x].name, r->index) == 0)
                it->ix = &it->tab->idx[x];
        }
        if (!it->ix)
            return IDB_ENOTFOUND;
    }
    id = it->ix ? it->ix->id : it->tab->id;
    maxcols = it->ix ? it->ix->ncols + it->tab->nkey : it->tab->nkey;
    it->reverse = (r->flags & IDB_RANGE_REVERSE) != 0;
    it->limit = r->limit;
    rc = encode_bound(it, &it->lo, id, r->lo, r->lo ? r->nlo : 0, maxcols);
    if (rc)
        return rc;
    if (r->flags & IDB_RANGE_PREFIX) {
        if (idb_buf_reserve(&it->hi, it->lo.len) != 0)
            return IDB_ENOMEM;
        it->hi.len = idb_key_successor(it->lo.p, it->lo.len, it->hi.p);
        return 0;
    }
    if (r->hi)
        return encode_bound(it, &it->hi, id, r->hi, r->nhi, maxcols);
    {   /* the end of the table or index: the successor of its id */
        idb_buf ib = {0};
        uint8_t succ[16];
        size_t n;

        idb_key_put_id(&ib, id);
        n = ib.failed ? 0 : idb_key_successor(ib.p, ib.len, succ);
        rc = ib.failed ? IDB_ENOMEM : 0;
        idb_buf_free(&ib);
        it->hi.len = 0;
        idb_buf_put(&it->hi, succ, n);
    }
    return rc ? rc : it->hi.failed ? IDB_ENOMEM : 0;
}

int idb_scan(idb_txn *t, const idb_range *r, idb_iter **out)
{
    idb_iter *it;
    int rc;

    if (out)
        *out = NULL;
    if (!t || !r || !r->table || !out)
        return IDB_EARG;
    it = iter_new(t);
    if (!it)
        return IDB_ENOMEM;
    rc = setup(it, r);
    if (rc == 0) {
        *out = it;
        return 0;
    }
    iter_free(it);
    return rc;
}

/* An index entry's base row into it->row. */
static int index_row(idb_iter *it)
{
    const idb_stable *tab = it->tab;
    const idb_sidx *ix = it->ix;
    int types[IDB_KEY_MAXCOLS], n = ix->ncols + tab->nkey, rc;
    idb_val vals[IDB_KEY_MAXCOLS];
    idb_resolved res = {0};
    uint64_t id;

    it->kbuf.len = 0;
    if (tab->flags & IDB_TABLE_SQL) { /* the entry ends with the rowid: tag 0x01 + 8 bytes */
        const uint8_t *k = it->cur.p;
        size_t kn = it->cur.len;

        if (kn < 10 || k[kn - 9] != 0x01)
            return IDB_ECORRUPT;
        idb_key_put_id(&it->kbuf, tab->id);
        idb_buf_put(&it->kbuf, k + kn - 9, 9);
        rc = it->kbuf.failed ? IDB_ENOMEM : 0;
    } else {
        for (int i = 0; i < n; i++)
            types[i] = range_col_type(tab, ix, i);
        rc = idb_key_decode(it->cur.p, it->cur.len, &id, types, vals, n, &it->a);
        if (rc)
            return rc == IDB_ENOMEM ? rc : IDB_ECORRUPT;
        rc = idb_key_encode(&it->kbuf, tab->id, vals + ix->ncols, tab->nkey);
    }
    if (rc == 0)
        rc = idb_read_point(it->t, it->kbuf.p, it->kbuf.len, &res, &it->a);
    if (rc == 0)
        rc = IDB_ECORRUPT; /* an index entry whose row is gone */
    if (rc < 0)
        return rc;
    {
        idb_blob_src bs = idb_txn_blob_src(it->t);

        return idb_read_row(tab, it->kbuf.p, it->kbuf.len, &res, it->row, &it->a, &bs);
    }
}

int idb_iter_next(idb_iter *it, idb_val *row, int ncols)
{
    idb_blob_src bs;
    int rc;

    if (!it || ncols < 0 || (ncols > 0 && !row) || ncols > it->tab->ncols)
        return IDB_EARG;
    rc = advance(it);
    if (rc <= 0 || it->count_only)
        return rc;
    bs = idb_txn_blob_src(it->t);
    it->row = idb_arena_alloc(&it->a, (size_t)it->tab->ncols * sizeof(*it->row));
    if (!it->row)
        rc = IDB_ENOMEM;
    else if (it->ix)
        rc = index_row(it);
    else
        rc = idb_read_row(it->tab, it->cur.p, it->cur.len, &it->res, it->row, &it->a, &bs);
    if (rc == 0) /* the values in blob extents */
        rc = idb_blob_load_row(&bs, it->row, ncols, &it->a);
    if (rc) {
        it->done = 1;
        return rc;
    }
    if (ncols)
        memcpy(row, it->row, (size_t)ncols * sizeof(*row));
    return 1;
}

void idb_iter_free(idb_iter *it)
{
    if (it)
        iter_free(it);
}

int idb_count(idb_txn *t, const idb_range *r, uint64_t *n)
{
    idb_iter *it;
    int rc;

    if (n)
        *n = 0;
    if (!n)
        return IDB_EARG;
    rc = idb_scan(t, r, &it);
    if (rc)
        return rc;
    it->count_only = 1;
    while ((rc = idb_iter_next(it, NULL, 0)) == 1)
        (*n)++;
    idb_iter_free(it);
    return rc;
}

int idb_txn_rows(idb_txn *t, const char *table, idb_row_cb cb, void *arg)
{
    idb_range r = {.table = table};
    idb_iter *it;
    idb_val *row;
    int rc, ncols;

    if (!t || !cb)
        return IDB_EARG;
    rc = idb_scan(t, &r, &it);
    if (rc)
        return rc;
    ncols = it->tab->ncols;
    row = malloc((size_t)ncols * sizeof(*row));
    rc = row ? 0 : IDB_ENOMEM;
    while (rc == 0 && (rc = idb_iter_next(it, row, ncols)) == 1)
        rc = cb(arg, row, ncols);
    free(row);
    idb_iter_free(it);
    return rc < 0 ? rc : 0;
}
