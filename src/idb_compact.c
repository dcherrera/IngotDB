/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_compact.c
 * @brief Implementation of compaction (spec §10): level 0 plus the overlapping level-1
 *        segments merge into new level-1 segments (64 KiB blocks, level 2, a table dictionary
 *        once a table is big enough, D-M2 / D-M6); shadowed versions and tombstones go; blob
 *        shards over half dead are rewritten (D-M4); install checks; and the background thread.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Steps, under COMPACT (a non-blocking try, so one compactor per store):
 *   1. refresh; pick the inputs: every level-0 segment, and every level-1 segment whose key
 *      range meets theirs (all of level 1 when blob shards need a rewrite, or when forced with
 *      no level 0). Every older version of an input key is then an input too, and the outputs
 *      never overlap the level-1 segments left out.
 *   2. pass 1 over the merge: bytes and the newest records of every table, to pick its
 *      dictionary (a new one only if it encodes the sample >= 5% smaller than the old one).
 *   3. pass 2: per key the newest version only (every snapshot of a view sees all of its
 *      segments, so nothing older is ever read); a tombstone goes too. The live bytes of blob
 *      shards drop by the extents the dropped versions named and the kept one does not.
 *      Refs into shards being rewritten are copied (frames as they are) to a new shard.
 *   4. outputs sealed (fsync), seg/ synced; then under the writer slot and LOCK: refresh, check
 *      every input is still named (and no newer version names a rewritten shard), install,
 *      adopt; then unlink the inputs, the dead shards and the unused dictionaries, and the
 *      leftovers of crashed seals and compactions.
 * Inputs are immutable, so encoding holds no LOCK; readers keep their views' mappings.
 */
#include "idb_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <pthread/qos.h>
#else
#include <sys/resource.h>
#endif

#include "idb_file.h"
#include "idb_key.h"
#include "idb_row.h"

int idb_compact_default = 1;
void (*idb_compact_test_hook)(idb *db);

idb_compact_cfg idb_compact_cfg_default(void)
{
    idb_compact_cfg c = {.l0_trigger = 4,
                         .l0_bytes = 32u << 20,
                         .l1_seg_bytes = 64u << 20,
                         .block = 64u << 10,
                         .level = 2,
                         .dict_min = IDB_DICT_MIN_TABLE,
                         .dict_bytes = IDB_DICT_BYTES,
                         .blob_dead_pct = 50};

    return c;
}

int idb_compact_due(const idb_manifest *m, const idb_compact_cfg *cfg)
{
    uint64_t bytes = 0;
    int n = 0;

    for (int i = 0; i < m->nsegs; i++) {
        if (m->segs[i].level == 0) {
            n++;
            bytes += m->segs[i].bytes;
        }
    }
    return n > 0 && (n >= cfg->l0_trigger || bytes >= cfg->l0_bytes);
}

/* ---- state ---- */

typedef struct {
    uint64_t id;           /* table or index id (the key's first varint) */
    idb_dict_sample sample;
    idb_dict *dict;        /* the dictionary its records encode with, or NULL */
    int fresh;             /* dict is new (written by this compaction) */
} tdict;

typedef struct {
    uint64_t number;
    idb_seg_info info;
    idb_dict *dict;
} out_seg;

typedef struct {
    idb *db;
    const idb_compact_cfg *cfg;
    idb_manifest man;
    idb_view *v;
    idb_seg **in;
    int nin, full;
    uint64_t gen0;
    tdict *td;
    int ntd;
    uint64_t *rew;         /* blob shards being rewritten */
    int nrew;
    idb_blob_writer *bw;
    idb_bnew badd;
    int have_badd;
    idb_bdeltas live;
    out_seg *outs;
    int nouts;
    idb_seg_writer *w;
    idb_dict *wdict;
    uint64_t wbytes;
    idb_buf vb;
    const idb_schema *schema; /* the handle's at the start (kept until close): dropped ids */
    idb_compact_stats st;
} cctx;

static void cctx_free(cctx *x)
{
    for (int i = 0; i < x->ntd; i++) {
        idb_dict_sample_free(&x->td[i].sample);
        idb_dict_unref(x->td[i].dict);
    }
    free(x->td);
    free(x->in);
    free(x->rew);
    idb_blob_writer_abort(x->bw);
    idb_bdeltas_free(&x->live);
    for (int i = 0; i < x->nouts; i++)
        idb_seg_info_clear(&x->outs[i].info);
    free(x->outs);
    idb_buf_free(&x->vb);
    idb_view_unref(x->v);
    idb_manifest_clear(&x->man);
}

static tdict *td_get(cctx *x, uint64_t id)
{
    tdict *t;

    for (int i = 0; i < x->ntd; i++) {
        if (x->td[i].id == id)
            return &x->td[i];
    }
    t = realloc(x->td, (size_t)(x->ntd + 1) * sizeof(*t));
    if (!t)
        return NULL;
    x->td = t;
    t = &x->td[x->ntd++];
    memset(t, 0, sizeof(*t));
    t->id = id;
    t->sample.table = id;
    t->sample.limit = x->cfg->dict_bytes;
    return t;
}

static int is_rewritten(const cctx *x, uint64_t shard)
{
    for (int i = 0; i < x->nrew; i++) {
        if (x->rew[i] == shard)
            return 1;
    }
    return 0;
}

/* ---- the inputs ---- */

static int seg_in(idb_seg *const *v, int n, uint64_t number)
{
    for (int i = 0; i < n; i++) {
        if (v[i]->number == number)
            return 1;
    }
    return 0;
}

static int pick_inputs(cctx *x, int force)
{
    const idb_view *v = x->v;
    const uint8_t *lo = NULL, *hi = NULL;
    size_t nlo = 0, nhi = 0;
    int want_rewrite = 0;

    for (int i = 0; i < x->man.nblobs && !x->db->compact_no_rewrite; i++) {
        const idb_man_blob *b = &x->man.blobs[i];

        if ((b->bytes - b->live) * 100 > b->bytes * (uint64_t)x->cfg->blob_dead_pct)
            want_rewrite = 1;
    }
    x->in = calloc((size_t)v->nsegs + 1, sizeof(*x->in));
    if (!x->in)
        return IDB_ENOMEM;
    for (int i = 0; i < v->nl0; i++) {
        idb_seg *s = v->segs[i];

        if (!lo || idb_key_cmp(s->key_lo, s->nkey_lo, lo, nlo) < 0)
            lo = s->key_lo, nlo = s->nkey_lo;
        if (!hi || idb_key_cmp(s->key_hi, s->nkey_hi, hi, nhi) > 0)
            hi = s->key_hi, nhi = s->nkey_hi;
        x->in[x->nin++] = s;
    }
    for (int i = v->nl0; i < v->nsegs; i++) {
        idb_seg *s = v->segs[i];
        int meets = lo && idb_key_cmp(s->key_hi, s->nkey_hi, lo, nlo) >= 0 &&
                    idb_key_cmp(s->key_lo, s->nkey_lo, hi, nhi) <= 0;

        if (meets || want_rewrite || (force && v->nl0 == 0))
            x->in[x->nin++] = s;
    }
    x->full = x->nin == v->nsegs;
    if (x->full && want_rewrite) {
        x->rew = malloc((size_t)x->man.nblobs * sizeof(*x->rew) + 1);
        if (!x->rew)
            return IDB_ENOMEM;
        for (int i = 0; i < x->man.nblobs; i++) {
            const idb_man_blob *b = &x->man.blobs[i];

            if ((b->bytes - b->live) * 100 > b->bytes * (uint64_t)x->cfg->blob_dead_pct)
                x->rew[x->nrew++] = b->number;
        }
    }
    return 0;
}

/* ---- the merge ---- */

typedef int (*key_fn)(cctx *x, const idb_mem_rec *recs, int n);

static int by_seq_desc(const void *a, const void *b)
{
    const idb_mem_rec *x = a, *y = b;

    return x->seq > y->seq ? -1 : x->seq < y->seq;
}

/* Every key of the inputs in order, its versions newest first (copied into an arena). */
static int merge(cctx *x, key_fn fn)
{
    idb_seg_cur *c = calloc((size_t)x->nin + 1, sizeof(*c));
    idb_mem_rec *recs = NULL;
    idb_arena a = {.chunk_size = 1u << 16};
    int nrecs = 0, cap = 0, rc = c ? 0 : IDB_ENOMEM;

    for (int i = 0; rc == 0 && i < x->nin; i++)
        rc = idb_seg_cur_seek(&c[i], x->in[i], NULL, 0, 0);
    while (rc == 0) {
        idb_mem_rec r, best = {0};
        uint8_t *key;
        size_t klen;
        int have = 0;

        for (int i = 0; i < x->nin; i++) {
            if (!c[i].b)
                continue;
            idb_seg_cur_rec(&c[i], &r);
            if (!have || idb_key_cmp(r.key, r.klen, best.key, best.klen) < 0) {
                best = r;
                have = 1;
            }
        }
        if (!have)
            break;
        idb_arena_reset(&a);
        key = idb_arena_dup(&a, best.key, best.klen);
        klen = best.klen;
        nrecs = 0;
        if (!key)
            rc = IDB_ENOMEM;
        for (int i = 0; rc == 0 && i < x->nin; i++) {
            while (rc == 0 && c[i].b) {
                idb_seg_cur_rec(&c[i], &r);
                if (idb_key_cmp(r.key, r.klen, key, klen) != 0)
                    break;
                if (nrecs == cap) {
                    int ncap = cap ? cap * 2 : 8;
                    idb_mem_rec *nr = realloc(recs, (size_t)ncap * sizeof(*nr));

                    if (!nr) {
                        rc = IDB_ENOMEM;
                        break;
                    }
                    recs = nr;
                    cap = ncap;
                }
                r.key = key;
                r.val = r.vlen ? idb_arena_dup(&a, r.val, r.vlen) : NULL;
                if (r.vlen && !r.val)
                    rc = IDB_ENOMEM;
                recs[nrecs++] = r;
                if (rc == 0)
                    rc = idb_seg_cur_next(&c[i]);
            }
        }
        if (rc == 0) {
            qsort(recs, (size_t)nrecs, sizeof(*recs), by_seq_desc);
            rc = fn(x, recs, nrecs);
        }
    }
    for (int i = 0; c && i < x->nin; i++)
        idb_seg_cur_close(&c[i]);
    free(c);
    free(recs);
    idb_arena_free(&a);
    return rc;
}

static uint64_t key_id(const idb_mem_rec *r)
{
    uint64_t id = 0;

    idb_key_get_id(r->key, r->klen, &id);
    return id;
}

/* ---- pass 1: dictionaries ---- */

static int sample_key(cctx *x, const idb_mem_rec *recs, int n)
{
    tdict *t;

    (void)n;
    if (recs[0].kind != IDB_VK_PUT)
        return 0;
    t = td_get(x, key_id(&recs[0]));
    if (!t)
        return IDB_ENOMEM;
    return idb_dict_sample_add(&t->sample, recs[0].seq, recs[0].key, recs[0].klen, recs[0].val,
                               recs[0].vlen);
}

/* The dictionary an input level-1 segment of table id already uses, or NULL. */
static idb_dict *old_dict(const cctx *x, uint64_t id)
{
    for (int i = 0; i < x->nin; i++) {
        const idb_seg *s = x->in[i];
        uint64_t sid = 0;

        idb_key_get_id(s->key_lo, s->nkey_lo, &sid);
        if (s->level == 1 && s->dict && sid == id)
            return s->dict;
    }
    return NULL;
}

static int choose_dicts(cctx *x)
{
    idb *db = x->db;
    idb_buf content = {0};
    int rc = 0;

    for (int i = 0; i < x->ntd && rc == 0; i++) {
        tdict *t = &x->td[i];
        idb_dict *old = old_dict(x, t->id), *cand = NULL;
        uint8_t sha[32];

        if (t->sample.bytes < x->cfg->dict_min)
            continue; /* too small for a dictionary (an old one is dropped with its segments) */
        rc = idb_dict_sample_content(&t->sample, &content);
        if (rc == 0 && content.len >= 1024)
            rc = idb_dict_new(content.p, content.len, x->cfg->level, &cand);
        if (rc || !cand)
            continue;
        if (old) { /* the view's copy decodes only: load one that encodes, for the trial */
            idb_dict *enc = NULL;
            uint64_t with_old = 0, with_new = idb_dict_trial(content.p, content.len, cand);

            rc = idb_dict_load(db->io, db->dir, old->sha, old->bytes, x->cfg->level, &enc);
            if (rc == 0)
                with_old = idb_dict_trial(content.p, content.len, enc);
            if (rc == 0 && (with_new == 0 || with_old == 0 ||
                            with_new * 100 > with_old * (100 - IDB_DICT_GAIN_PCT))) {
                idb_dict_unref(cand); /* not 5% better: keep the old one */
                t->dict = enc;
                continue;
            }
            idb_dict_unref(enc);
            if (rc) {
                idb_dict_unref(cand);
                break;
            }
        }
        rc = idb_dict_write(db->io, db->dir, content.p, content.len, sha); /* before any
                                                                               segment names it */
        if (rc == 0) {
            t->dict = cand;
            t->fresh = 1;
            x->st.dicts_new++;
        } else {
            idb_dict_unref(cand);
        }
    }
    idb_buf_free(&content);
    return rc;
}

/* ---- pass 2: the outputs ---- */

static int finish_out(cctx *x)
{
    const struct idb_io *io = x->db->io;
    out_seg *o;
    int rc;

    if (!x->w)
        return 0;
    o = &x->outs[x->nouts - 1];
    rc = idb_seg_writer_finish(x->w, io, &o->info); /* frees the writer */
    x->w = NULL;
    if (rc)
        x->nouts--; /* its file is gone */
    return rc;
}

static int open_out(cctx *x, idb_dict *d)
{
    idb_seg_wopts o = {.block_target = x->cfg->block,
                       .level = x->cfg->level,
                       .dict = d,
                       .io = x->db->io,
                       .full_sync = x->db->sync == IDB_SYNC_FULL};
    out_seg *outs;
    char path[1024];
    int rc = finish_out(x);

    if (rc)
        return rc;
    if (x->nouts + 1 >= (int)IDB_FILE_COMPACT_MAX)
        return IDB_EARG;
    outs = realloc(x->outs, (size_t)(x->nouts + 1) * sizeof(*outs));
    if (!outs)
        return IDB_ENOMEM;
    x->outs = outs;
    memset(&outs[x->nouts], 0, sizeof(*outs));
    outs[x->nouts].number = idb_file_compact(x->gen0, (uint32_t)x->nouts);
    outs[x->nouts].dict = d;
    if (idb_seg_path(path, sizeof path, x->db->dir, outs[x->nouts].number) != 0)
        return IDB_EARG;
    x->db->io->unlink(x->db->io->ctx, path); /* a crashed compaction's: nothing names it */
    rc = idb_seg_writer_open(path, &o, &x->w);
    if (rc == 0) {
        x->nouts++;
        x->wdict = d;
        x->wbytes = 0;
    }
    return rc;
}

/* A ref into a shard being rewritten: copy its frames to the new shard. */
static int remap_cb(void *arg, idb_extent *e)
{
    cctx *x = arg;
    idb_blobshard *s;
    idb_extent n;
    int rc;

    if (!is_rewritten(x, e->shard))
        return 0;
    pthread_rwlock_rdlock(&x->db->rw); /* x->v may still be the store's current view */
    s = idb_view_blob(x->v, e->shard);
    pthread_rwlock_unlock(&x->db->rw);
    if (!s)
        return IDB_ECORRUPT;
    if (!x->bw) {
        x->badd.shard = idb_file_compact(x->gen0, 0);
        rc = idb_blob_writer_new(x->db->io, x->db->dir, x->badd.shard,
                                 x->db->sync == IDB_SYNC_FULL, &x->bw);
        if (rc)
            return rc;
    }
    rc = idb_blob_writer_copy(x->bw, s, e, &n);
    if (rc == 0)
        rc = idb_bdeltas_add(&x->live, e->shard, -(int64_t)e->stored);
    if (rc == 0)
        rc = idb_bdeltas_add(&x->live, n.shard, (int64_t)n.stored);
    if (rc == 0)
        *e = n;
    return rc;
}

static int write_key(cctx *x, const idb_mem_rec *recs, int n)
{
    const idb_mem_rec *k = &recs[0];
    idb_xset kept = {0}, dead = {0};
    tdict *t;
    int gone = x->schema && idb_schema_dropped(x->schema, key_id(k)); /* DROP TABLE / INDEX */
    int rc = k->kind == IDB_VK_PUT && !gone ? idb_xset_add_row(&kept, k->val, k->vlen) : 0;

    for (int i = gone ? 0 : 1; rc == 0 && i < n; i++) {
        if (recs[i].kind == IDB_VK_PUT)
            rc = idb_xset_add_row(&dead, recs[i].val, recs[i].vlen);
    }
    for (int i = 0; rc == 0 && i < dead.n; i++) { /* refs pass from a version to the next */
        if (!idb_xset_has(&kept, &dead.v[i]))
            rc = idb_bdeltas_add(&x->live, dead.v[i].shard, -(int64_t)dead.v[i].stored);
    }
    idb_xset_free(&dead);
    x->st.dropped += (uint64_t)(n - 1 + gone);
    if (rc || k->kind == IDB_VK_TOMB || gone) {
        idb_xset_free(&kept);
        if (rc == 0 && !gone)
            x->st.tombs++;
        return rc;
    }
    {
        const uint8_t *val = k->val;
        size_t vlen = k->vlen;

        if (x->nrew && kept.n) {
            rc = idb_row_remap(k->val, k->vlen, remap_cb, x, &x->vb);
            val = x->vb.p;
            vlen = x->vb.len;
        }
        idb_xset_free(&kept);
        t = rc ? NULL : td_get(x, key_id(k));
        if (rc == 0 && !t)
            rc = IDB_ENOMEM;
        if (rc == 0 && (!x->w || x->wdict != t->dict || x->wbytes >= x->cfg->l1_seg_bytes))
            rc = open_out(x, t->dict);
        if (rc == 0)
            rc = idb_seg_writer_add(x->w, k->key, k->klen, k->seq, IDB_VK_PUT, val, vlen);
        if (rc == 0) {
            x->wbytes += k->klen + vlen;
            x->st.kept++;
        }
    }
    return rc;
}

static void drop_outputs(cctx *x)
{
    char path[1024];

    for (int i = 0; i < x->nouts; i++) {
        if (idb_seg_path(path, sizeof path, x->db->dir, x->outs[i].number) == 0)
            x->db->io->unlink(x->db->io->ctx, path);
    }
    if (x->have_badd)
        idb_unlink_blobs(x->db, &x->badd.shard, 1);
}

static int write_outputs(cctx *x)
{
    const struct idb_io *io = x->db->io;
    char segdir[1024];
    int rc = merge(x, sample_key);

    if (rc == 0)
        rc = choose_dicts(x);
    if (rc == 0)
        rc = merge(x, write_key);
    if (rc == 0)
        rc = finish_out(x);
    if (rc == 0 && x->bw) {
        x->badd.bytes = idb_blob_writer_stored(x->bw);
        rc = idb_blob_writer_finish(x->bw); /* sealed and synced before a segment names it */
        x->bw = NULL;
        x->have_badd = rc == 0;
    }
    if (rc == 0 && x->nouts) {
        if (snprintf(segdir, sizeof segdir, "%s/seg", x->db->dir) >= (int)sizeof segdir)
            rc = IDB_EARG;
        else if ((rc = io->sync_dir(io->ctx, segdir)) != 0)
            rc = idb_io_err(rc);
    }
    if (rc) {
        if (x->w) {
            idb_seg_writer_abort(x->w, io);
            x->w = NULL;
        }
        drop_outputs(x);
    }
    return rc;
}

/* ---- install ---- */

static int names_rewritten(void *arg, const idb_extent *e)
{
    return is_rewritten(arg, e->shard) ? 1 : 0;
}

/* 1 when a version newer than the inputs names a shard being rewritten: the memtable, or a
 * level-0 segment sealed since the start. Caller holds rmu (after a refresh under LOCK). */
static int newer_refs(cctx *x)
{
    idb *db = x->db;
    const idb_view *v = db->view;
    idb_mem_it it;
    const idb_mem_rec *r;
    int rc = 0;

    pthread_rwlock_rdlock(&db->rw);
    idb_mem_seek(v->mem, &it, NULL, 0, 0);
    for (; rc == 0 && (r = idb_mem_rec_at(&it)); idb_mem_next(&it)) {
        if (r->kind == IDB_VK_PUT)
            rc = idb_row_extents(r->val, r->vlen, names_rewritten, x);
    }
    pthread_rwlock_unlock(&db->rw);
    for (int i = 0; rc == 0 && i < v->nsegs; i++) {
        idb_seg_cur c = {0};
        idb_mem_rec rec;

        if (seg_in(x->in, x->nin, v->segs[i]->number))
            continue;
        rc = idb_seg_cur_seek(&c, v->segs[i], NULL, 0, 0);
        for (; rc == 0 && c.b; rc = idb_seg_cur_next(&c)) {
            idb_seg_cur_rec(&c, &rec);
            if (rec.kind == IDB_VK_PUT && (rc = idb_row_extents(rec.val, rec.vlen,
                                                                names_rewritten, x)) != 0)
                break;
        }
        idb_seg_cur_close(&c);
    }
    return rc;
}

/* The next manifest: inputs out, outputs in, dictionaries in use, blob shards updated. */
static int next_manifest(cctx *x, idb_manifest *m, uint64_t **drop, int *ndrop)
{
    idb *db = x->db;
    int n = 0, rc = idb_manifest_copy(m, &db->man);

    if (rc)
        return rc;
    for (int i = 0; i < m->nsegs; i++) {
        if (seg_in(x->in, x->nin, m->segs[i].number)) {
            free(m->segs[i].key_lo);
            free(m->segs[i].key_hi);
        } else {
            m->segs[n++] = m->segs[i];
        }
    }
    m->nsegs = n;
    if (x->nouts) {
        idb_man_seg *s = realloc(m->segs, (size_t)(n + x->nouts) * sizeof(*s));

        if (!s)
            return IDB_ENOMEM;
        m->segs = s;
    }
    for (int i = 0; i < x->nouts; i++) {
        const idb_seg_info *in = &x->outs[i].info;
        idb_man_seg *s = &m->segs[m->nsegs];

        memset(s, 0, sizeof(*s));
        s->key_lo = malloc(in->nkey_lo);
        s->key_hi = malloc(in->nkey_hi);
        if (!s->key_lo || !s->key_hi) {
            free(s->key_lo);
            free(s->key_hi);
            return IDB_ENOMEM;
        }
        m->nsegs++;
        memcpy(s->key_lo, in->key_lo, in->nkey_lo);
        memcpy(s->key_hi, in->key_hi, in->nkey_hi);
        s->nkey_lo = in->nkey_lo;
        s->nkey_hi = in->nkey_hi;
        s->number = x->outs[i].number;
        s->level = 1;
        s->seq_lo = in->seq_lo;
        s->seq_hi = in->seq_hi;
        s->bytes = in->bytes;
        s->xxh64 = in->xxh64;
    }
    m->gen++;
    /* dictionaries: those the kept segments (their open copies in the view) and outputs use */
    m->ndicts = 0;
    free(m->dicts);
    m->dicts = calloc((size_t)(db->view->nsegs + x->nouts) + 1, sizeof(*m->dicts));
    if (!m->dicts)
        return IDB_ENOMEM;
    for (int i = 0; i < db->view->nsegs + x->nouts; i++) {
        const idb_seg *s = i < db->view->nsegs ? db->view->segs[i] : NULL;
        const idb_dict *d = s ? s->dict : x->outs[i - db->view->nsegs].dict;
        int dup = 0;

        if (!d || (s && seg_in(x->in, x->nin, s->number)))
            continue;
        for (int j = 0; j < m->ndicts && !dup; j++)
            dup = memcmp(m->dicts[j].sha256, d->sha, 32) == 0;
        if (!dup) {
            memcpy(m->dicts[m->ndicts].sha256, d->sha, 32);
            m->dicts[m->ndicts++].bytes = d->bytes;
        }
    }
    return idb_manifest_blobs(m, &x->live, x->have_badd ? &x->badd : NULL, x->have_badd,
                              drop, ndrop);
}

static void unlink_old(cctx *x, const idb_manifest *now)
{
    const struct idb_io *io = x->db->io;
    char path[1024];

    for (int i = 0; i < x->nin; i++) {
        if (idb_seg_path(path, sizeof path, x->db->dir, x->in[i]->number) == 0)
            io->unlink(io->ctx, path); /* readers keep their mappings */
    }
    for (int i = 0; i < x->man.ndicts; i++) {
        int kept = 0;

        for (int j = 0; j < now->ndicts && !kept; j++)
            kept = memcmp(now->dicts[j].sha256, x->man.dicts[i].sha256, 32) == 0;
        if (!kept && idb_dict_path(path, sizeof path, x->db->dir, x->man.dicts[i].sha256) == 0)
            io->unlink(io->ctx, path);
    }
}

/* Step 4. @return 1 installed, 0 abandoned (an input left, or a newer ref to a rewrite), < 0 */
static int install(cctx *x)
{
    idb *db = x->db;
    idb_manifest m = {0};
    uint64_t *drop = NULL;
    int ndrop = 0, installed = 0, rc = idb_write_begin(db, 1);

    if (rc)
        return rc;
    pthread_mutex_lock(&db->rmu);
    for (int i = 0; i < x->nin && rc == 0; i++) {
        int named = 0;

        for (int j = 0; j < db->man.nsegs && !named; j++)
            named = db->man.segs[j].number == x->in[i]->number;
        rc = named ? 0 : 1;
    }
    if (rc == 0 && x->nrew) {
        rc = newer_refs(x);
        if (rc == 1)
            db->compact_no_rewrite = 1; /* merge without the rewrite next time */
    }
    if (rc == 0)
        rc = next_manifest(x, &m, &drop, &ndrop);
    pthread_mutex_unlock(&db->rmu);
    if (rc == 0)
        rc = idb_manifest_install(db->io, db->dir, &m, db->sync == IDB_SYNC_FULL);
    if (rc == 0) {
        installed = 1;
        rc = idb_refresh(db, 1);
    }
    idb_write_end(db);
    if (installed) {
        unlink_old(x, &m);
        idb_unlink_blobs(db, drop, ndrop);
        x->st.blobs_dropped = ndrop;
        x->st.blobs_rewritten = x->nrew;
        db->compact_no_rewrite = 0;
    }
    idb_manifest_clear(&m);
    free(drop);
    if (!installed)
        drop_outputs(x);
    return installed && rc == 0 ? 1 : rc == 1 ? 0 : rc;
}

int idb_compact_step(idb *db, int force)
{
    int fd = db->lock_fd[IDB_LOCK_COMPACT], rc;
    cctx x = {0};

    if (fd < 0 || pthread_mutex_trylock(&db->compactmu) != 0)
        return 0; /* read-only, or another thread of this handle is compacting */
    if (idb_lock_take(db->io, fd, -1) != 0) {
        pthread_mutex_unlock(&db->compactmu);
        return 0; /* another handle or process is compacting */
    }
    x.db = db;
    x.cfg = &db->ccfg;
    rc = idb_refresh(db, 0);
    if (rc == 0) {
        pthread_mutex_lock(&db->rmu);
        rc = idb_manifest_copy(&x.man, &db->man);
        x.v = idb_view_pin(db);
        pthread_mutex_unlock(&db->rmu);
        pthread_rwlock_rdlock(&db->rw);
        x.schema = db->schema;
        pthread_rwlock_unlock(&db->rw);
    }
    if (rc == 0 && !force && !idb_compact_due(&x.man, x.cfg))
        rc = 2; /* not due */
    if (rc == 0) {
        x.gen0 = x.man.gen + 1;
        rc = pick_inputs(&x, force);
    }
    if (rc == 0 && x.nin == 0)
        rc = 2;
    if (rc == 0)
        rc = write_outputs(&x);
    if (rc == 0 && idb_compact_test_hook)
        idb_compact_test_hook(db); /* tests: what another process may do meanwhile */
    if (rc == 0)
        rc = install(&x);
    if (rc == 1) {
        x.st.inputs = x.nin;
        x.st.outputs = x.nouts;
        x.st.full = x.full;
        db->compactions++;
    }
    if (rc >= 0) {
        uint64_t n = idb_cleanup_leftovers(db);

        if (rc == 1) {
            x.st.leftovers = n;
            db->clast = x.st;
        }
    }
    cctx_free(&x);
    idb_lock_release(db->io, fd);
    pthread_mutex_unlock(&db->compactmu);
    return rc == 2 ? 0 : rc;
}

/* ---- the background thread ---- */

static void low_priority(void)
{
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0); /* per thread; nice is per process */
#else
    (void)setpriority(PRIO_PROCESS, 0, 19); /* Linux: this thread only */
#endif
}

static void *compact_main(void *arg)
{
    idb *db = arg;

    low_priority();
    pthread_mutex_lock(&db->cmu);
    while (!db->compact_stop) {
        int rc;

        if (!db->compact_pending) {
            pthread_cond_wait(&db->ccv, &db->cmu);
            continue;
        }
        db->compact_pending = 0;
        pthread_mutex_unlock(&db->cmu);
        while ((rc = idb_compact_step(db, 0)) == 1)
            ;
        pthread_mutex_lock(&db->cmu);
        db->compact_error = rc; /* the next kick retries */
    }
    pthread_mutex_unlock(&db->cmu);
    return NULL;
}

void idb_compact_kick(idb *db)
{
    if (!db->compact_auto || db->lock_fd[IDB_LOCK_COMPACT] < 0)
        return;
    pthread_mutex_lock(&db->cmu);
    if (!db->compact_stop) {
        db->compact_pending = 1;
        if (!db->compact_started)
            db->compact_started =
                pthread_create(&db->compact_thread, NULL, compact_main, db) == 0;
        pthread_cond_signal(&db->ccv);
    }
    pthread_mutex_unlock(&db->cmu);
}

void idb_compact_stop(idb *db)
{
    int started;

    pthread_mutex_lock(&db->cmu);
    db->compact_stop = 1;
    started = db->compact_started;
    pthread_cond_signal(&db->ccv);
    pthread_mutex_unlock(&db->cmu);
    if (started)
        pthread_join(db->compact_thread, NULL);
}
