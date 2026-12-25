/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_io.h
 * @brief The I/O vtable every IngotDB file call goes through, the POSIX backend, and helpers that
 *        loop over short counts and map errno to IDB_E* codes.
 *
 * @status POSIX backend complete; nothing in the engine uses it yet (no engine code yet).
 * @issues IngotTS's its_shard_* calls open, write, sync and mmap files themselves, so segment and
 *         blob shard I/O does not pass through this table yet (see docs/format.md, "I/O seam").
 * @todo None
 *
 * Why a vtable: the power-loss suite (spec §14.2 suite 3) swaps in a recording backend that keeps
 * only what was durable at a cut point, and a fault backend that fails fsync, write or rename.
 * That only proves anything if the engine never calls the OS directly, so all file, directory,
 * lock and map calls are here, including the directory fsync after a rename.
 *
 * Return convention (every op): >= 0 on success; on failure the negated errno (-EIO, -ENOSPC,
 * ...), never -1 + errno, so a backend can inject any error without touching the global errno.
 * Byte ops (read/pread/write/pwrite) may return a short count, as the kernel may; callers that
 * need everything use idb_io_pread_all / idb_io_pwrite_all / idb_io_write_all.
 */
#ifndef IDB_IO_H
#define IDB_IO_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "ingotdb.h"

/* open flags (backend-neutral; the POSIX backend maps them to O_*) */
enum {
    IDB_IO_RDONLY = 1u << 0,
    IDB_IO_RDWR = 1u << 1,
    IDB_IO_CREATE = 1u << 2,   /* create if missing */
    IDB_IO_EXCL = 1u << 3,     /* with CREATE: fail with -EEXIST if present */
    IDB_IO_APPEND = 1u << 4,   /* write() goes to the end */
    IDB_IO_DIR = 1u << 5       /* open a directory, read-only */
};

/* flock ops */
enum { IDB_IO_LOCK_SH = 1, IDB_IO_LOCK_EX = 2, IDB_IO_LOCK_UN = 3, IDB_IO_LOCK_NB = 1 << 8 };

/** What stat/fstat report: enough for refresh stamps (spec §9.2) and sizes. */
typedef struct {
    uint64_t size;
    uint64_t dev;
    uint64_t ino;
    int64_t mtime_ns;
    uint32_t mode;             /* S_IF* | permission bits */
} idb_io_stat_t;

/** Called once per directory entry by list (not "." or ".."); return non-zero to stop early. */
typedef int (*idb_io_list_cb)(void *arg, const char *name);

struct idb_io {
    void *ctx; /* passed to every op */

    int (*open)(void *ctx, const char *path, uint32_t flags, uint32_t mode);  /* fd >= 0 */
    int (*close)(void *ctx, int fd);
    ssize_t (*read)(void *ctx, int fd, void *buf, size_t len);
    ssize_t (*pread)(void *ctx, int fd, void *buf, size_t len, uint64_t off);
    ssize_t (*write)(void *ctx, int fd, const void *buf, size_t len);
    ssize_t (*pwrite)(void *ctx, int fd, const void *buf, size_t len, uint64_t off);
    int (*fsync)(void *ctx, int fd);
    int (*fdatasync)(void *ctx, int fd);
    int (*full_fsync)(void *ctx, int fd);      /* also flush the drive cache (F_FULLFSYNC) */
    int (*ftruncate)(void *ctx, int fd, uint64_t len);
    int (*fstat)(void *ctx, int fd, idb_io_stat_t *st);
    int (*stat)(void *ctx, const char *path, idb_io_stat_t *st);
    int (*rename)(void *ctx, const char *from, const char *to);
    int (*unlink)(void *ctx, const char *path);
    int (*mkdir)(void *ctx, const char *path, uint32_t mode);
    int (*rmdir)(void *ctx, const char *path);
    int (*sync_dir)(void *ctx, const char *path);  /* make creates/renames/unlinks in it durable */
    int (*list)(void *ctx, const char *path, idb_io_list_cb cb, void *arg);
    int (*mmap)(void *ctx, int fd, size_t len, const void **out);  /* read-only, shared */
    int (*munmap)(void *ctx, const void *p, size_t len);
    int (*flock)(void *ctx, int fd, int op);   /* IDB_IO_LOCK_*; -EWOULDBLOCK with NB */
    int (*is_remote)(void *ctx, const char *path);  /* 1 network FS, 0 local */
};

/** The POSIX backend (a static table; ctx unused). */
const struct idb_io *idb_io_posix(void);

/** The backend in o (or POSIX when o or o->io is NULL). */
const struct idb_io *idb_io_from_opts(const idb_opts *o);

/** Map a negated errno to an IDB_E* code (ENOSPC/EDQUOT -> ENOSPC, ENOENT -> ENOTFOUND, ...). */
int idb_io_err(int neg_errno);

/* Loop until every byte is done. @return 0, or the negated errno (-EIO for a 0-byte write/read
 * past EOF: a pread_all that hits EOF early returns -EIO, never a short success). */
int idb_io_pread_all(const struct idb_io *io, int fd, void *buf, size_t len, uint64_t off);
int idb_io_pwrite_all(const struct idb_io *io, int fd, const void *buf, size_t len, uint64_t off);
int idb_io_write_all(const struct idb_io *io, int fd, const void *buf, size_t len);

#endif /* IDB_IO_H */
