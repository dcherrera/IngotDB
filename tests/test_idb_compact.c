/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_compact.c
 * @brief Compaction (spec §10): level 0 merges into level 1 with shadowed versions and
 *        tombstones dropped; a partial merge picks only the overlapping level-1 segments and
 *        still drops tombstones safely; a held snapshot reads its old view after the inputs are
 *        unlinked; blob shards over half dead are rewritten (and the rewrite is abandoned while
 *        a newer version still names the shard); table dictionaries are made, kept (< 5% gain)
 *        and dropped; leftovers are deleted and live files kept; an input that left the manifest
 *        abandons the install; a reader whose manifest names an unlinked file reloads;
 *        idb_snapshot_copy; idb_check finds wrong live bytes.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "idb_file.h"
#include "idb_internal.h"
#include "test_rng.h"

static char SDIR[600], BASE[600];
static int NDIR;

static const idb_col_def KV[] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_BLOB}};

static void new_dir(const char *name)
{
    snprintf(SDIR, sizeof SDIR, "%.500s/%.40s-%d.idb", BASE, name, NDIR++);
}

static idb *open_db(const struct idb_io *io)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE, .io = io};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(SDIR, &o, &db, NULL, 0), 0);
    if (db) {
        db->log_limit = 64u << 20;
        db->ccfg.level = 1;
        db->ccfg.block = 4096;
    }
    return db;
}

static void make_kv(idb *db, size_t inline_max)
{
    idb_table_def t = {.name = "kv", .cols = KV, .ncols = 2, .nkey = 1,
                       .blob_inline_max = inline_max};

    CHECK_EQ_INT(idb_table_create(db, &t), 0);
}

/* value of key k: n bytes of a pattern of (k, ver) */
static void fill(uint8_t *p, size_t n, int64_t k, int ver)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(k * 31 + ver * 7 + (int64_t)(i / 16));
}

static int put(idb *db, int64_t k, int ver, size_t n)
{
    uint8_t *b = malloc(n ? n : 1);
    idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_BLOB, .p = b, .len = n}};
    idb_txn *t;
    int rc = b ? idb_begin(db, IDB_WRITE, &t) : IDB_ENOMEM;

    if (rc == 0) {
        fill(b, n, k, ver);
        rc = idb_put(t, "kv", row, 2);
        rc = rc ? (idb_rollback(t), rc) : idb_commit(t, NULL);
    }
    free(b);
    return rc;
}

static int del(idb *db, int64_t k)
{
    idb_val key = {.type = IDB_INT, .i = k};
    idb_txn *t;
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_delete(t, "kv", &key);
    if (rc < 0) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL) == 0 ? rc : -1;
}

/* 1 if key k reads as (ver, n) in t (ver < 0: absent). */
static int is(idb_txn *t, int64_t k, int ver, size_t n)
{
    idb_val key = {.type = IDB_INT, .i = k}, row[2];
    int rc = idb_get(t, "kv", &key, row, 2);
    uint8_t *want;
    int ok;

    if (ver < 0)
        return rc == IDB_ENOTFOUND;
    if (rc || row[1].len != n)
        return 0;
    want = malloc(n ? n : 1);
    fill(want, n, k, ver);
    ok = memcmp(row[1].p, want, n) == 0;
    free(want);
    return ok;
}

static int is_now(idb *db, int64_t k, int ver, size_t n)
{
    idb_txn *t;
    int ok;

    if (idb_begin(db, IDB_READ, &t) != 0)
        return 0;
    ok = is(t, k, ver, n);
    idb_rollback(t);
    return ok;
}

static void seal(idb *db)
{
    db->log_limit = 1;
    CHECK_EQ_INT(put(db, 1000000, 0, 1), 0); /* freezes the log */
    db->log_limit = 64u << 20;
    while (idb_seal_step(db) == 1)
        ;
}

static int levels(const idb *db, int level)
{
    int n = 0;

    for (int i = 0; i < db->man.nsegs; i++)
        n += (int)db->man.segs[i].level == level;
    return n;
}

static int check_ok(void)
{
    char report[4096];
    int rc = idb_check(SDIR, IDB_CHECK_DEEP, report, sizeof report);

    if (rc)
        fprintf(stderr, "idb_check %s:\n%s", SDIR, report);
    return rc == 0;
}

static int exists(const char *rel)
{
    char path[800];
    struct stat st;

    snprintf(path, sizeof path, "%s/%s", SDIR, rel);
    return stat(path, &st) == 0;
}

/* Shadowed versions and tombstones go; a held snapshot keeps reading; reopen and check. */
static void basic(void)
{
    idb_txn *held;
    idb *db;

    new_dir("basic");
    db = open_db(NULL);
    if (!db)
        return;
    make_kv(db, 0);
    for (int round = 0; round < 3; round++) {
        for (int k = 0; k < 50; k++)
            CHECK_EQ_INT(put(db, k, round, 40), 0);
        seal(db);
    }
    for (int k = 0; k < 50; k += 5)
        CHECK_EQ_INT(del(db, k), 1);
    seal(db);
    CHECK_EQ_INT(levels(db, 0), 4);
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &held), 0);
    CHECK_EQ_INT(idb_compact_step(db, 0), 1);
    CHECK_EQ_INT(levels(db, 0), 0);
    CHECK(levels(db, 1) >= 1);
    CHECK(db->clast.full && db->clast.inputs == 4);
    CHECK_EQ_INT(db->clast.tombs, 10);   /* the deleted keys are gone for good */
    CHECK_EQ_INT(db->clast.kept, 41);    /* 40 live keys + the freeze key */
    CHECK(!exists("seg/s-000001.its"));  /* inputs unlinked */
    for (int k = 0; k < 50; k++) {
        CHECK(is(held, k, k % 5 ? 2 : -1, 40)); /* the old view, its files unlinked */
        CHECK(is_now(db, k, k % 5 ? 2 : -1, 40));
    }
    idb_rollback(held);
    idb_close(db);
    db = open_db(NULL);
    for (int k = 0; db && k < 50; k++)
        CHECK(is_now(db, k, k % 5 ? 2 : -1, 40));
    idb_close(db);
    CHECK(check_ok());
}

/* Many level-1 segments; new writes to a narrow range merge only the overlapping ones, and a
 * tombstone over a level-1 version is dropped (its old version was an input). */
static void partial(void)
{
    idb *db;
    int l1;

    new_dir("partial");
    db = open_db(NULL);
    if (!db)
        return;
    db->ccfg.l1_seg_bytes = 2000;
    make_kv(db, 0);
    for (int k = 0; k < 400; k++)
        CHECK_EQ_INT(put(db, k, 0, 30), 0);
    seal(db);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    l1 = levels(db, 1);
    CHECK(l1 >= 5);
    CHECK_EQ_INT(put(db, 200, 1, 30), 0);
    CHECK_EQ_INT(del(db, 201), 1);
    db->ccfg.l1_seg_bytes = 1u << 30;
    seal(db); /* the freeze key 1000000 is in the last level-1 segment too */
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    CHECK(!db->clast.full);
    CHECK(db->clast.inputs < l1 + 1);
    CHECK_EQ_INT(db->clast.tombs, 1);
    CHECK(is_now(db, 200, 1, 30));
    CHECK(is_now(db, 201, -1, 0));
    CHECK(is_now(db, 0, 0, 30) && is_now(db, 399, 0, 30));
    idb_close(db);
    CHECK(check_ok());
}

/* Blob shards: dead bytes, the rewrite of a shard over half dead, a shard all dead dropped,
 * and the rewrite abandoned while a log version still names the shard. */
static void blobs(void)
{
    uint8_t *b = malloc(100000);
    idb_val rows[8];
    idb_txn *t;
    idb *db;
    uint64_t first_shard;

    new_dir("blobs");
    db = open_db(NULL);
    if (!db || !b)
        return;
    make_kv(db, 0);
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0); /* 4 big values in one shard */
    for (int k = 0; k < 4; k++) {
        rows[2 * k] = (idb_val){.type = IDB_INT, .i = k};
        rows[2 * k + 1] = (idb_val){.type = IDB_BLOB, .p = b, .len = 100000};
        fill(b, 100000, k, 0);
        CHECK_EQ_INT(idb_put(t, "kv", &rows[2 * k], 2), 0);
    }
    first_shard = t->snap + 1;
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    CHECK_EQ_INT(put(db, 10, 0, 100000), 0); /* a shard of its own */
    seal(db);
    CHECK_EQ_INT(db->man.nblobs, 2);
    for (int k = 0; k < 3; k++)
        CHECK_EQ_INT(del(db, k), 1);
    CHECK_EQ_INT(del(db, 10), 1);
    seal(db);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1); /* drops the dead versions: 75% / 100% dead */
    CHECK_EQ_INT(db->clast.blobs_dropped, 1); /* key 10's shard */
    CHECK_EQ_INT(db->man.nblobs, 1);
    CHECK(db->man.blobs[0].live * 4 < db->man.blobs[0].bytes + 64);
    CHECK(check_ok());
    /* a newer version names the shard: the rewrite must wait */
    {
        idb_col_def nc = {.name = "tag", .type = IDB_INT};
        idb_val key = {.type = IDB_INT, .i = 3}, tag = {.type = IDB_INT, .i = 9};
        int col = 2;

        CHECK_EQ_INT(idb_column_add(db, "kv", &nc), 0);
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_update(t, "kv", &key, &col, &tag, 1), 0); /* keeps key 3's ref */
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    CHECK_EQ_INT(idb_compact_step(db, 1), 0); /* abandoned: the log names the shard */
    CHECK(db->compact_no_rewrite);
    CHECK_EQ_INT(db->man.blobs[0].number, first_shard);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1); /* merges without the rewrite */
    seal(db);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1); /* now every version is an input */
    CHECK_EQ_INT(db->clast.blobs_rewritten, 1);
    CHECK_EQ_INT(db->man.nblobs, 1);
    CHECK(IDB_FILE_TAG(db->man.blobs[0].number) == 2); /* blob/c-... */
    CHECK_EQ_INT(db->man.blobs[0].live, db->man.blobs[0].bytes);
    CHECK(is_now(db, 3, 0, 100000));
    for (int k = 0; k < 3; k++)
        CHECK(is_now(db, k, -1, 0));
    idb_close(db);
    CHECK(check_ok());
    free(b);
}

/* A table past the threshold gets a dictionary; an equal one is kept; it goes when the table
 * shrinks. */
static void dicts(void)
{
    idb_col_def c[2] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_TEXT}};
    idb_table_def def = {.name = "txt", .cols = c, .ncols = 2, .nkey = 1};
    static const char *words[] = {"the session ", "tool call ", "assistant ", "result: ok ",
                                  "file ", "path /src/", "error ", "build "};
    char text[400], sha_path[200];
    test_rng r = {42};
    idb_txn *t;
    idb *db;

    new_dir("dict");
    db = open_db(NULL);
    if (!db)
        return;
    db->ccfg.dict_min = 64u << 10;
    db->ccfg.dict_bytes = 16u << 10;
    make_kv(db, 0); /* seal() freezes with a kv row */
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    for (int k = 0; k < 600; k++) {
        idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_TEXT, .p = text}};
        size_t n = 0;

        while (n < 300) {
            const char *w = words[rng_below(&r, 8)];

            memcpy(text + n, w, strlen(w));
            n += strlen(w);
        }
        row[1].len = n;
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "txt", row, 2), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    seal(db);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    CHECK_EQ_INT(db->clast.dicts_new, 1);
    CHECK_EQ_INT(db->man.ndicts, 1);
    idb_dict_path(sha_path, sizeof sha_path, SDIR, db->man.dicts[0].sha256);
    {
        struct stat st;

        CHECK(stat(sha_path, &st) == 0);
    }
    CHECK_EQ_INT(idb_compact_step(db, 1), 1); /* the same rows: the old one stays */
    CHECK_EQ_INT(db->clast.dicts_new, 0);
    CHECK_EQ_INT(db->man.ndicts, 1);
    {
        static const char *other[] = {"kv cache layer ", "decode step ", "token 41 ", "die 7 ",
                                      "bank class ", "tensor q8_0 ", "shard seal ", "frame "};
        uint8_t first[32];

        memcpy(first, db->man.dicts[0].sha256, 32);
        for (int k = 0; k < 600; k++) { /* a new vocabulary: a new dictionary wins by > 5% */
            idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_TEXT, .p = text}};
            size_t n = 0;

            while (n < 300) {
                const char *w = other[rng_below(&r, 8)];

                memcpy(text + n, w, strlen(w));
                n += strlen(w);
            }
            row[1].len = n;
            CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
            CHECK_EQ_INT(idb_put(t, "txt", row, 2), 0);
            CHECK_EQ_INT(idb_commit(t, NULL), 0);
        }
        seal(db);
        CHECK_EQ_INT(idb_compact_step(db, 1), 1);
        CHECK_EQ_INT(db->clast.dicts_new, 1);
        CHECK_EQ_INT(db->man.ndicts, 1);
        CHECK(memcmp(first, db->man.dicts[0].sha256, 32) != 0);
        {
            struct stat st;

            CHECK(stat(sha_path, &st) != 0); /* the old file went with its segments */
        }
        idb_dict_path(sha_path, sizeof sha_path, SDIR, db->man.dicts[0].sha256);
    }
    idb_close(db);
    CHECK(check_ok());
    db = open_db(NULL);
    if (!db)
        return;
    db->ccfg.dict_min = 64u << 10;
    for (int k = 0; k < 590; k++) {
        idb_val key = {.type = IDB_INT, .i = k};

        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_delete(t, "txt", &key), 1);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    seal(db);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    CHECK_EQ_INT(db->man.ndicts, 0); /* too small now: no dictionary, the file is gone */
    {
        struct stat st;

        CHECK(stat(sha_path, &st) != 0);
    }
    idb_close(db);
    CHECK(check_ok());
}

static void touch(const char *rel)
{
    char path[800];
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", SDIR, rel);
    f = fopen(path, "w");
    if (f) {
        fputs("x", f);
        fclose(f);
    }
}

/* Leftovers go; a writer's pending shard and the oldest log's seal output stay. */
static void leftovers(void)
{
    idb *db;
    char pending[64], sealing[64];

    new_dir("left");
    db = open_db(NULL);
    if (!db)
        return;
    make_kv(db, 0);
    CHECK_EQ_INT(put(db, 1, 0, 10), 0);
    seal(db);
    CHECK_EQ_INT(put(db, 2, 0, 10), 0);
    seal(db);
    {
        char d[800];

        snprintf(d, sizeof d, "%s/blob", SDIR);
        mkdir(d, 0700);
        snprintf(d, sizeof d, "%s/dict", SDIR);
        mkdir(d, 0700);
    }
    touch("seg/s-000000.its");        /* below the oldest log, not named */
    touch("seg/c-000099-0.its");      /* a crashed compaction's */
    touch("blob/b-000002.its");       /* below next_seq, not named */
    touch("blob/c-000099-1.its");
    touch("dict/0000000000000000000000000000000000000000000000000000000000000000.dict.tmp");
    touch("log/000001.log");
    snprintf(pending, sizeof pending, "blob/b-%06llu.its",
             (unsigned long long)(db->last_seq + 1)); /* a writer's, not committed yet */
    snprintf(sealing, sizeof sealing, "seg/s-%06llu.its",
             (unsigned long long)db->man.logs[0].number); /* a seal may be writing it */
    touch(pending);
    touch(sealing);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    CHECK_EQ_INT(db->clast.leftovers, 6);
    CHECK(!exists("seg/s-000000.its") && !exists("seg/c-000099-0.its"));
    CHECK(!exists("blob/b-000002.its") && !exists("blob/c-000099-1.its"));
    CHECK(!exists("log/000001.log"));
    CHECK(exists(pending) && exists(sealing));
    idb_close(db);
}

/* An input that left the manifest (a broken peer) abandons the install. */
static void hook_drop_input(idb *db)
{
    idb_manifest m;

    pthread_mutex_lock(&db->rmu);
    CHECK_EQ_INT(idb_manifest_copy(&m, &db->man), 0);
    pthread_mutex_unlock(&db->rmu);
    free(m.segs[0].key_lo);
    free(m.segs[0].key_hi);
    memmove(m.segs, m.segs + 1, (size_t)(m.nsegs - 1) * sizeof(*m.segs));
    m.nsegs--;
    m.gen++;
    CHECK_EQ_INT(idb_manifest_install(db->io, db->dir, &m, 0), 0);
    idb_manifest_clear(&m);
}

static void install_check(void)
{
    idb *db;
    uint64_t gen;

    new_dir("gone");
    db = open_db(NULL);
    if (!db)
        return;
    make_kv(db, 0);
    for (int i = 0; i < 2; i++) {
        CHECK_EQ_INT(put(db, i, 0, 10), 0);
        seal(db);
    }
    idb_compact_test_hook = hook_drop_input;
    CHECK_EQ_INT(idb_compact_step(db, 1), 0);
    idb_compact_test_hook = NULL;
    gen = db->man.gen;
    CHECK(!exists("seg/c-000006-0.its") && !exists("seg/c-000005-0.its")); /* outputs gone */
    CHECK_EQ_INT(db->man.gen, gen);
    CHECK_EQ_INT(levels(db, 1), 0);
    idb_close(db);
}

/* ---- a reader whose manifest names a file compacted away before it opens it ---- */

static idb *RETRY_W;
static int RETRY_ARMED;
static struct idb_io RETRY_IO;

static int retry_open(void *ctx, const char *path, uint32_t flags, uint32_t mode)
{
    if (RETRY_ARMED && strstr(path, "/seg/s-")) {
        RETRY_ARMED = 0;
        CHECK_EQ_INT(idb_compact_step(RETRY_W, 1), 1); /* unlinks the segment being opened */
    }
    return idb_io_posix()->open(ctx, path, flags, mode);
}

static void reader_retry(void)
{
    idb_opts o = {.sync = IDB_SYNC_NONE, .io = &RETRY_IO};
    idb *w, *r = NULL;

    RETRY_IO = *idb_io_posix();
    RETRY_IO.open = retry_open;
    new_dir("retry");
    w = open_db(NULL);
    if (!w)
        return;
    make_kv(w, 0);
    CHECK_EQ_INT(put(w, 1, 0, 10), 0);
    CHECK_EQ_INT(idb_open(SDIR, &o, &r, NULL, 0), 0);
    if (r) {
        RETRY_W = w;
        seal(w); /* the reader's next refresh loads a manifest naming s-<n> ... */
        RETRY_ARMED = 1;
        CHECK(is_now(r, 1, 0, 10)); /* ... which is gone when it opens it: reload, read */
        CHECK_EQ_INT(RETRY_ARMED, 0);
        idb_close(r);
    }
    idb_close(w);
}

/* A copy of a live store opens alone and holds the rows as of the copy. */
static void snapshot(void)
{
    char dst[700];
    idb *db, *copy = NULL;
    idb_opts o = {.sync = IDB_SYNC_NONE};

    new_dir("snap");
    db = open_db(NULL);
    if (!db)
        return;
    make_kv(db, 0);
    for (int k = 0; k < 20; k++)
        CHECK_EQ_INT(put(db, k, 0, k < 3 ? 90000 : 50), 0);
    seal(db);
    CHECK_EQ_INT(idb_compact_step(db, 1), 1);
    CHECK_EQ_INT(put(db, 100, 0, 80000), 0); /* in the active log, its own shard */
    db->log_limit = 1;
    CHECK_EQ_INT(put(db, 101, 0, 30), 0); /* a frozen log */
    db->log_limit = 64u << 20;
    CHECK_EQ_INT(put(db, 102, 0, 30), 0);
    snprintf(dst, sizeof dst, "%s.copy", SDIR);
    CHECK_EQ_INT(idb_snapshot_copy(db, dst), 0);
    CHECK_EQ_INT(idb_snapshot_copy(db, dst), IDB_EEXIST);
    CHECK_EQ_INT(put(db, 103, 0, 30), 0); /* after the copy */
    idb_close(db);
    CHECK_EQ_INT(idb_open(dst, &o, &copy, NULL, 0), 0);
    if (copy) {
        for (int k = 0; k < 20; k++)
            CHECK(is_now(copy, k, 0, k < 3 ? 90000 : 50));
        CHECK(is_now(copy, 100, 0, 80000) && is_now(copy, 101, 0, 30));
        CHECK(is_now(copy, 102, 0, 30) && is_now(copy, 103, -1, 0));
        idb_close(copy);
    }
    {
        char report[4096];

        CHECK_EQ_INT(idb_check(dst, IDB_CHECK_DEEP, report, sizeof report), 0);
    }
}

/* idb_check: wrong live bytes in an otherwise valid manifest; a missing dictionary. */
static void check_finds(void)
{
    char report[4096];
    idb_manifest m;
    idb *db;

    new_dir("chk");
    db = open_db(NULL);
    if (!db)
        return;
    make_kv(db, 0);
    CHECK_EQ_INT(put(db, 1, 0, 100000), 0);
    seal(db);
    CHECK_EQ_INT(idb_check(SDIR, IDB_CHECK_DEEP, report, sizeof report), 0);
    CHECK(strstr(report, "result: ok") != NULL);
    CHECK_EQ_INT(idb_check(SDIR, 0, report, sizeof report), 0);
    CHECK_EQ_INT(idb_manifest_copy(&m, &db->man), 0);
    m.blobs[0].live -= 1;
    m.gen++;
    CHECK_EQ_INT(idb_manifest_install(db->io, db->dir, &m, 0), 0);
    idb_manifest_clear(&m);
    idb_close(db);
    CHECK_EQ_INT(idb_check(SDIR, IDB_CHECK_DEEP, report, sizeof report), IDB_ECORRUPT);
    CHECK(strstr(report, "live bytes") != NULL);
    CHECK_EQ_INT(idb_check(SDIR, 0, report, sizeof report), 0); /* shallow: hashes only */
    CHECK_EQ_INT(idb_check(SDIR, 4, report, sizeof report), IDB_EARG);
    CHECK_EQ_INT(idb_check(NULL, 0, report, sizeof report), IDB_EARG);
}

IDB_TEST_MAIN("test_idb_compact")
{
    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_idb_compact"));
    idb_seal_default = 0;
    idb_compact_default = 0;
    basic();
    partial();
    blobs();
    dicts();
    leftovers();
    install_check();
    reader_retry();
    snapshot();
    check_finds();
    return 0;
}
