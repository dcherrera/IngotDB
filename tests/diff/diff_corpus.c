/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_corpus.c
 * @brief Corpus file reader and string map (see diff_corpus.h).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "diff_corpus.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diff_util.h"

int diff_corpus_open(diff_corpus *c, const char *path)
{
    FILE *fp = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    dbuf b = {0};
    char tmp[65536];
    size_t n;

    memset(c, 0, sizeof *c);
    if (!fp)
        return -1;
    while ((n = fread(tmp, 1, sizeof tmp, fp)) > 0)
        dbuf_put(&b, tmp, n);
    if (fp != stdin)
        fclose(fp);
    dbuf_put(&b, "", 0);
    c->buf = b.p;
    c->len = b.n;
    return 0;
}

int diff_corpus_next(diff_corpus *c)
{
    while (c->pos < c->len) {
        char *line = c->buf + c->pos;
        char *nl = memchr(line, '\n', c->len - c->pos);
        size_t ll = nl ? (size_t)(nl - line) : c->len - c->pos;
        c->pos += ll + (nl ? 1 : 0);
        c->lineno++;
        if (ll && line[ll - 1] == '\r')
            ll--;
        line[ll] = '\0';
        if (ll == 0 || line[0] == '#')
            continue;
        c->nf = 0;
        memset(c->done, 0, sizeof c->done);
        for (char *p = line;;) {
            char *tab = strchr(p, '\t');
            if (c->nf < DIFF_MAX_FIELDS) {
                c->f[c->nf] = p;
                c->fl[c->nf] = tab ? (size_t)(tab - p) : strlen(p);
                c->nf++;
            }
            if (!tab)
                break;
            *tab = '\0';
            p = tab + 1;
        }
        return 1;
    }
    return 0;
}

void diff_corpus_close(diff_corpus *c)
{
    free(c->buf);
    memset(c, 0, sizeof *c);
}

int diff_corpus_has(diff_corpus *c, int i)
{
    return i < c->nf && !(c->fl[i] == 1 && c->f[i][0] == '-');
}

char *diff_corpus_field(diff_corpus *c, int i, size_t *n)
{
    if (i >= c->nf) {
        *n = 0;
        return NULL;
    }
    if (c->done[i]) {
        *n = c->fl[i];
        return c->f[i];
    }
    size_t got = diff_unescape(c->f[i], c->fl[i]);
    if (got == (size_t)-1) {
        *n = 0;
        return NULL;
    }
    c->f[i][got] = '\0';
    c->fl[i] = got;
    c->done[i] = 1;
    *n = got;
    return c->f[i];
}

int64_t diff_corpus_int(diff_corpus *c, int i, int64_t def)
{
    if (!diff_corpus_has(c, i))
        return def;
    char *end;
    long long v = strtoll(c->f[i], &end, 10);
    return *end ? def : (int64_t)v;
}

static size_t hash_str(const char *s)
{
    size_t h = 1469598103934665603u;
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 1099511628211u;
    return h;
}

static void map_grow(diff_map *m)
{
    diff_map old = *m;
    m->cap = old.cap ? old.cap * 2 : 64;
    m->key = calloc(m->cap, sizeof *m->key);
    m->val = calloc(m->cap, sizeof *m->val);
    m->n = 0;
    if (!m->key || !m->val)
        exit(2);
    for (size_t i = 0; i < old.cap; i++) {
        if (old.key[i]) {
            diff_map_put(m, old.key[i], old.val[i]);
            free(old.key[i]);
        }
    }
    free(old.key);
    free(old.val);
}

void *diff_map_get(diff_map *m, const char *key)
{
    if (!m->cap)
        return NULL;
    for (size_t i = hash_str(key) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->key[i])
            return NULL;
        if (strcmp(m->key[i], key) == 0)
            return m->val[i];
    }
}

void diff_map_put(diff_map *m, const char *key, void *val)
{
    if ((m->n + 1) * 2 > m->cap)
        map_grow(m);
    for (size_t i = hash_str(key) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->key[i]) {
            m->key[i] = strdup(key);
            m->val[i] = val;
            m->n++;
            return;
        }
        if (strcmp(m->key[i], key) == 0) {
            m->val[i] = val;
            return;
        }
    }
}

void diff_map_free(diff_map *m)
{
    for (size_t i = 0; i < m->cap; i++)
        free(m->key[i]);
    free(m->key);
    free(m->val);
    memset(m, 0, sizeof *m);
}
