/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_cli.c
 * @brief The ingotdb tool's commands without SQLite (docs/cli.md), run in this process through
 *        idb_cli_run: check (ok, and a corrupt store fails), dump (TSV escapes, blobs, NULL),
 *        stats, compact (seals then merges), snapshot, usage errors, and the SQLite commands'
 *        message in this build.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "../tools/ingotdb_cli.h"

static char SDIR[600], BASE[600], OUT[512 * 1024]; /* the dump holds a 100 KB blob as hex */

/* Run argv; OUT = what it printed (stdout and stderr together). @return the exit status */
static int run(int argc, const char **argv)
{
    FILE *f = tmpfile();
    size_t n;
    int st;

    OUT[0] = 0;
    if (!f)
        return -1;
    st = idb_cli_run(argc, (char **)argv, f, f);
    rewind(f);
    n = fread(OUT, 1, sizeof OUT - 1, f);
    OUT[n] = 0;
    fclose(f);
    return st;
}

static void make_store(void)
{
    idb_col_def c[4] = {{.name = "k", .type = IDB_INT},
                        {.name = "t", .type = IDB_TEXT},
                        {.name = "b", .type = IDB_BLOB},
                        {.name = "r", .type = IDB_REAL}};
    idb_table_def def = {.name = "items", .cols = c, .ncols = 4, .nkey = 1};
    idb_opts o = {.flags = IDB_OPEN_CREATE, .sync = IDB_SYNC_NONE};
    static uint8_t big[100000];
    idb *db = NULL;
    idb_txn *t;

    CHECK_EQ_INT(idb_open(SDIR, &o, &db, NULL, 0), 0);
    if (!db)
        return;
    db->log_limit = 2048; /* frozen logs for compact to seal */
    CHECK_EQ_INT(idb_table_create(db, &def), 0);
    for (int i = 0; i < 40; i++) {
        char text[64];
        idb_val row[4] = {{.type = IDB_INT, .i = i},
                          {.type = IDB_TEXT, .p = text},
                          {.type = IDB_NULL},
                          {.type = IDB_REAL, .r = i + 0.5}};

        row[1].len = (size_t)snprintf(text, sizeof text, "row %d\twith\\tab\nnewline", i);
        if (i == 3) {
            row[2] = (idb_val){.type = IDB_BLOB, .p = "\x01\xff", .len = 2};
        } else if (i == 4) {
            for (size_t k = 0; k < sizeof big; k++)
                big[k] = (uint8_t)k;
            row[2] = (idb_val){.type = IDB_BLOB, .p = big, .len = sizeof big};
        }
        CHECK_EQ_INT(idb_begin(db, IDB_WRITE, &t), 0);
        CHECK_EQ_INT(idb_put(t, "items", row, 4), 0);
        CHECK_EQ_INT(idb_commit(t, NULL), 0);
    }
    idb_close(db);
}

IDB_TEST_MAIN("test_cli")
{
    char copy[700];

    snprintf(BASE, sizeof BASE, "%s", idb_test_dir("test_cli"));
    snprintf(SDIR, sizeof SDIR, "%.500s/store.idb", BASE);
    snprintf(copy, sizeof copy, "%.500s/copy.idb", BASE);
    idb_seal_default = 0;
    idb_compact_default = 0;
    make_store();
    {
        const char *a[] = {"ingotdb", "check", SDIR, "--deep"};

        CHECK_EQ_INT(run(4, a), 0);
        CHECK(strstr(OUT, "result: ok") != NULL);
    }
    {
        const char *a[] = {"ingotdb", "compact", SDIR};

        CHECK_EQ_INT(run(3, a), 0);
        CHECK(strstr(OUT, "compacted: ") != NULL);
    }
    {
        const char *a[] = {"ingotdb", "dump", SDIR, "items"};

        CHECK_EQ_INT(run(4, a), 0);
        CHECK(strncmp(OUT, "k\tt\tb\tr\n0\trow 0\\twith\\\\tab\\nnewline\t\\N\t0.5\n", 43) == 0);
        CHECK(strstr(OUT, "\n3\trow 3\\twith\\\\tab\\nnewline\tx'01ff'\t3.5\n") != NULL);
        CHECK(strstr(OUT, "x'00010203") != NULL); /* the 100 KB blob, read from its extent */
        CHECK(strstr(OUT, "\n39\t") != NULL);
    }
    {
        const char *a[] = {"ingotdb", "stats", SDIR};

        CHECK_EQ_INT(run(3, a), 0);
        CHECK(strstr(OUT, "table items: 40 rows") != NULL);
        CHECK(strstr(OUT, "segment level 1") != NULL);
        CHECK(strstr(OUT, "blob shards: 1") != NULL);
    }
    {
        const char *a[] = {"ingotdb", "snapshot", SDIR, copy};
        const char *b[] = {"ingotdb", "check", copy, "--deep"};

        CHECK_EQ_INT(run(4, a), 0);
        CHECK_EQ_INT(run(4, b), 0);
        CHECK(strstr(OUT, "table items: 40 rows") != NULL);
        CHECK_EQ_INT(run(4, a), 1); /* the copy exists */
    }
    {
        const char *a[] = {"ingotdb", "dump", SDIR, "nope"};
        const char *b[] = {"ingotdb", "frobnicate", SDIR};
        const char *c[] = {"ingotdb", "import-sqlite", "x.db", SDIR};
        const char *d[] = {"ingotdb", "check", "no-such.idb"};

        CHECK_EQ_INT(run(4, a), 1);
        CHECK_EQ_INT(run(3, b), 2);
        CHECK(strstr(OUT, "usage: ingotdb") != NULL);
        CHECK_EQ_INT(run(4, c), 2);
        CHECK(strstr(OUT, "make cli-sqlite") != NULL);
        CHECK_EQ_INT(run(3, d), 1);
    }
    {
        char path[700];
        FILE *f;
        const char *a[] = {"ingotdb", "check", SDIR};

        snprintf(path, sizeof path, "%s/STORE", SDIR); /* a broken STORE file */
        f = fopen(path, "w");
        if (f) {
            fputs("garbage\n", f);
            fclose(f);
        }
        CHECK_EQ_INT(run(3, a), 1);
        CHECK(strstr(OUT, "result: IDB_") != NULL);
    }
    return 0;
}
