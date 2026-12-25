/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_io.c
 * @brief Implementation of the POSIX I/O backend (macOS and Linux) and the idb_io helpers.
 *
 * @status Complete for the ops in idb_io.h.
 * @issues None
 * @todo None
 */
#include "idb_io.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#else
#include <sys/vfs.h>
#endif

/* The negated errno of the last failed call (never 0: a failure with errno 0 is -EIO). */
static int neg_errno(void)
{
    return errno ? -errno : -EIO;
}

static int posix_open(void *ctx, const char *path, uint32_t flags, uint32_t mode)
{
    int oflags = O_CLOEXEC;
    int fd;

    (void)ctx;
    if (flags & IDB_IO_DIR)
        oflags |= O_RDONLY | O_DIRECTORY;
    else if (flags & IDB_IO_RDWR)
        oflags |= O_RDWR;
    else
        oflags |= O_RDONLY;
    if (flags & IDB_IO_CREATE)
        oflags |= O_CREAT;
    if (flags & IDB_IO_EXCL)
        oflags |= O_EXCL;
    if (flags & IDB_IO_APPEND)
        oflags |= O_APPEND;
    do {
        fd = open(path, oflags, (mode_t)mode);
    } while (fd < 0 && errno == EINTR);
    return fd >= 0 ? fd : neg_errno();
}

static int posix_close(void *ctx, int fd)
{
    (void)ctx;
    /* No EINTR retry: on Linux and macOS the descriptor is gone even when close reports EINTR. */
    return close(fd) == 0 ? 0 : neg_errno();
}

static ssize_t posix_read(void *ctx, int fd, void *buf, size_t len)
{
    ssize_t n;

    (void)ctx;
    do {
        n = read(fd, buf, len);
    } while (n < 0 && errno == EINTR);
    return n >= 0 ? n : neg_errno();
}

static ssize_t posix_pread(void *ctx, int fd, void *buf, size_t len, uint64_t off)
{
    ssize_t n;

    (void)ctx;
    if (off > (uint64_t)INT64_MAX)
        return -EINVAL;
    do {
        n = pread(fd, buf, len, (off_t)off);
    } while (n < 0 && errno == EINTR);
    return n >= 0 ? n : neg_errno();
}

static ssize_t posix_write(void *ctx, int fd, const void *buf, size_t len)
{
    ssize_t n;

    (void)ctx;
    do {
        n = write(fd, buf, len);
    } while (n < 0 && errno == EINTR);
    return n >= 0 ? n : neg_errno();
}

static ssize_t posix_pwrite(void *ctx, int fd, const void *buf, size_t len, uint64_t off)
{
    ssize_t n;

    (void)ctx;
    if (off > (uint64_t)INT64_MAX)
        return -EINVAL;
    do {
        n = pwrite(fd, buf, len, (off_t)off);
    } while (n < 0 && errno == EINTR);
    return n >= 0 ? n : neg_errno();
}

static int posix_fsync(void *ctx, int fd)
{
    (void)ctx;
    return fsync(fd) == 0 ? 0 : neg_errno();
}

static int posix_fdatasync(void *ctx, int fd)
{
    (void)ctx;
#if defined(__APPLE__)
    return fsync(fd) == 0 ? 0 : neg_errno(); /* macOS declares no fdatasync */
#else
    return fdatasync(fd) == 0 ? 0 : neg_errno();
#endif
}

static int posix_full_fsync(void *ctx, int fd)
{
    (void)ctx;
#if defined(__APPLE__)
    /* fsync on macOS does not flush the drive's cache; F_FULLFSYNC does. Some file systems
     * (e.g. some external volumes) refuse it: fall back to fsync there. */
    if (fcntl(fd, F_FULLFSYNC) == 0)
        return 0;
    if (errno != ENOTSUP && errno != EINVAL)
        return neg_errno();
#endif
    return fsync(fd) == 0 ? 0 : neg_errno();
}

static int posix_ftruncate(void *ctx, int fd, uint64_t len)
{
    int rc;

    (void)ctx;
    if (len > (uint64_t)INT64_MAX)
        return -EINVAL;
    do {
        rc = ftruncate(fd, (off_t)len);
    } while (rc < 0 && errno == EINTR);
    return rc == 0 ? 0 : neg_errno();
}

static void fill_stat(const struct stat *s, idb_io_stat_t *st)
{
    st->size = (uint64_t)s->st_size;
    st->dev = (uint64_t)s->st_dev;
    st->ino = (uint64_t)s->st_ino;
#if defined(__APPLE__)
    st->mtime_ns = (int64_t)s->st_mtimespec.tv_sec * 1000000000 + s->st_mtimespec.tv_nsec;
#else
    st->mtime_ns = (int64_t)s->st_mtim.tv_sec * 1000000000 + s->st_mtim.tv_nsec;
#endif
    st->mode = (uint32_t)s->st_mode;
}

static int posix_fstat(void *ctx, int fd, idb_io_stat_t *st)
{
    struct stat s;

    (void)ctx;
    if (fstat(fd, &s) != 0)
        return neg_errno();
    fill_stat(&s, st);
    return 0;
}

static int posix_stat(void *ctx, const char *path, idb_io_stat_t *st)
{
    struct stat s;

    (void)ctx;
    if (stat(path, &s) != 0)
        return neg_errno();
    fill_stat(&s, st);
    return 0;
}

static int posix_rename(void *ctx, const char *from, const char *to)
{
    (void)ctx;
    return rename(from, to) == 0 ? 0 : neg_errno();
}

static int posix_unlink(void *ctx, const char *path)
{
    (void)ctx;
    return unlink(path) == 0 ? 0 : neg_errno();
}

static int posix_mkdir(void *ctx, const char *path, uint32_t mode)
{
    (void)ctx;
    return mkdir(path, (mode_t)mode) == 0 ? 0 : neg_errno();
}

static int posix_rmdir(void *ctx, const char *path)
{
    (void)ctx;
    return rmdir(path) == 0 ? 0 : neg_errno();
}

static int posix_sync_dir(void *ctx, const char *path)
{
    int fd = posix_open(ctx, path, IDB_IO_DIR, 0);
    int rc;

    if (fd < 0)
        return fd;
    rc = posix_fsync(ctx, fd);
    posix_close(ctx, fd);
    return rc;
}

static int posix_list(void *ctx, const char *path, idb_io_list_cb cb, void *arg)
{
    DIR *d;
    struct dirent *e;
    int rc = 0;

    (void)ctx;
    d = opendir(path);
    if (!d)
        return neg_errno();
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (!e) {
            if (errno)
                rc = neg_errno();
            break;
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (cb(arg, e->d_name))
            break;
    }
    closedir(d);
    return rc;
}

static int posix_mmap(void *ctx, int fd, size_t len, const void **out)
{
    void *p;

    (void)ctx;
    if (len == 0)
        return -EINVAL;
    p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        return neg_errno();
    *out = p;
    return 0;
}

static int posix_munmap(void *ctx, const void *p, size_t len)
{
    (void)ctx;
    return munmap((void *)(uintptr_t)p, len) == 0 ? 0 : neg_errno();
}

static int posix_flock(void *ctx, int fd, int op)
{
    int how;
    int rc;

    (void)ctx;
    switch (op & ~IDB_IO_LOCK_NB) {
    case IDB_IO_LOCK_SH: how = LOCK_SH; break;
    case IDB_IO_LOCK_EX: how = LOCK_EX; break;
    case IDB_IO_LOCK_UN: how = LOCK_UN; break;
    default: return -EINVAL;
    }
    if (op & IDB_IO_LOCK_NB)
        how |= LOCK_NB;
    do {
        rc = flock(fd, how);
    } while (rc < 0 && errno == EINTR);
    return rc == 0 ? 0 : neg_errno();
}

#if !defined(__APPLE__)
/* Linux statfs f_type values of network (and FUSE) file systems, where flock and shared mmap do
 * not behave as on a local disk (spec §12). From linux/magic.h and the file systems' sources. */
static const uint64_t remote_fs_magic[] = {
    0x6969,      /* NFS */
    0x517B,      /* SMB */
    0xFE534D42,  /* SMB2 */
    0xFF534D42,  /* CIFS */
    0x5346414F,  /* AFS (OpenAFS) */
    0x6B414653,  /* kAFS */
    0x73757245,  /* CODA */
    0x01021997,  /* 9P (v9fs) */
    0x00C36400,  /* CEPH */
    0x47504653,  /* GPFS */
    0x013111A8,  /* IBRIX */
    0x65735546,  /* FUSE (sshfs, ...): treated as remote, it may be */
};
#endif

static int posix_is_remote(void *ctx, const char *path)
{
    struct statfs s;

    (void)ctx;
    if (statfs(path, &s) != 0)
        return neg_errno();
#if defined(__APPLE__)
    return (s.f_flags & MNT_LOCAL) ? 0 : 1;
#else
    for (size_t i = 0; i < sizeof remote_fs_magic / sizeof remote_fs_magic[0]; i++)
        if ((uint64_t)(uint32_t)s.f_type == remote_fs_magic[i])
            return 1;
    return 0;
#endif
}

static const struct idb_io posix_io = {
    .ctx = NULL,
    .open = posix_open,
    .close = posix_close,
    .read = posix_read,
    .pread = posix_pread,
    .write = posix_write,
    .pwrite = posix_pwrite,
    .fsync = posix_fsync,
    .fdatasync = posix_fdatasync,
    .full_fsync = posix_full_fsync,
    .ftruncate = posix_ftruncate,
    .fstat = posix_fstat,
    .stat = posix_stat,
    .rename = posix_rename,
    .unlink = posix_unlink,
    .mkdir = posix_mkdir,
    .rmdir = posix_rmdir,
    .sync_dir = posix_sync_dir,
    .list = posix_list,
    .mmap = posix_mmap,
    .munmap = posix_munmap,
    .flock = posix_flock,
    .is_remote = posix_is_remote,
};

const struct idb_io *idb_io_posix(void)
{
    return &posix_io;
}

const struct idb_io *idb_io_from_opts(const idb_opts *o)
{
    return (o && o->io) ? o->io : &posix_io;
}

int idb_io_err(int neg)
{
    switch (-neg) {
    case 0: return IDB_OK;
    case ENOSPC:
#ifdef EDQUOT
    case EDQUOT:
#endif
        return IDB_ENOSPC;
    case ENOENT: return IDB_ENOTFOUND;
    case EEXIST: return IDB_EEXIST;
    case ENOMEM: return IDB_ENOMEM;
    case EINVAL: return IDB_EARG;
    case EROFS:
    case EACCES:
    case EPERM: return IDB_EREADONLY;
    case EWOULDBLOCK: return IDB_EBUSY;
    default: return IDB_EIO;
    }
}

int idb_io_pread_all(const struct idb_io *io, int fd, void *buf, size_t len, uint64_t off)
{
    uint8_t *p = buf;

    while (len) {
        ssize_t n = io->pread(io->ctx, fd, p, len, off);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO; /* EOF before len bytes */
        p += n;
        len -= (size_t)n;
        off += (uint64_t)n;
    }
    return 0;
}

int idb_io_pwrite_all(const struct idb_io *io, int fd, const void *buf, size_t len, uint64_t off)
{
    const uint8_t *p = buf;

    while (len) {
        ssize_t n = io->pwrite(io->ctx, fd, p, len, off);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;
        p += n;
        len -= (size_t)n;
        off += (uint64_t)n;
    }
    return 0;
}

int idb_io_write_all(const struct idb_io *io, int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;

    while (len) {
        ssize_t n = io->write(io->ctx, fd, p, len);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}
