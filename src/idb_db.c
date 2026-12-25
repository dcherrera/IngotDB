/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_db.c
 * @brief Implementation of opening, creating and closing a store: the STORE file, the log,
 *        recovery (replay of every committed transaction, torn-tail truncate by the writer),
 *        and applying a transaction's frames to the in-memory state.
 *
 * @status Complete for a single log file and one writer handle per store.
 * @issues None
 * @todo None
 *
 * Store creation order (each step durable before the next names it):
 *   mkdir dir, log/ -> write log/000001.log header, fsync, fsync log/ and dir ->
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

int idb_writer_acquire(idb *db)
{
    int ms = db->lock_timeout_ms == 0 ? IDB_DEFAULT_LOCK_MS : db->lock_timeout_ms;
    struct timespec until;
    int rc = 0;

    clock_gettime(CLOCK_REALTIME, &until);
    if (ms > 0) {
        until.tv_sec += ms / 1000;
        until.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&db->wmu);
    while (db->writer_busy && rc == 0) {
        if (ms < 0 || pthread_cond_timedwait(&db->wcv, &db->wmu, &until) == ETIMEDOUT)
            rc = db->writer_busy ? IDB_EBUSY : 0;
    }
    if (rc == 0)
        db->writer_busy = 1;
    pthread_mutex_unlock(&db->wmu);
    return rc;
}

void idb_writer_release(idb *db)
{
    pthread_mutex_lock(&db->wmu);
    db->writer_busy = 0;
    pthread_cond_signal(&db->wcv);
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
    if (idb_key_get_id(key, klen, &id) == 0 || !idb_schema_table_by_id(db->schema, id))
        return IDB_ECORRUPT;
    if ((kind == IDB_VK_TOMB) != (rlen == 0))
        return IDB_ECORRUPT;
    return idb_mem_add(db->mem, key, klen, f->seq, kind, rest, rlen);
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
    int rc = 0;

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

static int replay_cb(void *arg, const idb_log_txn *txn)
{
    idb *db = arg;
    int rc = idb_apply_txn(db, txn);

    return rc == IDB_ENOMEM ? rc : rc ? IDB_ECORRUPT : 0;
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

/* ---- the log at open ---- */

static int read_whole(const struct idb_io *io, int fd, uint8_t **out, size_t *n)
{
    idb_io_stat_t st;
    uint8_t *buf;
    int rc = io->fstat(io->ctx, fd, &st);

    *out = NULL;
    *n = 0;
    if (rc)
        return idb_io_err(rc);
    if (st.size > (uint64_t)SIZE_MAX / 2)
        return IDB_ENOMEM;
    buf = malloc(st.size ? (size_t)st.size : 1);
    if (!buf)
        return IDB_ENOMEM;
    rc = idb_io_pread_all(io, fd, buf, (size_t)st.size, 0);
    if (rc) {
        free(buf);
        return idb_io_err(rc);
    }
    *out = buf;
    *n = (size_t)st.size;
    return 0;
}

/* Open the log, replay its committed transactions, and (writer only) cut a torn tail. */
static int recover_log(idb *db, char *err, size_t errcap)
{
    const struct idb_io *io = db->io;
    int ro = (db->flags & IDB_OPEN_READONLY) != 0;
    char path[1024];
    uint8_t *buf = NULL;
    size_t n = 0;
    idb_log_scan_result res;
    int rc;

    if (path_join(path, sizeof path, db->dir, IDB_LOG_NAME) != 0)
        return IDB_EARG;
    db->log_fd = io->open(io->ctx, path, ro ? IDB_IO_RDONLY : IDB_IO_RDWR, 0);
    if (db->log_fd < 0) {
        rc = db->log_fd == -ENOENT ? IDB_ECORRUPT : idb_io_err(db->log_fd);
        set_err(err, errcap, "open log", rc);
        return rc;
    }
    rc = read_whole(io, db->log_fd, &buf, &n);
    if (rc == 0 && (idb_log_header_decode(buf, n, &db->log_hdr) != 0 ||
                    memcmp(db->log_hdr.store_id, db->store_id, IDB_STORE_ID_LEN) != 0))
        rc = IDB_ECORRUPT;
    if (rc == 0)
        rc = idb_log_scan(buf, n, db->log_hdr.first_seq, replay_cb, db, &res);
    free(buf);
    if (rc) {
        set_err(err, errcap, "log recovery", rc);
        return rc;
    }
    db->log_end = res.valid_end;
    if (res.torn && !ro) {
        rc = io->ftruncate(io->ctx, db->log_fd, res.valid_end);
        if (rc == 0)
            rc = io->fsync(io->ctx, db->log_fd);
        if (rc) {
            rc = idb_io_err(rc);
            set_err(err, errcap, "truncate torn log tail", rc);
        }
    }
    return rc;
}

/* A writable handle holds LOCK exclusively for its life: one writer handle per store. */
static int take_writer_lock(idb *db)
{
    const struct idb_io *io = db->io;
    char path[1024];
    int rc;

    if (path_join(path, sizeof path, db->dir, "LOCK") != 0)
        return IDB_EARG;
    db->lock_fd = io->open(io->ctx, path, IDB_IO_RDWR | IDB_IO_CREATE, 0600);
    if (db->lock_fd < 0)
        return idb_io_err(db->lock_fd);
    rc = io->flock(io->ctx, db->lock_fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);
    if (rc == -EWOULDBLOCK || rc == -EAGAIN)
        return IDB_EBUSY;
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
    rc = io->is_remote(io->ctx, db->dir);
    if (rc)
        return rc > 0 ? IDB_EREMOTEFS : idb_io_err(rc);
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

    if (!db)
        return NULL;
    db->io = idb_io_from_opts(o);
    db->flags = o ? o->flags : 0;
    db->sync = o && o->sync ? o->sync : IDB_SYNC_DATA;
    db->lock_timeout_ms = o ? o->lock_timeout_ms : 0;
    db->log_fd = db->lock_fd = -1;
    db->dir = malloc(strlen(dir) + 1);
    db->mem = idb_mem_new();
    db->schema = idb_schema_new();
    if (!db->dir || !db->mem || !db->schema) {
        free(db->dir);
        idb_mem_free(db->mem);
        idb_schema_free(db->schema);
        free(db);
        return NULL;
    }
    strcpy(db->dir, dir);
    pthread_rwlock_init(&db->rw, NULL);
    pthread_mutex_init(&db->wmu, NULL);
    pthread_cond_init(&db->wcv, NULL);
    return db;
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
        rc = take_writer_lock(db);
        if (rc) {
            set_err(err, errcap, "LOCK", rc);
            goto fail;
        }
    }
    rc = fresh ? create_store(db) : 0;
    if (rc == 0)
        rc = read_store_file(db);
    if (rc) {
        set_err(err, errcap, fresh ? "create store" : "read STORE", rc);
        goto fail;
    }
    rc = recover_log(db, err, errcap);
    if (rc)
        goto fail;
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
    if (db->log_fd >= 0)
        db->io->close(db->io->ctx, db->log_fd);
    if (db->lock_fd >= 0)
        db->io->close(db->io->ctx, db->lock_fd); /* releases the flock */
    idb_mem_free(db->mem);
    idb_schema_free(db->schema);
    free(db->counters.v);
    pthread_rwlock_destroy(&db->rw);
    pthread_mutex_destroy(&db->wmu);
    pthread_cond_destroy(&db->wcv);
    free(db->dir);
    free(db);
}
