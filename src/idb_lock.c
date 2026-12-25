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

static const char *const LOCK_NAMES[IDB_LOCK_COUNT] = {"LOCK", "SEAL", "COMPACT"};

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

int idb_lock_take(const struct idb_io *io, int fd, int64_t deadline_ns)
{
    long pause = POLL_MIN_NS;

    for (;;) {
        int rc = io->flock(io->ctx, fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);
        int64_t left;
        struct timespec ts;

        if (rc == 0)
            return 0;
        if (rc != -EWOULDBLOCK && rc != -EAGAIN)
            return idb_io_err(rc);
        left = deadline_ns < 0 ? 0 : deadline_ns - idb_mono_ns();
        if (left <= 0)
            return IDB_EBUSY;
        ts.tv_sec = 0;
        ts.tv_nsec = left < pause ? (long)left : pause;
        nanosleep(&ts, NULL);
        pause = pause * 2 > POLL_MAX_NS ? POLL_MAX_NS : pause * 2;
    }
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
