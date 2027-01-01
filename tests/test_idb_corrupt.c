/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_corrupt.c
 * @brief Spec §14.2 suite 4, exhaustive part: every single-bit flip and every truncation of
 *        every file of a small store. Each must make the open or a read fail, or read exactly
 *        the original data; never a crash, never different data.
 *
 * @status Active (make test).
 * @issues None
 * @todo None
 *
 * The store (test_kill_work.h's tables and workload): transactions 1..SEALED sealed into a
 * segment (with a blob shard), SEALED+1..FROZEN in a frozen, unsealed log, the rest in the
 * active log; plus STORE, CURRENT, the manifest. For each file and each mutation the file is
 * changed in place, the store is opened read-only and every row of every table is hashed, then
 * idb_check (deep) runs (it must not crash; its verdict is not compared), and the file is put
 * back. A flip that lands in bytes nothing reads (an old manifest, a dead blob extent) reads as
 * identical, which is allowed.
 *
 * One exception, by design (spec §11: recovery replays each log's valid prefix): a flip or a
 * cut in the ACTIVE log reads as a torn tail, so the store may read as it was after an earlier
 * transaction of that log (any hash in digest[first txn of the log - 1 .. last]). A frozen log
 * gets no such leeway: it must read whole or fail.
 *
 *   test_idb_corrupt                  idb_check on every 4th mutation (make test, ~13 s)
 *   test_idb_corrupt --check-every 1  idb_check on every one (make crash)
 *   test_idb_corrupt --seed N         another store (seed 2 makes one blob shard, all of it live)
 *   test_idb_corrupt --file-max N     only the first N bytes of each file (quick runs)
 *   test_idb_corrupt --seeds DIR --file-max 0
 *                                     write the fuzz seeds (make fuzz-idb): DIR/manifest/,
 *                                     DIR/log/ (the store's files), DIR/seg/ (u8 shard blocks ‖
 *                                     u16 length ‖ decoded directory ‖ decoded row block 0)
 */
#include "test_harness.h"

#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>

#include "idb_hash.h"
#include "idb_ingotts.h"
#include "idb_internal.h"
#include "test_kill_check.h"
#include "test_kill_work.h"

#define SEALED 4
#define FROZEN 7
#define TXNS 10

static uint64_t DIGEST[TXNS + 1]; /* the store's hash after transaction n */
static long CHECK_EVERY = 1, MUTATIONS;
static uint64_t SEED = 2;

typedef struct {
    int errors, identical, prefix, bad;
} tally;

static void hash_val(uint64_t *h, const idb_val *v)
{
    uint8_t t = (uint8_t)v->type;

    *h = idb_xxh64(&t, 1, *h);
    if (v->type == IDB_INT)
        *h = idb_xxh64(&v->i, sizeof v->i, *h);
    else if (v->type == IDB_TEXT || v->type == IDB_BLOB)
        *h = idb_xxh64(v->p ? v->p : "", v->len, *h ^ v->len);
}

/* Hash every row of r, m and ids as db reads them now. @return 0 or an IDB_E code */
static int hash_store(idb *db, uint64_t *out)
{
    static const char *const T[] = {"r", "m", "ids"};
    static const int NC[] = {4, 2, 2};
    idb_txn *t = NULL;
    int rc = idb_begin(db, IDB_READ, &t);
    uint64_t h = 1;

    for (int i = 0; i < 3 && rc == 0; i++) {
        idb_range all = {.table = T[i]};
        idb_iter *it = NULL;
        idb_val row[4];

        rc = idb_scan(t, &all, &it);
        while (rc == 0 && (rc = idb_iter_next(it, row, NC[i])) == 1) {
            rc = 0;
            for (int c = 0; c < NC[i]; c++)
                hash_val(&h, &row[c]);
        }
        idb_iter_free(it);
        h = idb_xxh64("|", 1, h);
    }
    idb_rollback(t);
    *out = h;
    return rc < 0 ? rc : 0;
}

/* Build the store; DIGEST[n] after each commit. @return 0 or 1 */
static int build(const char *dir)
{
    idb_opts o = {.sync = IDB_SYNC_DATA};
    idb *db = NULL;
    int rc;

    idb_seal_default = 0;
    idb_compact_default = 0;
    rc = kw_setup(dir);
    if (rc == 0)
        rc = idb_open(dir, &o, &db, NULL, 0);
    if (rc == 0)
        rc = hash_store(db, &DIGEST[0]);
    for (uint64_t n = 1; n <= TXNS && rc == 0; n++) {
        int freeze = n == SEALED || n == FROZEN;

        db->log_limit = freeze ? 1 : 64u << 20; /* the commit freezes the log it went to */
        rc = kw_txn_do(db, SEED, n, 0);
        if (rc == 0)
            rc = hash_store(db, &DIGEST[n]);
        if (rc == 0 && n == SEALED)
            rc = idb_seal_step(db) == 1 ? 0 : IDB_EIO;
    }
    idb_close(db);
    if (rc)
        fprintf(stderr, "corrupt: building the store: %s\n", idb_error_name(rc));
    return rc != 0;
}

/* Read the store as it is now and judge it. active: the file is the active log. */
static void judge(const char *dir, int active, uint64_t first, tally *t, const char *what,
                  size_t off, int bit)
{
    idb_opts o = {.flags = IDB_OPEN_READONLY};
    idb *db = NULL;
    uint64_t h = 0;
    char report[2048];
    int rc = idb_open(dir, &o, &db, NULL, 0);

    if (rc == 0)
        rc = hash_store(db, &h);
    idb_close(db);
    if (MUTATIONS++ % CHECK_EVERY == 0)
        (void)idb_check(dir, IDB_CHECK_DEEP, report, sizeof report); /* must not crash */
    if (rc) {
        t->errors++;
        return;
    }
    if (h == DIGEST[TXNS]) {
        t->identical++;
        return;
    }
    for (uint64_t n = first; active && n < TXNS; n++) {
        if (h == DIGEST[n]) {
            t->prefix++;
            return;
        }
    }
    if (t->bad++ < 5)
        fprintf(stderr, "corrupt: %s %s at byte %zu bit %d: the store reads different data\n",
                what, bit < 0 ? "cut" : "flip", off, bit < 0 ? 0 : bit);
}

static int rewrite(const char *path, const uint8_t *p, size_t n)
{
    int fd = open(path, O_WRONLY | O_TRUNC);
    int ok = fd >= 0 && (n == 0 || write(fd, p, n) == (ssize_t)n);

    if (fd >= 0)
        close(fd);
    return ok ? 0 : -1;
}

/* The value of "--name X" on the command line, or NULL. */
static const char *arg_str(const char *name)
{
    for (int i = 1; i + 1 < idb_test_argc; i++) {
        if (strcmp(idb_test_argv[i], name) == 0)
            return idb_test_argv[i + 1];
    }
    return NULL;
}

static int put_file(const char *dir, const char *sub, const char *name, const uint8_t *p,
                    size_t n)
{
    char path[1200];
    FILE *f;
    int ok;

    if (snprintf(path, sizeof path, "%s/%s", dir, sub) >= (int)sizeof path)
        return -1;
    mkdir(path, 0700);
    if (snprintf(path, sizeof path, "%s/%s/%s", dir, sub, name) >= (int)sizeof path ||
        !(f = fopen(path, "wb")))
        return -1;
    ok = fwrite(p, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *p = NULL;
    long len;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0 &&
        (p = malloc((size_t)len + 1)) && fread(p, 1, (size_t)len, f) != (size_t)len) {
        free(p);
        p = NULL;
    }
    if (p)
        *n = (size_t)len;
    fclose(f);
    return p;
}

/* The fuzz seeds: the manifest and logs as they are, and the first segment's decoded directory
 * and row block 0. @return 0 or -1 */
static int write_seeds(const char *dir, const char *out, char names[][64], int n)
{
    idb_opts o = {.flags = IDB_OPEN_READONLY};
    idb *db = NULL;
    int rc = 0;

    char parent[800];

    if (snprintf(parent, sizeof parent, "%s", out) >= (int)sizeof parent) /* mkdir -p */
        return -1;
    for (char *q = parent + 1; *q; q++) {
        if (*q == '/') {
            *q = '\0';
            mkdir(parent, 0700);
            *q = '/';
        }
    }
    mkdir(out, 0700);
    for (int i = 0; i < n && rc == 0; i++) {
        char path[800];
        const char *slash = strrchr(names[i], '/');
        size_t len = 0;
        uint8_t *p;
        int is_log = strncmp(names[i], "log/", 4) == 0;

        if (!is_log && strncmp(names[i], "MANIFEST-", 9) != 0)
            continue;
        p = snprintf(path, sizeof path, "%s/%s", dir, names[i]) < (int)sizeof path ? slurp(path, &len)
                                                                                : NULL;
        rc = p ? put_file(out, is_log ? "log" : "manifest", slash ? slash + 1 : names[i], p, len)
               : -1;
        free(p);
    }
    if (rc == 0)
        rc = idb_open(dir, &o, &db, NULL, 0) == 0 ? 0 : -1;
    if (rc == 0 && db->view->nsegs > 0) {
        const idb_its_reader *r = db->view->segs[0]->its;
        uint32_t nb = idb_its_nblocks(r);
        size_t dl = idb_its_block_size(r, nb - 1), rl = idb_its_block_size(r, 0);
        uint8_t *buf = malloc(3 + dl + rl);
        idb_its_dctx *d = idb_its_dctx_new();

        rc = buf && d && nb >= 2 && dl <= 0xffff ? 0 : -1;
        if (rc == 0) {
            buf[0] = (uint8_t)nb;
            buf[1] = (uint8_t)dl;
            buf[2] = (uint8_t)(dl >> 8);
            rc = idb_its_decode(r, d, nb - 1, buf + 3, dl) == 0 &&
                 idb_its_decode(r, d, 0, buf + 3 + dl, rl) == 0 ? 0 : -1;
        }
        if (rc == 0)
            rc = put_file(out, "seg", "s-dir-block0", buf, 3 + dl + rl);
        idb_its_dctx_free(d);
        free(buf);
    }
    idb_close(db);
    return rc;
}

/* Every flip and cut of one file. */
static int mutate_file(const char *dir, const char *rel, int active, uint64_t first,
                       size_t file_max, tally *t)
{
    char path[1024];
    uint8_t *orig;
    size_t n;
    FILE *f;
    int fd, rc = 0;

    if (snprintf(path, sizeof path, "%s/%s", dir, rel) >= (int)sizeof path || !(f = fopen(path, "rb")))
        return -1;
    fseek(f, 0, SEEK_END);
    n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    orig = malloc(n ? n : 1);
    if (!orig || fread(orig, 1, n, f) != n) {
        fclose(f);
        free(orig);
        return -1;
    }
    fclose(f);
    fd = open(path, O_WRONLY);
    for (size_t i = 0; fd >= 0 && i < n && i < file_max; i++) {
        for (int b = 0; b < 8; b++) {
            uint8_t x = (uint8_t)(orig[i] ^ (1u << b));

            if (pwrite(fd, &x, 1, (off_t)i) != 1)
                rc = -1;
            judge(dir, active, first, t, rel, i, b);
        }
        if (pwrite(fd, &orig[i], 1, (off_t)i) != 1)
            rc = -1;
    }
    if (fd >= 0)
        close(fd);
    for (size_t len = 0; len < n && len < file_max; len++) {
        if (truncate(path, (off_t)len) != 0)
            rc = -1;
        judge(dir, active, first, t, rel, len, -1);
    }
    if (rewrite(path, orig, n) != 0 || fd < 0)
        rc = -1;
    free(orig);
    return rc;
}

/* The files to corrupt: every one except the empty lock files. */
static int list_files(const char *dir, const char *sub, char names[][64], int *n, int cap)
{
    char path[1024];
    DIR *d;
    struct dirent *e;

    if (snprintf(path, sizeof path, "%s%s%s", dir, *sub ? "/" : "", sub) >= (int)sizeof path ||
        !(d = opendir(path)))
        return -1;
    while ((e = readdir(d)) && *n < cap) {
        struct stat st;
        char full[1200];

        if (e->d_name[0] == '.' ||
            snprintf(full, sizeof full, "%s/%s", path, e->d_name) >= (int)sizeof full ||
            stat(full, &st) != 0 || S_ISDIR(st.st_mode) || st.st_size == 0)
            continue;
        if (snprintf(names[*n], 64, "%s%s%.40s", sub, *sub ? "/" : "", e->d_name) < 64)
            (*n)++;
    }
    closedir(d);
    return 0;
}

IDB_TEST_MAIN("test_idb_corrupt")
{
    const char *base = idb_test_dir("test_idb_corrupt");
    size_t file_max = (size_t)idb_test_arg_u64("--file-max", (unsigned long long)SIZE_MAX);
    char dir[600], names[64][64], active_log[64] = "";
    static const char *const SUBS[] = {"", "log", "seg", "blob", "dict"};
    int n = 0, have_seg = 0, have_blob = 0, logs = 0;
    long total = 0;

    SEED = (uint64_t)idb_test_arg_u64("--seed", SEED);
    CHECK_EVERY = (long)idb_test_arg_u64("--check-every", 4);
    if (CHECK_EVERY < 1)
        return 1;
    if (snprintf(dir, sizeof dir, "%s/store.idb", base) >= (int)sizeof dir || build(dir) != 0)
        return 1;
    for (int i = 0; i < 5; i++)
        list_files(dir, SUBS[i], names, &n, 64);
    for (int i = 0; i < n; i++) { /* the active log is the highest-numbered one */
        if (strncmp(names[i], "log/", 4) == 0) {
            logs++;
            if (strcmp(names[i], active_log) > 0)
                memcpy(active_log, names[i], sizeof active_log); /* both 64 bytes */
        }
        have_seg |= strncmp(names[i], "seg/", 4) == 0;
        have_blob |= strncmp(names[i], "blob/", 5) == 0;
    }
    CHECK(have_seg);
    CHECK(have_blob);
    CHECK_EQ_INT(logs, 2); /* the frozen one and the active one */
    if (arg_str("--seeds")) {
        CHECK_EQ_INT(write_seeds(dir, arg_str("--seeds"), names, n), 0);
        printf("corrupt: fuzz seeds in %s\n", arg_str("--seeds"));
    }
    for (int i = 0; i < n; i++) {
        tally t = {0};
        int active = strcmp(names[i], active_log) == 0;

        CHECK_EQ_INT(mutate_file(dir, names[i], active, FROZEN, file_max, &t), 0);
        CHECK_EQ_INT(t.bad, 0);
        total += t.errors + t.identical + t.prefix + t.bad;
        printf("corrupt: %-22s %6d errors, %6d identical, %5d earlier state%s\n", names[i],
               t.errors, t.identical, t.prefix, active ? " (active log)" : "");
    }
    printf("corrupt: %d files, %ld mutations\n", n, total);
    CHECK_EQ_INT(kw_check_store(dir), 0); /* every file was put back */
    return 0;
}
