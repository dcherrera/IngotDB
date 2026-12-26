/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_lock.c
 * @brief Tests LOCK, SEAL and COMPACT (spec §12): the lock files, LOCK held only for a write
 *        transaction, readers taking no lock, the lock_timeout_ms wait (IDB_EBUSY, no wait,
 *        a wait that ends when the holder lets go), two writable handles in one process
 *        catching up on each other, SEAL/COMPACT tries, maintenance holds (a no-wait writer
 *        waits for an install's LOCK or writer slot, and still fails at once on another
 *        writer's), and the network file system refusal.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * A flock belongs to an open file description, so a second open of LOCK in this process
 * conflicts with the store's exactly as another process would.
 */
#include "test_harness.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/file.h>
#include <time.h>

#include "idb_internal.h"
#include "idb_lock.h"

static const idb_col_def CTR[] = {
    {.name = "k", .type = IDB_TEXT, .flags = IDB_COL_NOT_NULL},
    {.name = "n", .type = IDB_INT, .flags = IDB_COL_NOT_NULL},
};

#define TXT(s) ((idb_val){.type = IDB_TEXT, .p = (s), .len = sizeof(s) - 1})
#define INT(x) ((idb_val){.type = IDB_INT, .i = (x)})

static char DIR[600];

static idb *open_db(uint32_t flags, int timeout_ms, const struct idb_io *io)
{
    idb_opts o = {.flags = flags, .lock_timeout_ms = timeout_ms, .io = io};
    idb *db = NULL;
    char err[128];
    int rc = idb_open(DIR, &o, &db, err, sizeof err);

    if (rc)
        fprintf(stderr, "open %s: %s (%s)\n", DIR, idb_error_name(rc), err);
    return db;
}

/* Another open file description of a lock file, as a second process would hold it. */
static int raw_lock_fd(const char *name)
{
    char path[700];

    snprintf(path, sizeof path, "%s/%s", DIR, name);
    return open(path, O_RDWR | O_CLOEXEC);
}

static int raw_try(int fd)
{
    return flock(fd, LOCK_EX | LOCK_NB) == 0 ? 0 : errno;
}

static double ms_since(int64_t t0)
{
    return (double)(idb_mono_ns() - t0) / 1e6;
}

/* Add delta to counter k in one write transaction. */
static int bump(idb *db, int64_t delta)
{
    idb_txn *t;
    idb_val key = TXT("k"), row[2];
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_get(t, "ctr", &key, row, 2);
    if (rc == IDB_ENOTFOUND)
        row[1] = INT(0), rc = 0;
    row[0] = key;
    row[1].i += delta;
    if (rc == 0)
        rc = idb_put(t, "ctr", row, 2);
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

static int64_t counter(idb *db)
{
    idb_txn *t;
    idb_val key = TXT("k"), row[2];
    int rc = idb_begin(db, IDB_READ, &t);

    if (rc)
        return -1;
    rc = idb_get(t, "ctr", &key, row, 2);
    idb_rollback(t);
    return rc ? -1 : row[1].i;
}

static void lock_files(void)
{
    static const char *const names[4] = {"LOCK", "SEAL", "COMPACT", "MAINT"};
    idb_table_def def = {.name = "ctr", .cols = CTR, .ncols = 2, .nkey = 1};
    idb *db = open_db(IDB_OPEN_CREATE, 0, NULL);
    char path[700];
    struct stat st;

    CHECK(db != NULL);
    if (!db)
        return;
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", DIR, names[i]);
        CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
        CHECK(strcmp(idb_lock_name(i), names[i]) == 0);
    }
    CHECK(idb_lock_name(4) == NULL);
    idb_close(db);
}

static void lock_per_transaction(void)
{
    idb *db = open_db(0, 0, NULL), *ro = open_db(IDB_OPEN_READONLY, 0, NULL);
    int fd = raw_lock_fd("LOCK");
    idb_txn *t;

    CHECK(db && ro && fd >= 0);
    if (!db || !ro || fd < 0)
        return;
    /* free between transactions: an open writable handle holds nothing */
    CHECK_EQ_INT(raw_try(fd), 0);
    flock(fd, LOCK_UN);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(raw_try(fd), EWOULDBLOCK);
    idb_rollback(t);
    CHECK_EQ_INT(raw_try(fd), 0);
    flock(fd, LOCK_UN);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(raw_try(fd), EWOULDBLOCK);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(raw_try(fd), 0);
    /* readers take no lock: a read transaction runs while someone else holds LOCK */
    {
        idb *nw = open_db(0, -1, NULL);

        CHECK_EQ_INT(nw ? bump(nw, 0) : -1, IDB_EBUSY); /* LOCK is held here (fd) */
        idb_close(nw);
    }
    CHECK_EQ_INT(idb_begin(ro, IDB_READ, &t), 0);
    idb_rollback(t);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    idb_rollback(t);
    flock(fd, LOCK_UN);
    close(fd);
    idb_close(ro);
    idb_close(db);
}

static void timeouts(void)
{
    idb *slow = open_db(0, 80, NULL), *now = open_db(0, -1, NULL);
    int fd = raw_lock_fd("LOCK");
    idb_txn *t = NULL;
    int64_t t0;
    double ms;

    CHECK(slow && now && fd >= 0);
    if (!slow || !now || fd < 0)
        return;
    CHECK_EQ_INT(raw_try(fd), 0);
    t0 = idb_mono_ns();
    CHECK_EQ_INT(idb_begin(slow, IDB_WRITE, &t), IDB_EBUSY);
    ms = ms_since(t0);
    CHECK(ms >= 75 && ms < 2000);
    t0 = idb_mono_ns();
    CHECK_EQ_INT(idb_begin(now, IDB_WRITE, &t), IDB_EBUSY);
    CHECK(ms_since(t0) < 50);
    CHECK_EQ_INT(idb_table_create(now, &(idb_table_def){.name = "x", .cols = CTR, .ncols = 2,
                                                         .nkey = 1}),
                 IDB_EBUSY);
    /* a busy writer slot still frees the handle for a later transaction */
    flock(fd, LOCK_UN);
    CHECK_EQ_INT(bump(now, 1), 0);
    CHECK_EQ_INT(bump(slow, 1), 0);
    close(fd);
    idb_close(slow);
    idb_close(now);
}

typedef struct {
    int fd;
    int hold_ms;
} holder_arg;

static void *holder(void *arg)
{
    holder_arg *h = arg;
    struct timespec ts = {0, (long)h->hold_ms * 1000000L};

    nanosleep(&ts, NULL);
    flock(h->fd, LOCK_UN);
    return NULL;
}

static void wait_then_take(void)
{
    idb *db = open_db(0, 3000, NULL);
    holder_arg h = {raw_lock_fd("LOCK"), 60};
    pthread_t th;
    int64_t t0;
    double ms;

    CHECK(db && h.fd >= 0);
    if (!db || h.fd < 0)
        return;
    CHECK_EQ_INT(raw_try(h.fd), 0);
    t0 = idb_mono_ns();
    CHECK_EQ_INT(pthread_create(&th, NULL, holder, &h), 0);
    CHECK_EQ_INT(bump(db, 1), 0); /* waits for the holder, then commits */
    ms = ms_since(t0);
    CHECK(ms >= 55 && ms < 2500);
    pthread_join(th, NULL);
    close(h.fd);
    idb_close(db);
}

static void two_writable_handles(void)
{
    idb *a = open_db(0, 0, NULL), *b = open_db(0, 0, NULL);
    int64_t start;

    CHECK(a && b);
    if (!a || !b)
        return;
    start = counter(a);
    CHECK(start >= 0);
    /* each write transaction catches up on the other handle's commits first: no lost update */
    for (int i = 0; i < 200; i++)
        CHECK_EQ_INT(bump(i % 2 ? a : b, 1), 0);
    CHECK_EQ_INT(counter(a), start + 200);
    CHECK_EQ_INT(counter(b), start + 200);
    idb_close(a);
    idb_close(b);
}

static void seal_compact(void)
{
    idb *db = open_db(0, 0, NULL);
    const struct idb_io *io = idb_io_posix();

    CHECK(db != NULL);
    if (!db)
        return;
    for (int w = IDB_LOCK_SEAL; w <= IDB_LOCK_COMPACT; w++) {
        int other = idb_lock_open(io, DIR, w);

        CHECK(other >= 0);
        CHECK_EQ_INT(idb_lock_take(io, db->lock_fd[w], -1), 0);
        CHECK_EQ_INT(idb_lock_take(io, other, -1), IDB_EBUSY);
        CHECK_EQ_INT(idb_lock_take(io, other, idb_lock_deadline(30)), IDB_EBUSY);
        /* SEAL and COMPACT never block a writer */
        CHECK_EQ_INT(bump(db, 0), 0);
        idb_lock_release(io, db->lock_fd[w]);
        CHECK_EQ_INT(idb_lock_take(io, other, -1), 0);
        idb_lock_release(io, other);
        io->close(io->ctx, other);
    }
    CHECK_EQ_INT(idb_lock_open(io, DIR, 7), IDB_EARG);
    idb_close(db);
}

/* Let go of a maintenance hold after hold_ms: LOCK, then MAINT, as an install does. */
typedef struct {
    int lock_fd, maint_fd, hold_ms;
} maint_arg;

static void *maint_holder(void *arg)
{
    maint_arg *h = arg;
    struct timespec ts = {0, (long)h->hold_ms * 1000000L};

    nanosleep(&ts, NULL);
    flock(h->lock_fd, LOCK_UN);
    flock(h->maint_fd, LOCK_UN);
    return NULL;
}

/* Release the handle's writer slot after 60 ms (an install of this handle finishing). */
static void *slot_holder(void *arg)
{
    struct timespec ts = {0, 60 * 1000000L};

    nanosleep(&ts, NULL);
    idb_writer_release(arg);
    return NULL;
}

static void maint_holds(void)
{
    idb *now = open_db(0, -1, NULL);
    maint_arg h = {raw_lock_fd("LOCK"), raw_lock_fd("MAINT"), 60};
    const struct idb_io *io = idb_io_posix();
    pthread_t th;
    int64_t t0;
    double ms;

    CHECK(now && h.lock_fd >= 0 && h.maint_fd >= 0);
    if (!now || h.lock_fd < 0 || h.maint_fd < 0)
        return;
    /* another handle's install holds MAINT and LOCK: the no-wait write waits, then commits */
    CHECK_EQ_INT(idb_lock_take_maint(io, h.lock_fd, h.maint_fd, -1), 0);
    CHECK_EQ_INT(idb_lock_take_maint(io, now->lock_fd[IDB_LOCK_WRITE],
                                     now->lock_fd[IDB_LOCK_MAINT], -1),
                 IDB_EBUSY); /* one install at a time */
    t0 = idb_mono_ns();
    CHECK_EQ_INT(pthread_create(&th, NULL, maint_holder, &h), 0);
    CHECK_EQ_INT(bump(now, 1), 0);
    ms = ms_since(t0);
    CHECK(ms >= 55 && ms < 2500);
    pthread_join(th, NULL);
    /* LOCK alone (a writer of another handle): still IDB_EBUSY at once */
    CHECK_EQ_INT(raw_try(h.lock_fd), 0);
    t0 = idb_mono_ns();
    CHECK_EQ_INT(bump(now, 1), IDB_EBUSY);
    CHECK(ms_since(t0) < 50);
    /* an install takes MAINT only while it has LOCK: it never leaves MAINT held while it
     * waits for a writer */
    CHECK_EQ_INT(idb_lock_take_maint(io, now->lock_fd[IDB_LOCK_WRITE],
                                     now->lock_fd[IDB_LOCK_MAINT], idb_lock_deadline(30)),
                 IDB_EBUSY);
    CHECK_EQ_INT(raw_try(h.maint_fd), 0);
    flock(h.maint_fd, LOCK_UN);
    /* ... and an install of a no-wait handle waits for that writer (no-wait writers never
     * starve it) */
    {
        holder_arg w = {h.lock_fd, 60};

        t0 = idb_mono_ns();
        CHECK_EQ_INT(pthread_create(&th, NULL, holder, &w), 0);
        CHECK_EQ_INT(idb_write_begin(now, 1), 0);
        ms = ms_since(t0);
        CHECK(ms >= 55 && ms < 2500);
        idb_write_end(now);
        pthread_join(th, NULL);
    }
    /* this handle's own install has the writer slot: the no-wait write waits for it */
    CHECK_EQ_INT(idb_writer_acquire(now, 1), 0);
    t0 = idb_mono_ns();
    CHECK_EQ_INT(pthread_create(&th, NULL, slot_holder, now), 0);
    CHECK_EQ_INT(bump(now, 1), 0);
    ms = ms_since(t0);
    CHECK(ms >= 55 && ms < 2500);
    pthread_join(th, NULL);
    /* a write transaction has the slot: a second no-wait one fails at once */
    CHECK_EQ_INT(idb_writer_acquire(now, 0), 0);
    t0 = idb_mono_ns();
    CHECK_EQ_INT(bump(now, 1), IDB_EBUSY);
    CHECK(ms_since(t0) < 50);
    idb_writer_release(now);
    CHECK_EQ_INT(bump(now, 1), 0);
    close(h.lock_fd);
    close(h.maint_fd);
    idb_close(now);
}

static int REMOTE_RC;

static int fake_remote(void *ctx, const char *path)
{
    (void)ctx;
    (void)path;
    return REMOTE_RC;
}

static void remote_fs(void)
{
    struct idb_io io = *idb_io_posix();
    char fresh[700];
    idb *db = NULL;
    idb_opts o = {.io = &io};

    io.is_remote = fake_remote;
    REMOTE_RC = 1;
    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), IDB_EREMOTEFS);
    o.flags = IDB_OPEN_READONLY;
    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), IDB_EREMOTEFS);
    snprintf(fresh, sizeof fresh, "%s-new", DIR);
    o.flags = IDB_OPEN_CREATE;
    CHECK_EQ_INT(idb_open(fresh, &o, &db, NULL, 0), IDB_EREMOTEFS);
    snprintf(fresh, sizeof fresh, "%s-new/STORE", DIR);
    CHECK(access(fresh, F_OK) != 0); /* refused before anything was written */
    REMOTE_RC = -EACCES;
    o.flags = 0;
    CHECK(idb_open(DIR, &o, &db, NULL, 0) < 0);
    CHECK_EQ_INT(idb_lock_check_local(&io, DIR), idb_io_err(-EACCES));
    REMOTE_RC = 0;
    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    idb_close(db);
    CHECK(db != NULL);
}

IDB_TEST_MAIN("test_idb_lock")
{
    snprintf(DIR, sizeof DIR, "%s/store.idb", idb_test_dir("test_idb_lock"));
    lock_files();
    lock_per_transaction();
    timeouts();
    wait_then_take();
    two_writable_handles();
    seal_compact();
    maint_holds();
    remote_fs();
    return 0;
}
