/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_seal.c
 * @brief Implementation of sealing (spec §9.3 step 2): the oldest frozen log becomes a level-0
 *        segment, its schema and id changes fold into the manifest checkpoint, and the log is
 *        dropped; plus the background thread that runs it.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Steps, under SEAL (a non-blocking try, so one sealer per store):
 *   1. refresh; the oldest log must be frozen (whole: the freeze synced it).
 *   2. read the log file and fold it: its row frames into a scratch memtable, its schema and
 *      next_id frames onto the manifest's checkpoint.
 *   3. write seg/s-<log number>.its: per key, the newest version as of the log's last seq,
 *      resolved (appends applied over the put below them, from the log or an older segment),
 *      16 KiB blocks at level 1; IngotTS seals it (fsync), then seg/ is fsynced.
 *   4. take the writer slot and LOCK, refresh, install the next manifest (the segment named,
 *      the log dropped, the folded checkpoint), adopt it, release.
 *   5. unlink the log.
 * A crash before 4 leaves the frozen log named and an unnamed segment file (replaced by the
 * next seal of that log); after 4, the segment. Never both counted: (key, seq) is one version.
 */
#include "idb_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_file.h"
#include "idb_key.h"
#include "idb_row.h"

int idb_seal_default = 1;

typedef struct {
    idb_schema *schema;  /* the checkpoint as of the log's last seq */
    idb_counters ids;
    idb_mem *mem;        /* the log's row versions */
} fold_t;

static void fold_free(fold_t *f)
{
    idb_schema_free(f->schema);
    free(f->ids.v);
    idb_mem_free(f->mem);
}

static int fold_cb(void *arg, const idb_log_txn *txn)
{
    fold_t *f = arg;
    int rc = 0;

    for (int i = 0; i < txn->nframes && rc == 0; i++) {
        const idb_frame *fr = &txn->frames[i];
        idb_rd r = idb_rd_init(fr->payload, fr->len);

        if (fr->type == IDB_FR_SCHEMA) {
            idb_schema *s;

            rc = idb_schema_decode(fr->payload, fr->len, &s);
            if (rc == 0 && s->gen != f->schema->gen + 1) {
                idb_schema_free(s);
                rc = IDB_ECORRUPT;
            }
            if (rc == 0) {
                idb_schema_free(f->schema);
                f->schema = s;
            }
        } else if (fr->type == IDB_FR_NEXT_ID) {
            uint64_t id = idb_rd_uvarint(&r);
            int64_t last = (int64_t)idb_rd_u64le(&r), *cur = idb_counter_find(&f->ids, id);

            rc = r.bad || (cur && last <= *cur) ? IDB_ECORRUPT
                                                : idb_counter_set(&f->ids, id, last);
        } else if (fr->type == IDB_FR_PUT || fr->type == IDB_FR_DELETE ||
                   fr->type == IDB_FR_APPEND) {
            size_t klen;
            const uint8_t *key = idb_rd_str(&r, &klen);
            uint64_t id;
            int kind = fr->type == IDB_FR_PUT ? IDB_VK_PUT
                       : fr->type == IDB_FR_DELETE ? IDB_VK_TOMB : IDB_VK_APPEND;

            if (r.bad || klen == 0 || idb_key_get_id(key, klen, &id) == 0 ||
                !idb_schema_owner(f->schema, id, NULL) ||
                (kind == IDB_VK_TOMB) != (idb_rd_left(&r) == 0))
                rc = IDB_ECORRUPT;
            else
                rc = idb_mem_add(f->mem, key, klen, fr->seq, kind, r.p, idb_rd_left(&r));
        } else {
            rc = IDB_ECORRUPT;
        }
    }
    return rc == IDB_ENOMEM ? rc : rc ? IDB_ECORRUPT : 0;
}

/* Read log number (first_seq .. seq_hi) whole and fold it onto the checkpoint of man. */
static int fold_log(idb *db, const idb_manifest *man, uint64_t number, uint64_t first_seq,
                    uint64_t seq_hi, fold_t *f)
{
    const struct idb_io *io = db->io;
    idb_log_scan_result res;
    idb_io_stat_t st;
    uint8_t *buf = NULL;
    char path[1024];
    int fd, rc;

    memset(f, 0, sizeof(*f));
    rc = idb_schema_decode(man->schema, man->nschema, &f->schema);
    if (rc)
        return rc == IDB_ENOMEM ? rc : IDB_ECORRUPT;
    for (int i = 0; i < man->nids && rc == 0; i++)
        rc = idb_counter_set(&f->ids, man->ids[i].table_id, man->ids[i].last);
    f->mem = idb_mem_new();
    if (rc || !f->mem)
        return rc ? rc : IDB_ENOMEM;
    if (idb_log_path(path, sizeof path, db->dir, number) != 0)
        return IDB_EARG;
    fd = io->open(io->ctx, path, IDB_IO_RDONLY, 0);
    if (fd < 0)
        return fd == -ENOENT ? IDB_ECORRUPT : idb_io_err(fd);
    rc = io->fstat(io->ctx, fd, &st);
    if (rc == 0 && st.size > (uint64_t)SIZE_MAX / 2)
        rc = -ENOMEM;
    if (rc == 0 && !(buf = malloc(st.size ? (size_t)st.size : 1)))
        rc = -ENOMEM;
    if (rc == 0)
        rc = idb_io_pread_all(io, fd, buf, (size_t)st.size, 0);
    io->close(io->ctx, fd);
    if (rc) {
        free(buf);
        return idb_io_err(rc);
    }
    {
        idb_log_header h;

        rc = idb_log_header_decode(buf, (size_t)st.size, &h) != 0 || h.first_seq != first_seq ||
                     memcmp(h.store_id, db->store_id, IDB_STORE_ID_LEN) != 0
                 ? IDB_ECORRUPT
                 : idb_log_scan(buf, (size_t)st.size, first_seq, fold_cb, f, &res);
    }
    if (rc == 0 && (res.torn || res.next_seq != seq_hi + 1))
        rc = IDB_ECORRUPT; /* a frozen log is whole and ends where the next one starts */
    free(buf);
    return rc;
}

/* The newest version of key in the view's segments, pushed into res (bytes copied into a). */
static int push_older(const idb_view *v, const uint8_t *key, size_t klen, idb_resolved *res,
                      idb_arena *a)
{
    int rc = 0;

    for (int i = 0; i < v->nsegs && rc == 0; i++) {
        idb_seg_cur c = {0};
        idb_mem_rec r;

        if (!idb_seg_may_contain(v->segs[i], key, klen))
            continue;
        rc = idb_seg_cur_seek(&c, v->segs[i], key, klen, UINT64_MAX);
        if (rc == 0 && c.b) {
            idb_seg_cur_rec(&c, &r);
            if (idb_key_cmp(r.key, r.klen, key, klen) == 0) {
                const uint8_t *val = r.vlen ? idb_arena_dup(a, r.val, r.vlen) : NULL;

                rc = r.vlen && !val ? IDB_ENOMEM : idb_res_push(res, r.kind, val, r.vlen, a);
            }
        }
        idb_seg_cur_close(&c);
    }
    return rc < 0 ? rc : 0;
}

/* What a seal does to blob shards (spec §7.6): the shard its resolved values go to, and the
 * live-byte changes. The log's versions all go away and the segment's records replace them, so
 * an extent a log version named stays live only if the record keeps it or an older segment
 * version still names it (refs pass from a version to the next one only). */
typedef struct {
    idb *db;
    const idb_view *v;
    uint64_t number, first_seq, seq_hi;
    idb_blob_writer *bw;  /* blob/s-<number>.its, made on the first resolved big value */
    idb_bdeltas live;
    idb_bnew *adds;       /* the shards joining the manifest: this log's commits' and bw */
    int nadds;
} seal_blobs;

/* 1 when shard n was written by a commit of this log (the seal folds it in). */
static int own_shard(const seal_blobs *sb, uint64_t n)
{
    return IDB_FILE_TAG(n) == 0 && n >= sb->first_seq && n <= sb->seq_hi;
}

/* The extents of key's newest version in the view's segments. */
static int older_extents(const idb_view *v, const uint8_t *key, size_t klen, idb_xset *p)
{
    int rc = 0, found = 0;

    for (int i = 0; i < v->nsegs && rc == 0 && !found; i++) {
        idb_seg_cur c = {0};
        idb_mem_rec r;

        if (!idb_seg_may_contain(v->segs[i], key, klen))
            continue;
        rc = idb_seg_cur_seek(&c, v->segs[i], key, klen, UINT64_MAX);
        if (rc == 0 && c.b) {
            idb_seg_cur_rec(&c, &r);
            if (idb_key_cmp(r.key, r.klen, key, klen) == 0) {
                found = 1;
                if (r.kind == IDB_VK_PUT)
                    rc = idb_xset_add_row(p, r.val, r.vlen);
            }
        }
        idb_seg_cur_close(&c);
    }
    return rc;
}

/* Account one key: logx = extents the log's versions named, out = the record's value. */
static int account_key(seal_blobs *sb, const uint8_t *key, size_t klen, const idb_xset *logx,
                       int kind, const uint8_t *val, size_t vlen)
{
    idb_xset outx = {0}, older = {0};
    int rc = kind == IDB_VK_PUT ? idb_xset_add_row(&outx, val, vlen) : 0, have_older = 0;

    for (int i = 0; rc == 0 && i < outx.n; i++) {
        const idb_extent *e = &outx.v[i];

        if (own_shard(sb, e->shard) || e->shard == (IDB_FILE_SEALBLOB | sb->number))
            rc = idb_bdeltas_add(&sb->live, e->shard, (int64_t)e->stored);
    }
    for (int i = 0; rc == 0 && i < logx->n; i++) {
        const idb_extent *e = &logx->v[i];

        if (own_shard(sb, e->shard) || idb_xset_has(&outx, e))
            continue; /* new shards count only what the record keeps */
        if (!have_older) {
            rc = older_extents(sb->v, key, klen, &older);
            have_older = 1;
        }
        if (rc == 0 && !idb_xset_has(&older, e))
            rc = idb_bdeltas_add(&sb->live, e->shard, -(int64_t)e->stored);
    }
    idb_xset_free(&outx);
    idb_xset_free(&older);
    return rc;
}

/* The shards that join the manifest with this seal (each enters if anything keeps it live). */
static int collect_adds(seal_blobs *sb)
{
    idb *db = sb->db;
    int n = 0, rc = 0;

    pthread_rwlock_rdlock(&db->rw); /* the store's view may gain shards meanwhile */
    sb->adds = malloc((size_t)(sb->v->nblobs + 1) * sizeof(*sb->adds));
    for (int i = 0; sb->adds && i < sb->v->nblobs; i++) {
        const idb_blobshard *s = sb->v->blobs[i];

        if (own_shard(sb, s->number))
            sb->adds[n++] = (idb_bnew){s->number, idb_blobshard_stored(s)};
    }
    pthread_rwlock_unlock(&db->rw);
    if (!sb->adds)
        return IDB_ENOMEM;
    if (sb->bw)
        sb->adds[n++] = (idb_bnew){idb_blob_writer_number(sb->bw), idb_blob_writer_stored(sb->bw)};
    sb->nadds = n;
    return rc;
}

/* One key's sealed version: the put as is, or rebuilt with its appends, or the tombstone. */
static int seal_key(fold_t *f, seal_blobs *sb, idb_seg_writer *w, const uint8_t *key,
                    size_t klen, uint64_t seq, idb_resolved *res, idb_arena *a, idb_buf *vb,
                    const idb_xset *logx)
{
    const idb_view *v = sb->v;
    const idb_stable *tab;
    idb_blob_src bs = {sb->db, v, NULL};
    idb_val *row;
    uint64_t id = 0;
    int rc = res->state ? 0 : push_older(v, key, klen, res, a);

    if (rc == 0)
        rc = idb_res_end(res);
    if (rc < 0)
        return rc;
    idb_key_get_id(key, klen, &id);
    if (idb_schema_dropped(f->schema, id))
        rc = 0; /* its table or index was dropped: sealed as a tombstone, compaction drops it */
    if (rc == 0) {
        rc = account_key(sb, key, klen, logx, IDB_VK_TOMB, NULL, 0);
        return rc ? rc : idb_seg_writer_add(w, key, klen, seq, IDB_VK_TOMB, NULL, 0);
    }
    if (res->napps == 0) {
        rc = account_key(sb, key, klen, logx, IDB_VK_PUT, res->base, res->nbase);
        return rc ? rc : idb_seg_writer_add(w, key, klen, seq, IDB_VK_PUT, res->base, res->nbase);
    }
    tab = idb_schema_table_by_id(f->schema, id);
    if (!tab)
        return IDB_ECORRUPT; /* appends on an index entry */
    row = idb_arena_alloc(a, (size_t)tab->ncols * sizeof(*row));
    if (!row)
        return IDB_ENOMEM;
    rc = idb_read_row(tab, key, klen, res, row, a, &bs);
    if (rc == 0) /* a value the appends grew past the inline limit goes to the seal's shard */
        rc = idb_blob_externalize(sb->db, &sb->bw, IDB_FILE_SEALBLOB | sb->number, tab, row, a);
    if (rc)
        return rc;
    vb->len = 0;
    idb_row_encode(vb, tab, row);
    if (vb->failed)
        return IDB_ENOMEM;
    rc = account_key(sb, key, klen, logx, IDB_VK_PUT, vb->p, vb->len);
    return rc ? rc : idb_seg_writer_add(w, key, klen, seq, IDB_VK_PUT, vb->p, vb->len);
}

/* Write the segment of the folded log. *have = 0 when it has no row versions (no file). */
static int write_segment(idb *db, fold_t *f, seal_blobs *sb, idb_seg_info *info, int *have)
{
    const struct idb_io *io = db->io;
    idb_seg_wopts wo = {.block_target = IDB_SEG_BLOCK_TARGET,
                        .level = 1,
                        .io = io,
                        .full_sync = db->sync == IDB_SYNC_FULL};
    idb_seg_writer *w = NULL;
    idb_resolved res = {0};
    idb_arena a = {.chunk_size = 65536};
    idb_buf vb = {0};
    idb_xset logx = {0};
    idb_mem_it it;
    const idb_mem_rec *r;
    char path[1024], segdir[1024];
    int rc;

    *have = idb_mem_count(f->mem) > 0;
    if (!*have)
        return 0;
    if (snprintf(segdir, sizeof segdir, "%s/seg", db->dir) >= (int)sizeof segdir ||
        idb_seg_path(path, sizeof path, db->dir, sb->number) != 0)
        return IDB_EARG;
    rc = io->mkdir(io->ctx, segdir, 0700);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, db->dir); /* the new seg/ entry is durable */
    if (rc && rc != -EEXIST)
        return idb_io_err(rc);
    io->unlink(io->ctx, path); /* a crashed seal's leftover: no manifest names it */
    rc = idb_seg_writer_open(path, &wo, &w);
    idb_mem_seek(f->mem, &it, NULL, 0, 0);
    while (rc == 0 && (r = idb_mem_rec_at(&it))) {
        const uint8_t *key = r->key;
        size_t klen = r->klen;
        uint64_t newest = r->seq;

        idb_arena_reset(&a);
        idb_res_reset(&res);
        logx.n = 0;
        for (; rc >= 0 && r && idb_key_cmp(r->key, r->klen, key, klen) == 0;
             idb_mem_next(&it), r = idb_mem_rec_at(&it)) {
            rc = idb_res_push(&res, r->kind, r->val, r->vlen, &a);
            if (rc >= 0 && r->kind == IDB_VK_PUT) {
                int x = idb_xset_add_row(&logx, r->val, r->vlen);

                rc = x ? x : rc;
            }
        }
        if (rc >= 0)
            rc = seal_key(f, sb, w, key, klen, newest, &res, &a, &vb, &logx);
    }
    idb_arena_free(&a);
    idb_buf_free(&vb);
    idb_xset_free(&logx);
    if (rc == 0)
        rc = collect_adds(sb);
    if (rc == 0 && sb->bw) {
        rc = idb_blob_writer_finish(sb->bw); /* sealed and synced before the segment names it */
        sb->bw = NULL;
    }
    if (rc == 0)
        rc = idb_seg_writer_finish(w, io, info); /* frees w */
    else
        idb_seg_writer_abort(w, io);
    if (rc == 0) {
        rc = io->sync_dir(io->ctx, segdir);
        if (rc) {
            io->unlink(io->ctx, path);
            idb_seg_info_clear(info);
            rc = idb_io_err(rc);
        }
    }
    return rc;
}

/* The next manifest: log `number` dropped, the folded checkpoint, the segment (if any). */
static int next_manifest(const idb *db, const fold_t *f, seal_blobs *blobs,
                         const idb_seg_info *info, idb_manifest *m, uint64_t **drop, int *ndrop)
{
    uint64_t number = blobs->number, seq_hi = blobs->seq_hi;
    idb_buf sb = {0};
    int rc = idb_manifest_copy(m, &db->man);

    if (rc)
        return rc;
    if (m->nlogs < 2 || m->logs[0].number != number || m->logs[0].state != IDB_LOG_FROZEN ||
        m->logs[1].first_seq != seq_hi + 1)
        return IDB_ECORRUPT; /* only a sealer drops logs, and SEAL is ours */
    memmove(m->logs, m->logs + 1, (size_t)(m->nlogs - 1) * sizeof(*m->logs));
    m->nlogs--;
    m->gen++;
    m->next_seq = seq_hi + 1;
    idb_schema_encode(f->schema, &sb);
    if (sb.failed)
        return IDB_ENOMEM;
    free(m->schema);
    m->schema = sb.p;
    m->nschema = sb.len;
    free(m->ids);
    m->ids = f->ids.n ? malloc((size_t)f->ids.n * sizeof(*m->ids)) : NULL;
    m->nids = 0;
    if (f->ids.n && !m->ids)
        return IDB_ENOMEM;
    for (int i = 0; i < f->ids.n; i++) { /* increasing table id, as the format requires */
        int j;

        if (!idb_schema_table_by_id(f->schema, f->ids.v[i].table_id))
            continue; /* a dropped table's counter */
        j = m->nids++;

        while (j > 0 && m->ids[j - 1].table_id > f->ids.v[i].table_id) {
            m->ids[j] = m->ids[j - 1];
            j--;
        }
        m->ids[j] = (idb_man_id){f->ids.v[i].table_id, f->ids.v[i].last};
    }
    if (info) {
        idb_man_seg *segs = realloc(m->segs, (size_t)(m->nsegs + 1) * sizeof(*segs));
        idb_man_seg *s;

        if (!segs)
            return IDB_ENOMEM;
        m->segs = segs;
        s = &segs[m->nsegs++];
        memset(s, 0, sizeof(*s));
        s->key_lo = malloc(info->nkey_lo);
        s->key_hi = malloc(info->nkey_hi);
        if (!s->key_lo || !s->key_hi)
            return IDB_ENOMEM;
        memcpy(s->key_lo, info->key_lo, info->nkey_lo);
        memcpy(s->key_hi, info->key_hi, info->nkey_hi);
        s->nkey_lo = info->nkey_lo;
        s->nkey_hi = info->nkey_hi;
        s->number = number;
        s->level = 0;
        s->seq_lo = info->seq_lo;
        s->seq_hi = info->seq_hi;
        s->bytes = info->bytes;
        s->xxh64 = info->xxh64;
    }
    return idb_manifest_blobs(m, &blobs->live, blobs->adds, blobs->nadds, drop, ndrop);
}

/* Step 4: the install, under the writer slot and LOCK. *installed = the manifest naming the
 * segment went in (from then on the segment file must stay, whatever fails after). */
static int install(idb *db, const fold_t *f, seal_blobs *sb, const idb_seg_info *info,
                   int *installed)
{
    idb_manifest m = {0};
    uint64_t *drop = NULL;
    int ndrop = 0, rc = idb_write_begin(db, 1);

    *installed = 0;
    if (rc)
        return rc;
    pthread_mutex_lock(&db->rmu);
    rc = next_manifest(db, f, sb, info, &m, &drop, &ndrop);
    pthread_mutex_unlock(&db->rmu);
    if (rc == 0)
        rc = idb_manifest_install(db->io, db->dir, &m, db->sync == IDB_SYNC_FULL);
    idb_manifest_clear(&m);
    if (rc == 0) {
        *installed = 1;
        rc = idb_refresh(db, 1); /* adopt it: the new view opens the segment */
    }
    idb_write_end(db);
    if (*installed)
        idb_unlink_blobs(db, drop, ndrop); /* shards nothing names any more */
    free(drop);
    return rc;
}

int idb_seal_step(idb *db)
{
    int fd = db->lock_fd[IDB_LOCK_SEAL], have = 0, installed = 0, rc;
    uint64_t number = 0, first_seq = 0, seq_hi = 0;
    idb_manifest man = {0};
    idb_seg_info info = {0};
    idb_view *v = NULL;
    seal_blobs sb = {0};
    fold_t f = {0};
    char path[1024];

    if (fd < 0 || pthread_mutex_trylock(&db->sealmu) != 0)
        return 0; /* read-only, or another thread of this handle is sealing (a flock does not
                     keep out threads sharing its descriptor) */
    if (idb_lock_take(db->io, fd, -1) != 0) {
        pthread_mutex_unlock(&db->sealmu);
        return 0; /* another handle or process is sealing */
    }
    rc = idb_refresh(db, 0);
    if (rc == 0) {
        pthread_mutex_lock(&db->rmu);
        rc = idb_manifest_copy(&man, &db->man);
        v = idb_view_pin(db); /* the segments as of this manifest */
        pthread_mutex_unlock(&db->rmu);
    }
    if (rc == 0 && (man.nlogs < 2 || man.logs[0].state != IDB_LOG_FROZEN))
        rc = 1; /* nothing frozen */
    if (rc == 0) {
        number = man.logs[0].number;
        first_seq = man.logs[0].first_seq;
        seq_hi = man.logs[1].first_seq - 1;
        rc = fold_log(db, &man, number, first_seq, seq_hi, &f);
    }
    sb.db = db;
    sb.v = v;
    sb.number = number;
    sb.first_seq = first_seq;
    sb.seq_hi = seq_hi;
    if (rc == 0)
        rc = write_segment(db, &f, &sb, &info, &have);
    if (rc == 0) {
        rc = install(db, &f, &sb, have ? &info : NULL, &installed);
        if (!installed && have && idb_seg_path(path, sizeof path, db->dir, number) == 0)
            db->io->unlink(db->io->ctx, path);
    }
    if (installed && idb_log_path(path, sizeof path, db->dir, number) == 0)
        db->io->unlink(db->io->ctx, path); /* readers holding it open keep reading */
    if (!installed && sb.nadds && sb.adds[sb.nadds - 1].shard == (IDB_FILE_SEALBLOB | number))
        idb_unlink_blobs(db, &sb.adds[sb.nadds - 1].shard, 1); /* the seal's own shard */
    idb_blob_writer_abort(sb.bw);
    idb_bdeltas_free(&sb.live);
    free(sb.adds);
    fold_free(&f);
    idb_seg_info_clear(&info);
    idb_view_unref(v);
    idb_manifest_clear(&man);
    idb_lock_release(db->io, fd);
    pthread_mutex_unlock(&db->sealmu);
    if (installed) {
        int due;

        db->seals++;
        pthread_mutex_lock(&db->rmu);
        due = idb_compact_due(&db->man, &db->ccfg);
        pthread_mutex_unlock(&db->rmu);
        if (due)
            idb_compact_kick(db); /* level 0 is over its trigger */
    }
    return rc == 1 ? 0 : rc == 0 ? 1 : rc;
}

/* ---- the background thread ---- */

static void *seal_main(void *arg)
{
    idb *db = arg;

    pthread_mutex_lock(&db->smu);
    while (!db->seal_stop) {
        int rc;

        if (!db->seal_pending) {
            pthread_cond_wait(&db->scv, &db->smu);
            continue;
        }
        db->seal_pending = 0;
        pthread_mutex_unlock(&db->smu);
        while ((rc = idb_seal_step(db)) == 1)
            ;
        pthread_mutex_lock(&db->smu);
        db->seal_error = rc; /* the next kick retries */
    }
    pthread_mutex_unlock(&db->smu);
    return NULL;
}

void idb_seal_kick(idb *db)
{
    if (!db->seal_auto || db->lock_fd[IDB_LOCK_SEAL] < 0)
        return;
    pthread_mutex_lock(&db->smu);
    if (!db->seal_stop) {
        db->seal_pending = 1;
        if (!db->seal_started)
            db->seal_started = pthread_create(&db->seal_thread, NULL, seal_main, db) == 0;
        pthread_cond_signal(&db->scv);
    }
    pthread_mutex_unlock(&db->smu);
}

void idb_seal_stop(idb *db)
{
    int started;

    pthread_mutex_lock(&db->smu);
    db->seal_stop = 1;
    started = db->seal_started;
    pthread_cond_signal(&db->scv);
    pthread_mutex_unlock(&db->smu);
    if (started)
        pthread_join(db->seal_thread, NULL);
}
