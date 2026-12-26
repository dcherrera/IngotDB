/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_db.c
 * @brief Implementation of opening, creating and closing a store: the STORE file, the first log
 *        and manifest, the lock files, the first refresh (replay of every committed
 *        transaction), and applying a transaction's frames to the in-memory state.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Store creation order, under LOCK (each step durable before the next names it):
 *   mkdir dir, log/ -> write log/000001.log header, fsync, fsync log/ and dir ->
 *   install MANIFEST-000001 + CURRENT (idb_manifest_install) ->
 *   write STORE.tmp, fsync, rename to STORE, fsync dir.
 * STORE present = the store exists; a crash before that leaves a directory the next create
 * finishes.
 */
#include "idb_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <unistd.h>
#if defined(__APPLE__)
#include <sys/random.h>
#endif

#include "idb_key.h"
#include "idb_lock.h"
#include "idb_manifest.h"

#define STORE_FORMAT 1

/* ---- small helpers ---- */

int64_t *idb_counter_find(idb_counters *c, uint64_t table_id)
{
    for (int i = 0; i < c->n; i++) {
        if (c->v[i].table_id == table_id)
            return &c->v[i].last;
    }
    return NULL;
}

int idb_counter_set(idb_counters *c, uint64_t table_id, int64_t last)
{
    int64_t *p = idb_counter_find(c, table_id);

    if (p) {
        *p = last;
        return 0;
    }
    if (c->n == c->cap) {
        int cap = c->cap ? c->cap * 2 : 8;
        idb_counter *v = realloc(c->v, (size_t)cap * sizeof(*v));

        if (!v)
            return IDB_ENOMEM;
        c->v = v;
        c->cap = cap;
    }
    c->v[c->n].table_id = table_id;
    c->v[c->n].last = last;
    c->n++;
    return 0;
}

uint64_t idb_wall_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void set_err(char *err, size_t cap, const char *what, int rc)
{
    if (err && cap)
        snprintf(err, cap, "%s: %s", what, idb_error_name(rc));
}

static int path_join(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s/%s", dir, name);

    return n > 0 && (size_t)n < cap ? 0 : IDB_EARG;
}

int idb_log_path(char *out, size_t cap, const char *dir, uint64_t number)
{
    int n = snprintf(out, cap, "%s/log/%06llu.log", dir, (unsigned long long)number);

    return n > 0 && (size_t)n < cap ? 0 : IDB_EARG;
}

static struct timespec abs_after_ms(int ms)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000L;
    }
    return t;
}

/*
 * A waiting seal or compaction install goes first: a busy writer thread never starves it. A
 * write transaction that finds the slot held by, or promised to, such an install waits for it
 * (up to IDB_MAINT_GRACE_MS) whatever lock_timeout_ms says: the store's own upkeep is not
 * another writer, and a no-wait write must not fail on it (spec §12, maintenance holds). An
 * install itself waits up to IDB_MAINT_GRACE_MS too, so no-wait writers never starve it.
 */
int idb_writer_acquire(idb *db, int prio)
{
    int ms = prio ? IDB_MAINT_GRACE_MS /* a background thread: it may wait */
             : db->lock_timeout_ms == 0 ? IDB_DEFAULT_LOCK_MS : db->lock_timeout_ms;
    struct timespec until = abs_after_ms(ms > 0 ? ms : 0), grace = abs_after_ms(IDB_MAINT_GRACE_MS);
    int rc = 0;

    pthread_mutex_lock(&db->wmu);
    db->prio_waiting += prio;
    while ((db->writer_busy || (!prio && db->prio_waiting)) && rc == 0) {
        int upkeep = !prio && (db->writer_busy ? db->slot_maint : db->prio_waiting > 0);

        if (upkeep) {
            if (pthread_cond_timedwait(&db->wcv, &db->wmu, &grace) == ETIMEDOUT)
                rc = IDB_EBUSY;
        } else if (ms < 0 || pthread_cond_timedwait(&db->wcv, &db->wmu, &until) == ETIMEDOUT) {
            rc = db->writer_busy || (!prio && db->prio_waiting) ? IDB_EBUSY : 0;
        }
    }
    db->prio_waiting -= prio;
    if (rc == 0) {
        db->writer_busy = 1;
        db->slot_maint = prio;
    }
    pthread_mutex_unlock(&db->wmu);
    return rc;
}

void idb_writer_release(idb *db)
{
    pthread_mutex_lock(&db->wmu);
    db->writer_busy = 0;
    db->slot_maint = 0;
    pthread_cond_broadcast(&db->wcv); /* the seal and the writers wait on one condition */
    pthread_mutex_unlock(&db->wmu);
}

/* ---- applying frames (replay and commit share this) ---- */

/* uvarint keylen ‖ key ‖ rest. */
static int split_keyed(const idb_frame *f, const uint8_t **key, size_t *klen,
                       const uint8_t **rest, size_t *rlen)
{
    idb_rd r = idb_rd_init(f->payload, f->len);

    *key = idb_rd_str(&r, klen);
    if (r.bad || *klen == 0)
        return IDB_ECORRUPT;
    *rest = r.p;
    *rlen = idb_rd_left(&r);
    return 0;
}

static int apply_row_frame(idb *db, const idb_frame *f)
{
    const uint8_t *key, *rest;
    size_t klen, rlen;
    uint64_t id;
    int kind = f->type == IDB_FR_PUT ? IDB_VK_PUT
               : f->type == IDB_FR_DELETE ? IDB_VK_TOMB : IDB_VK_APPEND;

    if (split_keyed(f, &key, &klen, &rest, &rlen) != 0)
        return IDB_ECORRUPT;
    if (idb_key_get_id(key, klen, &id) == 0 || !idb_schema_owner(db->schema, id, NULL))
        return IDB_ECORRUPT; /* a key of no table or index */
    if ((kind == IDB_VK_TOMB) != (rlen == 0))
        return IDB_ECORRUPT;
    return idb_mem_add(db->view->mem, key, klen, f->seq, kind, rest, rlen);
}

static int apply_schema_frame(idb *db, const idb_frame *f)
{
    idb_schema *s;
    int rc = idb_schema_decode(f->payload, f->len, &s);

    if (rc)
        return rc;
    if (s->gen != db->schema->gen + 1 || s->next_obj_id < db->schema->next_obj_id) {
        idb_schema_free(s);
        return IDB_ECORRUPT;
    }
    s->older = db->schema;
    db->schema = s;
    return 0;
}

static int apply_next_id_frame(idb *db, const idb_frame *f)
{
    idb_rd r = idb_rd_init(f->payload, f->len);
    uint64_t id = idb_rd_uvarint(&r);
    int64_t last = (int64_t)idb_rd_u64le(&r);
    const idb_stable *t = idb_schema_table_by_id(db->schema, id);
    int64_t *cur = idb_counter_find(&db->counters, id);

    if (r.bad || idb_rd_left(&r) || !t || !(t->flags & IDB_KEY_AUTO))
        return IDB_ECORRUPT;
    if (cur && last <= *cur)
        return IDB_ECORRUPT; /* ids only move up */
    return idb_counter_set(&db->counters, id, last);
}

int idb_apply_txn(idb *db, const idb_log_txn *txn)
{
    int rc = idb_apply_open_blobs(db, txn); /* first: a missing shard changes nothing */

    for (int i = 0; i < txn->nframes && rc == 0; i++) {
        const idb_frame *f = &txn->frames[i];

        switch (f->type) {
        case IDB_FR_PUT:
        case IDB_FR_DELETE:
        case IDB_FR_APPEND:
            rc = apply_row_frame(db, f);
            break;
        case IDB_FR_SCHEMA:
            rc = apply_schema_frame(db, f);
            break;
        case IDB_FR_NEXT_ID:
            rc = apply_next_id_frame(db, f);
            break;
        default:
            rc = IDB_ECORRUPT; /* range_delete is reserved: never written yet */
            break;
        }
    }
    if (rc == 0)
        db->last_seq = txn->seq;
    return rc;
}

/* ---- the STORE file ---- */

static void hex16(char out[33], const uint8_t id[16])
{
    static const char hx[] = "0123456789abcdef";

    for (int i = 0; i < 16; i++) {
        out[2 * i] = hx[id[i] >> 4];
        out[2 * i + 1] = hx[id[i] & 15];
    }
    out[32] = '\0';
}

static int unhex16(uint8_t id[16], const char *s)
{
    for (int i = 0; i < 32; i++) {
        char c = s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;

        if (v < 0)
            return IDB_ECORRUPT;
        if (i % 2 == 0)
            id[i / 2] = (uint8_t)(v << 4);
        else
            id[i / 2] |= (uint8_t)v;
    }
    return 0;
}

static int read_small(const struct idb_io *io, const char *path, char *buf, size_t cap,
                      size_t *n)
{
    idb_io_stat_t st;
    int fd = io->open(io->ctx, path, IDB_IO_RDONLY, 0), rc;

    if (fd < 0)
        return idb_io_err(fd);
    rc = io->fstat(io->ctx, fd, &st);
    if (rc == 0 && st.size >= cap)
        rc = -EFBIG;
    if (rc == 0)
        rc = idb_io_pread_all(io, fd, buf, (size_t)st.size, 0);
    io->close(io->ctx, fd);
    if (rc)
        return rc == -EFBIG ? IDB_ECORRUPT : idb_io_err(rc);
    buf[st.size] = '\0';
    *n = (size_t)st.size;
    return 0;
}

static int read_store_file(idb *db)
{
    char path[1024], buf[256], hex[33];
    unsigned format;
    unsigned long long created;
    size_t n = 0;
    int used = 0, rc;

    if (path_join(path, sizeof path, db->dir, "STORE") != 0)
        return IDB_EARG;
    rc = read_small(db->io, path, buf, sizeof buf, &n);
    if (rc)
        return rc;
    if (sscanf(buf, "IngotDB store\nformat %u\nid %32[0-9a-f]\ncreated %llu\n%n", &format,
               hex, &created, &used) != 3 || (size_t)used != n || strlen(hex) != 32)
        return IDB_ECORRUPT;
    if (format != STORE_FORMAT)
        return IDB_ECORRUPT;
    /* exactly the text a create writes, nothing looser */
    if (snprintf(path, sizeof path, "IngotDB store\nformat %u\nid %s\ncreated %llu\n", format,
                 hex, created) != (int)n || memcmp(path, buf, n) != 0)
        return IDB_ECORRUPT;
    return unhex16(db->store_id, hex);
}

/* Write path with data, fsync, close (path must not exist; a stale one is replaced). */
static int write_new_file(const struct idb_io *io, const char *path, const void *p, size_t n)
{
    int fd, rc;

    io->unlink(io->ctx, path);
    fd = io->open(io->ctx, path, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600);
    if (fd < 0)
        return fd;
    rc = idb_io_pwrite_all(io, fd, p, n, 0);
    if (rc == 0)
        rc = io->fsync(io->ctx, fd);
    io->close(io->ctx, fd);
    return rc;
}

/* MANIFEST-000001: the empty checkpoint (next_seq 1, empty schema) and log 1, active. */
static int install_first_manifest(idb *db)
{
    idb_manifest m = {0};
    idb_schema *empty = idb_schema_new();
    idb_buf b = {0};
    int rc;

    if (!empty)
        return IDB_ENOMEM;
    idb_schema_encode(empty, &b);
    idb_schema_free(empty);
    if (b.failed) {
        idb_buf_free(&b);
        return IDB_ENOMEM;
    }
    m.gen = 1;
    m.next_seq = 1;
    m.schema = b.p;
    m.nschema = b.len;
    rc = idb_manifest_add_log(&m, 1, 1, IDB_LOG_ACTIVE);
    if (rc == 0)
        rc = idb_manifest_install(db->io, db->dir, &m, db->sync == IDB_SYNC_FULL);
    idb_manifest_clear(&m); /* frees b.p */
    return rc;
}

static int create_store(idb *db)
{
    const struct idb_io *io = db->io;
    char path[1024], tmp[1024], text[160], hex[33];
    uint8_t hdr[IDB_LOG_HDR_SIZE];
    idb_log_header h = {0};
    int rc, n;

    if (getentropy(db->store_id, sizeof db->store_id) != 0)
        return IDB_EIO;
    if (path_join(path, sizeof path, db->dir, "log") != 0)
        return IDB_EARG;
    rc = io->mkdir(io->ctx, path, 0700);
    if (rc && rc != -EEXIST)
        return idb_io_err(rc);
    h.first_seq = 1;
    memcpy(h.store_id, db->store_id, sizeof h.store_id);
    idb_log_header_encode(hdr, &h);
    path_join(tmp, sizeof tmp, db->dir, IDB_LOG_NAME);
    rc = write_new_file(io, tmp, hdr, sizeof hdr);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, path);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, db->dir);
    if (rc)
        return idb_io_err(rc);
    rc = install_first_manifest(db);
    if (rc)
        return rc;
    hex16(hex, db->store_id);
    n = snprintf(text, sizeof text, "IngotDB store\nformat %d\nid %s\ncreated %llu\n",
                 STORE_FORMAT, hex, (unsigned long long)idb_wall_us());
    path_join(tmp, sizeof tmp, db->dir, "STORE.tmp");
    path_join(path, sizeof path, db->dir, "STORE");
    rc = write_new_file(io, tmp, text, (size_t)n);
    if (rc == 0)
        rc = io->rename(io->ctx, tmp, path);
    if (rc == 0)
        rc = io->sync_dir(io->ctx, db->dir);
    return rc ? idb_io_err(rc) : 0;
}

/* The directory exists (creating it when asked) and is local. */
static int prepare_dir(idb *db, int *fresh)
{
    const struct idb_io *io = db->io;
    idb_io_stat_t st;
    char path[1024];
    int rc = io->stat(io->ctx, db->dir, &st);

    *fresh = 0;
    if (rc == -ENOENT && (db->flags & IDB_OPEN_CREATE) && !(db->flags & IDB_OPEN_READONLY)) {
        rc = io->mkdir(io->ctx, db->dir, 0700);
        if (rc && rc != -EEXIST)
            return idb_io_err(rc);
        rc = io->stat(io->ctx, db->dir, &st);
    }
    if (rc)
        return idb_io_err(rc);
    if ((st.mode & 0170000) != 0040000)
        return IDB_EARG;
    rc = idb_lock_check_local(io, db->dir);
    if (rc)
        return rc;
    if (path_join(path, sizeof path, db->dir, "STORE") != 0)
        return IDB_EARG;
    rc = io->stat(io->ctx, path, &st);
    if (rc == -ENOENT) {
        if (!(db->flags & IDB_OPEN_CREATE) || (db->flags & IDB_OPEN_READONLY))
            return IDB_ENOTFOUND;
        *fresh = 1;
        return 0;
    }
    return rc ? idb_io_err(rc) : 0;
}

static int check_opts(const idb_opts *o)
{
    if (!o)
        return 0;
    for (size_t i = 0; i < sizeof o->reserved / sizeof o->reserved[0]; i++) {
        if (o->reserved[i])
            return IDB_EARG;
    }
    if (o->flags & ~(uint32_t)(IDB_OPEN_CREATE | IDB_OPEN_READONLY))
        return IDB_EARG;
    if (o->sync < IDB_SYNC_DEFAULT || o->sync > IDB_SYNC_FULL)
        return IDB_EARG;
    return 0;
}

static idb *new_handle(const char *dir, const idb_opts *o)
{
    idb *db = calloc(1, sizeof(*db));
    idb_mem *mem;

    if (!db)
        return NULL;
    db->io = idb_io_from_opts(o);
    db->flags = o ? o->flags : 0;
    db->sync = o && o->sync ? o->sync : IDB_SYNC_DATA;
    db->lock_timeout_ms = o ? o->lock_timeout_ms : 0;
    db->log_limit = IDB_LOG_FREEZE_BYTES;
    db->log_age_us = IDB_LOG_FREEZE_AGE_US;
    db->seal_auto = idb_seal_default;
    db->compact_auto = idb_compact_default;
    db->ccfg = idb_compact_cfg_default();
    db->log_fd = db->cur_fd = -1;
    for (int i = 0; i < IDB_LOCK_COUNT; i++)
        db->lock_fd[i] = -1;
    db->dir = malloc(strlen(dir) + 1);
    mem = idb_mem_new();
    db->view = mem ? idb_view_new(mem, 1) : NULL;
    db->schema = idb_schema_new();
    db->cache = idb_cache_new(o ? o->cache_bytes : 0);
    if (!db->dir || !db->view || !db->schema || !db->cache) {
        free(db->dir);
        if (db->view)
            idb_view_unref(db->view);
        else
            idb_mem_free(mem);
        idb_schema_free(db->schema);
        idb_cache_free(db->cache);
        free(db);
        return NULL;
    }
    strcpy(db->dir, dir);
    pthread_rwlock_init(&db->rw, NULL);
    pthread_mutex_init(&db->wmu, NULL);
    pthread_cond_init(&db->wcv, NULL);
    pthread_mutex_init(&db->rmu, NULL);
    pthread_mutex_init(&db->smu, NULL);
    pthread_cond_init(&db->scv, NULL);
    pthread_mutex_init(&db->sealmu, NULL);
    pthread_mutex_init(&db->cmu, NULL);
    pthread_cond_init(&db->ccv, NULL);
    pthread_mutex_init(&db->compactmu, NULL);
    return db;
}

/* A writable handle opens LOCK, SEAL and COMPACT (creating them), holding none of them. */
static int open_lock_files(idb *db)
{
    for (int i = 0; i < IDB_LOCK_COUNT; i++) {
        db->lock_fd[i] = idb_lock_open(db->io, db->dir, i);
        if (db->lock_fd[i] < 0) {
            int rc = db->lock_fd[i];

            db->lock_fd[i] = -1;
            return rc;
        }
    }
    return 0;
}

/* Create the store under LOCK, unless another process created it while we waited. */
static int create_locked(idb *db)
{
    char path[1024];
    idb_io_stat_t st;
    int rc = idb_lock_take(db->io, db->lock_fd[IDB_LOCK_WRITE],
                           idb_lock_deadline(db->lock_timeout_ms));

    if (rc)
        return rc;
    rc = path_join(path, sizeof path, db->dir, "STORE");
    if (rc == 0) {
        rc = db->io->stat(db->io->ctx, path, &st);
        rc = rc == -ENOENT ? create_store(db) : rc ? idb_io_err(rc) : 0;
    }
    idb_lock_release(db->io, db->lock_fd[IDB_LOCK_WRITE]);
    return rc;
}

/* The first refresh replays every log. A writable handle that gets LOCK at once also cuts a
 * crashed writer's torn tail now; otherwise the next write transaction's catch-up does. */
static int first_refresh(idb *db)
{
    int fd = db->lock_fd[IDB_LOCK_WRITE], mfd = db->lock_fd[IDB_LOCK_MAINT], rc;

    if (fd < 0 || idb_lock_take_maint(db->io, fd, mfd, -1) != 0)
        return idb_refresh(db, 0);
    rc = idb_refresh(db, 1);
    idb_lock_release_maint(db->io, fd, mfd);
    if (rc == 0 && db->man.nlogs > 1)
        idb_seal_kick(db); /* frozen logs a crashed or closed process left unsealed */
    return rc;
}

int idb_open(const char *dir, const idb_opts *o, idb **out, char *err, size_t errcap)
{
    idb *db;
    int fresh = 0, rc;

    if (err && errcap)
        err[0] = '\0';
    if (out)
        *out = NULL;
    if (!dir || !*dir || !out || strlen(dir) > 900)
        return IDB_EARG;
    rc = check_opts(o);
    if (rc)
        return rc;
    db = new_handle(dir, o);
    if (!db)
        return IDB_ENOMEM;
    rc = prepare_dir(db, &fresh);
    if (rc) {
        set_err(err, errcap, "open directory", rc);
        goto fail;
    }
    if (!(db->flags & IDB_OPEN_READONLY)) {
        rc = open_lock_files(db);
        if (rc) {
            set_err(err, errcap, "lock files", rc);
            goto fail;
        }
    }
    rc = fresh ? create_locked(db) : 0;
    if (rc == 0)
        rc = read_store_file(db);
    if (rc) {
        set_err(err, errcap, fresh ? "create store" : "read STORE", rc);
        goto fail;
    }
    rc = first_refresh(db);
    if (rc) {
        set_err(err, errcap, "recovery", rc);
        goto fail;
    }
    *out = db;
    return 0;
fail:
    idb_close(db);
    return rc;
}

void idb_close(idb *db)
{
    if (!db)
        return;
    idb_compact_stop(db);
    idb_seal_stop(db);
    idb_refresh_close(db);
    for (int i = 0; i < IDB_LOCK_COUNT; i++) {
        if (db->lock_fd[i] >= 0)
            db->io->close(db->io->ctx, db->lock_fd[i]); /* releases any flock */
    }
    idb_view_unref(db->view);
    idb_cache_free(db->cache); /* after the last segment unpins its blocks */
    idb_schema_free(db->schema);
    free(db->counters.v);
    pthread_rwlock_destroy(&db->rw);
    pthread_mutex_destroy(&db->wmu);
    pthread_cond_destroy(&db->wcv);
    pthread_mutex_destroy(&db->rmu);
    pthread_mutex_destroy(&db->smu);
    pthread_cond_destroy(&db->scv);
    pthread_mutex_destroy(&db->sealmu);
    pthread_mutex_destroy(&db->cmu);
    pthread_cond_destroy(&db->ccv);
    pthread_mutex_destroy(&db->compactmu);
    free(db->dir);
    free(db);
}
