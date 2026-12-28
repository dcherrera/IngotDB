/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_check.c
 * @brief Implementation of idb_check: open the store read-only (which checks CURRENT, the
 *        manifest, every named segment's size and hash, directory, dictionary and blob shard,
 *        and replays the logs), then check every row block, the level rules, and with
 *        IDB_CHECK_DEEP every row of every table, every index entry both ways, every blob
 *        extent's bytes, and that each blob shard's live bytes in the manifest are exactly
 *        what the segments name.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * The report is plain lines ("store: ...", "segments: ...", ..., "result: ok" or "result:
 * <IDB_E name>: <what failed>"). The return value is 0 or the first failure's code.
 */
#include "idb_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_file.h"
#include "idb_key.h"
#include "idb_row.h"
#include "sql/keyenc.h"

typedef struct {
    char *p;
    size_t cap, len;
    int rc;
} report_t;

static void say(report_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void say(report_t *r, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (!r->p || r->cap == 0 || r->len + 1 >= r->cap)
        return;
    va_start(ap, fmt);
    n = vsnprintf(r->p + r->len, r->cap - r->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        r->len = r->len + (size_t)n < r->cap ? r->len + (size_t)n : r->cap - 1;
}

static int fail(report_t *r, int rc, const char *what)
{
    if (r->rc == 0) {
        r->rc = rc;
        say(r, "result: %s: %s\n", idb_error_name(rc), what);
    }
    return rc;
}

/* ---- segments ---- */

typedef struct {
    uint64_t shard;
    uint64_t live; /* distinct extents named by segment versions */
} shard_sum;

typedef struct {
    idb *db;
    idb_xset seen;
    shard_sum *sums;
    int nsums;
    uint64_t extents, bytes;
    int deep;
    idb_arena a;
} blob_walk;

static int sum_add(blob_walk *w, const idb_extent *e)
{
    for (int i = 0; i < w->nsums; i++) {
        if (w->sums[i].shard == e->shard) {
            w->sums[i].live += e->stored;
            return 0;
        }
    }
    {
        shard_sum *s = realloc(w->sums, (size_t)(w->nsums + 1) * sizeof(*s));

        if (!s)
            return IDB_ENOMEM;
        w->sums = s;
        w->sums[w->nsums++] = (shard_sum){e->shard, e->stored};
    }
    return 0;
}

static int extent_cb(void *arg, const idb_extent *e)
{
    blob_walk *w = arg;
    idb_blobshard *s;
    int rc = 0;

    if (w->seen.n == w->seen.cap) { /* every ref, deduplicated at the end */
        int cap = w->seen.cap ? w->seen.cap * 2 : 64;
        idb_extent *v = realloc(w->seen.v, (size_t)cap * sizeof(*v));

        if (!v)
            return IDB_ENOMEM;
        w->seen.v = v;
        w->seen.cap = cap;
    }
    w->seen.v[w->seen.n++] = *e;
    s = idb_view_blob(w->db->view, e->shard);
    if (rc == 0 && !s)
        rc = IDB_ECORRUPT; /* a ref to no shard */
    if (rc == 0 && w->deep) {
        void *dst;

        idb_arena_reset(&w->a);
        dst = idb_arena_alloc(&w->a, (size_t)e->len);
        rc = dst ? idb_blobshard_read(s, e, dst) : IDB_ENOMEM;
    }
    w->extents++;
    w->bytes += e->len;
    return rc;
}

/* Every row block of every segment decodes and checks; with deep, every extent ref is read and
 * collected for the live-byte check. */
static int check_segments(idb *db, int deep, blob_walk *w, report_t *r, uint64_t *nblocks)
{
    const idb_view *v = db->view;
    int rc = 0;

    for (int i = 0; i < v->nsegs && rc == 0; i++) {
        idb_seg *s = v->segs[i];

        for (uint32_t b = 0; b < s->nblocks && rc == 0; b++) {
            idb_cblock *blk;

            rc = idb_seg_block(s, b, &blk);
            if (rc)
                break;
            (*nblocks)++;
            for (uint32_t k = 0; deep && k < idb_seg_block_nrec(blk) && rc == 0; k++) {
                idb_mem_rec rec;

                idb_seg_block_rec(blk, k, &rec);
                if (rec.kind == IDB_VK_PUT)
                    rc = idb_row_extents(rec.val, rec.vlen, extent_cb, w);
            }
            idb_cache_release(s->cache, blk);
        }
        if (rc)
            fail(r, rc, "a segment block or a blob extent it names");
    }
    return rc;
}

static int by_ref(const void *a, const void *b)
{
    const idb_extent *x = a, *y = b;

    if (x->shard != y->shard)
        return x->shard < y->shard ? -1 : 1;
    return x->first < y->first ? -1 : x->first > y->first;
}

/* live bytes in the manifest == the extents segment versions name (distinct per shard: the
 * versions of one key may share a ref, as an update keeps it). */
static int check_live(idb *db, blob_walk *w, report_t *r)
{
    const idb_manifest *m = &db->man;

    if (w->seen.n) /* qsort wants a pointer even for nothing */
        qsort(w->seen.v, (size_t)w->seen.n, sizeof(*w->seen.v), by_ref);
    for (int i = 0; i < w->seen.n; i++) {
        int rc;

        if (i > 0 && by_ref(&w->seen.v[i - 1], &w->seen.v[i]) == 0)
            continue;
        rc = sum_add(w, &w->seen.v[i]);
        if (rc)
            return fail(r, rc, "memory");
    }

    for (int i = 0; i < w->nsums; i++) {
        int named = 0;

        for (int j = 0; j < m->nblobs && !named; j++)
            named = m->blobs[j].number == w->sums[i].shard;
        if (!named)
            return fail(r, IDB_ECORRUPT, "a segment names a blob shard the manifest does not");
    }
    for (int j = 0; j < m->nblobs; j++) {
        uint64_t want = 0;

        for (int i = 0; i < w->nsums; i++) {
            if (w->sums[i].shard == m->blobs[j].number)
                want = w->sums[i].live;
        }
        if (want != m->blobs[j].live) {
            say(r, "blob shard %llx: manifest live %llu, segments name %llu\n",
                (unsigned long long)m->blobs[j].number, (unsigned long long)m->blobs[j].live,
                (unsigned long long)want);
            return fail(r, IDB_ECORRUPT, "a blob shard's live bytes");
        }
    }
    return 0;
}

/* ---- tables and indexes ---- */

typedef struct {
    idb_txn *t;
    const idb_stable *tab;
    uint64_t rows;
} rows_arg;

/* A row read whole (extents loaded by the scan); its index entries must exist. */
static int row_cb(void *arg, const idb_val *row, int ncols)
{
    rows_arg *a = arg;
    idb_buf k = {0};
    int rc = 0, sql = (a->tab->flags & IDB_TABLE_SQL) != 0;

    (void)ncols;
    a->rows++;
    for (int x = 0; x < a->tab->nidx && rc == 0; x++) {
        const idb_sidx *ix = &a->tab->idx[x];
        idb_resolved res;
        idb_arena ar = {.chunk_size = 4096};

        k.len = 0;
        idb_key_put_id(&k, ix->id);
        for (int c = 0; c < ix->ncols && rc == 0; c++) /* as idb_index.c writes it */
            rc = sql ? idb_sql_key_put(&k, &row[ix->cols[c]]) : idb_key_put_val(&k, &row[ix->cols[c]]);
        for (int c = 0; c < a->tab->nkey && rc == 0; c++)
            rc = idb_key_put_val(&k, &row[c]);
        if (rc == 0)
            rc = k.failed ? IDB_ENOMEM : idb_read_point(a->t, k.p, k.len, &res, &ar);
        rc = rc == 1 ? 0 : rc == 0 ? IDB_ECORRUPT : rc; /* a row without its entry */
        idb_arena_free(&ar);
    }
    idb_buf_free(&k);
    return rc;
}

static int check_tables(idb *db, report_t *r)
{
    idb_txn *t;
    int rc = idb_begin(db, IDB_READ, &t);

    if (rc)
        return fail(r, rc, "a read transaction");
    for (int i = 0; i < t->schema->ntables && rc == 0; i++) {
        const idb_stable *tab = &t->schema->tables[i];
        rows_arg a = {t, tab, 0};

        rc = idb_txn_rows(t, tab->name, row_cb, &a);
        if (rc) {
            fail(r, rc, "a row of a table, or an index entry it needs");
            break;
        }
        for (int x = 0; x < tab->nidx && rc == 0; x++) { /* every entry has its row */
            idb_range rg = {.table = tab->name, .index = tab->idx[x].name};
            uint64_t n = 0;

            rc = idb_count(t, &rg, &n);
            if (rc == 0 && n != a.rows)
                rc = IDB_ECORRUPT;
            if (rc)
                fail(r, rc, "an index whose entries are not its table's rows");
        }
        say(r, "table %s: %llu rows, %d indexes\n", tab->name, (unsigned long long)a.rows,
            tab->nidx);
    }
    idb_rollback(t);
    return rc;
}

int idb_check(const char *dir, int flags, char *report, size_t cap)
{
    idb_opts o = {.flags = IDB_OPEN_READONLY};
    report_t r = {report, cap, 0, 0};
    blob_walk w = {0};
    char err[256] = "";
    idb *db = NULL;
    uint64_t nblocks = 0;
    int deep = (flags & IDB_CHECK_DEEP) != 0, rc, nl0 = 0;

    if (report && cap)
        report[0] = '\0';
    if (!dir || (flags & ~(int)IDB_CHECK_DEEP))
        return IDB_EARG;
    rc = idb_open(dir, &o, &db, err, sizeof err);
    if (rc) {
        say(&r, "open: %s\n", err[0] ? err : idb_error_name(rc));
        return fail(&r, rc, "the store does not open (CURRENT, manifest, a named file or a log)");
    }
    for (int i = 0; i < db->man.nsegs; i++)
        nl0 += db->man.segs[i].level == 0;
    say(&r, "store: manifest gen %llu, next seq %llu, last seq %llu, %d logs, %d segments "
            "(%d level 0, %d level 1), %d blob shards, %d dictionaries\n",
        (unsigned long long)db->man.gen, (unsigned long long)db->man.next_seq,
        (unsigned long long)db->last_seq, db->man.nlogs, db->man.nsegs, nl0,
        db->man.nsegs - nl0, db->man.nblobs, db->man.ndicts);
    w.db = db;
    w.deep = deep;
    w.a.chunk_size = 1u << 16;
    rc = check_segments(db, deep, &w, &r, &nblocks);
    if (rc == 0)
        say(&r, "segments: %llu row blocks checked\n", (unsigned long long)nblocks);
    if (rc == 0 && deep) {
        rc = check_live(db, &w, &r);
        if (rc == 0)
            say(&r, "blobs: %llu extents, %llu bytes, live bytes match\n",
                (unsigned long long)w.extents, (unsigned long long)w.bytes);
    }
    if (rc == 0 && deep)
        rc = check_tables(db, &r);
    if (rc == 0)
        say(&r, "result: ok\n");
    idb_xset_free(&w.seen);
    free(w.sums);
    idb_arena_free(&w.a);
    idb_close(db);
    return rc;
}
