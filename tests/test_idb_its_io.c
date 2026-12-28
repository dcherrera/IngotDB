/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_its_io.c
 * @brief Shard file I/O goes through idb_io (IngotTS's its_io hook, src/idb_ingotts.c): a
 *        recording backend sees every segment and blob shard create (0600), write, sync and
 *        map, the directory sync after a create, and IDB_SYNC_FULL as full_fsync; faults it
 *        injects into a shard's write or sync fail the seal or the commit and lose nothing; a
 *        shard gone by the time IngotTS opens it reads as IDB_ECORRUPT (a refresh retries that).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "idb_internal.h"

static char SDIR[600], BASE[600];
static int NDIR;

/* ---- the recording backend ---- */

enum { K_OTHER, K_SEG, K_BLOB, K_SEGDIR, K_BLOBDIR, K_N };
enum { MAXFD = 1024, MAXMAP = 256 };

typedef struct {
    int creates, opens_rd, pwrites, fsyncs, fdatasyncs, full_fsyncs, fstats, mmaps, munmaps;
    int closes, unlinks, bad_mode;
} counts;

static pthread_mutex_t MU = PTHREAD_MUTEX_INITIALIZER;
static counts C[K_N];
static int FD_KIND[MAXFD];
static struct {
    const void *p;
    int kind;
} MAPS[MAXMAP];
/* Fault: FAIL_ERR into op FAIL_OP on FAIL_KIND files, after FAIL_SKIP such calls pass. */
static int FAIL_KIND, FAIL_OP, FAIL_ERR, FAIL_SKIP;
enum { OP_PWRITE = 1, OP_SYNC, OP_OPEN };
static struct idb_io REC;

static int ends_with(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);

    return n >= m && strcmp(s + n - m, suf) == 0;
}

static int path_kind(const char *path, uint32_t flags)
{
    if (flags & IDB_IO_DIR)
        return ends_with(path, "/seg") ? K_SEGDIR : ends_with(path, "/blob") ? K_BLOBDIR : K_OTHER;
    if (!ends_with(path, ".its"))
        return K_OTHER;
    return strstr(path, "/seg/") ? K_SEG : strstr(path, "/blob/") ? K_BLOB : K_OTHER;
}

static int fd_kind(int fd)
{
    return fd >= 0 && fd < MAXFD ? FD_KIND[fd] : K_OTHER;
}

/* Called with MU held: 1 when this call takes the armed fault. */
static int take_fault(int kind, int op)
{
    if (FAIL_ERR == 0 || FAIL_KIND != kind || FAIL_OP != op)
        return 0;
    if (FAIL_SKIP > 0) {
        FAIL_SKIP--;
        return 0;
    }
    return 1;
}

static int rec_open(void *ctx, const char *path, uint32_t flags, uint32_t mode)
{
    int k = path_kind(path, flags), fd;

    pthread_mutex_lock(&MU);
    fd = !(flags & IDB_IO_CREATE) && take_fault(k, OP_OPEN) ? -FAIL_ERR : 0;
    pthread_mutex_unlock(&MU);
    if (fd < 0)
        return fd;
    fd = idb_io_posix()->open(ctx, path, flags, mode);
    pthread_mutex_lock(&MU);
    if (fd >= 0 && fd < MAXFD)
        FD_KIND[fd] = k;
    if (fd >= 0 && (flags & IDB_IO_CREATE)) {
        C[k].creates++;
        C[k].bad_mode += mode != 0600;
    } else if (fd >= 0) {
        C[k].opens_rd += !(flags & IDB_IO_RDWR);
    }
    pthread_mutex_unlock(&MU);
    return fd;
}

static int rec_close(void *ctx, int fd)
{
    pthread_mutex_lock(&MU);
    C[fd_kind(fd)].closes++;
    if (fd >= 0 && fd < MAXFD)
        FD_KIND[fd] = K_OTHER;
    pthread_mutex_unlock(&MU);
    return idb_io_posix()->close(ctx, fd);
}

static ssize_t rec_pwrite(void *ctx, int fd, const void *buf, size_t len, uint64_t off)
{
    int k, fail;

    pthread_mutex_lock(&MU);
    k = fd_kind(fd);
    C[k].pwrites++;
    fail = take_fault(k, OP_PWRITE) ? FAIL_ERR : 0;
    if (fail && len <= 1)
        FAIL_ERR = 0; /* a short write each time, then one error */
    pthread_mutex_unlock(&MU);
    if (fail) /* the shard must keep no half frame */
        return len > 1 ? idb_io_posix()->pwrite(ctx, fd, buf, len / 2, off) : -fail;
    return idb_io_posix()->pwrite(ctx, fd, buf, len, off);
}

static int rec_sync(void *ctx, int fd, int which)
{
    int k, fail;

    pthread_mutex_lock(&MU);
    k = fd_kind(fd);
    if (which == 0)
        C[k].fsyncs++;
    else if (which == 1)
        C[k].fdatasyncs++;
    else
        C[k].full_fsyncs++;
    fail = take_fault(k, OP_SYNC);
    if (fail)
        FAIL_ERR = 0; /* one failing sync */
    pthread_mutex_unlock(&MU);
    if (fail)
        return -EIO;
    return which == 0   ? idb_io_posix()->fsync(ctx, fd)
           : which == 1 ? idb_io_posix()->fdatasync(ctx, fd)
                        : idb_io_posix()->full_fsync(ctx, fd);
}

static int rec_fsync(void *ctx, int fd)
{
    return rec_sync(ctx, fd, 0);
}

static int rec_fdatasync(void *ctx, int fd)
{
    return rec_sync(ctx, fd, 1);
}

static int rec_full_fsync(void *ctx, int fd)
{
    return rec_sync(ctx, fd, 2);
}

static int rec_fstat(void *ctx, int fd, idb_io_stat_t *st)
{
    pthread_mutex_lock(&MU);
    C[fd_kind(fd)].fstats++;
    pthread_mutex_unlock(&MU);
    return idb_io_posix()->fstat(ctx, fd, st);
}

static int rec_mmap(void *ctx, int fd, size_t len, const void **out)
{
    int rc = idb_io_posix()->mmap(ctx, fd, len, out);

    pthread_mutex_lock(&MU);
    C[fd_kind(fd)].mmaps += rc == 0;
    for (int i = 0; rc == 0 && i < MAXMAP; i++) {
        if (!MAPS[i].p) {
            MAPS[i].p = *out;
            MAPS[i].kind = fd_kind(fd);
            break;
        }
    }
    pthread_mutex_unlock(&MU);
    return rc;
}

static int rec_munmap(void *ctx, const void *p, size_t len)
{
    pthread_mutex_lock(&MU);
    for (int i = 0; i < MAXMAP; i++) {
        if (MAPS[i].p == p) {
            C[MAPS[i].kind].munmaps++;
            MAPS[i].p = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&MU);
    return idb_io_posix()->munmap(ctx, p, len);
}

static int rec_unlink(void *ctx, const char *path)
{
    pthread_mutex_lock(&MU);
    C[path_kind(path, 0)].unlinks++;
    pthread_mutex_unlock(&MU);
    return idb_io_posix()->unlink(ctx, path);
}

static void rec_reset(void)
{
    pthread_mutex_lock(&MU);
    memset(C, 0, sizeof C);
    FAIL_ERR = 0;
    pthread_mutex_unlock(&MU);
}

static void arm(int kind, int op, int err, int skip)
{
    pthread_mutex_lock(&MU);
    FAIL_KIND = kind;
    FAIL_OP = op;
    FAIL_ERR = err;
    FAIL_SKIP = skip;
    pthread_mutex_unlock(&MU);
}

static void rec_init(void)
{
    REC = *idb_io_posix();
    REC.open = rec_open;
    REC.close = rec_close;
    REC.pwrite = rec_pwrite;
    REC.fsync = rec_fsync;
    REC.fdatasync = rec_fdatasync;
    REC.full_fsync = rec_full_fsync;
    REC.fstat = rec_fstat;
    REC.mmap = rec_mmap;
    REC.munmap = rec_munmap;
    REC.unlink = rec_unlink;
    for (int i = 0; i < MAXFD; i++)
        FD_KIND[i] = K_OTHER;
}

/* ---- the store ---- */

static const idb_col_def COLS[] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_BLOB}};

static void new_dir(const char *name)
{
    snprintf(SDIR, sizeof SDIR, "%.500s/%.40s-%d.idb", BASE, name, NDIR++);
}

static idb *open_db(int sync)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .io = &REC, .sync = sync};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(SDIR, &o, &db, NULL, 0), 0);
    if (db)
        db->log_limit = 2048;
    return db;
}

/* v of row k: byte i = (k + i) % 251, n bytes. */
static void fill(uint8_t *p, size_t n, int64_t k)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(((uint64_t)k + i) % 251);
}

static int put(idb *db, int64_t k, size_t n)
{
    uint8_t *v = malloc(n);
    idb_txn *t = NULL;
    idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_BLOB, .p = v, .len = n}};
    int rc = v ? idb_begin(db, IDB_WRITE, &t) : IDB_ENOMEM;

    if (rc == 0) {
        fill(v, n, k);
        rc = idb_put(t, "t", row, 2);
        if (rc)
            idb_rollback(t);
        else
            rc = idb_commit(t, NULL);
    }
    free(v);
    return rc;
}

/* 1 when row k holds n bytes as written, 0 when it is absent, -1 when it is wrong. */
static int has(idb *db, int64_t k, size_t n)
{
    idb_txn *t;
    idb_val key = {.type = IDB_INT, .i = k}, row[2];
    uint8_t *want = malloc(n ? n : 1);
    int rc, ok = -1;

    if (!want || idb_begin(db, IDB_READ, &t) != 0) {
        free(want);
        return -1;
    }
    fill(want, n, k);
    rc = idb_get(t, "t", &key, row, 2);
    if (rc == IDB_ENOTFOUND)
        ok = 0;
    else if (rc == 0)
        ok = row[1].type == IDB_BLOB && row[1].len == n && memcmp(row[1].p, want, n) == 0 ? 1 : -1;
    idb_rollback(t);
    free(want);
    return ok;
}

static void make_table(idb *db)
{
    idb_table_def t = {.name = "t", .cols = COLS, .ncols = 2, .nkey = 1, .blob_inline_max = 1024};

    CHECK_EQ_INT(idb_table_create(db, &t), 0);
}

static int seal_all(idb *db)
{
    int n = 0, rc;

    while ((rc = idb_seal_step(db)) == 1)
        n++;
    return rc < 0 ? rc : n;
}

/* Shard files in SDIR/sub, and how many of them anyone but the owner may open. */
static int shard_files(const char *sub, int *open_to_others)
{
    char d[700], p[1000];
    DIR *dp;
    struct dirent *e;
    struct stat st;
    int n = 0;

    *open_to_others = 0;
    snprintf(d, sizeof d, "%s/%s", SDIR, sub);
    dp = opendir(d);
    while (dp && (e = readdir(dp))) {
        if (!ends_with(e->d_name, ".its"))
            continue;
        snprintf(p, sizeof p, "%s/%s", d, e->d_name);
        n++;
        *open_to_others += stat(p, &st) != 0 || (st.st_mode & 0077) != 0;
    }
    if (dp)
        closedir(dp);
    return n;
}

/* Rows 0..n-1: small ones in segments, every 4th a 4 KiB blob in a blob shard. */
static void fill_store(idb *db, int n)
{
    for (int64_t k = 0; k < n; k++)
        CHECK_EQ_INT(put(db, k, k % 4 == 0 ? 4096 : 64), 0);
}

static void check_rows(idb *db, int n)
{
    int bad = 0;

    for (int64_t k = 0; k < n; k++)
        bad += has(db, k, k % 4 == 0 ? 4096 : 64) != 1;
    CHECK_EQ_INT(bad, 0);
}

/* Writing: every shard's create, writes and syncs, and the directory sync, are seen. */
static void writes_seen(int sync)
{
    idb *db;
    int nseg, others;

    new_dir(sync == IDB_SYNC_FULL ? "full" : "data");
    rec_reset();
    db = open_db(sync);
    if (!db)
        return;
    make_table(db);
    fill_store(db, 120);
    nseg = seal_all(db);
    CHECK(nseg >= 2);
    check_rows(db, 120);
    pthread_mutex_lock(&MU);
    CHECK_EQ_INT(C[K_SEG].creates, nseg);
    CHECK(C[K_BLOB].creates >= 1);
    CHECK_EQ_INT(C[K_SEG].bad_mode + C[K_BLOB].bad_mode, 0); /* 0600, not IngotTS's 0644 */
    CHECK(C[K_SEG].pwrites >= 2 * nseg);                    /* header, blocks, index + footer */
    CHECK(C[K_BLOB].pwrites >= 2 * C[K_BLOB].creates);
    CHECK(C[K_SEGDIR].opens_rd >= nseg); /* the parent-directory sync after each create */
    CHECK(C[K_BLOBDIR].opens_rd >= C[K_BLOB].creates);
    for (int k = K_SEG; k <= K_BLOBDIR; k++) {
        int syncs = C[k].fsyncs + C[k].fdatasyncs + C[k].full_fsyncs;

        CHECK(syncs >= (k == K_SEG ? 2 * nseg : 1));
        if (sync == IDB_SYNC_FULL && k <= K_BLOB)
            CHECK_EQ_INT(syncs, C[k].full_fsyncs); /* F_FULLFSYNC, never plain fsync */
        if (sync != IDB_SYNC_FULL && k <= K_BLOB)
            CHECK_EQ_INT(C[k].full_fsyncs, 0);
    }
    pthread_mutex_unlock(&MU);
    CHECK_EQ_INT(shard_files("seg", &others), nseg);
    CHECK_EQ_INT(others, 0);
    CHECK(shard_files("blob", &others) >= 1);
    CHECK_EQ_INT(others, 0);
    rec_reset(); /* compaction writes its outputs through idb_io too */
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    check_rows(db, 120);
    pthread_mutex_lock(&MU);
    CHECK(C[K_SEG].creates >= 1);
    CHECK(C[K_SEG].pwrites >= 2 * C[K_SEG].creates);
    if (sync == IDB_SYNC_FULL)
        CHECK(C[K_SEG].full_fsyncs >= 2 * C[K_SEG].creates && C[K_SEG].fsyncs == 0);
    pthread_mutex_unlock(&MU);
    idb_close(db);
}

/* Reading: a reopened store maps its shards through idb_io and unmaps them all at close. */
static void reads_seen(void)
{
    idb *db;

    new_dir("read");
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    make_table(db);
    fill_store(db, 120);
    CHECK(seal_all(db) >= 2);
    idb_close(db);
    rec_reset();
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    check_rows(db, 120);
    pthread_mutex_lock(&MU);
    /* each segment: idb's own size + hash check, then IngotTS's mapping, which stays */
    CHECK(C[K_SEG].mmaps > C[K_SEG].munmaps);
    CHECK(C[K_BLOB].opens_rd >= 1 && C[K_BLOB].mmaps > C[K_BLOB].munmaps);
    pthread_mutex_unlock(&MU);
    idb_close(db);
    pthread_mutex_lock(&MU);
    CHECK_EQ_INT(C[K_SEG].mmaps, C[K_SEG].munmaps);
    CHECK_EQ_INT(C[K_BLOB].mmaps, C[K_BLOB].munmaps);
    CHECK_EQ_INT(C[K_SEG].opens_rd + C[K_SEG].creates, C[K_SEG].closes);
    pthread_mutex_unlock(&MU);
}

/* A fault in a segment's write or sync (after skip such calls pass: 0 = in the create, 1 = the
 * seal's block write or final fsync) fails that seal; the rows stay in the log, no shard file is
 * left, and the next seal writes them. */
static void seal_fault(int op, int err, int skip)
{
    idb *db;
    int rc, others;

    new_dir(op == OP_SYNC ? "segsync" : "segwrite");
    rec_reset();
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    make_table(db);
    for (int64_t k = 0; k < 60; k++)
        CHECK_EQ_INT(put(db, k, 64), 0);
    arm(K_SEG, op, err, skip);
    rc = idb_seal_step(db);
    CHECK_EQ_INT(rc, IDB_EIO);
    pthread_mutex_lock(&MU);
    CHECK_EQ_INT(C[K_SEG].creates, 1);
    CHECK_EQ_INT(C[K_SEG].closes, 1); /* the failed shard was closed through idb_io */
    pthread_mutex_unlock(&MU);
    CHECK_EQ_INT(shard_files("seg", &others), 0);
    arm(K_OTHER, 0, 0, 0);
    for (int64_t k = 0; k < 60; k++)
        CHECK_EQ_INT(has(db, k, 64), 1);
    CHECK(seal_all(db) >= 1);
    idb_close(db);
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    for (int64_t k = 0; k < 60; k++)
        CHECK_EQ_INT(has(db, k, 64), 1);
    idb_close(db);
}

/* A fault in a blob shard's write fails that commit and leaves no row; the store goes on. */
static void blob_fault(void)
{
    idb *db;

    new_dir("blobwrite");
    rec_reset();
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    make_table(db);
    CHECK_EQ_INT(put(db, 1, 4096), 0);
    arm(K_BLOB, OP_PWRITE, ENOSPC, 1);
    CHECK(put(db, 2, 4096) < 0);
    arm(K_OTHER, 0, 0, 0);
    CHECK_EQ_INT(has(db, 1, 4096), 1);
    CHECK_EQ_INT(has(db, 2, 4096), 0);
    CHECK_EQ_INT(put(db, 3, 4096), 0);
    CHECK_EQ_INT(has(db, 3, 4096), 1);
    idb_close(db);
}

/* idb_get's rc for row k (or idb_begin's). */
static int read_rc(idb *db, int64_t k)
{
    idb_txn *t;
    idb_val key = {.type = IDB_INT, .i = k}, row[2];
    int rc = idb_begin(db, IDB_READ, &t);

    if (rc)
        return rc;
    rc = idb_get(t, "t", &key, row, 2);
    idb_rollback(t);
    return rc;
}

/* A shard there for idb's own check but gone when IngotTS opens it (skip = the opens that pass:
 * a segment's size + hash check opens it first; a blob shard is only stat'ed) is what a refresh
 * sees when a seal or compaction installs and cleanup unlinks in between: IDB_ECORRUPT, which the
 * refresh retries once CURRENT has moved. Any other open error stays IDB_EIO. */
static void open_gone(int kind, int skip)
{
    const int errs[2] = {ENOENT, EIO};
    idb *db;

    new_dir(kind == K_SEG ? "seggone" : "blobgone");
    rec_reset();
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    make_table(db);
    fill_store(db, 120);
    CHECK(seal_all(db) >= 2);
    idb_close(db);
    for (int i = 0; i < 2; i++) {
        idb_opts o = {.io = &REC, .sync = IDB_SYNC_DATA};
        int rc;

        db = NULL;
        arm(kind, OP_OPEN, errs[i], skip);
        rc = idb_open(SDIR, &o, &db, NULL, 0);
        for (int64_t k = 0; rc == 0 && k < 120; k += 4) /* blob shards open on first read */
            rc = read_rc(db, k);
        arm(K_OTHER, 0, 0, 0);
        CHECK_EQ_INT(rc, errs[i] == ENOENT ? IDB_ECORRUPT : IDB_EIO);
        if (db)
            idb_close(db);
    }
    db = open_db(IDB_SYNC_DATA);
    if (!db)
        return;
    check_rows(db, 120);
    idb_close(db);
}

IDB_TEST_MAIN("test_idb_its_io")
{
    idb_seal_default = 0;    /* sealed by hand: the counts are per seal */
    idb_compact_default = 0; /* no merging behind the counts */
    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_idb_its_io"));
    rec_init();
    writes_seen(IDB_SYNC_DATA);
    writes_seen(IDB_SYNC_FULL);
    reads_seen();
    seal_fault(OP_PWRITE, ENOSPC, 0);
    seal_fault(OP_PWRITE, ENOSPC, 1);
    seal_fault(OP_SYNC, EIO, 0);
    seal_fault(OP_SYNC, EIO, 1);
    blob_fault();
    open_gone(K_SEG, 1);
    open_gone(K_BLOB, 0);
    return 0;
}
