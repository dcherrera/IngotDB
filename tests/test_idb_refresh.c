/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_refresh.c
 * @brief Tests refresh and catch-up (spec §9.2, §8.1 step 2) with several handles on one store:
 *        a reader sees every commit made before its idb_begin and nothing after its snapshot;
 *        an unchanged store costs one stat + one fstat; log freezes (new log + manifest) while
 *        readers and a second writer follow; a crashed writer's torn tail ignored by readers
 *        and cut by the next writer only; manifests that drop a log or go back refused.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <errno.h>
#include <stdint.h>

#include "idb_internal.h"
#include "idb_manifest.h"

static const idb_col_def KV[] = {
    {.name = "k", .type = IDB_INT},
    {.name = "v", .type = IDB_TEXT},
};

static char DIR[600];

/* ---- counting I/O backend ---- */

static struct {
    struct idb_io io;
    int stats, fstats, preads, opens;
} CIO;

static int c_stat(void *c, const char *p, idb_io_stat_t *st)
{
    CIO.stats++;
    return idb_io_posix()->stat(c, p, st);
}
static int c_fstat(void *c, int fd, idb_io_stat_t *st)
{
    CIO.fstats++;
    return idb_io_posix()->fstat(c, fd, st);
}
static ssize_t c_pread(void *c, int fd, void *b, size_t n, uint64_t off)
{
    CIO.preads++;
    return idb_io_posix()->pread(c, fd, b, n, off);
}
static int c_open(void *c, const char *p, uint32_t f, uint32_t m)
{
    CIO.opens++;
    return idb_io_posix()->open(c, p, f, m);
}

static const struct idb_io *counter_io(void)
{
    CIO.io = *idb_io_posix();
    CIO.io.stat = c_stat;
    CIO.io.fstat = c_fstat;
    CIO.io.pread = c_pread;
    CIO.io.open = c_open;
    return &CIO.io;
}

static void zero_counts(void)
{
    CIO.stats = CIO.fstats = CIO.preads = CIO.opens = 0;
}

static idb *open_db(uint32_t flags, const struct idb_io *io)
{
    idb_opts o = {.flags = flags, .io = io};
    idb *db = NULL;
    char err[128];
    int rc = idb_open(DIR, &o, &db, err, sizeof err);

    if (rc)
        fprintf(stderr, "open %s: %s (%s)\n", DIR, idb_error_name(rc), err);
    return db;
}

static int put_kv(idb *db, int64_t k, size_t vlen)
{
    static char text[512];
    idb_txn *t;
    idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_TEXT, .p = text, .len = vlen}};
    int rc = idb_begin(db, IDB_WRITE, &t);

    memset(text, 'a' + (int)(k % 26), sizeof text);
    if (rc)
        return rc;
    rc = idb_put(t, "kv", row, 2);
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

static int count_cb(void *arg, const idb_val *row, int ncols)
{
    (void)row;
    (void)ncols;
    (*(int64_t *)arg)++;
    return 0;
}

/* Rows of kv in a fresh read transaction (-1 on error); *seq = its snapshot. */
static int64_t rows(idb *db, uint64_t *seq)
{
    idb_txn *t;
    int64_t n = 0;
    int rc = idb_begin(db, IDB_READ, &t);

    if (rc)
        return -1;
    rc = idb_txn_rows(t, "kv", count_cb, &n);
    if (seq)
        *seq = t->snap;
    idb_rollback(t);
    return rc ? -1 : n;
}

static uint64_t file_size(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 ? (uint64_t)st.st_size : 0;
}

static void readers_follow(void)
{
    idb_table_def def = {.name = "kv", .cols = KV, .ncols = 2, .nkey = 1};
    idb *w = open_db(IDB_OPEN_CREATE, NULL), *r;
    idb_txn *held;
    uint64_t s1 = 0, s2 = 0;

    CHECK(w != NULL);
    if (!w)
        return;
    CHECK_EQ_INT(idb_table_create(w, &def), 0);
    r = open_db(IDB_OPEN_READONLY, counter_io());
    CHECK(r != NULL);
    if (!r)
        return;
    CHECK_EQ_INT(rows(r, &s1), 0);
    CHECK_EQ_INT(put_kv(w, 1, 10), 0);
    CHECK_EQ_INT(rows(r, &s2), 1); /* a commit made before begin is seen */
    CHECK(s2 == s1 + 1);
    CHECK_EQ_INT(idb_begin(r, IDB_READ, &held), 0);
    CHECK_EQ_INT(put_kv(w, 2, 10), 0);
    {
        int64_t n = 0;

        CHECK_EQ_INT(idb_txn_rows(held, "kv", count_cb, &n), 0);
        CHECK_EQ_INT(n, 1); /* the held snapshot does not move */
    }
    CHECK_EQ_INT(rows(r, NULL), 2);
    idb_rollback(held);
    /* nothing changed: one stat (CURRENT) + one fstat (the active log), nothing read */
    zero_counts();
    CHECK_EQ_INT(rows(r, NULL), 2);
    CHECK_EQ_INT(CIO.stats, 1);
    CHECK_EQ_INT(CIO.fstats, 1);
    CHECK_EQ_INT(CIO.preads + CIO.opens, 0);
    /* one commit: the same two calls plus one read of the new bytes */
    CHECK_EQ_INT(put_kv(w, 3, 10), 0);
    zero_counts();
    CHECK_EQ_INT(rows(r, NULL), 3);
    CHECK_EQ_INT(CIO.stats, 1);
    CHECK_EQ_INT(CIO.fstats, 1);
    CHECK_EQ_INT(CIO.preads, 1);
    idb_close(r);
    idb_close(w);
}

static int count_manifests(void)
{
    char p[800];
    int n = 0;

    for (int g = 1; g < 400; g++) {
        snprintf(p, sizeof p, "%s/MANIFEST-%06d", DIR, g);
        n += file_size(p) > 0;
    }
    return n;
}

static void freezes(void)
{
    idb *w = open_db(0, NULL), *w2 = open_db(0, NULL), *r = open_db(IDB_OPEN_READONLY, NULL);
    idb *lazy = open_db(IDB_OPEN_READONLY, NULL);
    int64_t base, k = 100;
    int bad = 0;

    CHECK(w && w2 && r && lazy);
    if (!w || !w2 || !r || !lazy)
        return;
    base = rows(lazy, NULL);
    w->log_limit = w2->log_limit = 4096;
    /* two writers take turns; r reads after every commit, lazy only at the end */
    for (int i = 0; i < 300; i++) {
        bad += put_kv(i % 3 ? w : w2, k++, 200) != 0;
        bad += rows(r, NULL) != base + i + 1;
    }
    CHECK_EQ_INT(bad, 0);
    CHECK(w->man.gen >= 10 && w->nlogs >= 10);
    CHECK_EQ_INT(rows(lazy, NULL), base + 300);
    CHECK_EQ_INT(rows(w, NULL), base + 300);
    CHECK_EQ_INT(rows(w2, NULL), base + 300);
    CHECK(lazy->nlogs == w->nlogs && lazy->man.gen == w->man.gen && w2->man.gen == w->man.gen);
    CHECK(count_manifests() == IDB_MANIFEST_KEEP);
    printf("refresh: 300 commits by 2 writers, %d logs, manifest gen %llu\n", w->nlogs,
           (unsigned long long)w->man.gen);
    idb_close(lazy);
    idb_close(r);
    idb_close(w2);
    idb_close(w);
    /* a fresh open replays every log */
    w = open_db(0, NULL);
    CHECK(w && rows(w, NULL) == base + 300);
    idb_close(w);
}

static void torn_tail(void)
{
    static const uint8_t junk[40] = {0x30, 0, 0, 0, 1, 0, 0, 0, 0xFF};
    idb *w = open_db(0, NULL), *r = open_db(IDB_OPEN_READONLY, NULL), *w2;
    char path[800];
    int64_t n;
    uint64_t size;
    FILE *f;

    CHECK(w && r);
    if (!w || !r)
        return;
    n = rows(r, NULL);
    CHECK_EQ_INT(put_kv(w, 9001, 10), 0);
    CHECK(idb_log_path(path, sizeof path, DIR, w->logs[w->nlogs - 1].number) == 0);
    idb_close(w);
    /* a writer died mid-write: bytes of a transaction that never committed */
    f = fopen(path, "ab");
    CHECK(f && fwrite(junk, 1, sizeof junk, f) == sizeof junk);
    if (f)
        fclose(f);
    size = file_size(path);
    CHECK_EQ_INT(rows(r, NULL), n + 1); /* the reader skips it */
    CHECK_EQ_INT(rows(r, NULL), n + 1);
    CHECK(file_size(path) == size);     /* and leaves it */
    idb_close(r);
    r = open_db(IDB_OPEN_READONLY, NULL);
    CHECK(r && file_size(path) == size); /* so does a read-only open */
    /* a writable open that gets LOCK at once cuts it */
    w = open_db(0, NULL);
    CHECK(w && file_size(path) == size - sizeof junk && w->log_end == size - sizeof junk);
    idb_close(w);
    /* with LOCK busy at open, the cut waits for the first write transaction's catch-up */
    f = fopen(path, "ab");
    CHECK(f && fwrite(junk, 1, sizeof junk, f) == sizeof junk);
    if (f)
        fclose(f);
    {
        int fd = idb_lock_open(idb_io_posix(), DIR, IDB_LOCK_WRITE);

        CHECK_EQ_INT(idb_lock_take(idb_io_posix(), fd, -1), 0);
        w2 = open_db(0, NULL);
        CHECK(w2 && file_size(path) == size);
        idb_lock_release(idb_io_posix(), fd);
        close(fd);
    }
    if (!w2)
        return;
    {
        idb_txn *t;

        CHECK_EQ_INT(idb_begin(w2, IDB_WRITE, &t), 0);
        CHECK(file_size(path) == size - sizeof junk && w2->log_end == size - sizeof junk);
        idb_rollback(t);
    }
    CHECK_EQ_INT(put_kv(w2, 9002, 10), 0);
    CHECK_EQ_INT(rows(r, NULL), n + 2);
    idb_close(w2);
    idb_close(r);
}

/* ---- the freeze's sync order, traced ---- */

static struct {
    struct idb_io io;
    int synced_fd[64], nsynced;
    int log_dir_synced;  /* log/ synced before CURRENT was renamed */
    int old_synced;      /* the frozen log's fd synced before CURRENT was renamed */
    int watch_fd;
    int renamed;
} FT;

static int ft_fsync(void *c, int fd)
{
    if (fd == FT.watch_fd && !FT.renamed)
        FT.old_synced = 1;
    return idb_io_posix()->fsync(c, fd);
}
static int ft_full(void *c, int fd)
{
    return ft_fsync(c, fd);
}
static int ft_sync_dir(void *c, const char *p)
{
    size_t n = strlen(p);

    if (n >= 4 && strcmp(p + n - 4, "/log") == 0 && !FT.renamed)
        FT.log_dir_synced = 1;
    return idb_io_posix()->sync_dir(c, p);
}
static int ft_rename(void *c, const char *a, const char *b)
{
    size_t n = strlen(b);

    if (n >= 8 && strcmp(b + n - 8, "/CURRENT") == 0 && FT.watch_fd >= 0)
        FT.renamed = 1;
    return idb_io_posix()->rename(c, a, b);
}

static void freeze_order(void)
{
    idb_opts o = {.sync = IDB_SYNC_NONE, .io = &FT.io};
    idb *w = NULL;
    uint64_t gen;
    int i;

    FT.io = *idb_io_posix();
    FT.io.fsync = ft_fsync;
    FT.io.full_fsync = ft_full;
    FT.io.sync_dir = ft_sync_dir;
    FT.io.rename = ft_rename;
    FT.watch_fd = -1;
    CHECK_EQ_INT(idb_open(DIR, &o, &w, NULL, 0), 0);
    if (!w)
        return;
    w->log_limit = w->log_end + 1500;
    gen = w->man.gen;
    FT.watch_fd = w->log_fd; /* SYNC_NONE: no commit syncs it, only the freeze */
    for (i = 0; i < 50 && w->man.gen == gen; i++)
        CHECK_EQ_INT(put_kv(w, 5000 + i, 100), 0);
    CHECK(w->man.gen == gen + 1 && FT.renamed);
    CHECK(FT.old_synced);      /* the old log is whole on disk before a manifest freezes it */
    CHECK(FT.log_dir_synced);  /* the new log's name is durable before a manifest names it */
    idb_close(w);
}

/* Install a manifest made from the live one by edit(), as a broken writer might. */
static int install_edited(void (*edit)(idb_manifest *))
{
    idb *w = open_db(0, NULL);
    idb_manifest m;
    int rc;

    if (!w)
        return -1;
    rc = idb_manifest_copy(&m, &w->man);
    idb_close(w);
    if (rc)
        return rc;
    edit(&m);
    rc = idb_manifest_install(idb_io_posix(), DIR, &m, 0);
    idb_manifest_clear(&m);
    return rc;
}

static void drop_first_log(idb_manifest *m)
{
    memmove(m->logs, m->logs + 1, (size_t)(m->nlogs - 1) * sizeof(*m->logs));
    m->nlogs--;
    m->next_seq = m->logs[0].first_seq;
    m->gen += 10;
}

static void renumber_first_log(idb_manifest *m)
{
    /* same count and a valid manifest, but log 1 now claims to start elsewhere */
    m->logs[0].first_seq = m->next_seq = m->logs[1].first_seq;
    m->gen += 20;
}

static void gen_back(idb_manifest *m)
{
    m->gen -= 2;
}

/* A new active log whose first_seq leaves a gap after the last commit (its header agrees). */
static void gap_log(idb_manifest *m)
{
    uint8_t hdr[IDB_LOG_HDR_SIZE];
    idb_log_header h = {0};
    uint64_t number = m->logs[m->nlogs - 1].number + 1, first;
    char path[800];
    FILE *f;
    idb *w = open_db(IDB_OPEN_READONLY, NULL);

    if (!w)
        return;
    first = w->last_seq + 3;
    memcpy(h.store_id, w->store_id, IDB_STORE_ID_LEN);
    idb_close(w);
    h.first_seq = first;
    idb_log_header_encode(hdr, &h);
    idb_log_path(path, sizeof path, DIR, number);
    f = fopen(path, "wb");
    if (f) {
        fwrite(hdr, 1, sizeof hdr, f);
        fclose(f);
    }
    m->logs[m->nlogs - 1].state = IDB_LOG_FROZEN;
    idb_manifest_add_log(m, number, first, IDB_LOG_ACTIVE);
    m->gen++;
}

/* Put the saved good CURRENT back (keep stays). */
static void restore_current(const char *cur, const char *keep)
{
    unlink(cur);
    CHECK_EQ_INT(link(keep, cur), 0);
}

static void back_and_drop(void)
{
    idb *r = open_db(IDB_OPEN_READONLY, NULL);
    idb_txn *t = NULL;
    char cur[800], keep[800];

    CHECK(r && rows(r, NULL) > 0);
    if (!r)
        return;
    snprintf(cur, sizeof cur, "%s/CURRENT", DIR);
    snprintf(keep, sizeof keep, "%s/CURRENT.keep", DIR);
    CHECK_EQ_INT(link(cur, keep), 0);
    CHECK_EQ_INT(install_edited(gen_back), 0);
    CHECK_EQ_INT(idb_begin(r, IDB_READ, &t), IDB_ECORRUPT); /* CURRENT went back */
    restore_current(cur, keep);
    CHECK_EQ_INT(install_edited(drop_first_log), 0);
    CHECK_EQ_INT(idb_begin(r, IDB_READ, &t), IDB_ECORRUPT); /* a log it read vanished */
    restore_current(cur, keep);
    CHECK_EQ_INT(install_edited(renumber_first_log), 0);
    CHECK_EQ_INT(idb_begin(r, IDB_READ, &t), IDB_ECORRUPT); /* ... or became another one */
    idb_close(r);
    CHECK_EQ_INT(rename(keep, cur), 0); /* the good CURRENT again */
}

static void bad_manifests(void)
{
    idb *r = open_db(IDB_OPEN_READONLY, NULL), *w;
    idb_txn *t = NULL;
    char path[800];
    FILE *f;

    CHECK(r && rows(r, NULL) > 0);
    if (!r)
        return;
    /* a torn tail in a frozen log: the freeze synced it whole, so this is corruption */
    CHECK(r->nlogs > 1 && idb_log_path(path, sizeof path, DIR, r->logs[0].number) == 0);
    f = fopen(path, "ab");
    CHECK(f && fwrite("torn", 1, 4, f) == 4);
    if (f)
        fclose(f);
    w = open_db(IDB_OPEN_READONLY, NULL);
    CHECK(w == NULL);
    idb_close(w);
    CHECK_EQ_INT(truncate(path, (off_t)file_size(path) - 4), 0);
    w = open_db(IDB_OPEN_READONLY, NULL);
    CHECK(w != NULL);
    idb_close(w);
    CHECK_EQ_INT(install_edited(gap_log), 0);
    CHECK_EQ_INT(idb_begin(r, IDB_READ, &t), IDB_ECORRUPT); /* commits missing between logs */
    idb_close(r);
    r = open_db(IDB_OPEN_READONLY, NULL); /* a fresh open refuses it too */
    CHECK(r == NULL);
    idb_close(r);
}

IDB_TEST_MAIN("test_idb_refresh")
{
    idb_seal_default = 0; /* this suite checks freezes and log slots: no seal drops a log */
    snprintf(DIR, sizeof DIR, "%s/store.idb", idb_test_dir("test_idb_refresh"));
    readers_follow();
    freezes();
    torn_tail();
    freeze_order();
    back_and_drop();
    bad_manifests();
    return 0;
}
