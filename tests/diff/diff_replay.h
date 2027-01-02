/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_replay.h
 * @brief Replay one corpus on two backends side by side and compare every event by the spec
 *        §26.3 rules; dumps compared after every write transaction.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#ifndef DIFF_REPLAY_H
#define DIFF_REPLAY_H

#include <stdio.h>

enum { DIFF_DUMP_NONE = 0, DIFF_DUMP_END = 1, DIFF_DUMP_TXN = 2 };

typedef struct {
    const char *a, *b;        /* backend names */
    const char *work;         /* scratch root: <work>/<corpus>/<a|b>/ (default build/difftest) */
    int dump;                 /* DIFF_DUMP_* (default TXN) */
    int pin_clock;            /* pin 'now' to the corpus's meta now (default on) */
    int fidelity_strict;      /* backend a must reproduce every recorded result */
    int errmsg_all;           /* compare every error message, not only constraint errors */
    int max_report;           /* mismatch lines printed per corpus */
    FILE *orderdep_log;       /* each order-dependent template once per corpus: corpus, site, SQL */
} diff_opts;

typedef struct {
    long events, executions, mismatches, orderdep, drift, dumps;
} diff_stats;

/* 0 = replayed (look at st for the verdict); -1 = the corpus or a backend could not be used. */
int diff_replay_file(const char *path, const diff_opts *o, diff_stats *st, FILE *report);

#endif /* DIFF_REPLAY_H */
