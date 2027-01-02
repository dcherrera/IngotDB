/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_util.c
 * @brief The fuzzer's random source, case lists and case files, and the work-tree cleanup.
 *
 * @status Test tool.
 * @issues None
 * @todo None
 */
#define _XOPEN_SOURCE 700 /* nftw on glibc */

#include <ctype.h>
#include <errno.h>
#include <ftw.h>
#include <strings.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fz.h"
#include "sqlite3.h"

uint64_t fz_next(fz_rng *r)
{
    uint64_t z = (r->s += 0x9e3779b97f4a7c15u);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}

int fz_below(fz_rng *r, int n)
{
    return n > 0 ? (int)(fz_next(r) % (uint64_t)n) : 0;
}

int fz_chance(fz_rng *r, int pct)
{
    return fz_below(r, 100) < pct;
}

static char *xstrdup(const char *z)
{
    size_t n = strlen(z) + 1;
    char *p = malloc(n);
    if (!p)
        exit(2);
    memcpy(p, z, n);
    return p;
}

void fz_case_add(fz_case *c, const char *sql)
{
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 64;
        char **v = realloc(c->sql, (size_t)c->cap * sizeof *v);
        if (!v)
            exit(2);
        c->sql = v;
    }
    c->sql[c->n++] = xstrdup(sql);
}

void fz_case_free(fz_case *c)
{
    for (int i = 0; i < c->n; i++)
        free(c->sql[i]);
    free(c->sql);
    c->sql = NULL;
    c->n = c->cap = 0;
}

int fz_case_read(fz_case *c, const char *path)
{
    FILE *f = fopen(path, "r");
    char line[65536];
    dbuf stmt = {0};

    if (!f) {
        perror(path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = 0;
        if (!stmt.n && (n == 0 || strncmp(line, "--", 2) == 0))
            continue;
        if (stmt.n)
            dbuf_puts(&stmt, "\n");
        dbuf_puts(&stmt, line);
        if (sqlite3_complete(stmt.p)) {
            fz_case_add(c, stmt.p);
            stmt.n = 0;
            stmt.p[0] = 0;
        }
    }
    fclose(f);
    if (stmt.n) {
        fprintf(stderr, "%s: the last statement is not complete\n", path);
        dbuf_free(&stmt);
        return -1;
    }
    dbuf_free(&stmt);
    return 0;
}

int fz_case_write(const fz_case *c, const char *path, const char *header)
{
    FILE *f = fopen(path, "w");

    if (!f) {
        perror(path);
        return -1;
    }
    if (header)
        fputs(header, f);
    for (int i = 0; i < c->n; i++) {
        size_t n = strlen(c->sql[i]);
        fputs(c->sql[i], f);
        if (!n || c->sql[i][n - 1] != ';')
            fputc(';', f);
        fputc('\n', f);
    }
    return fclose(f) == 0 ? 0 : -1;
}

static int rm_one(const char *p, const struct stat *sb, int flag, struct FTW *ftw)
{
    (void)sb;
    (void)ftw;
    return flag == FTW_DP ? rmdir(p) : unlink(p);
}

void fz_rmtree(const char *root, const char *path)
{
    size_t n = strlen(root);

    /* only a path strictly under the work root, never the root itself or anything above it */
    if (!n || strncmp(path, root, n) != 0 || path[n] != '/' || strstr(path + n, "/.."))
        return;
    nftw(path, rm_one, 16, FTW_DEPTH | FTW_PHYS);
}

int fz_is_query(const char *sql)
{
    while (*sql && (isspace((unsigned char)*sql) || *sql == '('))
        sql++;
    return strncasecmp(sql, "SELECT", 6) == 0 || strncasecmp(sql, "WITH", 4) == 0 ||
           strncasecmp(sql, "VALUES", 6) == 0;
}

void fz_case_truncate(fz_case *c, int n)
{
    while (c->n > n && c->n > 0)
        free(c->sql[--c->n]);
}

int fz_mkdirs(const char *path)
{
    char p[1024];
    size_t n = strlen(path);

    if (n == 0 || n >= sizeof p)
        return -1;
    memcpy(p, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (p[i] == '/' || p[i] == 0) {
            char c = p[i];
            p[i] = 0;
            if (mkdir(p, 0755) != 0 && errno != EEXIST)
                return -1;
            p[i] = c;
        }
    }
    return 0;
}
