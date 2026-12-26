/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_blob.c
 * @brief Blob extents (spec §7.6, D-M4): big values round-trip through blob shards with every
 *        transform (in the writing transaction, after commit, after reopen, after a seal), a
 *        small update keeps the ref, a rolled-back transaction leaves no shard, appends that
 *        grow a value past the limit go to the seal's shard, the seal names the commits'
 *        shards with exact live bytes and drops the dead ones, the inline limit, scans, a bit
 *        flip in a shard or a missing shard is IDB_ECORRUPT, and the codec rules.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "idb_file.h"
#include "idb_internal.h"
#include "idb_row.h"
#include "test_rng.h"

static char SDIR[600], BASE[600];
static int NDIR;

/* k int key, small text, big blob (shuffle given per test), note text */
static idb_col_def COLS[4] = {{.name = "k", .type = IDB_INT},
                              {.name = "small", .type = IDB_TEXT},
                              {.name = "big", .type = IDB_BLOB},
                              {.name = "note", .type = IDB_TEXT}};

static void new_dir(const char *name)
{
    snprintf(SDIR, sizeof SDIR, "%.500s/%.40s-%d.idb", BASE, name, NDIR++);
}

static idb *open_db(void)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(SDIR, &o, &db, NULL, 0), 0);
    return db;
}

static void make_table(idb *db, uint32_t shuffle, size_t inline_max)
{
    idb_col_def c[4];
    idb_table_def t = {.name = "t", .cols = c, .ncols = 4, .nkey = 1,
                       .blob_inline_max = inline_max};

    memcpy(c, COLS, sizeof c);
    c[2].flags = shuffle;
    CHECK_EQ_INT(idb_table_create(db, &t), 0);
}

/* f16-like data: slowly varying values, so a 2-byte shuffle helps */
static uint8_t *make_blob(size_t n, uint64_t seed)
{
    uint8_t *p = malloc(n);
    test_rng r = {seed};

    for (size_t i = 0; p && i + 1 < n; i += 2) {
        uint16_t v = (uint16_t)(0x3C00 + (i / 2 % 512) + rng_below(&r, 8));

        p[i] = (uint8_t)v;
        p[i + 1] = (uint8_t)(v >> 8);
    }
    if (p && n % 2)
        p[n - 1] = 7;
    return p;
}

static int put_row(idb *db, int64_t k, const char *small, const uint8_t *big, size_t nbig)
{
    idb_txn *t;
    idb_val row[4] = {{.type = IDB_INT, .i = k},
                      {.type = IDB_TEXT, .p = small, .len = strlen(small)},
                      {.type = big ? IDB_BLOB : IDB_NULL, .p = big, .len = nbig},
                      {.type = IDB_NULL}};
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_put(t, "t", row, 4);
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

/* 1 when row k's big column equals want[0..n) and small equals s. */
static int row_is(idb *db, int64_t k, const char *s, const uint8_t *want, size_t n)
{
    idb_txn *t;
    idb_val key = {.type = IDB_INT, .i = k}, row[4];
    int ok = 0;

    if (idb_begin(db, IDB_READ, &t) != 0)
        return 0;
    if (idb_get(t, "t", &key, row, 4) == 0)
        ok = row[2].type == IDB_BLOB && row[2].len == n && memcmp(row[2].p, want, n) == 0 &&
             row[1].len == strlen(s) && memcmp(row[1].p, s, row[1].len) == 0;
    idb_rollback(t);
    return ok;
}

static int get_rc(idb *db, int64_t k)
{
    idb_txn *t;
    idb_val key = {.type = IDB_INT, .i = k}, row[4];
    int rc = idb_begin(db, IDB_READ, &t);

    if (rc)
        return rc;
    rc = idb_get(t, "t", &key, row, 4);
    idb_rollback(t);
    return rc;
}

/* Files in SDIR/<sub> whose name starts with prefix. */
static int count_files(const char *sub, const char *prefix)
{
    char path[700];
    DIR *d;
    struct dirent *e;
    int n = 0;

    snprintf(path, sizeof path, "%s/%s", SDIR, sub);
    d = opendir(path);
    if (!d)
        return 0;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) == 0 && strstr(e->d_name, ".its"))
            n++;
    }
    closedir(d);
    return n;
}

static void seal_all(idb *db)
{
    idb_txn *t;

    db->log_limit = 1; /* the next commit freezes the log */
    CHECK_EQ_INT(put_row(db, 999999, "freeze", NULL, 0), 0);
    while (idb_seal_step(db) == 1)
        ;
    db->log_limit = 64u << 20; /* later commits stay in one log until the next seal_all */
    (void)t;
}

static void round_trip(uint32_t shuffle)
{
    size_t sizes[] = {65537, 1u << 20, (3u << 20) + 5};
    uint8_t *blobs[3];
    idb *db;

    new_dir("trip");
    db = open_db();
    if (!db)
        return;
    make_table(db, shuffle, 0);
    for (int i = 0; i < 3; i++) {
        blobs[i] = make_blob(sizes[i], (uint64_t)i + 1);
        CHECK_EQ_INT(put_row(db, i, "s", blobs[i], sizes[i]), 0);
        CHECK(row_is(db, i, "s", blobs[i], sizes[i]));
    }
    CHECK_EQ_INT(count_files("blob", "b-"), 3); /* one shard per committing transaction */
    db->log_limit = 1; /* a freeze swaps the view while the log still names the shards */
    CHECK_EQ_INT(put_row(db, 99, "f", NULL, 0), 0);
    db->log_limit = 64u << 20;
    for (int i = 0; i < 3; i++)
        CHECK(row_is(db, i, "s", blobs[i], sizes[i]));
    CHECK_EQ_INT(put_row(db, 3, "t", blobs[0], sizes[0]), 0); /* in the active log */
    CHECK_EQ_INT(idb_seal_step(db), 1); /* the frozen log only: a new view, row 3 still in a log */
    CHECK(row_is(db, 3, "t", blobs[0], sizes[0]));
    idb_close(db);
    db = open_db();
    for (int i = 0; db && i < 3; i++)
        CHECK(row_is(db, i, "s", blobs[i], sizes[i]));
    if (db) {
        seal_all(db);
        CHECK_EQ_INT(db->man.nblobs, 4); /* rows 0-2, and row 3 sealed with the next log */
        for (int i = 0; i < db->man.nblobs; i++)
            CHECK_EQ_INT(db->man.blobs[i].live, db->man.blobs[i].bytes); /* all live */
        for (int i = 0; i < 3; i++)
            CHECK(row_is(db, i, "s", blobs[i], sizes[i]));
        idb_close(db);
    }
    db = open_db();
    for (int i = 0; db && i < 3; i++)
        CHECK(row_is(db, i, "s", blobs[i], sizes[i]));
    idb_close(db);
    for (int i = 0; i < 3; i++)
        free(blobs[i]);
}

/* Read back inside the writing transaction (the unsealed shard), update keeps the ref, a
 * rollback leaves nothing. */
static void in_txn(void)
{
    uint8_t *b = make_blob(200000, 9);
    idb_val row[4] = {{.type = IDB_INT, .i = 1}, {.type = IDB_TEXT, .p = "a", .len = 1},
                      {.type = IDB_BLOB, .p = b, .len = 200000}, {.type = IDB_NULL}};
    idb_val key = {.type = IDB_INT, .i = 1}, got[4];
    int cols[1] = {1};
    idb_val nv = {.type = IDB_TEXT, .p = "bb", .len = 2};
    idb_txn *t;
    idb *db;

    new_dir("txn");
    db = open_db();
    if (!db || !b)
        return;
    db->log_limit = 64u << 20;
    make_table(db, 0, 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_put(t, "t", row, 4), 0);
    CHECK_EQ_INT(idb_get(t, "t", &key, got, 4), 0);
    CHECK(got[2].len == 200000 && memcmp(got[2].p, b, 200000) == 0);
    idb_rollback(t);
    CHECK_EQ_INT(count_files("blob", "b-"), 0); /* the rolled-back shard is gone */
    CHECK_EQ_INT(get_rc(db, 1), IDB_ENOTFOUND);
    CHECK_EQ_INT(put_row(db, 1, "a", b, 200000), 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_update(t, "t", &key, cols, &nv, 1), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(count_files("blob", "b-"), 1); /* the update kept the ref: no new shard */
    CHECK(row_is(db, 1, "bb", b, 200000));
    seal_all(db);
    CHECK_EQ_INT(db->man.nblobs, 1);
    CHECK(row_is(db, 1, "bb", b, 200000));
    /* replaced within one log: the first shard dies at the seal */
    CHECK_EQ_INT(put_row(db, 2, "x", b, 100000), 0);
    CHECK_EQ_INT(put_row(db, 2, "y", b + 1, 100000), 0);
    CHECK_EQ_INT(count_files("blob", "b-"), 3);
    seal_all(db);
    CHECK_EQ_INT(db->man.nblobs, 2);
    CHECK_EQ_INT(count_files("blob", "b-"), 2); /* the dead one is unlinked */
    CHECK(row_is(db, 2, "y", b + 1, 100000));
    idb_close(db);
    free(b);
}

/* Appends grow a text value past the limit: the seal resolves it into its own shard. */
static void appends(void)
{
    idb_col_def c[2] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_TEXT}};
    idb_table_def def = {.name = "s", .cols = c, .ncols = 2, .nkey = 1, .blob_inline_max = 1000};
    idb_val row[2] = {{.type = IDB_INT, .i = 5}, {.type = IDB_TEXT, .p = "start:", .len = 6}};
    idb_val key = {.type = IDB_INT, .i = 5}, got[2];
    idb_buf want = {0};
    idb_txn *t;
    idb *db;

    new_dir("app");
    db = open_db();
    if (!db)
        return;
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    make_table(db, 0, 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_put(t, "s", row, 2), 0);
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    idb_buf_put(&want, "start:", 6);
    for (int i = 0; i < 300; i++) { /* 300 x 10 bytes: 3 KB, past the 1000-byte limit */
        char piece[16];

        snprintf(piece, sizeof piece, "piece%04d,", i);
        idb_buf_put(&want, piece, 10);
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_append(t, "s", &key, 1, piece, 10), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
        if (i == 150)
            seal_all(db); /* the first half resolves inline-then-extent, the rest appends on it */
    }
    seal_all(db);
    CHECK(count_files("blob", "s-") >= 1);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_get(t, "s", &key, got, 2), 0);
    CHECK(got[1].len == want.len && memcmp(got[1].p, want.p, want.len) == 0);
    idb_rollback(t);
    idb_close(db);
    db = open_db();
    if (db) {
        CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
        CHECK_EQ_INT(idb_get(t, "s", &key, got, 2), 0);
        CHECK(got[1].len == want.len && memcmp(got[1].p, want.p, want.len) == 0);
        idb_rollback(t);
        idb_close(db);
    }
    idb_buf_free(&want);
}

/* The limit is per table; a scan returns big rows; a big value in an inline-only place. */
static void limits_and_scan(void)
{
    uint8_t *b = make_blob(5000, 3);
    idb_range r = {.table = "t"};
    idb_iter *it;
    idb_val row[4];
    idb_txn *t;
    idb *db;
    int n = 0;

    new_dir("lim");
    db = open_db();
    if (!db || !b)
        return;
    make_table(db, 0, 4096);
    CHECK_EQ_INT(put_row(db, 1, "a", b, 4096), 0); /* at the limit: inline */
    CHECK_EQ_INT(count_files("blob", "b-"), 0);
    CHECK_EQ_INT(put_row(db, 2, "b", b, 4097), 0); /* over it: an extent */
    CHECK_EQ_INT(count_files("blob", "b-"), 1);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
    CHECK_EQ_INT(idb_scan(t, &r, &it), 0);
    while (it && idb_iter_next(it, row, 4) == 1) {
        size_t want = n == 0 ? 4096 : 4097;

        CHECK(row[2].type == IDB_BLOB && row[2].len == want && memcmp(row[2].p, b, want) == 0);
        n++;
    }
    CHECK_EQ_INT(n, 2);
    idb_iter_free(it);
    idb_rollback(t);
    idb_close(db);
    free(b);
}

/* A flipped byte inside a shard, or a missing shard, is IDB_ECORRUPT, never wrong bytes. */
static void corrupt(void)
{
    uint8_t *b = make_blob(300000, 4);
    char path[700];
    FILE *f;
    long size;
    idb *db;

    new_dir("bad");
    db = open_db();
    if (!db || !b)
        return;
    make_table(db, 0, 0);
    CHECK_EQ_INT(put_row(db, 1, "a", b, 300000), 0);
    idb_close(db);
    snprintf(path, sizeof path, "%s/blob/b-000002.its", SDIR);
    f = fopen(path, "r+b");
    CHECK(f != NULL);
    if (f) {
        fseek(f, 0, SEEK_END);
        size = ftell(f);
        fseek(f, size / 3, SEEK_SET); /* inside the first frame */
        {
            int c = fgetc(f);

            fseek(f, size / 3, SEEK_SET);
            fputc(c ^ 0x10, f);
        }
        fclose(f);
    }
    db = open_db();
    if (db) {
        CHECK_EQ_INT(get_rc(db, 1), IDB_ECORRUPT);
        idb_close(db);
    }
    CHECK_EQ_INT(remove(path), 0);
    {
        idb_opts o = {.sync = IDB_SYNC_NONE};

        db = NULL;
        CHECK_EQ_INT(idb_open(SDIR, &o, &db, NULL, 0), IDB_ECORRUPT); /* the log names it */
        idb_close(db);
    }
    free(b);
}

/* A ref whose value hash is wrong reads as IDB_ECORRUPT (frames intact), in a sealed shard and
 * from the writer's own unsealed one. */
static void bad_hash(void)
{
    uint8_t *b = make_blob(3000000, 5), *out = malloc(3000000);
    idb_blob_writer *w = NULL;
    idb_blobshard *s = NULL;
    idb_extent e;

    new_dir("hash");
    CHECK_EQ_INT(mkdir(SDIR, 0700), 0);
    CHECK_EQ_INT(idb_blob_writer_new(idb_io_posix(), SDIR, 7, 0, &w), 0);
    if (!w || !b || !out)
        return;
    CHECK_EQ_INT(idb_blob_writer_put(w, b, 3000000, IDB_XF_SHUF4, &e), 0);
    CHECK_EQ_INT(idb_blob_writer_read(w, &e, out), 0);
    CHECK(memcmp(out, b, 3000000) == 0);
    e.xxh64 ^= 1;
    CHECK_EQ_INT(idb_blob_writer_read(w, &e, out), IDB_ECORRUPT);
    e.xxh64 ^= 1;
    CHECK_EQ_INT(idb_blob_writer_finish(w), 0);
    CHECK_EQ_INT(idb_blobshard_open(idb_io_posix(), SDIR, 7, &s), 0);
    if (s) {
        memset(out, 0, 3000000);
        CHECK_EQ_INT(idb_blobshard_read(s, &e, out), 0);
        CHECK(memcmp(out, b, 3000000) == 0);
        e.xxh64 ^= 1;
        CHECK_EQ_INT(idb_blobshard_read(s, &e, out), IDB_ECORRUPT);
        idb_blobshard_unref(s);
    }
    free(b);
    free(out);
}

/* A dynamic (SQL table, type 0) column: the ref keeps text vs blob through extents. */
static void dynamic(void)
{
    idb_col_def c[2] = {{.name = "k", .type = IDB_INT, .flags = IDB_COL_NOT_NULL},
                        {.name = "v", .type = 0}};
    idb_table_def def = {.name = "d", .cols = c, .ncols = 2, .nkey = 1, .flags = IDB_TABLE_SQL};
    uint8_t *b = make_blob(200000, 6);
    idb_txn *t;
    idb *db;

    new_dir("dyn");
    db = open_db();
    if (!db || !b)
        return;
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    for (int k = 0; k < 2; k++) {
        idb_val row[2] = {{.type = IDB_INT, .i = k},
                          {.type = k ? IDB_BLOB : IDB_TEXT, .p = b, .len = 200000}};

        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "d", row, 2), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    CHECK_EQ_INT(count_files("blob", "b-"), 2);
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < 2; k++) {
            idb_val key = {.type = IDB_INT, .i = k}, row[2];

            CHECK_EQ_INT(idb_begin(db, IDB_READ, &t), 0);
            CHECK_EQ_INT(idb_get(t, "d", &key, row, 2), 0);
            CHECK(row[1].type == (k ? IDB_BLOB : IDB_TEXT) && row[1].len == 200000 &&
                  memcmp(row[1].p, b, 200000) == 0);
            idb_rollback(t);
        }
        db->log_limit = 1;
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        {
            idb_val row[2] = {{.type = IDB_INT, .i = 9}, {.type = IDB_INT, .i = 1}};

            CHECK_EQ_INT(idb_put(t, "d", row, 2), 0);
        }
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
        db->log_limit = 64u << 20;
        while (idb_seal_step(db) == 1)
            ;
        CHECK_EQ_INT(idb_compact_step(db, 1), 1); /* the refs move to level 1 untouched */
    }
    idb_close(db);
    free(b);
}

static void codec(void)
{
    idb_extent e = {.shard = 7, .first = 3, .nblocks = 2, .len = (1u << 20) + 1, .stored = 99,
                    .xf = 4, .xxh64 = 0x1234};
    idb_extent d;
    idb_buf b = {0};
    uint8_t s[10], u[10], src[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

    idb_extent_encode(&b, &e);
    CHECK_EQ_INT(idb_extent_decode(b.p, b.len, &d), 0);
    CHECK(d.shard == 7 && d.first == 3 && d.nblocks == 2 && d.len == e.len && d.xf == 4);
    e.nblocks = 3; /* must match the length */
    b.len = 0;
    idb_extent_encode(&b, &e);
    CHECK_EQ_INT(idb_extent_decode(b.p, b.len, &d), IDB_ECORRUPT);
    e.nblocks = 2;
    e.xf = 3;
    b.len = 0;
    idb_extent_encode(&b, &e);
    CHECK_EQ_INT(idb_extent_decode(b.p, b.len, &d), IDB_ECORRUPT);
    idb_buf_free(&b);
    for (int k = 2; k <= 4; k += 2) {
        idb_shuffle(s, src, 10, k);
        idb_unshuffle(u, s, 10, k);
        CHECK(memcmp(u, src, 10) == 0);
    }
    idb_shuffle(s, src, 10, 2);
    CHECK(s[0] == 1 && s[1] == 3 && s[5] == 2); /* low bytes first, then high bytes */
}

IDB_TEST_MAIN("test_idb_blob")
{
    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_idb_blob"));
    idb_seal_default = 0;
    idb_compact_default = 0;
    codec();
    bad_hash();
    dynamic();
    round_trip(0);
    round_trip(IDB_COL_SHUFFLE2);
    round_trip(IDB_COL_SHUFFLE4);
    in_txn();
    appends();
    limits_and_scan();
    corrupt();
    return 0;
}
