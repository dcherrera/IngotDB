/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_sql_parse.c
 * @brief libFuzzer target for the SQL front end (spec §26.4): parses every statement of the input
 *        as sqlite3_exec would, prints and dumps each tree, re-parses the printed SQL and aborts if
 *        the tree changed, and scans its features. Built with ASan + UBSan; a crash, a leak, UB
 *        or a round-trip difference is a finding.
 *
 * @status Active (make fuzz-sql; corpus seeds from tests/sql/corpus).
 * @issues None
 * @todo None
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/features.h"
#include "sql/parse.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static char *render(const idb_sql_stmt *s, const char *sql, int print)
{
    size_t n = print ? idb_sql_print(s, NULL, 0) : idb_sql_dump(s, sql, IDB_SQL_DUMP_SPANS, NULL, 0);
    char *buf = malloc(n + 1);
    if (!buf)
        abort();
    if (print)
        idb_sql_print(s, buf, n + 1);
    else
        idb_sql_dump(s, sql, IDB_SQL_DUMP_SPANS, buf, n + 1);
    return buf;
}

static void check_round_trip(const idb_sql_parsed *ps)
{
    char *printed = render(ps->stmt, NULL, 1);
    char *d1 = render(ps->stmt, NULL, 0);
    idb_sql_parsed again;
    idb_sql_error err;
    idb_sql_features used;

    idb_sql_features_scan(ps->stmt, &used);
    (void)idb_sql_first_unsupported(&used, 99);
    free(render(ps->stmt, ps->sql, 0));
    if (idb_sql_parse(printed, -1, NULL, &again, &err) != IDB_SQL_OK || !again.stmt) {
        fprintf(stderr, "printed SQL does not parse: %s\n%s\n", err.msg, printed);
        abort();
    }
    char *d2 = render(again.stmt, NULL, 0);
    if (strcmp(d1, d2) != 0) {
        fprintf(stderr, "round trip changed the tree:\n%s\n", printed);
        abort();
    }
    free(d2);
    idb_sql_parsed_free(&again);
    free(printed);
    free(d1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const char *z = (const char *)data;
    size_t left = size;

    for (int n = 0; n < 64 && left > 0; n++) {
        idb_sql_parsed ps;
        idb_sql_error err;
        int rc = idb_sql_parse(z, (long long)left, NULL, &ps, &err);
        if (rc != IDB_SQL_OK || !ps.stmt) {
            if (rc != IDB_SQL_OK && (!err.msg || !err.msg[0]))
                abort();  /* every error has a message */
            idb_sql_parsed_free(&ps);
            break;
        }
        check_round_trip(&ps);
        if (ps.tail == 0 || ps.tail > left)
            abort();
        z += ps.tail;
        left -= ps.tail;
        idb_sql_parsed_free(&ps);
    }
    return 0;
}
