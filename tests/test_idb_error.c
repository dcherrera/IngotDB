/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_error.c
 * @brief Tests idb_error_name: one distinct name per IDB_E* code, IngotTS codes passed through,
 *        unknown codes named IDB_UNKNOWN, and the IDB and ITS ranges never overlapping.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "ingotdb.h"
#include "ingot/ingotts/ingotts.h"

IDB_TEST_MAIN("test_idb_error")
{
    static const struct { int code; const char *name; } want[] = {
        {IDB_OK, "IDB_OK"},
        {IDB_EBUSY, "IDB_EBUSY"},
        {IDB_ENOTFOUND, "IDB_ENOTFOUND"},
        {IDB_EEXIST, "IDB_EEXIST"},
        {IDB_ETYPE, "IDB_ETYPE"},
        {IDB_ECORRUPT, "IDB_ECORRUPT"},
        {IDB_EIO, "IDB_EIO"},
        {IDB_ENOSPC, "IDB_ENOSPC"},
        {IDB_ENOMEM, "IDB_ENOMEM"},
        {IDB_EARG, "IDB_EARG"},
        {IDB_ESCHEMA, "IDB_ESCHEMA"},
        {IDB_EREADONLY, "IDB_EREADONLY"},
        {IDB_EREMOTEFS, "IDB_EREMOTEFS"},
        {IDB_EFAILED, "IDB_EFAILED"},
        {IDB_ENOTIMPL, "IDB_ENOTIMPL"},
        {IDB_EFULL, "IDB_EFULL"},
    };
    size_t n = sizeof want / sizeof want[0];

    /* every IDB code by its own name (catches a reordered or missing table entry) */
    for (size_t i = 0; i < n; i++) {
        const char *got = idb_error_name(want[i].code);
        CHECK(got != NULL);
        if (got && strcmp(got, want[i].name) != 0)
            fprintf(stderr, "code %d: got %s, want %s\n", want[i].code, got, want[i].name);
        CHECK(got && strcmp(got, want[i].name) == 0);
    }
    /* the table covers exactly IDB_EBUSY .. IDB_ERROR_MIN */
    CHECK_EQ_INT(n - 1, IDB_EBUSY - IDB_ERROR_MIN + 1);

    /* IngotTS codes are passed through to IngotTS's own text */
    CHECK(strcmp(idb_error_name(ITS_EIO), its_error_name(ITS_EIO)) == 0);
    CHECK(strcmp(idb_error_name(ITS_EARG), its_error_name(ITS_EARG)) == 0);
    CHECK(strcmp(idb_error_name(ITS_EVERSION), its_error_name(ITS_EVERSION)) == 0);
    CHECK(strcmp(idb_error_name(ITS_ZSTD_ETRUNCATED), its_error_name(ITS_ZSTD_ETRUNCATED)) == 0);
    CHECK(strcmp(idb_error_name(ITS_ZSTD_EARG), its_error_name(ITS_ZSTD_EARG)) == 0);

    /* the ranges are disjoint: the lowest ITS code is above the highest IDB code */
    CHECK((int)ITS_EARG > (int)IDB_EBUSY);
    CHECK((int)ITS_ZSTD_EARG > (int)ITS_EVERSION);

    /* anything else is unknown, never NULL */
    CHECK(strcmp(idb_error_name(1), "IDB_UNKNOWN") == 0);
    CHECK(strcmp(idb_error_name(-50), "IDB_UNKNOWN") == 0);
    CHECK(strcmp(idb_error_name(IDB_ERROR_MIN - 1), "IDB_UNKNOWN") == 0);
    CHECK(strcmp(idb_error_name(-199), "IDB_UNKNOWN") == 0);
    return 0;
}
