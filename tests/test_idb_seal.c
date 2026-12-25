/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_seal.c
 * @brief Sealing (spec §9.3): a frozen log becomes a segment and leaves the manifest and the
 *        disk; appends resolve over a sealed row; schema and id changes fold into the
 *        checkpoint (reopen, next_id); a held snapshot reads its old view across seals; a
 *        second handle behind the checkpoint catches up; a leftover segment file is replaced;
 *        a log with no rows seals to no segment; the 1 h trigger; the install order (seg/
 *        synced before the manifest, the log unlinked after CURRENT); the background thread;
 *        a corrupt frozen log is refused and changes nothing.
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
#include <time.h>

#include "idb_internal.h"

static char DIR[600], BASE[600];
static int NDIR;

static const idb_col_def KV[] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_TEXT}};

static void new_dir(const char *name)
{
    snprintf(DIR, sizeof DIR, "%.500s/%.40s-%d.idb", BASE, name, NDIR++);
}

static idb *open_db(uint32_t flags, const struct idb_io *io)
{
    idb_opts o = {.flags = flags, .io = io, .sync = IDB_SYNC_NONE};
    idb *db = NULL;

    CHECK_EQ_INT(idb_open(DIR, &o, &db, NULL, 0), 0);
    if (db)
        db->log_limit = 2048;
    return db;
}

static void make_kv(idb *db, uint32_t flags)
{
    idb_table_def t = {.name = "kv", .cols = KV, .ncols = 2, .nkey = 1, .flags = flags};

    CHECK_EQ_INT(idb_table_create(db, &t), 0);
}

static int put_kv(idb *db, int64_t k, const char *v)
{
    idb_txn *t;
    idb_val row[2] = {{.type = IDB_INT, .i = k}, {.type = IDB_TEXT, .p = v, .len = strlen(v)}};
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_put(t, "kv", row, 2);
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

/* v of key k at a fresh snapshot into out (or "-" when absent). */
static void get_kv(idb *db, int64_t k, char *out, size_t cap)
{
    idb_txn *t;
    idb_val key = {.type = IDB_INT, .i = k}, row[2];

    snprintf(out, cap, "?");
    if (idb_begin(db, IDB_READ, &t) != 0)
        return;
    if (idb_get(t, "kv", &key, row, 2) == 0)
        snprintf(out, cap, "%.*s", (int)row[1].len, (const char *)row[1].p);
    else
        snprintf(out, cap, "-");
    idb_rollback(t);
}

static int seal_all(idb *db)
{
    int n = 0, rc;

    while ((rc = idb_seal_step(db)) == 1)
        n++;
    CHECK_EQ_INT(rc, 0);
    return n;
}

static int exists(const char *rel)
{
    char p[800];
    struct stat st;

    snprintf(p, sizeof p, "%s/%s", DIR, rel);
    return stat(p, &st) == 0;
}

/* 1 when every memtable version is at or above the checkpoint: the rest left with the seal. */
static int mem_above_checkpoint(idb *db)
{
    idb_mem_it it;
    const idb_mem_rec *r;

    idb_mem_seek(db->view->mem, &it, NULL, 0, 0);
    for (; (r = idb_mem_rec_at(&it)); idb_mem_next(&it)) {
        if (r->seq < db->man.next_seq)
            return 0;
    }
    return 1;
}

static void fill(idb *db, int64_t from, int n, const char *v)
{
    int bad = 0;

    for (int64_t k = from; k < from + n; k++)
        bad += put_kv(db, k, v) != 0;
    CHECK_EQ_INT(bad, 0);
}

static void basic(void)
{
    idb *db, *ro;
    char v[64], name[64];
    uint64_t first;
    int sealed;

    new_dir("basic");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    make_kv(db, 0);
    fill(db, 0, 200, "value-0123456789-0123456789");
    CHECK(db->man.nlogs > 3); /* frozen logs piled up: nothing sealed them */
    first = db->man.logs[0].number;
    snprintf(name, sizeof name, "log/%06llu.log", (unsigned long long)first);
    CHECK(exists(name));
    sealed = seal_all(db);
    CHECK(sealed >= 3);
    CHECK_EQ_INT(db->man.nlogs, 1);
    CHECK_EQ_INT(db->man.nsegs, sealed); /* every sealed log had rows */
    CHECK(!exists(name));
    snprintf(name, sizeof name, "seg/s-%06llu.its", (unsigned long long)db->man.segs[0].number);
    CHECK(exists(name));
    CHECK(mem_above_checkpoint(db)); /* the sealed versions live in segments only */
    CHECK(idb_mem_count(db->view->mem) < 50);
    CHECK_EQ_INT(db->view->nsegs, db->man.nsegs);
    get_kv(db, 7, v, sizeof v);
    CHECK(strcmp(v, "value-0123456789-0123456789") == 0);
    get_kv(db, 999, v, sizeof v);
    CHECK(strcmp(v, "-") == 0);
    idb_close(db);
    ro = open_db(IDB_OPEN_READONLY, NULL);
    if (ro) {
        uint64_t n = 0;
        idb_txn *t;
        idb_range r = {.table = "kv"};

        CHECK_EQ_INT(idb_begin(ro, IDB_READ, &t), 0);
        CHECK_EQ_INT(idb_count(t, &r, &n), 0);
        CHECK_EQ_INT(n, 200);
        idb_rollback(t);
        CHECK_EQ_INT(idb_seal_step(ro), 0); /* read-only handles never seal */
        idb_close(ro);
    }
}

static int append_kv(idb *db, int64_t k, const char *s)
{
    idb_txn *t;
    idb_val key = {.type = IDB_INT, .i = k};
    int rc = idb_begin(db, IDB_WRITE, &t);

    if (rc)
        return rc;
    rc = idb_append(t, "kv", &key, 1, s, strlen(s));
    if (rc) {
        idb_rollback(t);
        return rc;
    }
    return idb_commit(t, NULL);
}

static void appends(void)
{
    idb *db;
    char v[256];

    new_dir("appends");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    make_kv(db, 0);
    CHECK_EQ_INT(put_kv(db, 1, "base"), 0);
    db->log_limit = 1; /* every commit freezes its log */
    CHECK_EQ_INT(put_kv(db, 2, "x"), 0);
    seal_all(db); /* "base" is in a segment */
    CHECK_EQ_INT(append_kv(db, 1, "+a"), 0); /* the append sits on the sealed put */
    CHECK_EQ_INT(append_kv(db, 1, "+b"), 0);
    get_kv(db, 1, v, sizeof v);
    CHECK(strcmp(v, "base+a+b") == 0);
    CHECK(seal_all(db) >= 2); /* each append log seals to the resolved row */
    CHECK(mem_above_checkpoint(db));
    get_kv(db, 1, v, sizeof v);
    CHECK(strcmp(v, "base+a+b") == 0);
    idb_close(db);
    db = open_db(0, NULL);
    if (db) {
        get_kv(db, 1, v, sizeof v);
        CHECK(strcmp(v, "base+a+b") == 0);
        idb_close(db);
    }
}

static void checkpoint_fold(void)
{
    idb *db;
    idb_txn *t;
    idb_col_def c = {.name = "n", .type = IDB_INT, .dflt = {.type = IDB_INT, .i = 42}};
    idb_val key = {.type = IDB_INT, .i = 1}, row[3];
    int64_t id = 0;

    new_dir("fold");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    make_kv(db, IDB_KEY_AUTO);
    for (int i = 0; i < 5; i++) {
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_next_id(t, "kv", &id), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    CHECK_EQ_INT(put_kv(db, 1, "one"), 0);
    CHECK_EQ_INT(idb_column_add(db, "kv", &c), 0);
    db->log_limit = 1;
    CHECK_EQ_INT(put_kv(db, 2, "two"), 0);
    seal_all(db);
    CHECK_EQ_INT(db->man.nlogs, 1);
    CHECK(db->man.next_seq > 1 && db->man.nids == 1 && db->man.ids[0].last == 5);
    idb_close(db);
    db = open_db(0, NULL); /* the logs that made the schema and the ids are gone */
    if (!db)
        return;
    CHECK(!exists("log/000001.log"));
    CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
    CHECK_EQ_INT(idb_get(t, "kv", &key, row, 3), 0);
    CHECK(row[2].type == IDB_INT && row[2].i == 42);
    CHECK_EQ_INT(idb_next_id(t, "kv", &id), 0);
    CHECK_EQ_INT(id, 6); /* never reused */
    CHECK_EQ_INT(idb_commit(t, NULL), 0);
    idb_close(db);
}

static void held_snapshot(void)
{
    idb *db;
    idb_txn *held;
    idb_val key = {.type = IDB_INT, .i = 3}, row[2];
    uint64_t n = 0;
    idb_range r = {.table = "kv"};

    new_dir("held");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    make_kv(db, 0);
    fill(db, 0, 50, "old");
    CHECK_EQ_INT(idb_begin(db, IDB_READ, &held), 0);
    fill(db, 0, 120, "new"); /* overwrites, freezes, then seals underneath the snapshot */
    seal_all(db);
    CHECK_EQ_INT(idb_get(held, "kv", &key, row, 2), 0);
    CHECK(row[1].len == 3 && memcmp(row[1].p, "old", 3) == 0);
    CHECK_EQ_INT(idb_count(held, &r, &n), 0);
    CHECK_EQ_INT(n, 50);
    idb_rollback(held);
    {
        char v[16];

        get_kv(db, 3, v, sizeof v);
        CHECK(strcmp(v, "new") == 0);
    }
    idb_close(db);
}

static void behind(void)
{
    idb *a, *b;
    char v[16];

    new_dir("behind");
    a = open_db(IDB_OPEN_CREATE, NULL);
    if (!a)
        return;
    make_kv(a, 0);
    CHECK_EQ_INT(put_kv(a, 1, "a1"), 0);
    b = open_db(0, NULL);
    if (!b)
        return;
    get_kv(b, 1, v, sizeof v); /* b has read part of the active log */
    CHECK(strcmp(v, "a1") == 0);
    fill(a, 2, 150, "more");
    seal_all(a); /* the log b was reading is sealed and gone */
    CHECK(a->man.next_seq > b->last_seq + 1);
    get_kv(b, 100, v, sizeof v);
    CHECK(strcmp(v, "more") == 0);
    CHECK_EQ_INT(b->last_seq, a->last_seq);
    CHECK_EQ_INT(b->view->nsegs, a->view->nsegs);
    CHECK_EQ_INT(put_kv(b, 1, "b1"), 0); /* and b writes on top */
    get_kv(a, 1, v, sizeof v);
    CHECK(strcmp(v, "b1") == 0);
    idb_close(a);
    idb_close(b);
}

static void leftover_and_empty(void)
{
    idb *db;
    char p[800], v[16];
    FILE *f;
    uint64_t gen;

    new_dir("leftover");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    db->log_limit = 1;
    make_kv(db, 0); /* log 1 holds only the schema frame: frozen with no rows */
    CHECK_EQ_INT(db->man.nlogs, 2);
    gen = db->man.gen;
    CHECK_EQ_INT(seal_all(db), 1);
    CHECK_EQ_INT(db->man.nsegs, 0); /* nothing to put in a segment */
    CHECK(db->man.gen == gen + 1 && db->man.next_seq == 2);
    CHECK(!exists("log/000001.log"));
    CHECK_EQ_INT(put_kv(db, 1, "v"), 0);
    snprintf(p, sizeof p, "%s/seg", DIR);
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/seg/s-%06llu.its", DIR, (unsigned long long)db->man.logs[0].number);
    f = fopen(p, "wb"); /* a crashed seal's half-written segment */
    if (f) {
        fputs("garbage", f);
        fclose(f);
    }
    CHECK_EQ_INT(seal_all(db), 1);
    CHECK_EQ_INT(db->man.nsegs, 1);
    idb_close(db);
    db = open_db(0, NULL);
    if (db) {
        get_kv(db, 1, v, sizeof v);
        CHECK(strcmp(v, "v") == 0);
        idb_close(db);
    }
}

static void age_trigger(void)
{
    idb *db;
    int nlogs;

    new_dir("age");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    db->log_limit = 1u << 30;
    make_kv(db, 0);
    fill(db, 0, 5, "v");
    nlogs = db->man.nlogs;
    CHECK_EQ_INT(nlogs, 1); /* small and young: no freeze */
    db->log_age_us = 1; /* its first commit is older than that: the next commit freezes */
    fill(db, 5, 1, "v");
    CHECK_EQ_INT(db->man.nlogs, 2);
    db->log_age_us = 60ull * 1000000ull;
    fill(db, 6, 2, "v"); /* the new log is young */
    CHECK_EQ_INT(db->man.nlogs, 2);
    db->logs[db->nlogs - 1].first_us -= 61ull * 1000000ull; /* ... until a minute passes */
    fill(db, 8, 1, "v");
    CHECK_EQ_INT(db->man.nlogs, 3);
    idb_close(db);
}

#include "test_idb_seal_more.h"

IDB_TEST_MAIN("test_idb_seal")
{
    idb_seal_default = 0; /* sealed by hand here, except in background() */
    idb_compact_default = 0; /* segments are counted here: no merging */
    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_idb_seal"));
    basic();
    appends();
    checkpoint_fold();
    held_snapshot();
    behind();
    leftover_and_empty();
    age_trigger();
    install_order();
    corrupt_frozen_log();
    background();
    return 0;
}
