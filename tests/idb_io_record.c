/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_io_record.c
 * @brief The recording I/O backend and the power-cut images of spec §14.2 suite 3 (see
 *        idb_io_record.h for the model).
 *
 * @status Used by test_idb_powerloss.
 * @issues None
 * @todo None
 *
 * Two halves. Recording (the rec_io_* calls) passes every call to POSIX and appends the ones
 * that change files to the trace, naming files by inode number (this file's own, not the
 * kernel's) so a write after a rename still lands in the right file. Replay (rp_*) walks the
 * trace into per-inode durable bytes + writes pending since the last fsync, and per-path
 * current and durable names; rec_cut seeks it to op k (forward from where it is, so cuts in
 * increasing k cost one pass) and writes the image.
 */
#include "idb_io_record.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test_rng.h"

enum { R_CREATE, R_WRITE, R_TRUNC, R_FSYNC, R_RENAME, R_UNLINK, R_SYNCDIR, R_MKDIR, R_MARK };

typedef struct {
    int kind;
    int ino;
    uint64_t off, len;  /* R_WRITE: offset, bytes; R_TRUNC: len = the new size; R_MARK: len = n,
                           off = durable */
    size_t data;        /* R_WRITE: where its bytes are in the arena */
    char *a, *b;        /* paths relative to the store (R_CREATE, R_RENAME, R_UNLINK, dirs) */
} rop;

#define REC_DIR (-2) /* the ino of a directory's name */

typedef struct {
    char *rel;
    int ino;         /* REC_DIR for a directory */
} rname;

typedef struct {
    rname *v;
    int n, cap;
} rnames;

typedef struct {
    uint8_t *p;
    size_t len, cap;
} rbytes;

typedef struct {
    rbytes dur;         /* replay: the bytes as of the last fsync */
    size_t *pend;       /* replay: ops (R_WRITE / R_TRUNC) since then */
    int npend, cappend;
} rino;

#define REC_MAXFD 4096

static struct {
    pthread_mutex_t mu;
    const struct idb_io *base;
    struct idb_io vt;
    char root[1024];
    size_t rootlen;
    int fd_ino[REC_MAXFD];         /* live: inode of each fd, -1 = not recorded */
    rnames live;                   /* live: the names now */
    rnames seeded;                 /* the names at rec_start */
    rop *ops;
    size_t nops, capops;
    rbytes arena;                  /* write data */
    rbytes *seed;                  /* per inode: the bytes at rec_start (empty for new ones) */
    int ninos, capinos;
    /* replay */
    size_t pos;
    rino *rp;
    int nrp;
    rnames cur, dur;
    size_t *vol;                   /* name ops no dir fsync has covered yet (indexes) */
    size_t nvol, capvol;
    int oom;
} R;

/* ---- small helpers ---- */

static int bytes_reserve(rbytes *b, size_t len)
{
    if (len <= b->cap)
        return 0;
    size_t cap = b->cap ? b->cap : 4096;
    uint8_t *p;

    while (cap < len)
        cap *= 2;
    p = realloc(b->p, cap);
    if (!p)
        return R.oom = 1, -1;
    b->p = p;
    b->cap = cap;
    return 0;
}

/* Write len bytes of p at off (the gap before it reads as zeros). */
static void bytes_write(rbytes *b, uint64_t off, const void *p, size_t len)
{
    if (bytes_reserve(b, (size_t)off + len))
        return;
    if (off > b->len)
        memset(b->p + b->len, 0, (size_t)off - b->len);
    memcpy(b->p + off, p, len);
    if (off + len > b->len)
        b->len = (size_t)off + len;
}

static void bytes_trunc(rbytes *b, uint64_t len)
{
    if (len > b->len && bytes_reserve(b, (size_t)len) == 0)
        memset(b->p + b->len, 0, (size_t)len - b->len);
    if (len <= b->len || b->cap >= len)
        b->len = (size_t)len;
}

static int names_find(const rnames *s, const char *rel)
{
    for (int i = 0; i < s->n; i++) {
        if (strcmp(s->v[i].rel, rel) == 0)
            return i;
    }
    return -1;
}

static void names_set(rnames *s, const char *rel, int ino)
{
    int i = names_find(s, rel);

    if (i >= 0) {
        s->v[i].ino = ino;
        return;
    }
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 64;
        rname *v = realloc(s->v, (size_t)cap * sizeof *v);

        if (!v) {
            R.oom = 1;
            return;
        }
        s->v = v;
        s->cap = cap;
    }
    s->v[s->n].rel = strdup(rel);
    s->v[s->n].ino = ino;
    if (!s->v[s->n].rel)
        R.oom = 1;
    else
        s->n++;
}

static void names_del(rnames *s, const char *rel)
{
    int i = names_find(s, rel);

    if (i < 0)
        return;
    free(s->v[i].rel);
    s->v[i] = s->v[--s->n];
}

static void names_free(rnames *s)
{
    for (int i = 0; i < s->n; i++)
        free(s->v[i].rel);
    free(s->v);
    memset(s, 0, sizeof *s);
}

/* 1 when rel is directly in directory dir ("" = the root). */
static int in_dir(const char *rel, const char *dir)
{
    const char *slash = strrchr(rel, '/');
    size_t n = slash ? (size_t)(slash - rel) : 0;

    return strlen(dir) == n && strncmp(rel, dir, n) == 0;
}

/* The path relative to the store, or NULL when it is outside it. "" = the store itself. */
static const char *rel_of(const char *path)
{
    if (strncmp(path, R.root, R.rootlen) != 0)
        return NULL;
    if (path[R.rootlen] == '\0')
        return "";
    return path[R.rootlen] == '/' ? path + R.rootlen + 1 : NULL;
}

static int new_ino(void)
{
    if (R.ninos == R.capinos) {
        int cap = R.capinos ? R.capinos * 2 : 64;
        rbytes *s = realloc(R.seed, (size_t)cap * sizeof *s);

        if (!s)
            return R.oom = 1, -1;
        memset(s + R.ninos, 0, (size_t)(cap - R.ninos) * sizeof *s);
        R.seed = s;
        R.capinos = cap;
    }
    return R.ninos++;
}

static rop *add_op(int kind)
{
    if (R.nops == R.capops) {
        size_t cap = R.capops ? R.capops * 2 : 1024;
        rop *v = realloc(R.ops, cap * sizeof *v);

        if (!v)
            return R.oom = 1, NULL;
        R.ops = v;
        R.capops = cap;
    }
    memset(&R.ops[R.nops], 0, sizeof R.ops[0]);
    R.ops[R.nops].kind = kind;
    R.ops[R.nops].ino = -1;
    return &R.ops[R.nops++];
}

/* ---- recording ---- */

static int rec_open(void *ctx, const char *path, uint32_t flags, uint32_t mode)
{
    const char *rel = rel_of(path);
    int fd = R.base->open(R.base->ctx, path, flags, mode);

    (void)ctx;
    if (fd < 0 || !rel || (flags & IDB_IO_DIR) || fd >= REC_MAXFD)
        return fd;
    pthread_mutex_lock(&R.mu);
    int i = names_find(&R.live, rel), ino;

    if (i >= 0) {
        ino = R.live.v[i].ino;
    } else { /* a new file (or one the store never named: it starts empty either way) */
        rop *o;

        ino = new_ino();
        names_set(&R.live, rel, ino);
        if ((o = add_op(R_CREATE))) {
            o->ino = ino;
            o->a = strdup(rel);
        }
    }
    R.fd_ino[fd] = ino;
    pthread_mutex_unlock(&R.mu);
    return fd;
}

static int rec_close(void *ctx, int fd)
{
    (void)ctx;
    if (fd >= 0 && fd < REC_MAXFD) {
        pthread_mutex_lock(&R.mu);
        R.fd_ino[fd] = -1;
        pthread_mutex_unlock(&R.mu);
    }
    return R.base->close(R.base->ctx, fd);
}

static int fd_ino(int fd)
{
    return fd >= 0 && fd < REC_MAXFD ? R.fd_ino[fd] : -1;
}

static void record_write(int fd, const void *buf, ssize_t n, uint64_t off)
{
    rop *o;

    if (n <= 0 || fd_ino(fd) < 0)
        return;
    pthread_mutex_lock(&R.mu);
    if (bytes_reserve(&R.arena, R.arena.len + (size_t)n) == 0 && (o = add_op(R_WRITE))) {
        o->ino = fd_ino(fd);
        o->off = off;
        o->len = (uint64_t)n;
        o->data = R.arena.len;
        memcpy(R.arena.p + R.arena.len, buf, (size_t)n);
        R.arena.len += (size_t)n;
    }
    pthread_mutex_unlock(&R.mu);
}

/* (The library writes with pwrite only; a write() is recorded at the offset it started at,
 * which is right for every fd not opened IDB_IO_APPEND, and the store opens none so.) */
static ssize_t rec_write(void *ctx, int fd, const void *buf, size_t len)
{
    off_t at = lseek(fd, 0, SEEK_CUR);
    ssize_t n = R.base->write(R.base->ctx, fd, buf, len);

    (void)ctx;
    if (at >= 0)
        record_write(fd, buf, n, (uint64_t)at);
    return n;
}

static ssize_t rec_pwrite(void *ctx, int fd, const void *buf, size_t len, uint64_t off)
{
    ssize_t n = R.base->pwrite(R.base->ctx, fd, buf, len, off);

    (void)ctx;
    record_write(fd, buf, n, off);
    return n;
}

static void record_ino_op(int kind, int fd, uint64_t len)
{
    rop *o;

    if (fd_ino(fd) < 0)
        return;
    pthread_mutex_lock(&R.mu);
    if ((o = add_op(kind))) {
        o->ino = fd_ino(fd);
        o->len = len;
    }
    pthread_mutex_unlock(&R.mu);
}

static int rec_fsync(void *ctx, int fd)
{
    int rc = R.base->fsync(R.base->ctx, fd);

    (void)ctx;
    if (rc == 0)
        record_ino_op(R_FSYNC, fd, 0);
    return rc;
}

static int rec_fdatasync(void *ctx, int fd)
{
    int rc = R.base->fdatasync(R.base->ctx, fd);

    (void)ctx;
    if (rc == 0)
        record_ino_op(R_FSYNC, fd, 0);
    return rc;
}

static int rec_full_fsync(void *ctx, int fd)
{
    int rc = R.base->full_fsync(R.base->ctx, fd);

    (void)ctx;
    if (rc == 0)
        record_ino_op(R_FSYNC, fd, 0);
    return rc;
}

static int rec_ftruncate(void *ctx, int fd, uint64_t len)
{
    int rc = R.base->ftruncate(R.base->ctx, fd, len);

    (void)ctx;
    if (rc == 0)
        record_ino_op(R_TRUNC, fd, len);
    return rc;
}

/* A namespace op on paths a (and b). */
static void record_names(int kind, const char *a, const char *b)
{
    const char *ra = rel_of(a), *rb = b ? rel_of(b) : NULL;
    rop *o;

    if (!ra || (b && !rb))
        return;
    pthread_mutex_lock(&R.mu);
    int ino = -1;

    if (kind == R_RENAME) {
        int i = names_find(&R.live, ra);

        if (i >= 0) {
            ino = R.live.v[i].ino;
            names_del(&R.live, ra);
            names_set(&R.live, rb, ino);
        }
    } else if (kind == R_UNLINK) {
        names_del(&R.live, ra);
    } else if (kind == R_MKDIR) {
        ino = REC_DIR;
        names_set(&R.live, ra, REC_DIR);
    }
    if ((o = add_op(kind))) {
        o->ino = ino;
        o->a = strdup(ra);
        o->b = rb ? strdup(rb) : NULL;
    }
    pthread_mutex_unlock(&R.mu);
}

static int rec_rename(void *ctx, const char *from, const char *to)
{
    int rc = R.base->rename(R.base->ctx, from, to);

    (void)ctx;
    if (rc == 0)
        record_names(R_RENAME, from, to);
    return rc;
}

static int rec_unlink(void *ctx, const char *path)
{
    int rc = R.base->unlink(R.base->ctx, path);

    (void)ctx;
    if (rc == 0)
        record_names(R_UNLINK, path, NULL);
    return rc;
}

static int rec_mkdir(void *ctx, const char *path, uint32_t mode)
{
    int rc = R.base->mkdir(R.base->ctx, path, mode);

    (void)ctx;
    if (rc == 0)
        record_names(R_MKDIR, path, NULL);
    return rc;
}

static int rec_sync_dir(void *ctx, const char *path)
{
    int rc = R.base->sync_dir(R.base->ctx, path);

    (void)ctx;
    if (rc == 0)
        record_names(R_SYNCDIR, path, NULL);
    return rc;
}

/* Calls that change nothing on disk: passed on as they are. */
static ssize_t rec_read(void *c, int fd, void *b, size_t n) { (void)c; return R.base->read(R.base->ctx, fd, b, n); }
static ssize_t rec_pread(void *c, int fd, void *b, size_t n, uint64_t o) { (void)c; return R.base->pread(R.base->ctx, fd, b, n, o); }
static int rec_fstat(void *c, int fd, idb_io_stat_t *s) { (void)c; return R.base->fstat(R.base->ctx, fd, s); }
static int rec_stat(void *c, const char *p, idb_io_stat_t *s) { (void)c; return R.base->stat(R.base->ctx, p, s); }
static int rec_rmdir(void *c, const char *p) { (void)c; return R.base->rmdir(R.base->ctx, p); }
static int rec_list(void *c, const char *p, idb_io_list_cb cb, void *a) { (void)c; return R.base->list(R.base->ctx, p, cb, a); }
static int rec_mmap(void *c, int fd, size_t n, const void **o) { (void)c; return R.base->mmap(R.base->ctx, fd, n, o); }
static int rec_munmap(void *c, const void *p, size_t n) { (void)c; return R.base->munmap(R.base->ctx, p, n); }
static int rec_flock(void *c, int fd, int op) { (void)c; return R.base->flock(R.base->ctx, fd, op); }
static int rec_is_remote(void *c, const char *p) { (void)c; return R.base->is_remote(R.base->ctx, p); }

/* Take the files of directory rel (and, at the root, its subdirectories) as durable. */
static int seed_dir(const char *rel)
{
    char path[2048];
    DIR *d;
    struct dirent *e;

    if (snprintf(path, sizeof path, "%s%s%s", R.root, *rel ? "/" : "", rel) >= (int)sizeof path)
        return -1;
    if (*rel)
        names_set(&R.live, rel, REC_DIR);
    if (!(d = opendir(path)))
        return -1;
    while ((e = readdir(d))) {
        char sub[1024], full[3072];
        struct stat st;
        int ino;

        if (e->d_name[0] == '.')
            continue;
        if (snprintf(sub, sizeof sub, "%s%s%s", rel, *rel ? "/" : "", e->d_name) >= (int)sizeof sub ||
            snprintf(full, sizeof full, "%s/%s", R.root, sub) >= (int)sizeof full || stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (!*rel)
                seed_dir(sub);
            continue;
        }
        ino = new_ino();
        if (ino < 0)
            break;
        names_set(&R.live, sub, ino);
        FILE *f = fopen(full, "rb");

        if (f && bytes_reserve(&R.seed[ino], (size_t)st.st_size + 1) == 0)
            R.seed[ino].len = fread(R.seed[ino].p, 1, (size_t)st.st_size, f);
        if (f)
            fclose(f);
    }
    closedir(d);
    return R.oom ? -1 : 0;
}

const struct idb_io *rec_start(const char *dir)
{
    rec_stop();
    pthread_mutex_init(&R.mu, NULL);
    R.base = idb_io_posix();
    if (snprintf(R.root, sizeof R.root, "%s", dir) >= (int)sizeof R.root)
        return NULL;
    R.rootlen = strlen(R.root);
    for (int i = 0; i < REC_MAXFD; i++)
        R.fd_ino[i] = -1;
    if (seed_dir("") != 0)
        return NULL;
    for (int i = 0; i < R.live.n; i++)
        names_set(&R.seeded, R.live.v[i].rel, R.live.v[i].ino);
    R.vt = (struct idb_io){NULL,          rec_open,      rec_close,  rec_read,     rec_pread,
                           rec_write,     rec_pwrite,    rec_fsync,  rec_fdatasync,
                           rec_full_fsync, rec_ftruncate, rec_fstat, rec_stat,     rec_rename,
                           rec_unlink,    rec_mkdir,     rec_rmdir,  rec_sync_dir, rec_list,
                           rec_mmap,      rec_munmap,    rec_flock,  rec_is_remote};
    return &R.vt;
}

void rec_mark(uint64_t n, int durable)
{
    rop *o;

    pthread_mutex_lock(&R.mu);
    if ((o = add_op(R_MARK))) {
        o->len = n;
        o->off = durable != 0;
    }
    pthread_mutex_unlock(&R.mu);
}

size_t rec_len(void)
{
    return R.nops;
}

uint64_t rec_acked_at(size_t k, int durable)
{
    uint64_t n = 0;

    for (size_t i = 0; i < k && i < R.nops; i++) {
        if (R.ops[i].kind == R_MARK && (R.ops[i].off || !durable) && R.ops[i].len > n)
            n = R.ops[i].len;
    }
    return n;
}

/* ---- replay ---- */

static void rp_reset(void)
{
    for (int i = 0; i < R.nrp; i++) {
        free(R.rp[i].dur.p);
        free(R.rp[i].pend);
    }
    free(R.rp);
    R.rp = NULL;
    R.nrp = 0;
    names_free(&R.cur);
    names_free(&R.dur);
    R.nvol = 0;
    R.pos = 0;
    R.rp = calloc((size_t)(R.ninos ? R.ninos : 1), sizeof *R.rp);
    if (!R.rp) {
        R.oom = 1;
        return;
    }
    R.nrp = R.ninos;
    for (int i = 0; i < R.ninos; i++) { /* seeded files: durable */
        if (R.seed[i].len)
            bytes_write(&R.rp[i].dur, 0, R.seed[i].p, R.seed[i].len);
    }
    for (int i = 0; i < R.seeded.n; i++) { /* ... with their names */
        names_set(&R.cur, R.seeded.v[i].rel, R.seeded.v[i].ino);
        names_set(&R.dur, R.seeded.v[i].rel, R.seeded.v[i].ino);
    }
}

static void apply_op(rbytes *b, const rop *o)
{
    if (o->kind == R_WRITE)
        bytes_write(b, o->off, R.arena.p + o->data, (size_t)o->len);
    else
        bytes_trunc(b, o->len);
}

static void vol_add(size_t i)
{
    if (R.nvol == R.capvol) {
        size_t cap = R.capvol ? R.capvol * 2 : 64;
        size_t *v = realloc(R.vol, cap * sizeof *v);

        if (!v) {
            R.oom = 1;
            return;
        }
        R.vol = v;
        R.capvol = cap;
    }
    R.vol[R.nvol++] = i;
}

static void rp_step(const rop *o)
{
    rino *f = o->ino >= 0 && o->ino < R.nrp ? &R.rp[o->ino] : NULL;

    if (o->kind == R_CREATE || o->kind == R_RENAME || o->kind == R_UNLINK || o->kind == R_MKDIR)
        vol_add((size_t)(o - R.ops));

    switch (o->kind) {
    case R_CREATE:
        names_set(&R.cur, o->a, o->ino);
        break;
    case R_WRITE:
    case R_TRUNC:
        if (f && f->npend == f->cappend) {
            int cap = f->cappend ? f->cappend * 2 : 16;
            size_t *p = realloc(f->pend, (size_t)cap * sizeof *p);

            if (!p) {
                R.oom = 1;
                break;
            }
            f->pend = p;
            f->cappend = cap;
        }
        if (f)
            f->pend[f->npend++] = (size_t)(o - R.ops);
        break;
    case R_FSYNC:
        for (int i = 0; f && i < f->npend; i++)
            apply_op(&f->dur, &R.ops[f->pend[i]]);
        if (f)
            f->npend = 0;
        break;
    case R_RENAME: {
        int i = names_find(&R.cur, o->a);

        if (i >= 0) {
            int ino = R.cur.v[i].ino;

            names_del(&R.cur, o->a);
            names_set(&R.cur, o->b, ino);
        }
        break;
    }
    case R_UNLINK:
        names_del(&R.cur, o->a);
        break;
    case R_MKDIR:
        names_set(&R.cur, o->a, REC_DIR);
        break;
    case R_SYNCDIR: {
        size_t w = 0;

        for (size_t i = 0; i < R.nvol; i++) { /* the ops in this directory are covered now */
            const rop *v = &R.ops[R.vol[i]];

            if (!in_dir(v->a, o->a) && !(v->b && in_dir(v->b, o->a)))
                R.vol[w++] = R.vol[i];
        }
        R.nvol = w;
        for (int i = R.dur.n - 1; i >= 0; i--) {
            if (in_dir(R.dur.v[i].rel, o->a))
                names_del(&R.dur, R.dur.v[i].rel);
        }
        for (int i = 0; i < R.cur.n; i++) {
            if (in_dir(R.cur.v[i].rel, o->a))
                names_set(&R.dur, R.cur.v[i].rel, R.cur.v[i].ino);
        }
        break;
    }
    default:
        break;
    }
}

/* Seek the replay to just after op k. */
static void rp_seek(size_t k)
{
    if (k < R.pos || !R.rp || R.nrp != R.ninos)
        rp_reset();
    for (; R.pos < k && R.pos < R.nops; R.pos++)
        rp_step(&R.ops[R.pos]);
}

/* The durable names plus a random subset, in order, of the name ops not yet covered. */
static void names_reordered(rnames *out, test_rng *rng)
{
    for (int i = 0; i < R.dur.n; i++)
        names_set(out, R.dur.v[i].rel, R.dur.v[i].ino);
    for (size_t i = 0; i < R.nvol; i++) {
        const rop *o = &R.ops[R.vol[i]];
        int j;

        if (rng_below(rng, 2))
            continue;
        switch (o->kind) {
        case R_CREATE:
        case R_MKDIR:
            names_set(out, o->a, o->ino);
            break;
        case R_RENAME: {
            int ino = (j = names_find(out, o->a)) >= 0 ? out->v[j].ino : o->ino;

            names_del(out, o->a);
            if (ino != -1)
                names_set(out, o->b, ino);
            break;
        }
        default:
            names_del(out, o->a);
            break;
        }
    }
}

int rec_cut(size_t k, int variant, uint64_t seed, const char *out)
{
    test_rng rng = {seed};
    rbytes img = {0};
    rnames mix = {0};
    const rnames *names = &R.dur;
    int rc = 0;

    rp_seek(k);
    if (variant == REC_NAMES) {
        names_reordered(&mix, &rng);
        names = &mix;
    }
    if (mkdir(out, 0700) != 0) {
        names_free(&mix);
        return -1;
    }
    for (int i = 0; i < names->n; i++) { /* directories first (the store's are one level) */
        char path[2048];

        if (names->v[i].ino != REC_DIR)
            continue;
        if (snprintf(path, sizeof path, "%s/%s", out, names->v[i].rel) >= (int)sizeof path ||
            (mkdir(path, 0700) != 0 && errno != EEXIST))
            rc = -1;
    }
    for (int i = 0; i < names->n && rc == 0; i++) {
        const char *slash = strrchr(names->v[i].rel, '/');
        const rino *f;

        if (names->v[i].ino < 0 || names->v[i].ino >= R.nrp)
            continue; /* a directory */
        if (slash) { /* a file in a directory whose own name never became durable is gone */
            char parent[1024];
            int d;

            if (snprintf(parent, sizeof parent, "%.*s", (int)(slash - names->v[i].rel),
                         names->v[i].rel) >= (int)sizeof parent)
                continue;
            d = names_find(names, parent);
            if (d < 0 || names->v[d].ino != REC_DIR)
                continue;
        }
        f = &R.rp[names->v[i].ino];
        int keep = variant == REC_DURABLE ? 0 : variant == REC_RANDOM
                   ? (int)rng_below(&rng, (uint64_t)f->npend + 1) : f->npend;
        char path[2048];
        FILE *fp;

        img.len = 0;
        if (f->dur.len)
            bytes_write(&img, 0, f->dur.p, f->dur.len);
        for (int j = 0; j < keep; j++) {
            const rop *o = &R.ops[f->pend[j]];

            if (variant == REC_RANDOM && j == keep - 1 && o->kind == R_WRITE && o->len > 1 &&
                rng_below(&rng, 2)) {
                /* torn: a prefix of the write, then garbage to the end of its sector */
                size_t cut = (size_t)rng_below(&rng, o->len), end = (size_t)o->off + cut;
                size_t sector_end = (end | 511) + 1;
                uint8_t junk[512];

                bytes_write(&img, o->off, R.arena.p + o->data, cut);
                if (sector_end > (size_t)(o->off + o->len))
                    sector_end = (size_t)(o->off + o->len);
                for (size_t b = 0; b < sector_end - end; b++)
                    junk[b] = (uint8_t)rng_next(&rng);
                if (sector_end > end)
                    bytes_write(&img, end, junk, sector_end - end);
            } else {
                apply_op(&img, o);
            }
        }
        fp = snprintf(path, sizeof path, "%s/%s", out, names->v[i].rel) < (int)sizeof path
             ? fopen(path, "wb") : NULL;
        if (!fp || (img.len && fwrite(img.p, 1, img.len, fp) != img.len))
            rc = -1;
        if (fp && fclose(fp) != 0)
            rc = -1;
    }
    free(img.p);
    names_free(&mix);
    return rc || R.oom ? -1 : 0;
}

void rec_stop(void)
{
    for (size_t i = 0; i < R.nops; i++) {
        free(R.ops[i].a);
        free(R.ops[i].b);
    }
    free(R.ops);
    free(R.arena.p);
    for (int i = 0; i < R.ninos; i++)
        free(R.seed[i].p);
    free(R.seed);
    names_free(&R.live);
    names_free(&R.seeded);
    for (int i = 0; i < R.nrp; i++) {
        free(R.rp[i].dur.p);
        free(R.rp[i].pend);
    }
    free(R.rp);
    names_free(&R.cur);
    names_free(&R.dur);
    free(R.vol);
    memset(&R, 0, sizeof R);
}
