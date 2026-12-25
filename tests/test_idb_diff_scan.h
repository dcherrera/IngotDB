/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_diff_scan.h
 * @brief The differential suite's scan checks (included by test_idb_diff.c after its model):
 *        random scans (primary key or index; full, range [lo, hi) or prefix; forward or
 *        reverse; with or without a limit) and counts, run on the store and computed on the
 *        model independently (filter, sort, reverse, cut), compared row by row.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_DIFF_SCAN_H
#define IDB_TEST_DIFF_SCAN_H

/* A row's scan tuple: the index columns then the key (index scans), or the key. */
static int scan_tuple(const mtable *t, int use_idx, const mrow *r, mval *out)
{
    int n = 0;

    if (use_idx) {
        for (int i = 0; i < t->nidx_cols; i++)
            out[n++] = r->c[t->idx_cols[i]];
    }
    for (int k = 0; k < t->nkey; k++)
        out[n++] = r->c[k];
    return n;
}

static int tuple_cmp(const mval *a, const mval *b, int n)
{
    for (int i = 0; i < n; i++) {
        int c = mcmp(&a[i], &b[i]);

        if (c)
            return c;
    }
    return 0;
}

/* A random bound of n leading tuple columns (values of those columns' types). */
static void gen_bound(const mtable *t, int use_idx, int n, idb_val *v, mval *mv)
{
    for (int i = 0; i < n; i++) {
        int col = use_idx && i < t->nidx_cols ? t->idx_cols[i]
                                              : i - (use_idx ? t->nidx_cols : 0);

        v[i] = gen_val(t, col, i < 2 ? i : 3, 0);
        if (v[i].type == IDB_INT)
            v[i].i = (int64_t)rng_below(&R.r, 5) - 1 + (t->autokey && col == 0 ? 1 : 0);
        memset(&mv[i], 0, sizeof(mv[i]));
        mval_set(&mv[i], &v[i]);
        v[i] = as_val(&mv[i]); /* the model's copy: gen_val's byte slots get reused */
    }
}

typedef struct {
    const mrow *r;
    mval tup[MAXCOLS];
    int n;
} srow;

static const mtable *SORT_T;

static int srow_cmp(const void *a, const void *b)
{
    const srow *x = a, *y = b;
    int c = tuple_cmp(x->tup, y->tup, x->n);

    (void)SORT_T;
    return c;
}

/* One random scan (and a count of the same range) on tx against model m's table ti. */
static void op_scan(idb_txn *tx, const model *m, int ti)
{
    const mtable *t = &m->t[ti];
    int use_idx = t->idx_on && rng_below(&R.r, 2), ntup = (use_idx ? t->nidx_cols : 0) + t->nkey;
    int kind = (int)rng_below(&R.r, 4); /* 0 all, 1 lo only, 2 lo + hi, 3 prefix */
    int nlo = kind ? 1 + (int)rng_below(&R.r, (uint64_t)ntup) : 0;
    int nhi = kind == 2 ? 1 + (int)rng_below(&R.r, (uint64_t)ntup) : 0;
    idb_val lo[MAXCOLS], hi[MAXCOLS], row[MAXCOLS];
    mval mlo[MAXCOLS], mhi[MAXCOLS];
    idb_range r = {.table = t->name, .index = use_idx ? t->idx_name : NULL};
    srow *rows = calloc((size_t)t->nrows + 1, sizeof(*rows));
    int n = 0, got = 0, rc;
    uint64_t cnt = 0;
    idb_iter *it = NULL;

    if (!t->exists || !rows) {
        free(rows);
        return;
    }
    gen_bound(t, use_idx, nlo, lo, mlo);
    gen_bound(t, use_idx, nhi, hi, mhi);
    r.lo = nlo ? lo : NULL;
    r.nlo = nlo;
    r.hi = nhi ? hi : NULL;
    r.nhi = nhi;
    r.flags = (kind == 3 ? IDB_RANGE_PREFIX : 0) |
              (rng_below(&R.r, 2) ? IDB_RANGE_REVERSE : 0);
    r.limit = rng_below(&R.r, 3) == 0 ? 1 + rng_below(&R.r, 4) : 0;
    /* the model: filter, sort by tuple, reverse, cut */
    for (int i = 0; i < t->nrows; i++) {
        srow *s = &rows[n];

        s->r = t->rows[i];
        s->n = scan_tuple(t, use_idx, t->rows[i], s->tup);
        if (nlo && (kind == 3 ? tuple_cmp(s->tup, mlo, nlo) != 0 : tuple_cmp(s->tup, mlo, nlo) < 0))
            continue;
        if (nhi && tuple_cmp(s->tup, mhi, nhi) >= 0)
            continue;
        n++;
    }
    SORT_T = t;
    qsort(rows, (size_t)n, sizeof(*rows), srow_cmp);
    R.scans++;
    R.idx_scans += use_idx;
    EXPECT(idb_count(tx, &r, &cnt), 0, "count");
    EXPECT(cnt, r.limit && (uint64_t)n > r.limit ? (long long)r.limit : n, "count rows");
    EXPECT(idb_scan(tx, &r, &it), 0, "scan");
    while (it && (rc = idb_iter_next(it, row, t->ncols)) == 1) {
        int want = r.flags & IDB_RANGE_REVERSE ? n - 1 - got : got;

        if (got >= n || (r.limit && (uint64_t)got >= r.limit)) {
            EXPECT(got, n, "scan extra row");
            break;
        }
        if (!row_same(t, row, rows[want].r->c, t->ncols))
            EXPECT(want, -1, "scan row");
        got++;
        R.scan_rows++;
    }
    if (it) {
        EXPECT(rc < 0 ? rc : 0, 0, "scan end");
        EXPECT(got, r.limit && (uint64_t)n > r.limit ? (long long)r.limit : n, "scan rows");
    }
    idb_iter_free(it);
    for (int i = 0; i < nlo; i++)
        mval_free(&mlo[i]);
    for (int i = 0; i < nhi; i++)
        mval_free(&mhi[i]);
    free(rows);
}

#endif /* IDB_TEST_DIFF_SCAN_H */
