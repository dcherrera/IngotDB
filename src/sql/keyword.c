/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file keyword.c
 * @brief SQL keyword table (SQLite 3.54.0's 147 keywords, default build), case-insensitive lookup,
 *        the keyword-to-identifier fallback set and token names.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * The fallback set is parse.y's %fallback ID list as built into the 3.54.0 amalgamation's
 * yyFallback table: these keywords become plain identifiers wherever the keyword itself cannot
 * parse (context's `key TEXT PRIMARY KEY` column, a column named `replace`, a function `like()`).
 */
#include <string.h>

#include "sql/tok.h"

typedef struct {
    const char *name;
    int type;
} keyword_entry;

/* Sorted by name (strcmp order) for the binary search. */
static const keyword_entry keywords[] = {
    {"ABORT", TK_ABORT}, {"ACTION", TK_ACTION}, {"ADD", TK_ADD}, {"AFTER", TK_AFTER},
    {"ALL", TK_ALL}, {"ALTER", TK_ALTER}, {"ALWAYS", TK_ALWAYS}, {"ANALYZE", TK_ANALYZE},
    {"AND", TK_AND}, {"AS", TK_AS}, {"ASC", TK_ASC}, {"ATTACH", TK_ATTACH},
    {"AUTOINCREMENT", TK_AUTOINCR}, {"BEFORE", TK_BEFORE}, {"BEGIN", TK_BEGIN},
    {"BETWEEN", TK_BETWEEN}, {"BY", TK_BY}, {"CASCADE", TK_CASCADE}, {"CASE", TK_CASE},
    {"CAST", TK_CAST}, {"CHECK", TK_CHECK}, {"COLLATE", TK_COLLATE}, {"COLUMN", TK_COLUMNKW},
    {"COMMIT", TK_COMMIT}, {"CONFLICT", TK_CONFLICT}, {"CONSTRAINT", TK_CONSTRAINT},
    {"CREATE", TK_CREATE}, {"CROSS", TK_JOIN_KW}, {"CURRENT", TK_CURRENT},
    {"CURRENT_DATE", TK_CTIME_KW}, {"CURRENT_TIME", TK_CTIME_KW},
    {"CURRENT_TIMESTAMP", TK_CTIME_KW}, {"DATABASE", TK_DATABASE}, {"DEFAULT", TK_DEFAULT},
    {"DEFERRABLE", TK_DEFERRABLE}, {"DEFERRED", TK_DEFERRED}, {"DELETE", TK_DELETE},
    {"DESC", TK_DESC}, {"DETACH", TK_DETACH}, {"DISTINCT", TK_DISTINCT}, {"DO", TK_DO},
    {"DROP", TK_DROP}, {"EACH", TK_EACH}, {"ELSE", TK_ELSE}, {"END", TK_END},
    {"ESCAPE", TK_ESCAPE}, {"EXCEPT", TK_EXCEPT}, {"EXCLUDE", TK_EXCLUDE},
    {"EXCLUSIVE", TK_EXCLUSIVE}, {"EXISTS", TK_EXISTS}, {"EXPLAIN", TK_EXPLAIN},
    {"FAIL", TK_FAIL}, {"FILTER", TK_FILTER}, {"FIRST", TK_FIRST}, {"FOLLOWING", TK_FOLLOWING},
    {"FOR", TK_FOR}, {"FOREIGN", TK_FOREIGN}, {"FROM", TK_FROM}, {"FULL", TK_JOIN_KW},
    {"GENERATED", TK_GENERATED}, {"GLOB", TK_LIKE_KW}, {"GROUP", TK_GROUP},
    {"GROUPS", TK_GROUPS}, {"HAVING", TK_HAVING}, {"IF", TK_IF}, {"IGNORE", TK_IGNORE},
    {"IMMEDIATE", TK_IMMEDIATE}, {"IN", TK_IN}, {"INDEX", TK_INDEX}, {"INDEXED", TK_INDEXED},
    {"INITIALLY", TK_INITIALLY}, {"INNER", TK_JOIN_KW}, {"INSERT", TK_INSERT},
    {"INSTEAD", TK_INSTEAD}, {"INTERSECT", TK_INTERSECT}, {"INTO", TK_INTO}, {"IS", TK_IS},
    {"ISNULL", TK_ISNULL}, {"JOIN", TK_JOIN}, {"KEY", TK_KEY}, {"LAST", TK_LAST},
    {"LEFT", TK_JOIN_KW}, {"LIKE", TK_LIKE_KW}, {"LIMIT", TK_LIMIT}, {"MATCH", TK_MATCH},
    {"MATERIALIZED", TK_MATERIALIZED}, {"NATURAL", TK_JOIN_KW}, {"NO", TK_NO},
    {"NOT", TK_NOT}, {"NOTHING", TK_NOTHING}, {"NOTNULL", TK_NOTNULL}, {"NULL", TK_NULL},
    {"NULLS", TK_NULLS}, {"OF", TK_OF}, {"OFFSET", TK_OFFSET}, {"ON", TK_ON}, {"OR", TK_OR},
    {"ORDER", TK_ORDER}, {"OTHERS", TK_OTHERS}, {"OUTER", TK_JOIN_KW}, {"OVER", TK_OVER},
    {"PARTITION", TK_PARTITION}, {"PLAN", TK_PLAN}, {"PRAGMA", TK_PRAGMA},
    {"PRECEDING", TK_PRECEDING}, {"PRIMARY", TK_PRIMARY}, {"QUERY", TK_QUERY},
    {"RAISE", TK_RAISE}, {"RANGE", TK_RANGE}, {"RECURSIVE", TK_RECURSIVE},
    {"REFERENCES", TK_REFERENCES}, {"REGEXP", TK_LIKE_KW}, {"REINDEX", TK_REINDEX},
    {"RELEASE", TK_RELEASE}, {"RENAME", TK_RENAME}, {"REPLACE", TK_REPLACE},
    {"RESTRICT", TK_RESTRICT}, {"RETURNING", TK_RETURNING}, {"RIGHT", TK_JOIN_KW},
    {"ROLLBACK", TK_ROLLBACK}, {"ROW", TK_ROW}, {"ROWS", TK_ROWS}, {"SAVEPOINT", TK_SAVEPOINT},
    {"SELECT", TK_SELECT}, {"SET", TK_SET}, {"TABLE", TK_TABLE}, {"TEMP", TK_TEMP},
    {"TEMPORARY", TK_TEMP}, {"THEN", TK_THEN}, {"TIES", TK_TIES}, {"TO", TK_TO},
    {"TRANSACTION", TK_TRANSACTION}, {"TRIGGER", TK_TRIGGER}, {"UNBOUNDED", TK_UNBOUNDED},
    {"UNION", TK_UNION}, {"UNIQUE", TK_UNIQUE}, {"UPDATE", TK_UPDATE}, {"USING", TK_USING},
    {"VACUUM", TK_VACUUM}, {"VALUES", TK_VALUES}, {"VIEW", TK_VIEW}, {"VIRTUAL", TK_VIRTUAL},
    {"WHEN", TK_WHEN}, {"WHERE", TK_WHERE}, {"WINDOW", TK_WINDOW}, {"WITH", TK_WITH},
    {"WITHOUT", TK_WITHOUT},
};

#define KEYWORD_COUNT ((int)(sizeof keywords / sizeof keywords[0]))
#define KEYWORD_MAX_LEN 17 /* CURRENT_TIMESTAMP */

_Static_assert(sizeof keywords / sizeof keywords[0] == 147, "SQLite 3.54.0 has 147 keywords");

int idb_sql_keyword_code(const char *z, size_t n)
{
    char up[KEYWORD_MAX_LEN + 1];
    int lo = 0, hi = KEYWORD_COUNT - 1;

    if (n < 2 || n > KEYWORD_MAX_LEN)
        return TK_ID;
    for (size_t i = 0; i < n; i++) {
        char c = z[i];
        up[i] = (char)(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    }
    up[n] = '\0';
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int cmp = strcmp(up, keywords[mid].name);
        if (cmp == 0)
            return keywords[mid].type;
        if (cmp < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return TK_ID;
}

int idb_sql_keyword_count(void) { return KEYWORD_COUNT; }

const char *idb_sql_keyword_name(int i)
{
    return i >= 0 && i < KEYWORD_COUNT ? keywords[i].name : NULL;
}

int idb_sql_token_fallback(int type)
{
    switch (type) {
    case TK_EXPLAIN: case TK_QUERY: case TK_PLAN: case TK_BEGIN: case TK_DEFERRED:
    case TK_IMMEDIATE: case TK_EXCLUSIVE: case TK_END: case TK_ROLLBACK: case TK_SAVEPOINT:
    case TK_RELEASE: case TK_IF: case TK_TEMP: case TK_WITHOUT: case TK_ABORT: case TK_ACTION:
    case TK_AFTER: case TK_ANALYZE: case TK_ASC: case TK_ATTACH: case TK_BEFORE: case TK_BY:
    case TK_CASCADE: case TK_CAST: case TK_CONFLICT: case TK_DATABASE: case TK_DESC:
    case TK_DETACH: case TK_EACH: case TK_FAIL: case TK_MATCH: case TK_LIKE_KW:
    case TK_COLUMNKW: case TK_DO: case TK_FOR: case TK_IGNORE: case TK_INITIALLY:
    case TK_INSTEAD: case TK_NO: case TK_KEY: case TK_OF: case TK_OFFSET: case TK_PRAGMA:
    case TK_RAISE: case TK_RECURSIVE: case TK_REPLACE: case TK_RESTRICT: case TK_ROW:
    case TK_ROWS: case TK_TRIGGER: case TK_VACUUM: case TK_VIEW: case TK_VIRTUAL: case TK_WITH:
    case TK_NULLS: case TK_FIRST: case TK_LAST: case TK_CURRENT: case TK_FOLLOWING:
    case TK_PARTITION: case TK_PRECEDING: case TK_RANGE: case TK_UNBOUNDED: case TK_EXCLUDE:
    case TK_GROUPS: case TK_OTHERS: case TK_TIES: case TK_GENERATED: case TK_ALWAYS:
    case TK_MATERIALIZED: case TK_REINDEX: case TK_RENAME: case TK_CTIME_KW:
        return 1;
    default:
        return 0;
    }
}

static const char *const token_names[] = {
    "EOF",
#define IDB_SQL_TK_NAME(name) #name,
    IDB_SQL_TOKEN_LIST(IDB_SQL_TK_NAME)
#undef IDB_SQL_TK_NAME
};

_Static_assert(sizeof token_names / sizeof token_names[0] == TK_COUNT, "one name per token");

const char *idb_sql_token_name(int type)
{
    return type >= 0 && type < TK_COUNT ? token_names[type] : "?";
}
