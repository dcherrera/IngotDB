/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_cache.c
 * @brief SQLite 3.54.0's per-statement JSON parse cache (JsonCache): four entries, oldest
 *        evicted, each mapping a JSON text to its JSONB parse (json.h).
 *
 * @status Complete.
 * @issues Entries are found by text only; SQLite also matches the very buffer of a value it
 *         produced (a pointer test), which differs only when two entries hold equal texts.
 * @todo None
 *
 * The cache is not only a speed-up in SQLite: a hit returns the entry's JSONB and its "used
 * JSON5" flag, and the output of json_set / json_remove / json_patch ... is cached with the
 * edited JSONB of its input when the text outgrew JsonString's 100-byte static buffer. So
 * json_valid('-16') in a statement that also ran json_insert('-0x10', ...) sees the cached
 * JSON5 flag and returns 0, and a cached JSONB with a malformed number renders raw. IngotDB
 * keeps the same cache so those results match too. The statement owns it (idb_sql_env);
 * idb_sql_json_cache_reset ends it.
 */
#include <stdlib.h>
#include <string.h>

#include "sql/json.h"

#define CACHE_SIZE 4 /* JSON_CACHE_SIZE */

typedef struct {
    char *json;
    int njson;
    uint8_t *blob;
    uint32_t nblob;
    uint8_t nonstd;
} entry;

typedef struct {
    int n;
    entry a[CACHE_SIZE];
} cache;

static void entry_free(entry *e)
{
    free(e->json);
    free(e->blob);
}

void idb_sql_json_cache_reset(idb_sql_env *env)
{
    cache *k = env ? env->json_cache : NULL;

    if (!k)
        return;
    for (int i = 0; i < k->n; i++)
        entry_free(&k->a[i]);
    free(k);
    env->json_cache = NULL;
}

int idb_json_cache_find(idb_sql_func_ctx *c, idb_sql_value *v, int editable, idb_json *p)
{
    cache *k = c->env ? c->env->json_cache : NULL;
    int i;

    if (!k || v->type != IDB_SQL_TEXT)
        return 0;
    for (i = 0; i < k->n; i++)
        if (k->a[i].njson == v->n && memcmp(k->a[i].json, v->z, (size_t)v->n) == 0)
            break;
    if (i >= k->n)
        return 0;
    if (i < k->n - 1) { /* the entry becomes the most recent */
        entry t = k->a[i];
        memmove(&k->a[i], &k->a[i + 1], sizeof t * (size_t)(k->n - i - 1));
        k->a[k->n - 1] = t;
        i = k->n - 1;
    }
    p->blob = malloc(k->a[i].nblob ? k->a[i].nblob : 1);
    if (!p->blob) {
        p->oom = 1;
        return 1;
    }
    memcpy(p->blob, k->a[i].blob, k->a[i].nblob);
    p->nblob = p->nalloc = k->a[i].nblob;
    p->nonstd = k->a[i].nonstd;
    p->cached = (uint8_t)!editable; /* an editable copy may be cached again with its output */
    return 1;
}

void idb_json_cache_add(idb_sql_func_ctx *c, const char *json, int njson, const idb_json *p)
{
    cache *k;
    entry e = {0};

    if (!c->env || p->oom)
        return;
    k = c->env->json_cache;
    if (!k) {
        k = calloc(1, sizeof *k);
        if (!k)
            return; /* the cache is an exact-results mirror, not storage: nothing breaks */
        c->env->json_cache = k;
    }
    e.json = malloc((size_t)njson + 1);
    e.blob = malloc(p->nblob ? p->nblob : 1);
    if (!e.json || !e.blob) {
        entry_free(&e);
        return;
    }
    memcpy(e.json, json, (size_t)njson);
    e.json[njson] = 0;
    e.njson = njson;
    memcpy(e.blob, p->blob, p->nblob);
    e.nblob = p->nblob;
    e.nonstd = p->nonstd;
    if (k->n >= CACHE_SIZE) {
        entry_free(&k->a[0]);
        memmove(&k->a[0], &k->a[1], sizeof k->a[0] * (CACHE_SIZE - 1));
        k->n = CACHE_SIZE - 1;
    }
    k->a[k->n++] = e;
}
