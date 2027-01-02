/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file codegen_pragma.c
 * @brief PRAGMA statements, BEGIN / COMMIT / ROLLBACK, and the system tables in FROM
 *        (sqlite_schema / sqlite_master, pragma_table_info(...)) (codegen.h).
 *
 * @status Complete for Phase 17 (spec v2 §24.7-§24.8). Other pragmas SQLite knows are refused
 *         with "unsupported: PRAGMA x"; names SQLite does not know do nothing, as there.
 * @issues None
 * @todo None
 *
 * SQLite 3.54.0's pragma.c rules kept: the value is the token as written (a name or string
 * dequoted, "-" before a negative number); numbers are sqlite3Atoi's (32-bit, 0 on anything
 * else); synchronous is (level + 1) & 7 (0 = 1) and reads level - 1, names by getSafetyLevel,
 * and may not change inside a transaction (a prepare error); journal_mode reads "wal" whatever
 * it is set to (IngotDB has one mode); busy_timeout returns the timeout after setting it;
 * user_version is a 32-bit cookie in the schema record (so a rollback takes it back);
 * table_info(t) gives cid, name, type, notnull, dflt_value, pk and nothing for a missing table.
 * PRAGMA foreign_keys is Phase 16's (FkPragma).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/affinity.h"
#include "sql/codegen.h"

/* Every pragma the default 3.54.0 build knows (aPragmaName). */
static const char *const known[] = {
    "analysis_limit", "application_id", "auto_vacuum", "automatic_index", "busy_timeout", "cache_size",
    "cache_spill", "case_sensitive_like", "cell_size_check", "checkpoint_fullfsync", "collation_list",
    "compile_options", "count_changes", "data_store_directory", "data_version", "database_list",
    "defer_foreign_keys", "empty_result_callbacks", "encoding", "foreign_key_check", "foreign_key_list",
    "foreign_keys", "freelist_count", "full_column_names", "fullfsync", "function_list", "hard_heap_limit",
    "ignore_check_constraints", "incremental_vacuum", "index_info", "index_list", "index_xinfo",
    "integrity_check", "journal_mode", "journal_size_limit", "legacy_alter_table", "locking_mode",
    "max_page_count", "mmap_size", "module_list", "optimize", "page_count", "page_size", "pragma_list",
    "query_only", "quick_check", "read_uncommitted", "recursive_triggers", "reverse_unordered_selects",
    "schema_version", "secure_delete", "short_column_names", "shrink_memory", "soft_heap_limit",
    "synchronous", "table_info", "table_list", "table_xinfo", "temp_store", "temp_store_directory",
    "threads", "trusted_schema", "user_version", "wal_autocheckpoint", "wal_checkpoint", "writable_schema"};

enum { P_NONE = 0, P_FK, P_JOURNAL, P_SYNC, P_BUSY, P_UVER, P_TABLE_INFO };

static int pragma_id(const char *name)
{
    static const struct { const char *name; int id; } built[] = {
        {"foreign_keys", P_FK}, {"journal_mode", P_JOURNAL}, {"synchronous", P_SYNC},
        {"busy_timeout", P_BUSY}, {"user_version", P_UVER}, {"table_info", P_TABLE_INFO}};

    for (size_t i = 0; i < sizeof built / sizeof *built; i++) {
        if (idb_sql_ieq(name, built[i].name))
            return built[i].id;
    }
    return P_NONE;
}

static int pragma_known(const char *name)
{
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        if (idb_sql_ieq(name, known[i]))
            return 1;
    }
    return 0;
}

int idb_cg_pragma_built(const idb_sql_pragma *pr)
{
    if (pr->schema.z && !idb_sql_ieq(pr->schema.z, "main"))
        return 0;
    return pragma_id(pr->name.z) != P_NONE || !pragma_known(pr->name.z);
}

/* zRight: the value as SQLite's parser hands it over ("-" + the number when negative). */
static const char *value_text(idb_cg *g, const idb_sql_pragma *pr, char *buf, size_t cap)
{
    (void)g;
    if (!pr->has_value)
        return NULL;
    snprintf(buf, cap, "%s%s", pr->negative ? "-" : "", pr->value ? pr->value : "");
    return buf;
}

static int is_digit(int c)
{
    return c >= '0' && c <= '9';
}

static int is_xdigit(int c)
{
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* sqlite3GetInt32. 1 = a 32-bit integer (*v), 0 = not one. */
static int get_int32(const char *z, int32_t *v)
{
    int64_t x = 0;
    int neg = 0, i;

    if (z[0] == '-') {
        neg = 1;
        z++;
    } else if (z[0] == '+') {
        z++;
    } else if (z[0] == '0' && (z[1] == 'x' || z[1] == 'X') && is_xdigit((unsigned char)z[2])) {
        uint32_t u = 0;
        z += 2;
        while (z[0] == '0')
            z++;
        for (i = 0; i < 8 && is_xdigit((unsigned char)z[i]); i++)
            u = u * 16 + (uint32_t)(is_digit(z[i]) ? z[i] - '0' : (z[i] | 0x20) - 'a' + 10);
        if ((u & 0x80000000u) == 0 && !is_xdigit((unsigned char)z[i])) {
            *v = (int32_t)u;
            return 1;
        }
        return 0;
    }
    if (!is_digit((unsigned char)z[0]))
        return 0;
    while (z[0] == '0')
        z++;
    for (i = 0; i < 11 && is_digit((unsigned char)z[i]); i++)
        x = x * 10 + (z[i] - '0');
    if (i > 10 || x - neg > 2147483647)
        return 0;
    *v = (int32_t)(neg ? -x : x);
    return 1;
}

static int32_t atoi32(const char *z)
{
    int32_t v = 0;

    get_int32(z, &v);
    return v;
}

/* getSafetyLevel(z, 0, 1) */
static int safety_level(const char *z)
{
    static const struct { const char *name; int v; } names[] = {
        {"on", 1}, {"no", 0}, {"off", 0}, {"false", 0}, {"yes", 1}, {"true", 1}, {"extra", 3}, {"full", 2}};

    if (is_digit((unsigned char)*z))
        return atoi32(z) != 0;
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        if (idb_sql_ieq(z, names[i].name))
            return names[i].v;
    }
    return 1;
}

/* sqlite3GetBoolean(z, 0) for foreign_keys */
static int boolean(const idb_sql_pragma *pr)
{
    const char *z = pr->value ? pr->value : "";

    if (pr->negative)
        return 0;
    if (is_digit((unsigned char)*z))
        return atoi(z) != 0;
    return idb_sql_ieq(z, "on") || idb_sql_ieq(z, "yes") || idb_sql_ieq(z, "true");
}

static void set_columns(idb_cg *g, int n, const char *const *names)
{
    const char **v = idb_cg_alloc(g, sizeof *v * (size_t)n);

    if (!v)
        return;
    for (int i = 0; i < n; i++)
        v[i] = names[i];
    g->p->colnames = v;
    g->p->ncolumns = n;
}

static void one_column(idb_cg *g, const char *name)
{
    set_columns(g, 1, &name);
}

static void text_reg(idb_cg *g, int r, const char *z)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    v.type = IDB_SQL_TEXT;
    v.z = (char *)idb_cg_str(g, z, strlen(z));
    v.n = (int)strlen(z);
    idb_cg_value(g, &v, r);
}

/* Sorter cursor cur filled by SchemaFill what (table_info: of the table in r[arg]). */
static int fill_sorter(idb_cg *g, int what, int arg, int npay)
{
    int cur = idb_cg_cursor(g, IDB_VC_SORTER);

    g->p->curs[cur].nkey = 1;
    g->p->curs[cur].npay = npay;
    g->p->curs[cur].desc = "A";
    idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, cur, 1, 0))->p4.z = "A";
    idb_cg_op(g, IDB_OP_SchemaFill, cur, what, arg);
    return cur;
}

static const char *const table_info_cols[] = {"cid", "name", "type", "notnull", "dflt_value", "pk"};

static int table_info(idb_cg *g, const idb_sql_pragma *pr)
{
    int r = idb_cg_reg(g, 1), out = idb_cg_reg(g, 6), cur, top, end = idb_cg_label(g);
    char buf[600];
    const char *z = value_text(g, pr, buf, sizeof buf);

    set_columns(g, 6, table_info_cols);
    if (!z) { /* no table named: no rows */
        idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
        return g->rc;
    }
    text_reg(g, r, z);
    cur = fill_sorter(g, 2, r, 6);
    idb_cg_op(g, IDB_OP_SorterSort, cur, end, 0);
    top = g->p->nops;
    idb_cg_op(g, IDB_OP_SorterData, cur, out, 0);
    idb_cg_op(g, IDB_OP_ResultRow, out, 6, 0);
    idb_cg_op(g, IDB_OP_SorterNext, cur, top, 0);
    idb_cg_here(g, end);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

int idb_cg_pragma(idb_cg *g, const idb_sql_stmt *s)
{
    const idb_sql_pragma *pr = &s->u.pragma;
    char buf[600];
    const char *z = value_text(g, pr, buf, sizeof buf);
    int id = pragma_id(pr->name.z), r;

    if (pr->schema.z && !idb_sql_ieq(pr->schema.z, "main"))
        return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: PRAGMA %s.%s", pr->schema.z, pr->name.z);
    g->p->notxn = 1;
    switch (id) {
    case P_NONE:
        if (pragma_known(pr->name.z))
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: PRAGMA %s", pr->name.z);
        break; /* no such pragma: nothing, no error (SQLite) */
    case P_FK:
        if (!z) {
            r = idb_cg_reg(g, 1);
            idb_cg_op(g, IDB_OP_FkPragma, -1, r, 0);
            idb_cg_op(g, IDB_OP_ResultRow, r, 1, 0);
            one_column(g, "foreign_keys");
        } else {
            idb_cg_op(g, IDB_OP_FkPragma, boolean(pr), 0, 0);
        }
        break;
    case P_JOURNAL: /* one mode: every value reads back "wal" */
        r = idb_cg_reg(g, 1);
        text_reg(g, r, "wal");
        idb_cg_op(g, IDB_OP_ResultRow, r, 1, 0);
        one_column(g, "journal_mode");
        break;
    case P_SYNC:
        if (!z) {
            r = idb_cg_reg(g, 1);
            idb_cg_op(g, IDB_OP_Pragma, IDB_PRAGMA_SYNCHRONOUS, r, 0);
            idb_cg_op(g, IDB_OP_ResultRow, r, 1, 0);
            one_column(g, "synchronous");
        } else if (g->flags & IDB_SQL_IN_TXN) {
            return idb_cg_error(g, IDB_SQL_ERROR, -1, "Safety level may not be changed inside a transaction");
        } else {
            int level = ((is_digit((unsigned char)z[0]) ? atoi32(z) : safety_level(z)) + 1) & 7;
            r = idb_cg_reg(g, 1);
            idb_cg_op(g, IDB_OP_Integer, level ? level : 1, r, 0);
            idb_cg_op(g, IDB_OP_Pragma, IDB_PRAGMA_SYNCHRONOUS, 0, r);
        }
        break;
    case P_BUSY: {
        int32_t ms;
        r = idb_cg_reg(g, 2);
        if (z && get_int32(z, &ms)) {
            idb_cg_op(g, IDB_OP_Integer, ms, r + 1, 0);
            idb_cg_op(g, IDB_OP_Pragma, IDB_PRAGMA_BUSY_TIMEOUT, r, r + 1);
        } else {
            idb_cg_op(g, IDB_OP_Pragma, IDB_PRAGMA_BUSY_TIMEOUT, r, 0);
        }
        idb_cg_op(g, IDB_OP_ResultRow, r, 1, 0);
        one_column(g, "timeout");
        break;
    }
    case P_UVER: /* in the schema record: read or written inside the transaction */
        g->p->notxn = 0;
        r = idb_cg_reg(g, 1);
        if (!z) {
            idb_cg_op(g, IDB_OP_Pragma, IDB_PRAGMA_USER_VERSION, r, 0);
            idb_cg_op(g, IDB_OP_ResultRow, r, 1, 0);
            one_column(g, "user_version");
        } else {
            g->p->readonly = 0;
            idb_cg_op(g, IDB_OP_Integer, atoi32(z), r, 0);
            idb_cg_op(g, IDB_OP_Pragma, IDB_PRAGMA_USER_VERSION, 0, r);
        }
        break;
    case P_TABLE_INFO:
        g->p->notxn = 0;
        return table_info(g, pr);
    default:
        break;
    }
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

/* ---- BEGIN / COMMIT / ROLLBACK ---- */

int idb_cg_txn(idb_cg *g, const idb_sql_stmt *s)
{
    int what = s->kind == IDB_SQL_STMT_BEGIN ? IDB_TXN_BEGIN : s->kind == IDB_SQL_STMT_COMMIT ? IDB_TXN_COMMIT
                                                                                           : IDB_TXN_ROLLBACK;

    g->p->notxn = 1;
    idb_cg_op(g, IDB_OP_Txn, what, what == IDB_TXN_BEGIN ? s->u.txn.mode : 0, 0);
    idb_cg_op(g, IDB_OP_Halt, 0, 0, 0);
    return g->rc;
}

/* ---- sqlite_schema and pragma_table_info in FROM ---- */

static const char *const schema_cols[] = {"type", "name", "tbl_name", "rootpage", "sql"};

int idb_cg_system_src(idb_cg *g, const idb_sql_src_item *it, const char *alias, idb_cg_src **out)
{
    int schema = !it->has_args && (idb_sql_ieq(it->table.z, "sqlite_schema") || idb_sql_ieq(it->table.z, "sqlite_master"));
    int tinfo = it->has_args && idb_sql_ieq(it->table.z, "pragma_table_info");
    idb_cg_src *s;
    int n, arg = 0, sp;

    *out = NULL;
    if (!schema && !tinfo)
        return 0;
    if (it->schema.z && !idb_sql_ieq(it->schema.z, "main"))
        return 0; /* the caller's "no such table" */
    if (tinfo) { /* pragma_table_info(table [, schema]): constant arguments only */
        const idb_sql_list *args = it->args;
        idb_sql_bx *x = NULL;
        int ns = g->sc->nsrc;

        if (!args || args->n < 1 || args->n > 2) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: pragma_table_info with %d arguments", args ? args->n : 0);
            return -1;
        }
        if (args->n == 2 && !(args->items[1].expr->kind == IDB_SQL_E_STRING &&
                              idb_sql_ieq(args->items[1].expr->text, "main"))) {
            idb_cg_error(g, IDB_SQL_ERROR, -1, "unsupported: pragma_table_info of another schema");
            return -1;
        }
        g->sc->nsrc = 0; /* the argument sees no FROM item (a correlated one is not built) */
        idb_cg_bind(g, args->items[0].expr, 0, &x);
        g->sc->nsrc = ns;
        if (g->rc)
            return -1;
        arg = idb_cg_reg(g, 1);
        idb_cg_expr(g, x, arg);
    }
    s = idb_cg_add_src(g, IDB_CG_SRC_ROWS);
    if (!s)
        return -1;
    n = schema ? 5 : 6;
    sp = s->cur;
    g->p->curs[sp].nkey = 1;
    g->p->curs[sp].npay = n;
    g->p->curs[sp].desc = "A";
    idb_cg_at(g, idb_cg_op(g, IDB_OP_SorterOpen, sp, 1, 0))->p4.z = "A";
    idb_cg_op(g, IDB_OP_SchemaFill, sp, schema ? 1 : 2, arg);
    s->name = alias ? alias : idb_cg_str(g, it->table.z, strlen(it->table.z));
    s->ncols = n;
    s->colnames = idb_cg_alloc(g, sizeof *s->colnames * (size_t)n);
    s->colaff = idb_cg_alloc(g, (size_t)n);
    if (!s->colnames || !s->colaff)
        return -1;
    for (int j = 0; j < n; j++) {
        s->colnames[j] = schema ? schema_cols[j] : table_info_cols[j];
        /* sqlite_schema(type text, name text, tbl_name text, rootpage int, sql text); the pragma
         * module declares its columns without types */
        s->colaff[j] = (uint8_t)(schema ? (j == 3 ? IDB_SQL_AFF_INTEGER : IDB_SQL_AFF_TEXT) : IDB_SQL_AFF_BLOB);
    }
    s->reg = idb_cg_reg(g, n);
    *out = s;
    return 1;
}
