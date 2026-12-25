/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file sqlparse.c
 * @brief Developer tool: parse SQL from argv or stdin and show the tree, the printed SQL or the
 *        error, statement by statement (the same loop sqlite3_exec runs over a script).
 *
 * @status Test tool (built with the tests, never shipped).
 * @issues None
 * @todo None
 *
 *   build/<cfg>/tests/sqlparse [dump|spans|print|round] ['SQL' | < file.sql]
 *   build/<cfg>/tests/sqlparse ast GOLDEN.expect > GOLDEN.ast
 * dump: the tree; spans: the tree with source spans; print: the SQL printer's output;
 * round: print, re-parse and say whether the two trees match; ast: the golden AST file for the
 * statements an .expect file says parse (tests/test_sql_golden.c compares against it).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/parse.h"

static char *read_all(FILE *f)
{
    size_t cap = 1 << 16, n = 0;
    char *buf = malloc(cap);
    size_t got;

    while (buf && (got = fread(buf + n, 1, cap - n - 1, f)) > 0) {
        n += got;
        if (cap - n < 2) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
            cap *= 2;
        }
    }
    if (buf)
        buf[n] = '\0';
    return buf;
}

static char *render(const idb_sql_stmt *s, const char *sql, int mode)
{
    size_t n = mode == 'p' ? idb_sql_print(s, NULL, 0)
                           : idb_sql_dump(s, sql, mode == 's' ? IDB_SQL_DUMP_SPANS : 0, NULL, 0);
    char *buf = malloc(n + 1);
    if (!buf)
        return NULL;
    if (mode == 'p')
        idb_sql_print(s, buf, n + 1);
    else
        idb_sql_dump(s, sql, mode == 's' ? IDB_SQL_DUMP_SPANS : 0, buf, n + 1);
    return buf;
}

static int round_trip(const idb_sql_parsed *ps)
{
    char *printed = render(ps->stmt, NULL, 'p');
    char *d1 = render(ps->stmt, NULL, 'd');
    idb_sql_parsed again;
    idb_sql_error err;
    int ok = 0;

    if (idb_sql_parse(printed, -1, NULL, &again, &err) != IDB_SQL_OK) {
        printf("round: re-parse failed: %s\n  printed: %s\n", err.msg, printed);  /* before free */
    } else {
        char *d2 = render(again.stmt, NULL, 'd');
        ok = d1 && d2 && strcmp(d1, d2) == 0;
        printf("round: %s\n", ok ? "same" : "DIFFERENT");
        if (!ok)
            printf("  printed: %s\n--- first\n%s\n--- again\n%s\n", printed, d1, d2);
        free(d2);
    }
    idb_sql_parsed_free(&again);
    free(printed);
    free(d1);
    return ok;
}

/* For every "ok" / "semantic" line of an .expect file: "== SQL" then its tree with spans. */
static int write_ast_golden(const char *path)
{
    FILE *f = fopen(path, "r");
    char *text = f ? read_all(f) : NULL;

    if (f)
        fclose(f);
    if (!text)
        return 2;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *sql = strchr(line, '\t');
        if (!sql || (strncmp(line, "ok", 2) != 0 && strncmp(line, "semantic", 8) != 0))
            continue;
        sql++;
        idb_sql_parsed ps;
        idb_sql_error err;
        printf("== %s\n", sql);
        if (idb_sql_parse(sql, -1, NULL, &ps, &err) == IDB_SQL_OK) {
            char *out = render(ps.stmt, ps.sql, 's');
            printf("%s\n", out ? out : "(out of memory)");
            free(out);
        } else {
            printf("error: %s\n", err.msg);
        }
        idb_sql_parsed_free(&ps);
    }
    free(text);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "ast") == 0)
        return write_ast_golden(argv[2]);
    const char *mode = argc > 1 ? argv[1] : "dump";
    char *input = NULL;
    int m = mode[0] == 'p' ? 'p' : mode[0] == 's' ? 's' : mode[0] == 'r' ? 'r' : 'd';
    int bad = 0;

    if (argc > 2) {
        size_t n = strlen(argv[2]);
        input = malloc(n + 1);
        if (input)
            memcpy(input, argv[2], n + 1);
    } else {
        input = read_all(stdin);
    }
    if (!input)
        return 2;
    for (const char *z = input; *z;) {
        idb_sql_parsed ps;
        idb_sql_error err;
        if (idb_sql_parse(z, -1, NULL, &ps, &err) != IDB_SQL_OK) {
            printf("error: %s (offset %d)\n", err.msg, err.offset);
            idb_sql_parsed_free(&ps);  /* err.msg is printed before this */
            bad = 1;
            break;
        }
        if (!ps.stmt) {
            idb_sql_parsed_free(&ps);
            break;
        }
        if (m == 'r') {
            bad |= !round_trip(&ps);
        } else {
            char *out = render(ps.stmt, ps.sql, m);
            printf("%s\n", out ? out : "(out of memory)");
            free(out);
        }
        z += ps.tail;
        idb_sql_parsed_free(&ps);
    }
    free(input);
    return bad;
}
