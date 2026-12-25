/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_fts_unicode61.c
 * @brief Tests the unicode61 tokenizer without the oracle: the shared golden cases (each also
 *        checked against SQLite by make fts-oracle), the table fingerprint, buffer growth, early
 *        stop and error return from the callback.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdlib.h>

#include "fts/fts_tok.h"
#include "fts_unicode61_golden.h"

static int collect(void *ctx, int tflags, const char *tok, int n, int s, int e)
{
    (void)tflags;
    u61_out_add(ctx, tok, n, s, e);
    return IDB_OK;
}

static int stop_after_one(void *ctx, int tflags, const char *tok, int n, int s, int e)
{
    (void)tflags;
    u61_out_add(ctx, tok, n, s, e);
    return IDB_TOK_DONE;
}

static int fail_at_once(void *ctx, int tflags, const char *tok, int n, int s, int e)
{
    (void)ctx;
    (void)tflags;
    (void)tok;
    (void)n;
    (void)s;
    (void)e;
    return IDB_ECORRUPT;
}

/* Tokenize text with the given options into out ("!" if create fails). */
static int run(const char *const *opts, int nopt, const char *text, int ntext, idb_tok_cb cb,
               struct u61_out *out)
{
    idb_tok *t;
    int rc;

    out->len = 0;
    out->buf[0] = '\0';
    if (idb_tok_unicode61.create(opts, nopt, &t) != IDB_OK) {
        CHECK(t == NULL);
        strcpy(out->buf, "!");
        out->len = 1;
        return IDB_EARG;
    }
    rc = idb_tok_unicode61.tokenize(t, out, IDB_TOKENIZE_DOCUMENT, text,
                                    ntext < 0 ? (int)strlen(text) : ntext, NULL, 0, cb);
    out->buf[out->len] = '\0';
    idb_tok_unicode61.destroy(t);
    return rc;
}

IDB_TEST_MAIN("test_fts_unicode61")
{
    static struct u61_out out;

    for (int i = 0; i < U61_GOLDEN_N; i++) {
        const struct u61_golden *g = &u61_golden[i];

        run(g->opts, g->nopt, g->text, g->ntext, collect, &out);
        if (strcmp(out.buf, g->want) != 0)
            fprintf(stderr, "golden %d: got \"%s\" want \"%s\"\n", i, out.buf, g->want);
        CHECK(strcmp(out.buf, g->want) == 0);
    }

    /* Table fingerprint: every codepoint's category, folds and mark flag. */
    uint64_t h = 0xcbf29ce484222325ull;
    for (int c = 0; c <= 0x10FFFF; c++) {
        u61_fnv(&h, idb_u61_category((uint32_t)c));
        u61_fnv(&h, idb_u61_fold(c, 0));
        u61_fnv(&h, idb_u61_fold(c, 1));
        u61_fnv(&h, idb_u61_fold(c, 2));
        u61_fnv(&h, idb_u61_isdiacritic(c) != 0);
    }
    if (h != U61_TABLE_FINGERPRINT)
        fprintf(stderr, "table fingerprint 0x%016llx\n", (unsigned long long)h);
    CHECK(h == U61_TABLE_FINGERPRINT);

    /* Spot checks of the lookups (category numbers: Ll 5, Lu 9, Mn 12, Nd 13, Zs 29, Co 31). */
    CHECK_EQ_INT(idb_u61_category('a'), 5);
    CHECK_EQ_INT(idb_u61_category('A'), 9);
    CHECK_EQ_INT(idb_u61_category('7'), 13);
    CHECK_EQ_INT(idb_u61_category(' '), 29);
    CHECK_EQ_INT(idb_u61_category(0x0301), 12);
    CHECK_EQ_INT(idb_u61_category(0xE000), 31);
    CHECK_EQ_INT(idb_u61_category(0x4E2D), 0);
    CHECK_EQ_INT(idb_u61_category(0x100000), 0);
    CHECK_EQ_INT(idb_u61_fold(0xC9, 0), 0xE9);
    CHECK_EQ_INT(idb_u61_fold(0xC9, 1), 'e');
    CHECK_EQ_INT(idb_u61_fold(0x0301, 1), 0);
    CHECK_EQ_INT(idb_u61_fold(0x10400, 1), 0x10428);
    CHECK(idb_u61_isdiacritic(0x0301));
    CHECK(!idb_u61_isdiacritic(0x0300 + 0x70));

    /* A 600-byte token (300 x U+00C9) grows the 64-byte fold buffer several times. */
    {
        char text[601], want[400];

        for (int i = 0; i < 300; i++) {
            text[2 * i] = '\xc3';
            text[2 * i + 1] = '\x89';
            want[i] = 'e';
        }
        text[600] = '\0';
        snprintf(want + 300, sizeof want - 300, ":0:600;");
        CHECK_EQ_INT(run(NULL, 0, text, -1, collect, &out), IDB_OK);
        CHECK(strcmp(out.buf, want) == 0);
    }

    /* IDB_TOK_DONE stops early with IDB_OK; an error code stops and is returned. */
    CHECK_EQ_INT(run(NULL, 0, "one two three", -1, stop_after_one, &out), IDB_OK);
    CHECK(strcmp(out.buf, "one:0:3;") == 0);
    CHECK_EQ_INT(run(NULL, 0, "one two", -1, fail_at_once, &out), IDB_ECORRUPT);
    CHECK_EQ_INT(run(NULL, 0, "", -1, fail_at_once, &out), IDB_OK);

    /* Bad arguments. */
    {
        idb_tok *t = (idb_tok *)&out;
        const char *nul[2] = {"tokenchars", NULL};

        CHECK_EQ_INT(idb_tok_unicode61.create(nul, 2, &t), IDB_EARG);
        CHECK(t == NULL);
        CHECK_EQ_INT(idb_tok_unicode61.create(NULL, -2, &t), IDB_EARG);
        idb_tok_unicode61.destroy(NULL);
    }
    return 0;
}
