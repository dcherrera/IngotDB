/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_lock.c
 * @brief Implementation of the lock files, timed exclusive flocks and the local-FS check.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_lock.h"

#include <errno.h>
#include <stdio.h>
#include <time.h>

#define DEFAULT_TIMEOUT_MS 5000
#define POLL_MIN_NS 50000L
#define POLL_MAX_NS 1000000L

static const char *const LOCK_NAMES[IDB_LOCK_COUNT] = {"LOCK", "SEAL", "COMPACT", "MAINT"};

const char *idb_lock_name(int which)
{
    return which >= 0 && which < IDB_LOCK_COUNT ? LOCK_NAMES[which] : NULL;
}

int idb_lock_open(const struct idb_io *io, const char *dir, int which)
{
    char path[1024];
    const char *name = idb_lock_name(which);
    int n, fd;

    if (!name)
        return IDB_EARG;
    n = snprintf(path, sizeof path, "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof path)
        return IDB_EARG;
    fd = io->open(io->ctx, path, IDB_IO_RDWR | IDB_IO_CREATE, 0600);
    return fd >= 0 ? fd : idb_io_err(fd);
}

int64_t idb_mono_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int64_t idb_lock_deadline(int timeout_ms)
{
    int ms = timeout_ms == 0 ? DEFAULT_TIMEOUT_MS : timeout_ms;

    return ms < 0 ? -1 : idb_mono_ns() + (int64_t)ms * 1000000;
}

static int busy(int rc)
{
    return rc == -EWOULDBLOCK || rc == -EAGAIN;
}

/* Sleep the next poll pause, at most until deadline_ns. */
static void pause_until(long *pause, int64_t deadline_ns)
{
    int64_t left = deadline_ns - idb_mono_ns();
    struct timespec ts = {0, left < *pause ? (long)(left > 0 ? left : 0) : *pause};

    nanosleep(&ts, NULL);
    *pause = *pause * 2 > POLL_MAX_NS ? POLL_MAX_NS : *pause * 2;
}

int idb_lock_take(const struct idb_io *io, int fd, int64_t deadline_ns)
{
    long pause = POLL_MIN_NS;

    for (;;) {
        int rc = io->flock(io->ctx, fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);

        if (rc == 0)
            return 0;
        if (!busy(rc))
            return idb_io_err(rc);
        if (deadline_ns < 0 || deadline_ns - idb_mono_ns() <= 0)
            return IDB_EBUSY;
        pause_until(&pause, deadline_ns);
    }
}

/* 1 when a maintenance hold has MAINT, 0 when it is free, or the I/O error. */
static int maint_held(const struct idb_io *io, int maint_fd)
{
    int rc = io->flock(io->ctx, maint_fd, IDB_IO_LOCK_SH | IDB_IO_LOCK_NB);

    if (rc == 0) {
        io->flock(io->ctx, maint_fd, IDB_IO_LOCK_UN);
        return 0;
    }
    return busy(rc) ? 1 : idb_io_err(rc);
}

int idb_lock_take_writer(const struct idb_io *io, int lock_fd, int maint_fd, int64_t deadline_ns)
{
    int64_t grace = idb_mono_ns() + (int64_t)IDB_MAINT_GRACE_MS * 1000000;
    long pause = POLL_MIN_NS;
    int other = 0; /* consecutive looks that found another writer holding LOCK */

    if (maint_fd < 0)
        return idb_lock_take(io, lock_fd, deadline_ns);
    for (;;) {
        int rc = io->flock(io->ctx, lock_fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB), held;
        int64_t now;

        if (rc == 0)
            return 0;
        if (!busy(rc))
            return idb_io_err(rc);
        held = maint_held(io, maint_fd);
        if (held < 0)
            return held;
        now = idb_mono_ns();
        if (held) { /* upkeep has it for a moment: wait, past lock_timeout_ms too */
            other = 0;
            if (grace - now <= 0)
                return IDB_EBUSY;
            pause_until(&pause, grace);
            continue;
        }
        /* Two looks in a row, so a hold handed from one maintenance step to the next between
         * the try and the probe is not taken for another writer. */
        if (++other < 2)
            continue;
        if (deadline_ns < 0 || deadline_ns - now <= 0)
            return IDB_EBUSY;
        pause_until(&pause, deadline_ns);
    }
}

int idb_lock_take_maint(const struct idb_io *io, int lock_fd, int maint_fd, int64_t deadline_ns)
{
    long pause = POLL_MIN_NS;

    for (;;) {
        int rc = io->flock(io->ctx, maint_fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);

        if (rc == 0) {
            rc = io->flock(io->ctx, lock_fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);
            if (rc == 0)
                return 0;
            io->flock(io->ctx, maint_fd, IDB_IO_LOCK_UN); /* a writer has LOCK: never sit on
                                                             MAINT while waiting for it */
        }
        if (!busy(rc))
            return idb_io_err(rc);
        if (deadline_ns < 0 || deadline_ns - idb_mono_ns() <= 0)
            return IDB_EBUSY;
        pause_until(&pause, deadline_ns);
    }
}

void idb_lock_release_maint(const struct idb_io *io, int lock_fd, int maint_fd)
{
    idb_lock_release(io, lock_fd);
    idb_lock_release(io, maint_fd);
}

void idb_lock_release(const struct idb_io *io, int fd)
{
    if (fd >= 0)
        io->flock(io->ctx, fd, IDB_IO_LOCK_UN);
}

int idb_lock_check_local(const struct idb_io *io, const char *dir)
{
    int rc = io->is_remote(io->ctx, dir);

    return rc == 0 ? 0 : rc > 0 ? IDB_EREMOTEFS : idb_io_err(rc);
}
