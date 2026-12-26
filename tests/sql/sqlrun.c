/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file sqlrun.c
 * @brief Test tool: run SQL statements on an IngotDB store through the VM (src/sql/stmt.h) and
 *        print each result in a canonical form (the same one tests/oracle/test_sql_vm_oracle.c
 *        prints for SQLite), for debugging and hand comparison.
 *
 *   sqlrun [--explain] [--scan] [--spill BYTES] [--prepare] STORE_DIR < statements.sql
 *
 * --prepare: only prepare each statement (one line: "prepared" or the error); nothing runs.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 * One line per statement: "ok [v,...][v,...] changes=N rowid=N" or "error <code>: <message>".
 * Values: n, i:<int>, r:<16 hex digits>, t:'text', b:<hex>.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ingotdb.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"

static void value(const idb_sql_value *v)
{
    uint64_t bits;

    switch (v->type) {
    case IDB_SQL_INTEGER:
        printf("i:%lld", (long long)v->i);
        break;
    case IDB_SQL_FLOAT:
        memcpy(&bits, &v->r, 8);
        printf("r:%016llx", (unsigned long long)bits);
        break;
    case IDB_SQL_TEXT:
        printf("t:'");
        for (int i = 0; i < v->n; i++) {
            unsigned char c = (unsigned char)v->z[i];
            if (c >= 0x20 && c < 0x7f && c != '\'' && c != '\\')
                putchar(c);
            else
                printf("\\x%02x", c);
        }
        putchar('\'');
        break;
    case IDB_SQL_BLOB:
        printf("b:");
        for (int i = 0; i < v->n; i++)
            printf("%02x", (unsigned char)v->z[i]);
        break;
    default:
        putchar('n');
    }
}

static char *slurp(FILE *f)
{
    size_t n = 0, cap = 4096;
    char *b = malloc(cap);

    while (b) {
        size_t k = fread(b + n, 1, cap - n - 1, f);
        n += k;
        if (k == 0)
            break;
        if (n + 1 >= cap) {
            char *nb = realloc(b, cap * 2);
            if (!nb) {
                free(b);
                return NULL;
            }
            b = nb;
            cap *= 2;
        }
    }
    if (b)
        b[n] = 0;
    return b;
}

int main(int argc, char **argv)
{
    idb_opts o = {0};
    idb *db = NULL;
    idb_sql_conn *c = NULL;
    char err[256], *sql;
    int explain = 0, i = 1;
    size_t off = 0, len, spill = 0;

    for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
        if (strcmp(argv[i], "--explain") == 0)
            explain = 1;
        else if (strcmp(argv[i], "--scan") == 0)
            explain |= 2;
        else if (strcmp(argv[i], "--prepare") == 0)
            explain |= 8;
        else if (strcmp(argv[i], "--spill") == 0 && i + 1 < argc)
            explain |= 4, spill = (size_t)strtoull(argv[++i], NULL, 10);
        else
            break;
    }
    if (i + 1 != argc) {
        fprintf(stderr, "usage: sqlrun [--explain] [--scan] [--spill BYTES] [--prepare] STORE_DIR < sql\n");
        return 2;
    }
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    if (idb_open(argv[i], &o, &db, err, sizeof err) != 0 || idb_sql_conn_open(db, &c) != 0) {
        fprintf(stderr, "sqlrun: cannot open %s: %s\n", argv[i], err);
        return 2;
    }
    if (explain & 2)
        idb_sql_conn_set_plan(c, 1);
    if (explain & 4)
        idb_sql_conn_set_spill(c, spill);
    sql = slurp(stdin);
    len = sql ? strlen(sql) : 0;
    while (sql && off < len) {
        idb_sql_prep *s;
        size_t used = 0;
        int rc = idb_sql_prepare(c, sql + off, (long long)(len - off), &s, &used);
        if (rc) {
            printf("error %d: %s\n", idb_sql_conn_errcode(c), idb_sql_conn_errmsg(c));
            /* skip to the next ';' */
            const char *semi = strchr(sql + off, ';');
            off = semi ? (size_t)(semi - sql) + 1 : len;
            continue;
        }
        off += used ? used : len - off;
        if (!s)
            continue;
        if (explain & 8) {
            printf("prepared\n");
            idb_sql_prep_finalize(s);
            continue;
        }
        if (explain & 1) {
            static char buf[1 << 16];
            idb_sql_prep_explain(s, buf, sizeof buf);
            printf("%s", buf);
        }
        printf("ok");
        while ((rc = idb_sql_prep_step(s)) == IDB_VM_ROW) {
            printf(" [");
            for (int k = 0; k < idb_sql_prep_column_count(s); k++) {
                if (k)
                    putchar(',');
                value(idb_sql_column_value(s, k));
            }
            printf("]");
        }
        if (rc != IDB_VM_DONE)
            printf(" error %d: %s", idb_sql_conn_errcode(c), idb_sql_conn_errmsg(c));
        printf(" changes=%lld rowid=%lld\n", (long long)idb_sql_conn_changes(c),
               (long long)idb_sql_conn_last_insert_rowid(c));
        idb_sql_prep_finalize(s);
    }
    free(sql);
    idb_sql_conn_close(c);
    idb_close(db);
    return 0;
}
