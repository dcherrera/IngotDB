/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_bm25.c
 * @brief bm25 (fts.h idb_fts_bm25): FTS5's fts5_aux.c bm25, the same steps in the same order.
 *
 * @status Complete for Phase 19b: bit-equal to SQLite 3.54.0 on every row the oracle compares.
 * @issues None
 * @todo None
 *
 * Per query (cached): N = the totals' row count (0 is SQLITE_CORRUPT_VTAB, as FTS5's xRowCount),
 * avgdl = total tokens / N, and per phrase IDF = ln((N - n + 0.5) / (n + 0.5)), clamped to 1e-6
 * when <= 0, where n = rows the phrase alone matches (FTS5 clones the phrase with its column
 * filter and counts). Per row: f_i = the sum of the column weights of phrase i's instances, D =
 * the row's tokens (a row without sizes is SQLITE_CORRUPT_VTAB), score = -sum_i IDF_i * f_i *
 * (k1 + 1) / (f_i + k1 * (1 - b + b * D / avgdl)), k1 = 1.2, b = 0.75. A NaN (avgdl 0) is NULL at
 * the SQL level, as sqlite3_result_double makes it.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fts/fts_expr_int.h"

/* sqlite3Fts5ExprClonePhrase + xQueryPhrase with fts5CountCb: rows matching phrase i alone. */
static int phrase_hits(idb_fts_expr *e, int i, int64_t *hits)
{
    const fx_phrase *orig = e->ph[i];
    idb_fts_expr c;
    fx_node root;
    fx_near near;
    fx_phrase ph, *pp = &ph;
    fx_term *terms = NULL;
    int rc = 0;

    *hits = 0;
    memset(&c, 0, sizeof c);
    memset(&root, 0, sizeof root);
    memset(&near, 0, sizeof near);
    memset(&ph, 0, sizeof ph);
    if (orig->nterm) {
        terms = calloc((size_t)orig->nterm, sizeof *terms);
        if (!terms)
            return IDB_ENOMEM;
        for (int t = 0; t < orig->nterm; t++) {
            terms[t].z = orig->terms[t].z;
            terms[t].n = orig->terms[t].n;
            terms[t].prefix = orig->terms[t].prefix;
            terms[t].first = orig->terms[t].first;
        }
    }
    ph.terms = terms;
    ph.nterm = orig->nterm;
    ph.node = &root;
    near.nphrase = 1;
    near.ph = &pp;
    near.colset = orig->node && orig->node->near ? orig->node->near->colset : NULL;
    root.near = &near;
    root.has_next = 1;
    root.type = orig->nterm == 1 && !orig->terms[0].first ? FX_TERM : FX_STRING;
    c.root = &root;
    c.ph = &pp;
    c.nphrase = 1;
    rc = idb_fts_expr_first(&c, e->f, 0, INT64_MIN, INT64_MAX);
    while (rc == 0 && !root.eof) {
        (*hits)++;
        rc = idb_fts_expr_next(&c);
    }
    idb_fx_release(&root);
    free(terms);
    return rc;
}

void idb_fts_bm25_cache_free(idb_fts_bm25_cache *c)
{
    free(c->idf);
    memset(c, 0, sizeof *c);
}

int idb_fts_bm25(idb_fts *f, idb_fts_expr *e, int64_t rowid, const double *w, int nw,
                 idb_fts_bm25_cache *cache, double *out)
{
    const double k1 = 1.2;
    const double b = 0.75;
    int nc = idb_fts_cfg(f)->ncol, rc;
    double score = 0.0, D = 0.0;
    int *sz;

    if (!cache->ready) {
        int64_t nrow = 0, ntok = 0, *tot = calloc((size_t)nc + 1, sizeof *tot);
        int np = idb_fts_expr_nphrase(e);
        if (!tot)
            return IDB_ENOMEM;
        cache->idf = calloc((size_t)np * 2 + 1, sizeof *cache->idf);
        if (!cache->idf) {
            free(tot);
            return IDB_ENOMEM;
        }
        cache->freq = cache->idf + np;
        cache->nphrase = np;
        rc = idb_fts_totals(f, &nrow, tot);
        if (rc == 0 && nrow <= 0)
            rc = IDB_ECORRUPT; /* sqlite3Fts5StorageRowCount */
        for (int i = 0; i < nc; i++)
            ntok += tot[i];
        free(tot);
        if (rc)
            return rc;
        cache->avgdl = (double)ntok / (double)nrow;
        for (int i = 0; i < np; i++) {
            int64_t hit = 0;
            rc = phrase_hits(e, i, &hit);
            if (rc)
                return rc;
            double idf = log(((double)(nrow - hit) + 0.5) / ((double)hit + 0.5)); /* FTS5: i64 - i64, then double */
            if (idf <= 0.0)
                idf = 1e-6;
            cache->idf[i] = idf;
        }
        cache->ready = 1;
    }
    double *freq = cache->freq;
    memset(freq, 0, sizeof *freq * (size_t)cache->nphrase);
    /* xInst: every phrase's instances in position order; only the per-phrase sums matter */
    for (int i = 0; i < cache->nphrase; i++) {
        const int64_t *pos;
        int n = idb_fts_expr_poslist(e, i, &pos);
        for (int k = 0; k < n; k++) {
            int ic = IDB_FTS_POS_COL(pos[k]);
            double wt = nw > ic ? w[ic] : 1.0;
            freq[i] += wt;
        }
    }
    sz = calloc((size_t)nc + 1, sizeof *sz);
    if (!sz)
        return IDB_ENOMEM;
    rc = idb_fts_docsize(f, rowid, sz);
    if (rc == 0) {
        int ntok = 0;
        for (int i = 0; i < nc; i++)
            ntok += sz[i];
        D = (double)ntok;
    }
    free(sz);
    if (rc)
        return rc;
    for (int i = 0; i < cache->nphrase; i++) {
        score += cache->idf[i] * ((freq[i] * (k1 + 1.0)) / (freq[i] + k1 * (1 - b + b * D / cache->avgdl)));
    }
    *out = -1.0 * score;
    return 0;
}
