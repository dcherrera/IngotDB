/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_manifest.c
 * @brief Tests the manifest (spec §7.3, §11): encode/decode round trip with every list filled,
 *        every bit flip and every truncation refused, hash-valid but invalid structures refused,
 *        the exact install order (traced through the I/O vtable), keeping the last 4 manifests,
 *        CURRENT parsing, a missing or mismatched manifest refused by idb_open, and a store
 *        naming segments refused until Phase 4 reads them.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <errno.h>
#include <stdint.h>

#include "idb_hash.h"
#include "idb_internal.h"
#include "idb_manifest.h"

static char BASE[600];

static uint8_t KEY_A[3] = {1, 2, 3}, KEY_B[2] = {9, 9};

/* A manifest with every list non-empty (valid by idb_manifest_decode's rules). */
static void full_manifest(idb_manifest *m, idb_buf *schema)
{
    static idb_man_id ids[2] = {{3, 41}, {9, -2}};
    static idb_man_log logs[3] = {{4, 5, IDB_LOG_FROZEN}, {5, 9, IDB_LOG_FROZEN},
                                  {7, 30, IDB_LOG_ACTIVE}};
    static idb_man_seg segs[2];
    static idb_man_blob blobs[1] = {{2, 1u << 20, 4096}};
    static idb_man_dict dicts[1] = {{{0xAB, 0xCD}, 65536}};
    idb_schema *s = idb_schema_new();

    segs[0] = (idb_man_seg){.number = 11, .level = 1, .seq_lo = 1, .seq_hi = 4, .key_lo = KEY_A,
                            .nkey_lo = 3, .key_hi = KEY_B, .nkey_hi = 2, .bytes = 16384,
                            .xxh64 = 0x1122334455667788ull};
    segs[1] = (idb_man_seg){.number = 12, .level = 0, .seq_lo = 2, .seq_hi = 3, .key_lo = KEY_B,
                            .nkey_lo = 2, .key_hi = KEY_B, .nkey_hi = 0, .bytes = 1};
    idb_schema_encode(s, schema);
    idb_schema_free(s);
    memset(m, 0, sizeof(*m));
    m->gen = 7;
    m->next_seq = 5;
    for (int i = 0; i < 16; i++)
        m->origin[i] = (uint8_t)(i * 7 + 1);
    m->epoch = 3;
    m->ids = ids;
    m->nids = 2;
    m->schema = schema->p;
    m->nschema = schema->len;
    m->logs = logs;
    m->nlogs = 3;
    m->segs = segs;
    m->nsegs = 2;
    m->blobs = blobs;
    m->nblobs = 1;
    m->dicts = dicts;
    m->ndicts = 1;
}

static void round_trip(void)
{
    idb_manifest m, d, c;
    idb_buf schema = {0}, a = {0}, b = {0};

    full_manifest(&m, &schema);
    idb_manifest_encode(&m, &a);
    CHECK(!a.failed);
    CHECK_EQ_INT(idb_manifest_decode(a.p, a.len, &d), 0);
    CHECK(d.gen == 7 && d.next_seq == 5 && d.epoch == 3 && memcmp(d.origin, m.origin, 16) == 0);
    CHECK(d.nids == 2 && d.ids[1].table_id == 9 && d.ids[1].last == -2);
    CHECK(d.nlogs == 3 && d.logs[2].number == 7 && d.logs[2].state == IDB_LOG_ACTIVE);
    CHECK(d.nsegs == 2 && d.segs[0].nkey_lo == 3 && memcmp(d.segs[0].key_lo, KEY_A, 3) == 0);
    CHECK(d.segs[0].xxh64 == 0x1122334455667788ull && d.segs[1].nkey_hi == 0);
    CHECK(d.nblobs == 1 && d.blobs[0].live == 4096 && d.ndicts == 1 && d.dicts[0].sha256[1] == 0xCD);
    CHECK(d.nschema == schema.len && memcmp(d.schema, schema.p, schema.len) == 0);
    /* a deep copy encodes to the same bytes */
    CHECK_EQ_INT(idb_manifest_copy(&c, &d), 0);
    idb_manifest_encode(&c, &b);
    CHECK(b.len == a.len && memcmp(a.p, b.p, a.len) == 0);
    idb_manifest_clear(&c);
    idb_manifest_clear(&d);
    CHECK(d.logs == NULL && d.nlogs == 0);
    idb_buf_free(&a);
    idb_buf_free(&b);
    idb_buf_free(&schema);
}

static void every_flip_and_cut(void)
{
    idb_manifest m, d;
    idb_buf schema = {0}, a = {0};
    int accepted = 0;

    full_manifest(&m, &schema);
    idb_manifest_encode(&m, &a);
    for (size_t i = 0; i < a.len * 8; i++) {
        a.p[i / 8] ^= (uint8_t)(1u << (i % 8));
        if (idb_manifest_decode(a.p, a.len, &d) != IDB_ECORRUPT) {
            accepted++;
            idb_manifest_clear(&d);
        }
        a.p[i / 8] ^= (uint8_t)(1u << (i % 8));
    }
    for (size_t n = 0; n < a.len; n++) {
        if (idb_manifest_decode(a.p, n, &d) != IDB_ECORRUPT) {
            accepted++;
            idb_manifest_clear(&d);
        }
    }
    printf("manifest: %zu bytes, %zu flips and %zu cuts refused\n", a.len, a.len * 8, a.len);
    CHECK_EQ_INT(accepted, 0);
    idb_buf_free(&a);
    idb_buf_free(&schema);
}

/* Encode m, apply patch (offset from the start, or from the end when negative), re-hash. */
static int decode_patched(const idb_manifest *m, long at, uint8_t val, int extra)
{
    idb_buf b = {0};
    idb_manifest d;
    int rc;

    idb_manifest_encode(m, &b);
    b.len -= 8;
    if (extra)
        idb_buf_put_u8(&b, 0);
    if (at)
        b.p[at > 0 ? (size_t)at : b.len - (size_t)-at] = val;
    idb_buf_put_u64le(&b, idb_xxh64(b.p, b.len, 0));
    rc = idb_manifest_decode(b.p, b.len, &d);
    if (rc == 0)
        idb_manifest_clear(&d);
    idb_buf_free(&b);
    return rc;
}

static void structure_rules(void)
{
    idb_manifest m;
    idb_buf schema = {0};
    idb_man_log saved[3];
    idb_man_id ids_saved[2];

    full_manifest(&m, &schema);
    memcpy(saved, m.logs, sizeof saved);
    memcpy(ids_saved, m.ids, sizeof ids_saved);
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), 0);          /* the re-hash itself is fine */
    CHECK_EQ_INT(decode_patched(&m, 8, 2, 0), IDB_ECORRUPT);  /* version 2 */
    CHECK_EQ_INT(decode_patched(&m, 12, 1, 0), IDB_ECORRUPT); /* flags */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 1), IDB_ECORRUPT);  /* a trailing byte */
    m.gen = 0;
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    m.gen = 7;
    m.logs[1].state = IDB_LOG_ACTIVE; /* two active logs */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    memcpy(m.logs, saved, sizeof saved);
    m.logs[2].state = IDB_LOG_FROZEN; /* none active */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    memcpy(m.logs, saved, sizeof saved);
    m.logs[2].state = 3;
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    memcpy(m.logs, saved, sizeof saved);
    m.logs[1].number = 4; /* numbers must increase */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    memcpy(m.logs, saved, sizeof saved);
    m.logs[1].first_seq = 4; /* first_seq must not go back */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    memcpy(m.logs, saved, sizeof saved);
    m.next_seq = 6; /* the first log starts at next_seq */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    m.next_seq = 5;
    m.nlogs = 0;
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    m.nlogs = 3;
    m.ids[1].table_id = 3; /* ids strictly increasing */
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), IDB_ECORRUPT);
    memcpy(m.ids, ids_saved, sizeof ids_saved);
    CHECK_EQ_INT(decode_patched(&m, 0, 0, 0), 0);
    idb_buf_free(&schema);
}

/* ---- tracing I/O backend ---- */

static struct {
    struct idb_io io;
    char ops[64][96];
    int n;
} TR;

static const char *base(const char *p)
{
    const char *s = strrchr(p, '/');

    return s ? s + 1 : p;
}

static void note(const char *op, const char *a, const char *b)
{
    if (TR.n < 64)
        snprintf(TR.ops[TR.n++], sizeof TR.ops[0], "%s %s%s%s", op, a ? base(a) : "",
                 b ? " " : "", b ? base(b) : "");
}

static int t_open(void *c, const char *p, uint32_t f, uint32_t m)
{
    note("open", p, NULL);
    return idb_io_posix()->open(c, p, f, m);
}
static int t_unlink(void *c, const char *p)
{
    note("unlink", p, NULL);
    return idb_io_posix()->unlink(c, p);
}
static int t_rename(void *c, const char *a, const char *b)
{
    note("rename", a, b);
    return idb_io_posix()->rename(c, a, b);
}
static int t_fsync(void *c, int fd)
{
    note("fsync", NULL, NULL);
    return idb_io_posix()->fsync(c, fd);
}
static int t_full(void *c, int fd)
{
    note("full_fsync", NULL, NULL);
    return idb_io_posix()->full_fsync(c, fd);
}
static int t_sync_dir(void *c, const char *p)
{
    note("sync_dir", p, NULL);
    return idb_io_posix()->sync_dir(c, p);
}
static ssize_t t_pwrite(void *c, int fd, const void *p, size_t n, uint64_t off)
{
    note("pwrite", NULL, NULL);
    return idb_io_posix()->pwrite(c, fd, p, n, off);
}
static int t_close(void *c, int fd)
{
    note("close", NULL, NULL);
    return idb_io_posix()->close(c, fd);
}

static const struct idb_io *tracer(void)
{
    TR.io = *idb_io_posix();
    TR.io.open = t_open;
    TR.io.unlink = t_unlink;
    TR.io.rename = t_rename;
    TR.io.fsync = t_fsync;
    TR.io.full_fsync = t_full;
    TR.io.sync_dir = t_sync_dir;
    TR.io.pwrite = t_pwrite;
    TR.io.close = t_close;
    TR.n = 0;
    return &TR.io;
}

static int file_exists(const char *dir, const char *name)
{
    char p[800];
    struct stat st;

    snprintf(p, sizeof p, "%s/%s", dir, name);
    return stat(p, &st) == 0;
}

static void install_order(void)
{
    static const char *const want[] = {
        "unlink MANIFEST-000006.tmp", "open MANIFEST-000006.tmp", "pwrite ", "fsync ", "close ",
        "rename MANIFEST-000006.tmp MANIFEST-000006", "sync_dir inst",
        "unlink CURRENT.tmp", "open CURRENT.tmp", "pwrite ", "fsync ", "close ",
        "rename CURRENT.tmp CURRENT", "sync_dir inst", "unlink MANIFEST-000002"};
    int nwant = (int)(sizeof want / sizeof want[0]), same = 1;
    char dir[700];
    idb_manifest m;
    idb_buf schema = {0};
    const struct idb_io *io = tracer();

    snprintf(dir, sizeof dir, "%s/inst", BASE);
    mkdir(dir, 0700);
    full_manifest(&m, &schema);
    for (uint64_t g = 1; g <= 7; g++) {
        m.gen = g;
        TR.n = 0;
        CHECK_EQ_INT(idb_manifest_install(io, dir, &m, g == 7), 0);
        if (g != 6)
            continue;
        CHECK_EQ_INT(TR.n, nwant);
        for (int i = 0; i < nwant && i < TR.n; i++)
            same &= strcmp(TR.ops[i], want[i]) == 0;
        if (!same)
            for (int i = 0; i < TR.n; i++)
                fprintf(stderr, "  op %d: %s\n", i, TR.ops[i]);
        CHECK(same);
    }
    /* IDB_SYNC_FULL stores sync with F_FULLFSYNC, twice */
    CHECK(strcmp(TR.ops[3], "full_fsync ") == 0 && strcmp(TR.ops[10], "full_fsync ") == 0);
    /* the last 4 are kept */
    CHECK(!file_exists(dir, "MANIFEST-000003") && file_exists(dir, "MANIFEST-000004"));
    CHECK(file_exists(dir, "MANIFEST-000007") && !file_exists(dir, "MANIFEST-000007.tmp"));
    CHECK(!file_exists(dir, "CURRENT.tmp"));
    {
        idb_manifest d;
        idb_io_stat_t st;
        int fd = -1;

        CHECK_EQ_INT(idb_manifest_load(idb_io_posix(), dir, &d, &fd, &st), 0);
        CHECK(d.gen == 7 && fd >= 0 && st.size == 16);
        idb_manifest_clear(&d);
        if (fd >= 0)
            close(fd);
    }
    idb_buf_free(&schema);
}

static int write_text(const char *dir, const char *name, const char *text)
{
    char p[800];
    FILE *f;

    snprintf(p, sizeof p, "%s/%s", dir, name);
    f = fopen(p, "wb");
    if (!f)
        return -1;
    fputs(text, f);
    return fclose(f);
}

static int open_rc(const char *dir)
{
    idb *db = NULL;
    int rc = idb_open(dir, NULL, &db, NULL, 0);

    idb_close(db);
    return rc;
}

static void current_and_open(void)
{
    static const char *const bad[] = {"MANIFEST-1\n", "MANIFEST-000001", "MANIFEST-000001\n\n",
                                      "manifest-000001\n", "MANIFEST-0000001\n", "MANIFEST-00000a\n",
                                      "MANIFEST-000000\n", "\n", ""};
    char dir[700];
    idb_opts o = {.flags = IDB_OPEN_CREATE};
    idb *db = NULL;

    snprintf(dir, sizeof dir, "%s/open.idb", BASE);
    CHECK_EQ_INT(idb_open(dir, &o, &db, NULL, 0), 0);
    if (!db)
        return;
    /* a new store: gen 1, the empty checkpoint, log 1 active, no replica */
    CHECK(db->man.gen == 1 && db->man.next_seq == 1 && db->man.nlogs == 1);
    CHECK(db->man.logs[0].number == 1 && db->man.logs[0].state == IDB_LOG_ACTIVE);
    CHECK(db->man.epoch == 0 && db->man.origin[0] == 0 && db->man.nsegs == 0);
    idb_close(db);
    CHECK_EQ_INT(open_rc(dir), 0);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK_EQ_INT(write_text(dir, "CURRENT", bad[i]), 0);
        CHECK_EQ_INT(open_rc(dir), IDB_ECORRUPT);
    }
    CHECK_EQ_INT(write_text(dir, "CURRENT", "MANIFEST-000002\n"), 0); /* names a missing one */
    CHECK_EQ_INT(open_rc(dir), IDB_ECORRUPT);
    {
        char a[800], b[800];

        /* a manifest under the wrong name (its gen says 1) */
        snprintf(a, sizeof a, "%s/MANIFEST-000001", dir);
        snprintf(b, sizeof b, "%s/MANIFEST-000002", dir);
        CHECK_EQ_INT(link(a, b), 0);
        CHECK_EQ_INT(open_rc(dir), IDB_ECORRUPT);
        unlink(b);
        snprintf(a, sizeof a, "%s/CURRENT", dir);
        unlink(a);
        CHECK_EQ_INT(open_rc(dir), IDB_ECORRUPT); /* no CURRENT: never a silent fallback */
    }
    CHECK_EQ_INT(write_text(dir, "CURRENT", "MANIFEST-000001\n"), 0);
    CHECK_EQ_INT(open_rc(dir), 0);
}

/* A manifest naming a segment file that is not there: ECORRUPT (spec §11, never a skip). A
 * blob shard: not read until Phase 5. */
static void named_files(int blob)
{
    char dir[700];
    idb_opts o = {.flags = IDB_OPEN_CREATE};
    idb *db = NULL;
    idb_manifest m;
    idb_man_seg seg = {.number = 1, .key_lo = KEY_A, .nkey_lo = 3, .key_hi = KEY_B, .nkey_hi = 2};
    idb_man_blob b = {.number = 2, .bytes = 10, .live = 10};

    snprintf(dir, sizeof dir, "%s/%s.idb", BASE, blob ? "blob" : "seg");
    CHECK_EQ_INT(idb_open(dir, &o, &db, NULL, 0), 0);
    if (!db)
        return;
    CHECK_EQ_INT(idb_manifest_copy(&m, &db->man), 0);
    idb_close(db);
    m.gen = 2;
    free(m.segs);
    free(m.blobs);
    if (blob) {
        m.segs = NULL;
        m.blobs = &b;
        m.nblobs = 1;
    } else {
        m.blobs = NULL;
        m.segs = &seg;
        m.nsegs = 1;
    }
    CHECK_EQ_INT(idb_manifest_install(idb_io_posix(), dir, &m, 0), 0);
    m.segs = NULL;
    m.nsegs = 0;
    m.blobs = NULL;
    m.nblobs = 0;
    idb_manifest_clear(&m);
    CHECK_EQ_INT(open_rc(dir), IDB_ECORRUPT); /* the named file is missing */
}

IDB_TEST_MAIN("test_idb_manifest")
{
    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_idb_manifest"));
    round_trip();
    every_flip_and_cut();
    structure_rules();
    install_order();
    current_and_open();
    named_files(0);
    named_files(1);
    return 0;
}
