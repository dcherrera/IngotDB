/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file api_util.c
 * @brief Implementation of idb_sql.h's exec, errstr, complete, memory, printf and library calls.
 *
 * @status Complete for Phase 18.
 * @issues None
 * @todo The text index (spec v2 §25) adds "ENABLE_FTS5" to the compile options when it lands.
 *
 * exec follows SQLite's legacy.c: statements are prepared and stepped in turn through the
 * public calls (so trace_v2 sees them), the callback gets column names and texts, a non-zero
 * return is ABORT. complete is SQLite 3.54.0's sqlite3_complete: its state machine, and a
 * trailing unterminated comment, quote or bracket makes the text incomplete.
 */
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ingotdb.h"
#include "sql/api_int.h"
#include "sql/func.h"

/* ---- exec ---- */

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

static char *dup_text(const char *z)
{
    size_t n = strlen(z);
    char *d = malloc(n + 1);

    if (d)
        memcpy(d, z, n + 1);
    return d;
}

/* One statement through the callback. Returns its full code (ABORT when the callback stops). */
static int exec_one(idb_sql *db, idb_sql_statement *s, int (*cb)(void *, int, char **, char **),
                    void *arg)
{
    char **cols = NULL;
    int ncol = 0, rc;

    for (;;) {
        rc = idb_sql_step(s);
        if (cb && rc == IDB_SQL_ROW) {
            if (!cols) {
                ncol = idb_sql_column_count(s);
                cols = calloc((size_t)(2 * ncol + 1), sizeof *cols);
                if (!cols) {
                    idb_sql_finalize(s);
                    idb_sql_api_error(db, IDB_SQL_NOMEM, NULL);
                    return IDB_SQL_NOMEM;
                }
                for (int i = 0; i < ncol; i++)
                    cols[i] = (char *)(uintptr_t)idb_sql_column_name(s, i);
            }
            char **vals = &cols[ncol];
            for (int i = 0; i < ncol; i++) {
                vals[i] = (char *)(uintptr_t)idb_sql_column_text(s, i);
                if (!vals[i] && idb_sql_column_type(s, i) != IDB_SQL_NULL) {
                    free(cols);
                    idb_sql_finalize(s);
                    idb_sql_api_error(db, IDB_SQL_NOMEM, NULL);
                    return IDB_SQL_NOMEM;
                }
            }
            vals[ncol] = NULL;
            if (cb(arg, ncol, vals, cols)) {
                free(cols);
                idb_sql_finalize(s);
                idb_sql_api_error(db, IDB_SQL_ABORT, NULL);
                return IDB_SQL_ABORT;
            }
        }
        if (rc != IDB_SQL_ROW) {
            free(cols);
            idb_sql_finalize(s);
            return db->ecode;
        }
    }
}

int idb_sql_exec(idb_sql *db, const char *sql, int (*cb)(void *, int, char **, char **),
                 void *arg, char **errmsg)
{
    int rc = IDB_SQL_OK;

    if (errmsg)
        *errmsg = NULL;
    if (!db || !db->c)
        return IDB_SQL_MISUSE;
    if (!sql)
        sql = "";
    idb_sql_api_lock(db);
    idb_sql_api_error(db, IDB_SQL_OK, NULL);
    while (rc == IDB_SQL_OK && sql[0]) {
        idb_sql_statement *s = NULL;
        const char *left = NULL;
        rc = idb_sql_prepare_v2(db, sql, -1, &s, &left);
        if (rc != IDB_SQL_OK) {
            rc = db->ecode;
            break;
        }
        sql = left;
        if (s) {
            rc = exec_one(db, s, cb, arg);
            while (is_space(sql[0]))
                sql++;
        }
    }
    if (rc == IDB_SQL_OK)
        idb_sql_api_error(db, IDB_SQL_OK, NULL);
    if (rc != IDB_SQL_OK && errmsg) {
        *errmsg = dup_text(idb_sql_errmsg(db));
        if (!*errmsg) {
            idb_sql_api_error(db, IDB_SQL_NOMEM, NULL);
            rc = IDB_SQL_NOMEM;
        }
    }
    rc = idb_sql_api_mask(db, rc);
    idb_sql_api_unlock(db);
    return rc;
}

/* ---- errstr (sqlite3ErrStr) ---- */

const char *idb_sql_errstr(int rc)
{
    static const char *const msg[] = {
        "not an error", "SQL logic error", NULL, "access permission denied", "query aborted",
        "database is locked", "database table is locked", "out of memory",
        "attempt to write a readonly database", "interrupted", "disk I/O error",
        "database disk image is malformed", "unknown operation", "database or disk is full",
        "unable to open database file", "locking protocol", NULL, "database schema has changed",
        "string or blob too big", "constraint failed", "datatype mismatch",
        "bad parameter or other API misuse", NULL, "authorization denied", NULL,
        "column index out of range", "file is not a database", "notification message",
        "warning message",
    };

    switch (rc) {
    case 4 | (2 << 8):
        return "abort due to ROLLBACK";
    case IDB_SQL_ROW:
        return "another row available";
    case IDB_SQL_DONE:
        return "no more rows available";
    default:
        rc &= 0xff;
        if (rc >= 0 && rc < (int)(sizeof msg / sizeof msg[0]) && msg[rc])
            return msg[rc];
        return "unknown error";
    }
}

/* ---- complete (sqlite3_complete) ---- */

enum { TK_SEMI, TK_WS, TK_OTHER, TK_EXPLAIN, TK_CREATE, TK_TEMP, TK_TRIGGER, TK_END };

static int id_char(unsigned char c)
{
    return c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$';
}

static int word_is(const char *z, int n, const char *w)
{
    return (int)strlen(w) == n && strncasecmp(z, w, (size_t)n) == 0;
}

int idb_sql_complete(const char *sql)
{
    /* SQLite's complete.c transitions, trans[state][token]; states INVALID 0, START 1, NORMAL 2,
     * EXPLAIN 3, CREATE 4, TRIGGER 5, SEMI 6, END 7; tokens in TK_* order. */
    static const unsigned char trans[8][8] = {
        {1, 0, 2, 3, 4, 2, 2, 2}, {1, 1, 2, 3, 4, 2, 2, 2}, {1, 2, 2, 2, 2, 2, 2, 2},
        {1, 3, 3, 2, 4, 2, 2, 2}, {1, 4, 2, 2, 2, 4, 5, 2}, {6, 5, 5, 5, 5, 5, 5, 5},
        {6, 6, 5, 5, 5, 5, 5, 7}, {1, 7, 5, 5, 5, 5, 5, 5},
    };
    int state = 0;
    const char *z = sql;

    if (!sql)
        return 0;
    while (*z) {
        int token;
        switch (*z) {
        case ';':
            token = TK_SEMI;
            break;
        case ' ': case '\r': case '\t': case '\n': case '\f':
            token = TK_WS;
            break;
        case '/':
            if (z[1] != '*') {
                token = TK_OTHER;
                break;
            }
            z += 2;
            while (z[0] && (z[0] != '*' || z[1] != '/'))
                z++;
            if (z[0] == 0)
                return 0;
            z++;
            token = TK_WS;
            break;
        case '-':
            if (z[1] != '-') {
                token = TK_OTHER;
                break;
            }
            while (*z && *z != '\n')
                z++;
            if (*z == 0) /* an unterminated comment is pending: incomplete (3.54.0) */
                return 0;
            token = TK_WS;
            break;
        case '[':
            z++;
            while (*z && *z != ']')
                z++;
            if (*z == 0)
                return 0;
            token = TK_OTHER;
            break;
        case '`': case '"': case '\'': {
            char c = *z;
            z++;
            while (*z && *z != c)
                z++;
            if (*z == 0)
                return 0;
            token = TK_OTHER;
            break;
        }
        default:
            if (id_char((unsigned char)*z)) {
                int n = 1;
                while (id_char((unsigned char)z[n]))
                    n++;
                token = TK_OTHER;
                if (word_is(z, n, "create"))
                    token = TK_CREATE;
                else if (word_is(z, n, "trigger"))
                    token = TK_TRIGGER;
                else if (word_is(z, n, "temp") || word_is(z, n, "temporary"))
                    token = TK_TEMP;
                else if (word_is(z, n, "end"))
                    token = TK_END;
                else if (word_is(z, n, "explain"))
                    token = TK_EXPLAIN;
                z += n - 1;
            } else {
                token = TK_OTHER;
            }
            break;
        }
        state = trans[state][token];
        z++;
    }
    return state == 1;
}

/* ---- memory and printf ---- */

void *idb_sql_malloc(int n)
{
    return n > 0 ? malloc((size_t)n) : NULL;
}

void *idb_sql_malloc64(idb_sql_uint64 n)
{
    return n > 0 && n <= (idb_sql_uint64)SIZE_MAX ? malloc((size_t)n) : NULL;
}

void *idb_sql_realloc(void *p, int n)
{
    if (n <= 0) {
        free(p);
        return NULL;
    }
    return realloc(p, (size_t)n);
}

void idb_sql_free(void *p)
{
    free(p);
}

char *idb_sql_vmprintf(const char *fmt, va_list ap)
{
    return fmt ? idb_sql_printf_c(fmt, ap) : NULL;
}

char *idb_sql_mprintf(const char *fmt, ...)
{
    va_list ap;
    char *z;

    va_start(ap, fmt);
    z = idb_sql_vmprintf(fmt, ap);
    va_end(ap);
    return z;
}

/* ---- library ---- */

#define IDB_SQL_STR2(x) #x
#define IDB_SQL_STR(x) IDB_SQL_STR2(x)

const char *idb_sql_libversion(void)
{
    return IDB_SQL_STR(IDB_VERSION_MAJOR) "." IDB_SQL_STR(IDB_VERSION_MINOR) ".0";
}

int idb_sql_libversion_number(void)
{
    return IDB_VERSION_MAJOR * 1000000 + IDB_VERSION_MINOR * 1000;
}

int idb_sql_compileoption_used(const char *name)
{
    static const char *const opts[] = {"OMIT_LOAD_EXTENSION", "THREADSAFE=1"};
    size_t n;

    if (!name)
        return 0;
    if (strncasecmp(name, "SQLITE_", 7) == 0)
        name += 7;
    n = strlen(name);
    for (size_t i = 0; i < sizeof opts / sizeof opts[0]; i++) {
        size_t k = strlen(opts[i]);
        if (strncasecmp(name, opts[i], n) == 0 && (k == n || opts[i][n] == '='))
            return 1;
    }
    return 0;
}

int idb_sql_threadsafe(void)
{
    return 1;
}
