/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_fault_io.h
 * @brief The I/O faults of spec §14.2 suite 3: an idb_io backend that passes every call to
 *        POSIX except one chosen call, which fails (fsync -EIO, write -ENOSPC, rename -EIO),
 *        or that makes every write short (a random prefix written and its count returned).
 *
 * @status Used by test_idb_powerloss.
 * @issues None
 * @todo None
 *
 * Calls are counted per class (FI_FSYNC counts fsync, fdatasync and full_fsync; FI_WRITE
 * write and pwrite; FI_RENAME rename) only while armed, so a test arms it after the store's
 * open and the fault lands in the workload. fi.seen[class] is the count so far: a clean run
 * with nth = 0 gives the number of calls to enumerate.
 */
#ifndef IDB_TEST_FAULT_IO_H
#define IDB_TEST_FAULT_IO_H

#include <errno.h>
#include <string.h>

#include "idb_io.h"
#include "test_rng.h"

enum { FI_FSYNC, FI_WRITE, FI_RENAME, FI_SHORT, FI_COUNT };

static const char *const FI_NAMES[FI_COUNT] = {"fsync EIO", "write ENOSPC", "rename EIO",
                                               "short writes"};

typedef struct {
    const struct idb_io *base;
    struct idb_io vt;
    int armed;
    int cls;            /* FI_*: which class fails */
    long nth;           /* the nth call of cls fails (1-based; 0 = none) */
    long seen[FI_COUNT];
    int hit;            /* the fault was injected */
    test_rng rng;       /* FI_SHORT: how short */
} fault_io;

static fault_io FIO;

/* 1 when this call of class cls is the one to fail. */
static inline int fio_fail(int cls)
{
    if (!FIO.armed)
        return 0;
    FIO.seen[cls]++;
    if (FIO.cls == cls && FIO.nth > 0 && FIO.seen[cls] == FIO.nth) {
        FIO.hit = 1;
        return 1;
    }
    return 0;
}

static int fio_open(void *c, const char *p, uint32_t f, uint32_t m) { (void)c; return FIO.base->open(FIO.base->ctx, p, f, m); }
static int fio_close(void *c, int fd) { (void)c; return FIO.base->close(FIO.base->ctx, fd); }
static ssize_t fio_read(void *c, int fd, void *b, size_t n) { (void)c; return FIO.base->read(FIO.base->ctx, fd, b, n); }
static ssize_t fio_pread(void *c, int fd, void *b, size_t n, uint64_t o) { (void)c; return FIO.base->pread(FIO.base->ctx, fd, b, n, o); }
static int fio_ftruncate(void *c, int fd, uint64_t n) { (void)c; return FIO.base->ftruncate(FIO.base->ctx, fd, n); }
static int fio_fstat(void *c, int fd, idb_io_stat_t *s) { (void)c; return FIO.base->fstat(FIO.base->ctx, fd, s); }
static int fio_stat(void *c, const char *p, idb_io_stat_t *s) { (void)c; return FIO.base->stat(FIO.base->ctx, p, s); }
static int fio_unlink(void *c, const char *p) { (void)c; return FIO.base->unlink(FIO.base->ctx, p); }
static int fio_mkdir(void *c, const char *p, uint32_t m) { (void)c; return FIO.base->mkdir(FIO.base->ctx, p, m); }
static int fio_rmdir(void *c, const char *p) { (void)c; return FIO.base->rmdir(FIO.base->ctx, p); }
static int fio_sync_dir(void *c, const char *p) { (void)c; return FIO.base->sync_dir(FIO.base->ctx, p); }
static int fio_list(void *c, const char *p, idb_io_list_cb cb, void *a) { (void)c; return FIO.base->list(FIO.base->ctx, p, cb, a); }
static int fio_mmap(void *c, int fd, size_t n, const void **o) { (void)c; return FIO.base->mmap(FIO.base->ctx, fd, n, o); }
static int fio_munmap(void *c, const void *p, size_t n) { (void)c; return FIO.base->munmap(FIO.base->ctx, p, n); }
static int fio_flock(void *c, int fd, int op) { (void)c; return FIO.base->flock(FIO.base->ctx, fd, op); }
static int fio_is_remote(void *c, const char *p) { (void)c; return FIO.base->is_remote(FIO.base->ctx, p); }

/* A short write: at most len - 1 bytes (at least 1), as the kernel may do. */
static inline size_t fio_short(size_t len)
{
    return FIO.armed && FIO.cls == FI_SHORT && len > 1 ? 1 + (size_t)rng_below(&FIO.rng, len - 1)
                                                       : len;
}

static ssize_t fio_write(void *c, int fd, const void *b, size_t n)
{
    (void)c;
    if (fio_fail(FI_WRITE))
        return -ENOSPC;
    return FIO.base->write(FIO.base->ctx, fd, b, fio_short(n));
}

static ssize_t fio_pwrite(void *c, int fd, const void *b, size_t n, uint64_t o)
{
    (void)c;
    if (fio_fail(FI_WRITE))
        return -ENOSPC;
    return FIO.base->pwrite(FIO.base->ctx, fd, b, fio_short(n), o);
}

static int fio_fsync(void *c, int fd) { (void)c; return fio_fail(FI_FSYNC) ? -EIO : FIO.base->fsync(FIO.base->ctx, fd); }
static int fio_fdatasync(void *c, int fd) { (void)c; return fio_fail(FI_FSYNC) ? -EIO : FIO.base->fdatasync(FIO.base->ctx, fd); }
static int fio_full_fsync(void *c, int fd) { (void)c; return fio_fail(FI_FSYNC) ? -EIO : FIO.base->full_fsync(FIO.base->ctx, fd); }

static int fio_rename(void *c, const char *a, const char *b)
{
    (void)c;
    return fio_fail(FI_RENAME) ? -EIO : FIO.base->rename(FIO.base->ctx, a, b);
}

/* Set up (disarmed): the nth call of class cls will fail (FI_SHORT: every write is short). */
static inline const struct idb_io *fault_io_init(int cls, long nth, uint64_t seed)
{
    memset(&FIO, 0, sizeof FIO);
    FIO.base = idb_io_posix();
    FIO.cls = cls;
    FIO.nth = nth;
    FIO.rng.s = seed;
    FIO.vt = (struct idb_io){NULL,          fio_open,      fio_close,  fio_read,     fio_pread,
                             fio_write,     fio_pwrite,    fio_fsync,  fio_fdatasync,
                             fio_full_fsync, fio_ftruncate, fio_fstat, fio_stat,     fio_rename,
                             fio_unlink,    fio_mkdir,     fio_rmdir,  fio_sync_dir, fio_list,
                             fio_mmap,      fio_munmap,    fio_flock,  fio_is_remote};
    return &FIO.vt;
}

#endif /* IDB_TEST_FAULT_IO_H */
