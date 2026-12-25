/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_golden.c
 * @brief The parser against SQLite 3.54.0's verdicts and against its own golden trees: every
 *        corpus statement (tests/sql/corpus) parses exactly when SQLite's parser accepts it, stops
 *        at the same tail, fails with SQLite's message and error offset, prints back to SQL that
 *        parses to the same tree, and dumps to the reviewed tree in its tests/sql/golden .ast file.
 *
 * @status Active
 * @issues None
 * @todo When Phase 10's catalogue lands, add its templates as a corpus file (spec §23.1).
 *
 * The .expect files come from SQLite itself (make sql-golden, tests/sql/sql_oracle.c); this test
 * needs no SQLite. Verdicts: "ok tail=N", "semantic msg=..." (parsed; SQLite's error was name
 * resolution), "error offset=N msg=...".
 */
#include <dirent.h>

#include "test_harness.h"

#include "sql/parse.h"

#define GOLDEN_DIR "tests/sql/golden"

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    if (buf)
        buf[n] = '\0';
    fclose(f);
    return buf;
}

static char *render(const idb_sql_stmt *s, const char *sql, int print, unsigned flags)
{
    size_t n = print ? idb_sql_print(s, NULL, 0) : idb_sql_dump(s, sql, flags, NULL, 0);
    char *buf = malloc(n + 1);
    if (!buf)
        exit(2);
    if (print)
        idb_sql_print(s, buf, n + 1);
    else
        idb_sql_dump(s, sql, flags, buf, n + 1);
    return buf;
}

/* The tree the .ast file holds for sql ("== sql\n<tree>\n"), or NULL. */
static const char *ast_for(const char *ast, const char *sql, size_t *len)
{
    size_t n = strlen(sql);
    for (const char *p = ast; (p = strstr(p, "== ")) != NULL; p += 3) {
        if ((p == ast || p[-1] == '\n') && strncmp(p + 3, sql, n) == 0 && p[3 + n] == '\n') {
            const char *start = p + 3 + n + 1;
            const char *end = strstr(start, "\n== ");
            *len = end ? (size_t)(end - start) : strlen(start) - 1;
            return start;
        }
    }
    return NULL;
}

static int check_tree(const idb_sql_parsed *ps, const char *sql, const char *ast)
{
    int ok = 1;
    char *printed = render(ps->stmt, NULL, 1, 0);
    char *d1 = render(ps->stmt, NULL, 0, 0);
    idb_sql_parsed again;
    idb_sql_error err;

    if (idb_sql_parse(printed, -1, NULL, &again, &err) != IDB_SQL_OK || !again.stmt) {
        fprintf(stderr, "round trip: %s\n  printed %s\n  -> %s\n", sql, printed, err.msg);
        ok = 0;
    } else {
        char *d2 = render(again.stmt, NULL, 0, 0);
        if (strcmp(d1, d2) != 0) {
            fprintf(stderr, "round trip changed the tree: %s\n  printed %s\n", sql, printed);
            ok = 0;
        }
        free(d2);
    }
    idb_sql_parsed_free(&again);
    size_t len = 0;
    const char *want = ast_for(ast, sql, &len);
    char *got = render(ps->stmt, ps->sql, 0, IDB_SQL_DUMP_SPANS);
    if (!want || strlen(got) != len || strncmp(got, want, len) != 0) {
        fprintf(stderr, "tree differs from the golden .ast: %s\n%s\n", sql, got);
        ok = 0;
    }
    free(got);
    free(printed);
    free(d1);
    return ok;
}

/* One .expect line: verdict TAB sql. Returns 1 if the parser agrees. */
static int check_case(char *line, const char *ast, int *cases)
{
    char *sql = strchr(line, '\t');
    if (!sql)
        return 1;
    *sql++ = '\0';
    (*cases)++;

    idb_sql_parsed ps;
    idb_sql_error err;
    int rc = idb_sql_parse(sql, -1, NULL, &ps, &err);
    int ok = 1;
    if (strncmp(line, "error ", 6) == 0) {
        int off = atoi(line + strlen("error offset="));
        const char *msg = strstr(line, " msg=") + 5;
        ok = rc != IDB_SQL_OK && strcmp(err.msg, msg) == 0 && err.offset == off;
        if (!ok)
            fprintf(stderr, "%s\n  want: offset=%d %s\n  got:  rc=%d offset=%d %s\n", sql, off,
                    msg, rc, err.offset, rc ? err.msg : "(parsed)");
    } else {
        /* "ok" with no statement: the case is only ';' (SQLite prepares it to a NULL statement) */
        ok = rc == IDB_SQL_OK && (ps.stmt || strncmp(line, "ok", 2) == 0);
        if (ok && strncmp(line, "ok tail=", 8) == 0 && (long)ps.tail != atol(line + 8)) {
            fprintf(stderr, "%s\n  tail %zu, SQLite %s\n", sql, ps.tail, line + 8);
            ok = 0;
        } else if (!ok) {
            fprintf(stderr, "%s\n  SQLite parses it (%s); IngotDB: %s\n", sql, line, err.msg);
        }
        if (ok && ps.stmt)
            ok = check_tree(&ps, sql, ast);
    }
    idb_sql_parsed_free(&ps);
    return ok;
}

static int check_file(const char *name, int *cases)
{
    char path[512], ast_path[512];
    int bad = 0;

    snprintf(path, sizeof path, "%s/%s", GOLDEN_DIR, name);
    snprintf(ast_path, sizeof ast_path, "%s/%.*s.ast", GOLDEN_DIR, (int)(strlen(name) - 7), name);
    char *expect = slurp(path);
    char *ast = slurp(ast_path);
    if (!expect || !ast) {
        fprintf(stderr, "cannot read %s or %s\n", path, ast_path);
        free(expect);
        free(ast);
        return 1;
    }
    for (char *line = strtok(expect, "\n"); line; line = strtok(NULL, "\n"))
        bad += !check_case(line, ast, cases);
    free(expect);
    free(ast);
    return bad;
}

IDB_TEST_MAIN("test_sql_golden")
{
    DIR *d = opendir(GOLDEN_DIR);
    int files = 0, cases = 0;
    struct dirent *e;

    CHECK(d != NULL);
    if (!d)
        return 1;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 8 || strcmp(e->d_name + n - 7, ".expect") != 0)
            continue;
        files++;
        int bad = check_file(e->d_name, &cases);
        if (bad)
            fprintf(stderr, "%s: %d case(s) disagree\n", e->d_name, bad);
        CHECK_EQ_INT(bad, 0);
    }
    closedir(d);
    CHECK(files >= 9);
    CHECK(cases >= 400);
    printf("test_sql_golden: %d files, %d cases\n", files, cases);
    return 0;
}
