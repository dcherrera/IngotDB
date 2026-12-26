#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# fts_index_redproof.sh: prove test_fts_index_oracle can fail (Phase 19b). Each line breaks one
# rule of the text index with sed, rebuilds, and requires the oracle run (seeds 1..ROUNDS) to
# FAIL; then restores the file and requires it to pass. Objects, the library and the test binary
# are deleted around every build (make 3.81 skips same-second edits). Needs the oracle
# amalgamation (the oracle fetch rule). From the repository root: make fts-query-redproof.
set -u
CFG=${CFG:-build/cc}
ROUNDS=${ROUNDS:-300}
T=$CFG/oracle/test_fts_index_oracle
bad=0

run() {
    "$T" --seed 1 --rounds "$ROUNDS" --queries 300 >/dev/null 2>&1
}

one() {
    f=$1; expr=$2
    cp "$f" "$f.redproof"
    sed "$expr" "$f.redproof" > "$f"
    if cmp -s "$f" "$f.redproof"; then
        echo "redproof: '$expr' did not change $f"; mv "$f.redproof" "$f"; bad=1; return
    fi
    rm -rf "$CFG/src/fts" "$CFG/libingotdb.a" "$T" "$T.o"
    make "$T" >/dev/null 2>&1
    if [ -x "$T" ]; then run; broken=$?; else broken=0; fi
    mv "$f.redproof" "$f"
    touch "$f"
    rm -rf "$CFG/src/fts" "$CFG/libingotdb.a" "$T" "$T.o"
    make "$T" >/dev/null 2>&1
    run; fixed=$?
    # a break must build and fail the test (a break that does not build proves nothing)
    if [ $broken -eq 0 ] || [ $fixed -ne 0 ]; then bad=1; s=FAIL; else s=ok; fi
    echo "redproof $s: broken=$broken restored=$fixed ($f: $expr)"
}

# options (fts_config.c): the tokenize= words
one src/fts/fts_config.c 's/            s->c->tok\[i\] = dup(words\[i\]);/            s->c->tok[i] = dup(i ? "1" : words[i]);/'
# postings, sizes, totals (fts_index.c)
one src/fts/fts_index.c 's/        t->pos\[t->npos++\] = IDB_FTS_POS(d->col, d->sz - 1);/        t->pos[t->npos++] = IDB_FTS_POS(d->col, d->sz);/'
one src/fts/fts_index.c 's/            int r = idb_delete(f->txn, f->post, k);/            int r = 0;/'
one src/fts/fts_index.c 's/                if (tot\[c\] < 0)/                if (tot[c] < -1)/'
one src/fts/fts_index.c 's/        rc = put_totals(f, nrow + 1, tot);/        rc = put_totals(f, nrow + 2, tot);/'
one src/fts/fts_index.c 's/        int r = idb_delete(f->txn, f->doc, \&key);/        int r = key.i < 0 ? idb_delete(f->txn, f->doc, \&key) : 0;/'
# the query language (fts_parse.c)
one src/fts/fts_parse.c 's/        p->nphrase--;$/        ;/'
one src/fts/fts_parse.c 's/        n = IDB_FTS_NEAR_DEFAULT;/        n = IDB_FTS_NEAR_DEFAULT - 1;/'
one src/fts/fts_parse.c 's/    if (n->type != FX_NOT \&\& sub->type == n->type) {/    if (0) {/'
one src/fts/fts_parse.c 's/        c.ph->terms\[c.ph->nterm - 1\].prefix = prefix;/        c.ph->terms[0].prefix = prefix;/'
one src/fts/fts_parse.c 's/        } else if (d > 0) {/        } else if (d < 0) {/'
one src/fts/fts_parse.c 's/    for (int i = 0; i < b->nphrase; i++)$/    for (int i = 0; i < 0; i++)/'
one src/fts/fts_parse.c 's/            parse_error(p, "fts5: syntax error near \\"%.\*s\\"", tok.n, tok.p);/            parse_error(p, "fts5: syntax error");/'
# evaluation (fts_expr.c)
one src/fts/fts_expr.c 's/                lo = hi - near->ph\[i\]->nterm - near->nnear;/                lo = hi - near->nnear;/'
one src/fts/fts_expr.c 's/    if (n->nomatch \&\& n != e->root)/    if (0)/'
one src/fts/fts_expr.c 's/        zero_poslist(b);/        ;/'
one src/fts/fts_expr.c 's/        if (cmp > 0 || (cmp == 0 \&\& !c->nomatch))/        if (cmp > 0)/'
one src/fts/fts_expr.c 's/    rc = cs \&\& cs->n == 0 ? 0 : idb_fts_scan_term/    rc = idb_fts_scan_term/'
one src/fts/fts_expr.c 's/        if (!first || IDB_FTS_POS_OFF(pos) == 0) {/        if (!first || IDB_FTS_POS_OFF(pos) <= 1) {/'
one src/fts/fts_expr.c 's/    it->k = desc ? nr - 1 : 0;/    it->k = 0;/'
one src/fts/fts_expr.c 's/            qsort(it->pos + start, np - start, sizeof \*it->pos, cmp_i64);/            qsort(it->pos + start, np - start - 1, sizeof *it->pos, cmp_i64);/'
# bm25 (fts_bm25.c)
one src/fts/fts_bm25.c 's/            if (idf <= 0.0)/            if (idf < 0.0)/'
one src/fts/fts_bm25.c 's/            double wt = nw > ic ? w\[ic\] : 1.0;/            double wt = nw > ic ? w[0] : 1.0;/'
one src/fts/fts_bm25.c 's/    const double b = 0.75;/    const double b = 0.7500000000000001;/'

[ $bad -eq 0 ] && echo "fts-query-redproof: every break failed the test" || echo "fts-query-redproof: FAILED"
exit $bad
