/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_features.c
 * @brief Tests the feature scan and the "unsupported: <what>" refusal: features found in nested
 *        places (subqueries, CTEs, trigger steps, join constraints), the first unsupported feature
 *        by phase, the message text, and that every feature has a name and a phase.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include "sql/features.h"
#include "sql/parse.h"

static void scan(const char *sql, idb_sql_features *u)
{
    idb_sql_parsed ps;
    idb_sql_error err;
    int rc = idb_sql_parse(sql, -1, NULL, &ps, &err);
    if (rc)
        fprintf(stderr, "%s: %s\n", sql, err.msg);
    CHECK_EQ_INT(rc, 0);
    idb_sql_features_scan(ps.stmt, u);
    idb_sql_parsed_free(&ps);
}

static void expect_has(const char *sql, int feature)
{
    idb_sql_features u;
    scan(sql, &u);
    if (!idb_sql_features_has(&u, feature))
        fprintf(stderr, "%s: no %s\n", sql, idb_sql_feature_name(feature));
    CHECK(idb_sql_features_has(&u, feature));
}

IDB_TEST_MAIN("test_sql_features")
{
    idb_sql_features u;
    char msg[128];

    for (int f = 0; f < IDB_SQL_FEAT_COUNT; f++) {
        CHECK(strlen(idb_sql_feature_name(f)) > 0);
        CHECK(idb_sql_feature_phase(f) >= 12 && idb_sql_feature_phase(f) <= 45);
    }
    expect_has("SELECT a FROM t WHERE b IN (SELECT max(c) OVER (ORDER BY d) FROM u)",
               IDB_SQL_FEAT_EXPR_WINDOW_FUNCTION);
    expect_has("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n FROM r) SELECT * FROM r",
               IDB_SQL_FEAT_SEL_CTE_RECURSIVE);
    expect_has("SELECT * FROM a JOIN b ON a.x IN (SELECT y FROM c NATURAL JOIN d)",
               IDB_SQL_FEAT_FROM_NATURAL);
    expect_has("CREATE TRIGGER g AFTER INSERT ON t BEGIN INSERT INTO u VALUES (1) "
               "ON CONFLICT DO NOTHING; END",
               IDB_SQL_FEAT_DML_UPSERT);
    expect_has("INSERT INTO t VALUES ((SELECT 1))", IDB_SQL_FEAT_EXPR_SUBQUERY);
    expect_has("CREATE INDEX i ON t(lower(a))", IDB_SQL_FEAT_DDL_EXPRESSION_INDEX);
    expect_has("UPDATE t SET (a, b) = (1, 2)", IDB_SQL_FEAT_DML_ROW_VALUE_SET);
    expect_has("SELECT a -> '$' FROM t", IDB_SQL_FEAT_EXPR_JSON_ARROW);
    expect_has("SELECT a FROM t WHERE b REGEXP 'x'", IDB_SQL_FEAT_EXPR_REGEXP);
    expect_has("EXPLAIN QUERY PLAN SELECT 1", IDB_SQL_FEAT_EXPLAIN_QUERY_PLAN);

    /* plain INSERT VALUES is not INSERT ... SELECT; the index on a bare column is not an
     * expression index */
    scan("INSERT INTO t (a) VALUES (1), (2)", &u);
    CHECK(!idb_sql_features_has(&u, IDB_SQL_FEAT_DML_INSERT_SELECT));
    scan("CREATE INDEX i ON t(a COLLATE nocase DESC)", &u);
    CHECK(!idb_sql_features_has(&u, IDB_SQL_FEAT_DDL_EXPRESSION_INDEX));

    /* nothing is built at Phase 11: the first feature in features.def order is named */
    scan("SELECT DISTINCT a FROM t GROUP BY a", &u);
    int f = idb_sql_first_unsupported(&u, 11);
    CHECK_EQ_INT(f, IDB_SQL_FEAT_STMT_SELECT);
    idb_sql_unsupported_message(f, msg, sizeof msg);
    CHECK(strcmp(msg, "unsupported: SELECT") == 0);
    /* once Phase 14 is in, GROUP BY (Phase 15) is the gap; after 15, nothing */
    f = idb_sql_first_unsupported(&u, 14);
    CHECK_EQ_INT(f, IDB_SQL_FEAT_SEL_GROUP_BY);
    idb_sql_unsupported_message(f, msg, sizeof msg);
    CHECK(strcmp(msg, "unsupported: GROUP BY") == 0);
    CHECK_EQ_INT(idb_sql_first_unsupported(&u, 15), -1);
    idb_sql_features_scan(NULL, &u);
    CHECK_EQ_INT(idb_sql_first_unsupported(&u, 0), -1);
    return 0;
}
