/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_kill_io.h
 * @brief The targeted kill points of spec §14.2 suite 2 (IDB_TEST_KILL_AT): an idb_io backend
 *        for the kill -9 child that passes every call to the POSIX backend and, at the Nth time
 *        the store reaches the named point, tells the parent ("K\n" on the ack pipe) and stops
 *        that thread until the parent's SIGKILL arrives.
 *
 * @status Used by test_idb_kill (the child side only).
 * @issues None
 * @todo None
 *
 * The points live here, in the test's I/O backend, not in the library: the library needs no
 * test hooks, and the points are defined by the file calls the spec's order (§11) names.
 *   frame        a log write: only a prefix of the frames is written, then the kill (a torn tail)
 *   blob_log     a blob shard was fsynced; the commit's log write has not started
 *   seg_install  a segment was fsynced; the manifest that names it is not yet written
 *   man_rename   MANIFEST-<gen> or CURRENT was renamed into place; the dir fsync has not run
 *   compact      any write, rename, unlink or dir fsync of a compaction the child runs
 * The child never signals anything: the parent, which spawned it, does the kill. A stopped
 * thread whose parent has gone exits the process (no orphans).
 */
#ifndef IDB_TEST_KILL_IO_H
#define IDB_TEST_KILL_IO_H

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "idb_io.h"
#include "test_rng.h"

enum { KP_NONE, KP_FRAME, KP_BLOB_LOG, KP_SEG_INSTALL, KP_MAN_RENAME, KP_COMPACT, KP_COUNT };

static const char *const KP_NAMES[KP_COUNT] = {"none", "frame", "blob_log", "seg_install",
                                               "man_rename", "compact"};

enum { KF_OTHER, KF_LOG, KF_BLOB, KF_SEG };

#define KIO_MAXFD 4096

typedef struct {
    const struct idb_io *base;
    struct idb_io vt;
    int point;           /* KP_* */
    long target, count;  /* fire at the target-th time the point is reached */
    int fired;
    int pipefd;          /* the ack pipe to the parent */
    pid_t parent;
    int blob_synced, seg_synced; /* under mu */
    test_rng rng;        /* where a torn frame is cut */
    pthread_mutex_t mu;
    uint8_t kind[KIO_MAXFD];
} kill_io;

static kill_io KIO;
static _Thread_local int kio_in_compact; /* set by the child around idb_compact_step */

static inline int kio_kind(const char *path)
{
    return strstr(path, "/log/") ? KF_LOG : strstr(path, "/blob/") ? KF_BLOB
           : strstr(path, "/seg/") ? KF_SEG : KF_OTHER;
}

static inline int kio_fd_kind(int fd)
{
    return fd >= 0 && fd < KIO_MAXFD ? KIO.kind[fd] : KF_OTHER;
}

/* Tell the parent, then wait for its SIGKILL. Never returns. */
static inline void kio_stop(void)
{
    static const char msg[] = "K\n";

    if (write(KIO.pipefd, msg, 2) != 2)
        _exit(3);
    for (;;) {
        struct timespec ts = {0, 50000000L};

        nanosleep(&ts, NULL);
        if (getppid() != KIO.parent)
            _exit(3);
    }
}

/* The point was reached: 1 when this is the time to stop (the caller stops after its part). */
static inline int kio_hit(int point)
{
    int fire;

    if (KIO.point != point)
        return 0;
    pthread_mutex_lock(&KIO.mu);
    fire = !KIO.fired && ++KIO.count == KIO.target;
    KIO.fired |= fire;
    pthread_mutex_unlock(&KIO.mu);
    return fire;
}

/* Read and clear a flag (blob_synced, seg_synced: threads share them). */
static inline int kio_take(int *flag)
{
    int was;

    pthread_mutex_lock(&KIO.mu);
    was = *flag;
    *flag = 0;
    pthread_mutex_unlock(&KIO.mu);
    return was;
}

static int kio_open(void *ctx, const char *path, uint32_t flags, uint32_t mode)
{
    int fd;

    (void)ctx;
    if (strstr(path, "/MANIFEST-") && strstr(path, ".tmp") && kio_take(&KIO.seg_synced) &&
        kio_hit(KP_SEG_INSTALL))
        kio_stop();
    fd = KIO.base->open(KIO.base->ctx, path, flags, mode);
    if (fd >= 0 && fd < KIO_MAXFD)
        KIO.kind[fd] = (uint8_t)kio_kind(path);
    return fd;
}

static int kio_close(void *ctx, int fd)
{
    (void)ctx;
    if (fd >= 0 && fd < KIO_MAXFD)
        KIO.kind[fd] = KF_OTHER;
    return KIO.base->close(KIO.base->ctx, fd);
}

static ssize_t kio_read(void *ctx, int fd, void *buf, size_t len)
{
    (void)ctx;
    return KIO.base->read(KIO.base->ctx, fd, buf, len);
}

static ssize_t kio_pread(void *ctx, int fd, void *buf, size_t len, uint64_t off)
{
    (void)ctx;
    return KIO.base->pread(KIO.base->ctx, fd, buf, len, off);
}

/* A write to a log file: the blob_log and frame points (a frame stop writes a prefix and never
 * returns). */
static inline void kio_log_write(int fd, const void *buf, size_t len, uint64_t off, int positional)
{
    if (kio_fd_kind(fd) != KF_LOG)
        return;
    if (kio_take(&KIO.blob_synced) && kio_hit(KP_BLOB_LOG))
        kio_stop();
    if (len >= 2 && kio_hit(KP_FRAME)) {
        size_t cut = 1 + (size_t)rng_below(&KIO.rng, len - 1);

        if (positional)
            KIO.base->pwrite(KIO.base->ctx, fd, buf, cut, off);
        else
            KIO.base->write(KIO.base->ctx, fd, buf, cut);
        kio_stop();
    }
}

static ssize_t kio_write(void *ctx, int fd, const void *buf, size_t len)
{
    (void)ctx;
    if (kio_in_compact && kio_hit(KP_COMPACT))
        kio_stop();
    kio_log_write(fd, buf, len, 0, 0);
    return KIO.base->write(KIO.base->ctx, fd, buf, len);
}

static ssize_t kio_pwrite(void *ctx, int fd, const void *buf, size_t len, uint64_t off)
{
    (void)ctx;
    if (kio_in_compact && kio_hit(KP_COMPACT))
        kio_stop();
    kio_log_write(fd, buf, len, off, 1);
    return KIO.base->pwrite(KIO.base->ctx, fd, buf, len, off);
}

static inline void kio_synced(int fd)
{
    int k = kio_fd_kind(fd);

    if (k == KF_BLOB || k == KF_SEG) {
        pthread_mutex_lock(&KIO.mu);
        *(k == KF_BLOB ? &KIO.blob_synced : &KIO.seg_synced) = 1;
        pthread_mutex_unlock(&KIO.mu);
    }
}

static int kio_fsync(void *ctx, int fd)
{
    int rc;

    (void)ctx;
    rc = KIO.base->fsync(KIO.base->ctx, fd);
    kio_synced(fd);
    return rc;
}

static int kio_fdatasync(void *ctx, int fd)
{
    int rc;

    (void)ctx;
    rc = KIO.base->fdatasync(KIO.base->ctx, fd);
    kio_synced(fd);
    return rc;
}

static int kio_full_fsync(void *ctx, int fd)
{
    int rc;

    (void)ctx;
    rc = KIO.base->full_fsync(KIO.base->ctx, fd);
    kio_synced(fd);
    return rc;
}

static int kio_ftruncate(void *ctx, int fd, uint64_t len)
{
    (void)ctx;
    return KIO.base->ftruncate(KIO.base->ctx, fd, len);
}

static int kio_fstat(void *ctx, int fd, idb_io_stat_t *st)
{
    (void)ctx;
    return KIO.base->fstat(KIO.base->ctx, fd, st);
}

static int kio_stat(void *ctx, const char *path, idb_io_stat_t *st)
{
    (void)ctx;
    return KIO.base->stat(KIO.base->ctx, path, st);
}

static int kio_rename(void *ctx, const char *from, const char *to)
{
    const char *base = strrchr(to, '/');
    int rc;

    (void)ctx;
    if (kio_in_compact && kio_hit(KP_COMPACT))
        kio_stop();
    rc = KIO.base->rename(KIO.base->ctx, from, to);
    base = base ? base + 1 : to;
    if (rc == 0 && (strncmp(base, "MANIFEST-", 9) == 0 || strcmp(base, "CURRENT") == 0) &&
        kio_hit(KP_MAN_RENAME))
        kio_stop();
    return rc;
}

static int kio_unlink(void *ctx, const char *path)
{
    (void)ctx;
    if (kio_in_compact && kio_hit(KP_COMPACT))
        kio_stop();
    return KIO.base->unlink(KIO.base->ctx, path);
}

static int kio_mkdir(void *ctx, const char *path, uint32_t mode)
{
    (void)ctx;
    return KIO.base->mkdir(KIO.base->ctx, path, mode);
}

static int kio_rmdir(void *ctx, const char *path)
{
    (void)ctx;
    return KIO.base->rmdir(KIO.base->ctx, path);
}

static int kio_sync_dir(void *ctx, const char *path)
{
    (void)ctx;
    if (kio_in_compact && kio_hit(KP_COMPACT))
        kio_stop();
    return KIO.base->sync_dir(KIO.base->ctx, path);
}

static int kio_list(void *ctx, const char *path, idb_io_list_cb cb, void *arg)
{
    (void)ctx;
    return KIO.base->list(KIO.base->ctx, path, cb, arg);
}

static int kio_mmap(void *ctx, int fd, size_t len, const void **out)
{
    (void)ctx;
    return KIO.base->mmap(KIO.base->ctx, fd, len, out);
}

static int kio_munmap(void *ctx, const void *p, size_t len)
{
    (void)ctx;
    return KIO.base->munmap(KIO.base->ctx, p, len);
}

static int kio_flock(void *ctx, int fd, int op)
{
    (void)ctx;
    return KIO.base->flock(KIO.base->ctx, fd, op);
}

static int kio_is_remote(void *ctx, const char *path)
{
    (void)ctx;
    return KIO.base->is_remote(KIO.base->ctx, path);
}

/* Set up the backend: stop at the target-th time point is reached (KP_NONE: never). */
static inline const struct idb_io *kill_io_init(int point, long target, uint64_t seed, int pipefd)
{
    memset(&KIO, 0, sizeof KIO);
    pthread_mutex_init(&KIO.mu, NULL);
    KIO.base = idb_io_posix();
    KIO.point = point;
    KIO.target = target;
    KIO.pipefd = pipefd;
    KIO.parent = getppid();
    KIO.rng.s = seed;
    KIO.vt = (struct idb_io){NULL,          kio_open,      kio_close,  kio_read,    kio_pread,
                             kio_write,     kio_pwrite,    kio_fsync,  kio_fdatasync,
                             kio_full_fsync, kio_ftruncate, kio_fstat, kio_stat,    kio_rename,
                             kio_unlink,    kio_mkdir,     kio_rmdir,  kio_sync_dir, kio_list,
                             kio_mmap,      kio_munmap,    kio_flock,  kio_is_remote};
    return &KIO.vt;
}

#endif /* IDB_TEST_KILL_IO_H */
