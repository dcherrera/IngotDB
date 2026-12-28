/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb_sql.c
 * @brief ingotdb sql (spec v2 §29.3, docs/cli.md): run SQL on a store through the public API
 *        (idb_sql.h), one-shot or at a prompt; output as aligned columns, --tsv or --json;
 *        .tables and .schema; read-only unless --write.
 * @status Complete
 * @issues None
 * @todo None
 *
 * The store is opened as a SQL connection (READONLY, or READWRITE with --write); the dot commands
 * read the schema rows in a read transaction of the same store.
 */
#include "ingotdb_cli.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "idb_internal.h"
#include "idb_sql.h"
#include "sql/api_int.h"
#include "sql/table.h"
#include "sql/tabinfo.h"

enum { OUT_COLUMNS, OUT_TSV, OUT_JSON };

static FILE *cli_in;

void idb_cli_set_input(FILE *in)
{
    cli_in = in;
}

typedef struct {
    char *z;
    size_t n, cap;
} cbuf;

static int cb_add(cbuf *b, const char *z, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->n + n + 1)
            cap *= 2;
        char *d = realloc(b->z, cap);
        if (!d)
            return -1;
        b->z = d;
        b->cap = cap;
    }
    memcpy(b->z + b->n, z, n);
    b->n += n;
    b->z[b->n] = 0;
    return 0;
}

static void put_hex(cbuf *b, const unsigned char *p, int n)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        char two[2] = {hx[p[i] >> 4], hx[p[i] & 15]};
        cb_add(b, two, 2);
    }
}

/* ---- one statement's rows ---- */

/* Column mode: every cell as text (NULL empty, a blob x'hex'), widths from the widest cell. */
static int print_columns(idb_sql_statement *s, FILE *out)
{
    int nc = idb_sql_column_count(s), rc, nrow = 0;
    cbuf cells = {0};
    size_t *width = calloc((size_t)nc + 1, sizeof *width), *off = NULL, noff = 0, capoff = 0;

    for (int i = 0; i < nc; i++)
        width[i] = strlen(idb_sql_column_name(s, i));
    while ((rc = idb_sql_step(s)) == IDB_SQL_ROW) {
        nrow++;
        for (int i = 0; i < nc; i++) {
            size_t start = cells.n, len;
            if (noff == capoff) {
                size_t *o2;
                capoff = capoff ? capoff * 2 : 64;
                if (!(o2 = realloc(off, capoff * sizeof *off)))
                    break;
                off = o2;
            }
            off[noff++] = start;
            if (idb_sql_column_type(s, i) == IDB_SQL_BLOB) {
                cb_add(&cells, "x'", 2);
                put_hex(&cells, idb_sql_column_blob(s, i), idb_sql_column_bytes(s, i));
                cb_add(&cells, "'", 1);
            } else if (idb_sql_column_type(s, i) != IDB_SQL_NULL) {
                const char *t = (const char *)idb_sql_column_text(s, i);
                cb_add(&cells, t, (size_t)idb_sql_column_bytes(s, i));
            }
            cb_add(&cells, "\0", 1); /* a NUL ends each cell */
            len = cells.n - 1 - start;
            if (len > width[i])
                width[i] = len;
        }
    }
    if (nrow) {
        for (int i = 0; i < nc; i++)
            fprintf(out, "%s%-*s", i ? "  " : "", (int)width[i], idb_sql_column_name(s, i));
        fputc('\n', out);
        for (int i = 0; i < nc; i++) {
            fprintf(out, "%s", i ? "  " : "");
            for (size_t k = 0; k < width[i]; k++)
                fputc('-', out);
        }
        fputc('\n', out);
        for (int r = 0; r < nrow; r++) {
            for (int i = 0; i < nc; i++)
                fprintf(out, "%s%-*s", i ? "  " : "", (int)width[i], cells.z + off[(size_t)r * (size_t)nc + (size_t)i]);
            fputc('\n', out);
        }
    }
    free(cells.z);
    free(off);
    free(width);
    return rc;
}

static int print_tsv(idb_sql_statement *s, FILE *out)
{
    int nc = idb_sql_column_count(s), rc, first = 1;

    while ((rc = idb_sql_step(s)) == IDB_SQL_ROW) {
        if (first) {
            for (int i = 0; i < nc; i++)
                fprintf(out, "%s%s", i ? "\t" : "", idb_sql_column_name(s, i));
            fputc('\n', out);
            first = 0;
        }
        for (int i = 0; i < nc; i++) {
            int t = idb_sql_column_type(s, i);
            if (i)
                fputc('\t', out);
            if (t == IDB_SQL_NULL)
                idb_cli_put_field(out, IDB_NULL, 0, 0, NULL, 0);
            else if (t == IDB_SQL_INTEGER)
                idb_cli_put_field(out, IDB_INT, idb_sql_column_int64(s, i), 0, NULL, 0);
            else if (t == IDB_SQL_FLOAT)
                idb_cli_put_field(out, IDB_REAL, 0, idb_sql_column_double(s, i), NULL, 0);
            else if (t == IDB_SQL_TEXT)
                idb_cli_put_field(out, IDB_TEXT, 0, 0, idb_sql_column_text(s, i),
                                  (size_t)idb_sql_column_bytes(s, i));
            else
                idb_cli_put_field(out, IDB_BLOB, 0, 0, idb_sql_column_blob(s, i),
                                  (size_t)idb_sql_column_bytes(s, i));
        }
        fputc('\n', out);
    }
    return rc;
}

static void json_str(FILE *out, const unsigned char *z, int n)
{
    fputc('"', out);
    for (int i = 0; i < n; i++) {
        unsigned char c = z[i];
        if (c == '"' || c == '\\')
            fprintf(out, "\\%c", c);
        else if (c == '\n')
            fputs("\\n", out);
        else if (c == '\t')
            fputs("\\t", out);
        else if (c == '\r')
            fputs("\\r", out);
        else if (c < 0x20)
            fprintf(out, "\\u%04x", c);
        else
            fputc(c, out);
    }
    fputc('"', out);
}

/* sqlite3 -json's shape: one object per row, "[" before the first, "]" after the last. */
static int print_json(idb_sql_statement *s, FILE *out)
{
    int nc = idb_sql_column_count(s), rc, nrow = 0;

    while ((rc = idb_sql_step(s)) == IDB_SQL_ROW) {
        fputs(nrow++ ? ",\n{" : "[{", out);
        for (int i = 0; i < nc; i++) {
            const char *name = idb_sql_column_name(s, i);
            int t = idb_sql_column_type(s, i);
            if (i)
                fputc(',', out);
            json_str(out, (const unsigned char *)name, (int)strlen(name));
            fputc(':', out);
            if (t == IDB_SQL_NULL) {
                fputs("null", out);
            } else if (t == IDB_SQL_INTEGER || t == IDB_SQL_FLOAT) {
                fputs((const char *)idb_sql_column_text(s, i), out);
            } else if (t == IDB_SQL_TEXT) {
                json_str(out, idb_sql_column_text(s, i), idb_sql_column_bytes(s, i));
            } else {
                cbuf h = {0};
                put_hex(&h, idb_sql_column_blob(s, i), idb_sql_column_bytes(s, i));
                json_str(out, (const unsigned char *)(h.z ? h.z : ""), (int)h.n);
                free(h.z);
            }
        }
        fputc('}', out);
    }
    if (nrow)
        fputs("]\n", out);
    return rc;
}

/* Run every statement of sql; the first error stops it. Returns 0 or 1. */
static int run_sql(idb_sql *db, const char *sql, int mode, FILE *out, FILE *err)
{
    while (sql && *sql) {
        idb_sql_statement *s = NULL;
        const char *tail = NULL;
        int rc = idb_sql_prepare_v2(db, sql, -1, &s, &tail);
        if (rc != IDB_SQL_OK) {
            fprintf(err, "ingotdb: sql: %s\n", idb_sql_errmsg(db));
            return 1;
        }
        if (s) {
            rc = mode == OUT_TSV ? print_tsv(s, out) : mode == OUT_JSON ? print_json(s, out)
                                                                         : print_columns(s, out);
            if (rc != IDB_SQL_DONE) {
                fprintf(err, "ingotdb: sql: %s\n", idb_sql_errmsg(db));
                idb_sql_finalize(s);
                return 1;
            }
            idb_sql_finalize(s);
        }
        sql = tail;
    }
    return 0;
}

/* ---- dot commands ---- */

typedef struct {
    FILE *out;
    const char *only; /* .schema t: objects of table t; NULL = all */
    int tables;       /* .tables: names only */
} dot_arg;

static int dot_row(void *arg, const char *type, const char *name, const char *tbl, const char *sql)
{
    dot_arg *a = arg;

    if (a->tables) {
        if (strcmp(type, "table") == 0)
            fprintf(a->out, "%s\n", name);
    } else if (sql && (!a->only || idb_sql_ieq(a->only, tbl))) {
        fprintf(a->out, "%s;\n", sql);
    }
    return 0;
}

static int dot(idb_sql *db, char *line, FILE *out, FILE *err, int *quit)
{
    char *cmd = strtok(line, " \t\r\n"), *argt = strtok(NULL, " \t\r\n");
    dot_arg a = {out, NULL, 0};
    idb_txn *t = NULL;

    if (strcmp(cmd, ".quit") == 0 || strcmp(cmd, ".exit") == 0) {
        *quit = 1;
        return 0;
    }
    if (strcmp(cmd, ".help") == 0) {
        fprintf(out, ".tables          table names\n.schema [table]  CREATE statements\n"
                     ".quit            leave\n");
        return 0;
    }
    if (strcmp(cmd, ".tables") == 0)
        a.tables = 1;
    else if (strcmp(cmd, ".schema") == 0)
        a.only = argt;
    else {
        fprintf(err, "ingotdb: sql: unknown command %s (.help)\n", cmd);
        return 1;
    }
    if (idb_begin(db->store, IDB_READ, &t) != 0) {
        fprintf(err, "ingotdb: sql: cannot read the schema\n");
        return 1;
    }
    idb_sql_schema_rows(t, dot_row, &a);
    idb_rollback(t);
    return 0;
}

/* ---- the prompt ---- */

static int prompt(idb_sql *db, int mode, FILE *in, FILE *out, FILE *err)
{
    int tty = isatty(fileno(in)), status = 0, quit = 0;
    cbuf buf = {0};
    char line[8192];

    for (;;) {
        if (tty)
            fputs(buf.n ? "   ...> " : "ingotdb> ", out), fflush(out);
        if (!fgets(line, sizeof line, in))
            break;
        if (buf.n == 0 && line[0] == '.') {
            status |= dot(db, line, out, err, &quit);
            if (quit)
                break;
            continue;
        }
        cb_add(&buf, line, strlen(line));
        if (idb_sql_complete(buf.z)) {
            status |= run_sql(db, buf.z, mode, out, err);
            buf.n = 0;
            buf.z[0] = 0;
        }
    }
    if (buf.n && strspn(buf.z, " \t\r\n") < buf.n) /* the last statement without its ';' */
        status |= run_sql(db, buf.z, mode, out, err);
    free(buf.z);
    return status;
}

int idb_cli_sql(int argc, char **argv, FILE *out, FILE *err)
{
    const char *store = NULL, *sql = NULL;
    int mode = OUT_COLUMNS, write = 0, rc;
    idb_sql *db = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0)
            mode = OUT_JSON;
        else if (strcmp(argv[i], "--tsv") == 0)
            mode = OUT_TSV;
        else if (strcmp(argv[i], "--write") == 0)
            write = 1;
        else if (!store)
            store = argv[i];
        else if (!sql)
            sql = argv[i];
        else
            store = NULL, i = argc; /* too many arguments */
    }
    if (!store) {
        fprintf(err, "usage: ingotdb sql <store> [--json|--tsv] [--write] [\"SQL\"]\n");
        return 2;
    }
    rc = idb_sql_open_v2(store, &db, write ? IDB_SQL_OPEN_READWRITE | IDB_SQL_OPEN_CREATE : IDB_SQL_OPEN_READONLY, NULL);
    if (rc != IDB_SQL_OK) {
        fprintf(err, "ingotdb: %s: %s\n", store, idb_sql_errmsg(db));
        idb_sql_close(db);
        return 1;
    }
    idb_sql_busy_timeout(db, 5000);
    rc = sql ? run_sql(db, sql, mode, out, err) : prompt(db, mode, cli_in ? cli_in : stdin, out, err);
    idb_sql_close(db);
    return rc;
}
