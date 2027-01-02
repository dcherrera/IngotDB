/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_difftest.c
 * @brief The differential runner (spec §26.2): replay corpora on two backends, compare by the
 *        §26.3 rules, print one summary per corpus, and exit by the expected verdict.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 *   idb_difftest [-a BACKEND] [-b BACKEND] [--work DIR] [--dump none|end|txn] [--no-clock-pin]
 *                [--strict-fidelity] [--errmsg-all] [--max-report N]
 *                [--orderdep-log FILE] [--expect any|green|red|orderdep] corpus...
 *   idb_difftest --list
 *
 * Exit: 0 when the verdict matches --expect (default any: no mismatch; order-dependent results
 * allowed), 1 when it does not, 2 on a usage or I/O error.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diff_backend.h"
#include "diff_replay.h"

static int usage(void)
{
    fprintf(stderr, "usage: idb_difftest [-a BACKEND] [-b BACKEND] [--work DIR] [--dump none|end|txn]\n"
                    "                    [--no-clock-pin] [--strict-fidelity] [--errmsg-all]\n"
                    "                    [--max-report N] [--orderdep-log FILE]\n"
                    "                    [--expect any|green|red|orderdep] corpus...\n"
                    "       idb_difftest --list\n");
    return 2;
}

static int parse_dump(const char *s)
{
    if (strcmp(s, "none") == 0) return DIFF_DUMP_NONE;
    if (strcmp(s, "end") == 0) return DIFF_DUMP_END;
    if (strcmp(s, "txn") == 0) return DIFF_DUMP_TXN;
    return -1;
}

static int verdict_ok(const char *expect, long mismatches, long orderdep)
{
    if (strcmp(expect, "green") == 0) return mismatches == 0 && orderdep == 0;
    if (strcmp(expect, "red") == 0) return mismatches > 0;
    if (strcmp(expect, "orderdep") == 0) return mismatches == 0 && orderdep > 0;
    return mismatches == 0;
}

int main(int argc, char **argv)
{
    diff_opts o = {.a = "sqlite", .b = "sqlite", .work = "build/difftest", .dump = DIFF_DUMP_TXN,
                   .pin_clock = 1, .max_report = 20};
    const char *expect = "any";
    int first = argc;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (strcmp(a, "--list") == 0) {
            for (const char *const *n = diff_backend_names(); *n; n++)
                printf("%s\n", *n);
            return 0;
        } else if (strcmp(a, "-a") == 0 && more) o.a = argv[++i];
        else if (strcmp(a, "-b") == 0 && more) o.b = argv[++i];
        else if (strcmp(a, "--work") == 0 && more) o.work = argv[++i];
        else if (strcmp(a, "--dump") == 0 && more) {
            if ((o.dump = parse_dump(argv[++i])) < 0)
                return usage();
        } else if (strcmp(a, "--no-clock-pin") == 0) o.pin_clock = 0;
        else if (strcmp(a, "--strict-fidelity") == 0) o.fidelity_strict = 1;
        else if (strcmp(a, "--errmsg-all") == 0) o.errmsg_all = 1;
        else if (strcmp(a, "--max-report") == 0 && more) o.max_report = atoi(argv[++i]);
        else if (strcmp(a, "--expect") == 0 && more) expect = argv[++i];
        else if (strcmp(a, "--orderdep-log") == 0 && more) {
            if (!(o.orderdep_log = fopen(argv[++i], "a"))) {
                perror(argv[i]);
                return 2;
            }
        }
        else if (a[0] == '-') return usage();
        else {
            first = i;
            break;
        }
    }
    if (first >= argc || (strcmp(expect, "any") && strcmp(expect, "green") && strcmp(expect, "red") &&
                          strcmp(expect, "orderdep")))
        return usage();

    diff_stats total = {0};
    for (int i = first; i < argc; i++) {
        diff_stats st;
        if (diff_replay_file(argv[i], &o, &st, stdout) != 0)
            return 2;
        printf("%s: %ld events, %ld executions, %ld dumps, %ld mismatches, %ld order-dependent, "
               "%ld fidelity drift\n", argv[i], st.events, st.executions, st.dumps, st.mismatches,
               st.orderdep, st.drift);
        total.events += st.events;
        total.executions += st.executions;
        total.dumps += st.dumps;
        total.mismatches += st.mismatches;
        total.orderdep += st.orderdep;
        total.drift += st.drift;
    }
    int ok = verdict_ok(expect, total.mismatches, total.orderdep);
    printf("idb_difftest %s vs %s: %d corpora, %ld events, %ld mismatches, %ld order-dependent, "
           "%ld drift: expect %s: %s\n", o.a, o.b, argc - first, total.events, total.mismatches,
           total.orderdep, total.drift, expect, ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
