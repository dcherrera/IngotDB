/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file features.h
 * @brief The SQL feature list (features.def): which features a parsed statement uses, and the
 *        "unsupported: <what>" refusal for any whose phase has not landed.
 *
 * @status Complete; every feature's built phase is above the parser's (nothing executes yet).
 * @issues None
 * @todo None
 *
 * Use (the binder, Phase 12a on): idb_sql_features_scan(stmt, &used); then
 * idb_sql_first_unsupported(&used, built_phase) names the first feature that needs a later
 * phase, and the statement fails at prepare with "unsupported: <what>".
 */
#ifndef IDB_SQL_FEATURES_H
#define IDB_SQL_FEATURES_H

#include <stdint.h>

#include "sql/ast.h"

enum {
#define X(tag, what, phase) IDB_SQL_FEAT_##tag,
#include "sql/features.def"
#undef X
    IDB_SQL_FEAT_COUNT
};

typedef struct {
    uint64_t bits[(IDB_SQL_FEAT_COUNT + 63) / 64];
} idb_sql_features;

/** Text a feature is named by in "unsupported: <what>". */
const char *idb_sql_feature_name(int feature);

/** Phase (plan numbering) that builds the feature. */
int idb_sql_feature_phase(int feature);

/** Every feature stmt uses (statement, clauses, sub-selects, triggers' steps). */
void idb_sql_features_scan(const idb_sql_stmt *stmt, idb_sql_features *used);

/** 1 if feature is in set. */
int idb_sql_features_has(const idb_sql_features *set, int feature);

/**
 * The first used feature whose phase is above built_phase (features.def order), or -1 if all are
 * built. Phase numbers: 12 = 12a/12b, 14 = 14a/14b, 33 = 33a/33b.
 */
int idb_sql_first_unsupported(const idb_sql_features *used, int built_phase);

/** Write "unsupported: <what>" for feature into buf (snprintf rules); returns the length. */
int idb_sql_unsupported_message(int feature, char *buf, unsigned long cap);

#endif /* IDB_SQL_FEATURES_H */
