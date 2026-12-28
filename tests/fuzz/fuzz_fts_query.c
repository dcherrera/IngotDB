/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_fts_query.c
 * @brief libFuzzer target for the MATCH language (Phase 19b): random query text parsed and run
 *        over a small fixed text index, with bm25 on every row, under ASan + UBSan.
 *
 * @status Active (make fuzz-fts, make fuzz-fts-driver).
 * @issues None
 * @todo None
 *
 * Input: byte 0 picks the MATCH's left side (a column or the table) and the direction; the rest
 * is the query (cut at its first NUL, as FTS5 reads it). Invariants checked (abort on failure):
 * a parse fails with a message or succeeds; rows come in strictly increasing (decreasing) rowid
 * order, at most the table's rows; bm25 is NaN or finite and <= 0 with the default weights; the
 * same query run twice gives the same rows. Comparing with SQLite is the oracles' job
 * (make fts-query-oracle); this target looks for crashes, leaks and undefined behaviour.
 *
 * The index is built once per process in $TMPDIR/fuzz_fts_query-<pid> (removed at exit).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fts/fts.h"
#include "sql/vdbe.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define NDOC 40

static idb *g_db;
static idb_fts_config g_cfg;
static char g_dir[512];

static const char *const words[] = {"alpha", "Beta", "gamma", "café", "cafe", "résumé", "ǖber", "中文", "x",
                                    "k80",   "the",  "near",  "and",  "or",   "not",    "a",    "123", "ελλάδα"};

static void cleanup(void)
{
    if (g_db)
        idb_close(g_db);
    if (g_dir[0])
        idb_vt_rmtree(g_dir);
    idb_fts_config_free(&g_cfg);
}

static void setup(void)
{
    const char *args[] = {"a", "b", "tokenize = 'unicode61 remove_diacritics 2'"};
    const char *tmp = getenv("TMPDIR");
    idb_opts o = {0};
    idb_txn *t;
    idb_fts *f;
    uint64_t s = 1;

    if (idb_fts_config_parse("f", 3, args, &g_cfg, NULL, 0))
        abort();
    snprintf(g_dir, sizeof g_dir, "%s/fuzz_fts_query-%ld", tmp && tmp[0] ? tmp : ".", (long)getpid());
    idb_vt_rmtree(g_dir);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    if (idb_open(g_dir, &o, &g_db, NULL, 0) || idb_begin(g_db, IDB_WRITE, &t) || idb_fts_create_tables(t, &g_cfg) ||
        idb_fts_open(t, &g_cfg, &f))
        abort();
    for (int d = 1; d <= NDOC; d++) {
        char text[2][200];
        idb_fts_text tx[2];
        for (int c = 0; c < 2; c++) {
            size_t n = 0;
            text[c][0] = 0;
            for (int w = 0; w < (int)(s % 9); w++) {
                s = s * 6364136223846793005ull + 1442695040888963407ull;
                n += (size_t)snprintf(text[c] + n, sizeof text[c] - n, "%s ", words[(s >> 33) % 18]);
            }
            tx[c] = (idb_fts_text){text[c], (int)strlen(text[c])};
            s = s * 6364136223846793005ull + 1;
        }
        if (idb_fts_insert(f, d, tx))
            abort();
    }
    idb_fts_close(f);
    if (idb_commit(t, NULL))
        abort();
    atexit(cleanup);
}

/* Run q; rows into out (at most NDOC + 1). @return the row count, -1 on a parse error */
static int run(idb_fts *f, const char *q, int icol, int desc, int64_t *out)
{
    idb_fts_expr *e = NULL;
    idb_fts_bm25_cache cache = {0};
    char msg[256];
    int n = 0, rc = idb_fts_expr_parse(f, q, icol, &e, msg, sizeof msg);

    if (rc) {
        if (e || (rc == IDB_EARG && !msg[0]))
            abort(); /* an error always says why */
        return -1;
    }
    rc = idb_fts_expr_first(e, f, desc, desc ? INT64_MAX : INT64_MIN, desc ? INT64_MIN : INT64_MAX);
    while (rc == 0 && !idb_fts_expr_eof(e)) {
        int64_t id = idb_fts_expr_rowid(e);
        double score = 0;
        if (n > NDOC || id < 1 || id > NDOC || (n && (desc ? id >= out[n - 1] : id <= out[n - 1])))
            abort();
        out[n++] = id;
        if (idb_fts_bm25(f, e, id, NULL, 0, &cache, &score) == 0 && !isnan(score) && (!isfinite(score) || score > 0))
            abort();
        rc = idb_fts_expr_next(e);
    }
    if (rc)
        abort();
    idb_fts_bm25_cache_free(&cache);
    idb_fts_expr_free(e);
    return n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    idb_txn *t;
    idb_fts *f;
    int64_t a[NDOC + 2], b[NDOC + 2];
    char *q;
    int icol, desc, na, nb;

    if (!g_db)
        setup();
    if (size < 1)
        return 0;
    icol = data[0] % 3; /* a, b, or the table (2) */
    desc = (data[0] >> 2) & 1;
    q = malloc(size);
    if (!q)
        return 0;
    memcpy(q, data + 1, size - 1);
    q[size - 1] = 0;
    if (idb_begin(g_db, IDB_READ, &t) || idb_fts_open(t, &g_cfg, &f))
        abort();
    na = run(f, q, icol, desc, a);
    nb = run(f, q, icol, desc, b);
    if (na != nb || (na > 0 && memcmp(a, b, sizeof *a * (size_t)na) != 0))
        abort();
    idb_fts_close(f);
    idb_rollback(t);
    free(q);
    return 0;
}
