/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_io.c
 * @brief Tests the POSIX I/O backend op by op on a real directory, the short-count helpers on a
 *        fake backend, and the errno -> IDB_E* mapping.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <errno.h>
#include <stdint.h>

#include "idb_io.h"

/* ---- a fake backend: an in-memory file that moves at most `step` bytes per call ---- */
typedef struct {
    uint8_t buf[64];
    size_t step;   /* bytes per call; 0 = report 0 bytes (no progress) */
    int fail;      /* negated errno to return instead, or 0 */
    size_t pos;    /* write() position */
} fake_file;

static ssize_t fake_pwrite(void *ctx, int fd, const void *buf, size_t len, uint64_t off)
{
    fake_file *f = ctx;
    size_t n = len < f->step ? len : f->step;

    (void)fd;
    if (f->fail)
        return f->fail;
    if (off + n > sizeof f->buf)
        return -EFBIG;
    memcpy(f->buf + off, buf, n);
    return (ssize_t)n;
}

static ssize_t fake_pread(void *ctx, int fd, void *buf, size_t len, uint64_t off)
{
    fake_file *f = ctx;
    size_t n = len < f->step ? len : f->step;

    (void)fd;
    if (f->fail)
        return f->fail;
    if (off >= sizeof f->buf)
        return 0;
    if (off + n > sizeof f->buf)
        n = sizeof f->buf - (size_t)off;
    memcpy(buf, f->buf + off, n);
    return (ssize_t)n;
}

static ssize_t fake_write(void *ctx, int fd, const void *buf, size_t len)
{
    fake_file *f = ctx;
    ssize_t n = fake_pwrite(ctx, fd, buf, len, f->pos);

    if (n > 0)
        f->pos += (size_t)n;
    return n;
}

static void test_short_counts(void)
{
    fake_file f = {.step = 3};
    struct idb_io io = {.ctx = &f, .pwrite = fake_pwrite, .pread = fake_pread,
                        .write = fake_write};
    const char msg[] = "seventeen bytes!";
    char back[sizeof msg] = {0};

    /* 3 bytes per call: the helpers loop until every byte is done */
    CHECK_EQ_INT(idb_io_pwrite_all(&io, 0, msg, sizeof msg, 4), 0);
    CHECK(memcmp(f.buf + 4, msg, sizeof msg) == 0);
    CHECK_EQ_INT(idb_io_pread_all(&io, 0, back, sizeof back, 4), 0);
    CHECK(memcmp(back, msg, sizeof msg) == 0);
    CHECK_EQ_INT(idb_io_write_all(&io, 0, msg, sizeof msg), 0);
    CHECK_EQ_INT(f.pos, sizeof msg);

    /* reading past the end is an error, never a short success */
    CHECK_EQ_INT(idb_io_pread_all(&io, 0, back, sizeof back, sizeof f.buf - 4), -EIO);

    /* no progress is an error, never a hang */
    f.step = 0;
    CHECK_EQ_INT(idb_io_pwrite_all(&io, 0, msg, sizeof msg, 0), -EIO);
    CHECK_EQ_INT(idb_io_write_all(&io, 0, msg, sizeof msg), -EIO);

    /* an injected error is passed through unchanged */
    f.step = 3;
    f.fail = -ENOSPC;
    CHECK_EQ_INT(idb_io_pwrite_all(&io, 0, msg, sizeof msg, 0), -ENOSPC);
    CHECK_EQ_INT(idb_io_pread_all(&io, 0, back, sizeof back, 0), -ENOSPC);
}

static void test_err_map(void)
{
    CHECK_EQ_INT(idb_io_err(0), IDB_OK);
    CHECK_EQ_INT(idb_io_err(-ENOSPC), IDB_ENOSPC);
    CHECK_EQ_INT(idb_io_err(-ENOENT), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_io_err(-EEXIST), IDB_EEXIST);
    CHECK_EQ_INT(idb_io_err(-ENOMEM), IDB_ENOMEM);
    CHECK_EQ_INT(idb_io_err(-EROFS), IDB_EREADONLY);
    CHECK_EQ_INT(idb_io_err(-EWOULDBLOCK), IDB_EBUSY);
    CHECK_EQ_INT(idb_io_err(-EIO), IDB_EIO);
    CHECK_EQ_INT(idb_io_err(-EXDEV), IDB_EIO);
}

static void test_from_opts(void)
{
    struct idb_io mine = {0};
    idb_opts o = {0};

    CHECK(idb_io_from_opts(NULL) == idb_io_posix());
    CHECK(idb_io_from_opts(&o) == idb_io_posix());
    o.io = &mine;
    CHECK(idb_io_from_opts(&o) == &mine);
}

typedef struct {
    int saw_a, saw_b, other;
} list_seen;

static int list_cb(void *arg, const char *name)
{
    list_seen *s = arg;

    if (strcmp(name, "a") == 0)
        s->saw_a++;
    else if (strcmp(name, "b") == 0)
        s->saw_b++;
    else
        s->other++;
    return 0;
}

static void test_posix_files(const struct idb_io *io, const char *dir)
{
    char a[600], b[600], sub[600];
    const char data[] = "0123456789abcdef";
    char back[sizeof data];
    const void *map = NULL;
    idb_io_stat_t st;
    list_seen seen = {0};
    int fd, fd2;

    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    snprintf(sub, sizeof sub, "%s/sub", dir);

    /* create, write, sync, read back */
    fd = io->open(io->ctx, a, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK_EQ_INT(io->open(io->ctx, a, IDB_IO_RDWR | IDB_IO_CREATE | IDB_IO_EXCL, 0600), -EEXIST);
    CHECK_EQ_INT(idb_io_pwrite_all(io, fd, data, sizeof data, 0), 0);
    CHECK_EQ_INT(io->fdatasync(io->ctx, fd), 0);
    CHECK_EQ_INT(io->fsync(io->ctx, fd), 0);
    CHECK_EQ_INT(io->full_fsync(io->ctx, fd), 0);
    CHECK_EQ_INT(idb_io_pread_all(io, fd, back, sizeof back, 0), 0);
    CHECK(memcmp(back, data, sizeof data) == 0);
    CHECK_EQ_INT(io->pread(io->ctx, fd, back, sizeof back, sizeof data), 0); /* EOF */
    CHECK_EQ_INT(io->fstat(io->ctx, fd, &st), 0);
    CHECK_EQ_INT(st.size, sizeof data);
    CHECK((st.mode & 0777) == 0600);

    /* map (read-only, shared) sees the bytes */
    CHECK_EQ_INT(io->mmap(io->ctx, fd, sizeof data, &map), 0);
    CHECK(map && memcmp(map, data, sizeof data) == 0);
    CHECK_EQ_INT(io->munmap(io->ctx, map, sizeof data), 0);
    CHECK_EQ_INT(io->mmap(io->ctx, fd, 0, &map), -EINVAL);

    /* truncate */
    CHECK_EQ_INT(io->ftruncate(io->ctx, fd, 4), 0);
    CHECK_EQ_INT(io->fstat(io->ctx, fd, &st), 0);
    CHECK_EQ_INT(st.size, 4);

    /* flock: a second open file description cannot take EX while the first holds it */
    fd2 = io->open(io->ctx, a, IDB_IO_RDONLY, 0);
    CHECK(fd2 >= 0);
    CHECK_EQ_INT(io->flock(io->ctx, fd, IDB_IO_LOCK_EX), 0);
    CHECK_EQ_INT(io->flock(io->ctx, fd2, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB), -EWOULDBLOCK);
    CHECK_EQ_INT(io->flock(io->ctx, fd, IDB_IO_LOCK_UN), 0);
    CHECK_EQ_INT(io->flock(io->ctx, fd2, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB), 0);
    CHECK_EQ_INT(io->flock(io->ctx, fd2, 99), -EINVAL);
    CHECK_EQ_INT(io->close(io->ctx, fd2), 0);
    CHECK_EQ_INT(io->close(io->ctx, fd), 0);

    /* append mode: write() goes to the end */
    fd = io->open(io->ctx, a, IDB_IO_RDWR | IDB_IO_APPEND, 0);
    CHECK(fd >= 0);
    CHECK_EQ_INT(idb_io_write_all(io, fd, "XY", 2), 0);
    CHECK_EQ_INT(idb_io_pread_all(io, fd, back, 6, 0), 0);
    CHECK(memcmp(back, "0123XY", 6) == 0);
    CHECK_EQ_INT(io->read(io->ctx, fd, back, 1), 0); /* write() left the offset at the end */
    CHECK_EQ_INT(io->close(io->ctx, fd), 0);
    fd = io->open(io->ctx, a, IDB_IO_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK_EQ_INT(io->read(io->ctx, fd, back, 2), 2); /* a fresh descriptor reads from 0 */
    CHECK(memcmp(back, "01", 2) == 0);
    CHECK(io->write(io->ctx, fd, "Z", 1) < 0); /* read-only */
    CHECK_EQ_INT(io->close(io->ctx, fd), 0);

    /* rename + directory sync; stat on the old name is ENOENT */
    CHECK_EQ_INT(io->rename(io->ctx, a, b), 0);
    CHECK_EQ_INT(io->sync_dir(io->ctx, dir), 0);
    CHECK_EQ_INT(io->stat(io->ctx, a, &st), -ENOENT);
    CHECK_EQ_INT(io->stat(io->ctx, b, &st), 0);
    CHECK_EQ_INT(st.size, 6);

    /* mkdir, list, then clean up */
    CHECK_EQ_INT(io->mkdir(io->ctx, sub, 0700), 0);
    CHECK_EQ_INT(io->mkdir(io->ctx, sub, 0700), -EEXIST);
    fd = io->open(io->ctx, sub, IDB_IO_DIR, 0);
    CHECK(fd >= 0);
    CHECK_EQ_INT(io->fsync(io->ctx, fd), 0);
    CHECK_EQ_INT(io->close(io->ctx, fd), 0);
    CHECK_EQ_INT(io->list(io->ctx, dir, list_cb, &seen), 0);
    CHECK_EQ_INT(seen.saw_a, 0);
    CHECK_EQ_INT(seen.saw_b, 1);
    CHECK_EQ_INT(seen.other, 1); /* "sub" */
    CHECK_EQ_INT(io->list(io->ctx, a, list_cb, &seen), -ENOENT);
    CHECK_EQ_INT(io->is_remote(io->ctx, dir), 0);
    CHECK_EQ_INT(io->is_remote(io->ctx, a), -ENOENT);
    CHECK_EQ_INT(io->rmdir(io->ctx, sub), 0);
    CHECK_EQ_INT(io->unlink(io->ctx, b), 0);
    CHECK_EQ_INT(io->unlink(io->ctx, b), -ENOENT);
    CHECK_EQ_INT(io->open(io->ctx, a, IDB_IO_RDONLY, 0), -ENOENT);
}

IDB_TEST_MAIN("test_idb_io")
{
    const struct idb_io *io = idb_io_posix();
    const char *dir = idb_test_dir("test_idb_io");

    test_short_counts();
    test_err_map();
    test_from_opts();
    test_posix_files(io, dir);
    CHECK_EQ_INT(io->rmdir(io->ctx, dir), 0);
    return 0;
}
