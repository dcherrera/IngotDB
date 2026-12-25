/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_seal_more.h
 * @brief test_idb_seal.c, continued: the seal's install order traced through the I/O vtable,
 *        a corrupt frozen log, and the background seal thread.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef IDB_TEST_SEAL_MORE_H
#define IDB_TEST_SEAL_MORE_H

/* ---- a tracing I/O backend: sync_dir, creates, renames, unlinks in order ---- */

#define NTRACE 256
static struct {
    struct idb_io io;
    char ev[NTRACE][160];
    int n, on;
} TR;

static void trace(const char *what, const char *path)
{
    const char *base = strrchr(path, '/');
    const char *dir = base && base > path ? base - 1 : path;

    while (dir > path && *dir != '/')
        dir--; /* keep "parent/name" */
    if (TR.on && TR.n < NTRACE)
        snprintf(TR.ev[TR.n++], sizeof TR.ev[0], "%s %s", what, *dir == '/' ? dir + 1 : dir);
}

static int t_open(void *c, const char *p, uint32_t f, uint32_t m)
{
    if (f & IDB_IO_CREATE)
        trace("create", p);
    return idb_io_posix()->open(c, p, f, m);
}
static int t_rename(void *c, const char *a, const char *b)
{
    trace("rename", b);
    return idb_io_posix()->rename(c, a, b);
}
static int t_unlink(void *c, const char *p)
{
    trace("unlink", p);
    return idb_io_posix()->unlink(c, p);
}
static int t_sync_dir(void *c, const char *p)
{
    trace("sync_dir", p);
    return idb_io_posix()->sync_dir(c, p);
}

static int find_ev(const char *prefix, int from)
{
    for (int i = from; i < TR.n; i++) {
        if (strncmp(TR.ev[i], prefix, strlen(prefix)) == 0)
            return i;
    }
    return -1;
}

static void install_order(void)
{
    idb *db;
    int seg_sync, man_tmp, cur, unl;
    char want[80];

    TR.io = *idb_io_posix();
    TR.io.open = t_open;
    TR.io.rename = t_rename;
    TR.io.unlink = t_unlink;
    TR.io.sync_dir = t_sync_dir;
    new_dir("order");
    db = open_db(IDB_OPEN_CREATE, &TR.io);
    if (!db)
        return;
    make_kv(db, 0);
    db->log_limit = 1;
    CHECK_EQ_INT(put_kv(db, 1, "v"), 0); /* the log with the create, frozen */
    CHECK_EQ_INT(put_kv(db, 2, "v"), 0); /* the log with row 1, frozen */
    CHECK_EQ_INT(seal_all(db), 2); /* create + row 1, then row 2 */
    TR.n = 0;
    TR.on = 1;
    CHECK_EQ_INT(put_kv(db, 3, "v"), 0); /* freezes the log holding row 3 */
    CHECK_EQ_INT(seal_all(db), 1);
    TR.on = 0;
    seg_sync = find_ev("sync_dir ", 0);
    while (seg_sync >= 0 && !strstr(TR.ev[seg_sync], "/seg"))
        seg_sync = find_ev("sync_dir ", seg_sync + 1);
    man_tmp = find_ev("create ", seg_sync < 0 ? 0 : seg_sync);
    while (man_tmp >= 0 && !strstr(TR.ev[man_tmp], "MANIFEST-"))
        man_tmp = find_ev("create ", man_tmp + 1);
    cur = find_ev("rename ", man_tmp < 0 ? 0 : man_tmp);
    while (cur >= 0 && !strstr(TR.ev[cur], "/CURRENT"))
        cur = find_ev("rename ", cur + 1);
    snprintf(want, sizeof want, "unlink log/");
    unl = find_ev(want, cur < 0 ? 0 : cur);
    CHECK(find_ev("create seg/s-", 0) >= 0 || find_ev("unlink seg/s-", 0) >= 0);
    CHECK(seg_sync >= 0 && man_tmp > seg_sync && cur > man_tmp && unl > cur);
    if (!(seg_sync >= 0 && man_tmp > seg_sync && cur > man_tmp && unl > cur)) {
        for (int i = 0; i < TR.n; i++)
            fprintf(stderr, "  %s\n", TR.ev[i]);
    }
    idb_close(db);
}

/* ---- a frozen log whose bytes went bad: the seal refuses it and changes nothing ---- */

static void corrupt_frozen_log(void)
{
    idb *db;
    char p[800];
    uint64_t gen;
    FILE *f;
    long size;

    new_dir("corrupt");
    db = open_db(IDB_OPEN_CREATE, NULL);
    if (!db)
        return;
    make_kv(db, 0);
    fill(db, 0, 100, "value-0123456789"); /* several frozen logs */
    CHECK(db->man.nlogs > 2);
    CHECK_EQ_INT(idb_seal_step(db), 1); /* the create log */
    gen = db->man.gen;
    snprintf(p, sizeof p, "%s/log/%06llu.log", DIR, (unsigned long long)db->man.logs[0].number);
    f = fopen(p, "r+b");
    CHECK(f != NULL);
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, size / 2, SEEK_SET);
    {
        int c = fgetc(f);

        fseek(f, size / 2, SEEK_SET);
        fputc(c ^ 0x10, f);
    }
    fclose(f);
    CHECK_EQ_INT(idb_seal_step(db), IDB_ECORRUPT);
    CHECK_EQ_INT(db->man.gen, gen);
    snprintf(p, sizeof p, "seg/s-%06llu.its", (unsigned long long)db->man.logs[0].number);
    CHECK(!exists(p)); /* the half-made segment was removed */
    snprintf(p, sizeof p, "log/%06llu.log", (unsigned long long)db->man.logs[0].number);
    CHECK(exists(p));
    idb_close(db);
}

/* ---- the background thread: a freeze wakes it, it seals, close joins it ---- */

static void background(void)
{
    idb *db;
    char v[32];

    idb_seal_default = 1;
    new_dir("background");
    db = open_db(IDB_OPEN_CREATE, NULL);
    idb_seal_default = 0;
    if (!db)
        return;
    make_kv(db, 0);
    fill(db, 0, 300, "value-0123456789-0123456789");
    for (int i = 0; i < 500 && db->man.nsegs == 0; i++) {
        struct timespec ts = {0, 10000000};

        nanosleep(&ts, NULL);
        get_kv(db, 1, v, sizeof v); /* refresh: adopt what the thread installed */
    }
    CHECK(db->man.nsegs > 0 && db->seals > 0);
    get_kv(db, 299, v, sizeof v);
    CHECK(strcmp(v, "value-0123456789-0123456789") == 0);
    CHECK_EQ_INT(db->seal_error, 0);
    idb_close(db); /* joins the thread */
}

#endif /* IDB_TEST_SEAL_MORE_H */
