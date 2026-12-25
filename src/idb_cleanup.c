/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_cleanup.c
 * @brief Implementation of leftover cleanup (spec §11 recovery step 4): files under seg/,
 *        blob/, dict/ and log/ that the live manifest does not name and that nothing can name
 *        again, deleted by the compactor.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * A file is a leftover when (with M the live manifest, L0 = M's oldest log number):
 *   seg/s-<n>   n < L0 and not named (its log was sealed; a seal of log L0 may be writing it)
 *   seg/c-*     not named (only the COMPACT holder, the caller, writes these)
 *   blob/b-<n>  n < M.next_seq and not named (its commit was sealed, or never happened; a
 *               writer's pending shard is at or above next_seq)
 *   blob/s-<n>  n < L0 and not named
 *   blob/c-*    not named
 *   dict/...    not named (written only by the COMPACT holder)
 *   log/<n>     n < L0 (sealed; the seal unlinks it, unless it crashed first)
 * Views map the files they read, so deleting a file a reader still uses changes nothing for it.
 */
#include "idb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_file.h"

typedef struct {
    idb *db;
    const idb_manifest *m;
    const char *sub;
    uint64_t deleted;
} clean_arg;

/* "<prefix>-<digits>.its" -> n; "c-<gen>-<i>.its" -> the compaction number. 1 parsed, 0 not. */
static int parse_its(const char *name, char *kind, uint64_t *n)
{
    unsigned long long a = 0, b = 0;
    char tail[8];
    int used = 0;

    if ((name[0] == 'c') && sscanf(name, "c-%llu-%llu.its%n", &a, &b, &used) == 2 &&
        name[used] == 0 && b < IDB_FILE_COMPACT_MAX) {
        *kind = 'c';
        *n = idb_file_compact(a, (uint32_t)b);
        return 1;
    }
    if (sscanf(name, "%c-%llu%7s", kind, &a, tail) == 3 && strcmp(tail, ".its") == 0 &&
        (*kind == 's' || *kind == 'b') && a < (1ull << 62)) {
        *n = a;
        return 1;
    }
    return 0;
}

static int seg_named(const idb_manifest *m, uint64_t n)
{
    for (int i = 0; i < m->nsegs; i++) {
        if (m->segs[i].number == n)
            return 1;
    }
    return 0;
}

static int blob_named(const idb_manifest *m, uint64_t n)
{
    for (int i = 0; i < m->nblobs; i++) {
        if (m->blobs[i].number == n)
            return 1;
    }
    return 0;
}

static int dict_named(const idb_manifest *m, const char *name)
{
    char hex[65];

    for (int i = 0; i < m->ndicts; i++) {
        for (int j = 0; j < 32; j++)
            snprintf(hex + 2 * j, 3, "%02x", m->dicts[i].sha256[j]);
        if (strncmp(name, hex, 64) == 0 && strcmp(name + 64, ".dict") == 0)
            return 1;
    }
    return 0;
}

static int leftover(const clean_arg *c, const char *name)
{
    const idb_manifest *m = c->m;
    uint64_t l0 = m->logs[0].number, n;
    char kind;

    if (strcmp(c->sub, "dict") == 0)
        return !dict_named(m, name);
    if (strcmp(c->sub, "log") == 0) {
        unsigned long long a;
        int used = 0;

        return sscanf(name, "%llu.log%n", &a, &used) == 1 && name[used] == 0 && a < l0;
    }
    if (!parse_its(name, &kind, &n))
        return 0;
    if (strcmp(c->sub, "seg") == 0)
        return kind == 'c' ? !seg_named(m, n) : kind == 's' && n < l0 && !seg_named(m, n);
    if (kind == 'c')
        return !blob_named(m, n);
    if (kind == 's')
        return n < l0 && !blob_named(m, IDB_FILE_SEALBLOB | n);
    return n < m->next_seq && !blob_named(m, n);
}

static int clean_cb(void *arg, const char *name)
{
    clean_arg *c = arg;
    char path[1024];

    if (leftover(c, name) &&
        snprintf(path, sizeof path, "%s/%s/%s", c->db->dir, c->sub, name) < (int)sizeof path &&
        c->db->io->unlink(c->db->io->ctx, path) == 0)
        c->deleted++;
    return 0;
}

uint64_t idb_cleanup_leftovers(idb *db)
{
    static const char *const subs[] = {"seg", "blob", "dict", "log"};
    idb_manifest m = {0};
    clean_arg c = {db, &m, NULL, 0};
    int rc = idb_refresh(db, 0);

    if (rc == 0) {
        pthread_mutex_lock(&db->rmu);
        rc = idb_manifest_copy(&m, &db->man);
        pthread_mutex_unlock(&db->rmu);
    }
    for (int i = 0; rc == 0 && m.nlogs > 0 && i < 4; i++) {
        char path[1024];

        c.sub = subs[i];
        if (snprintf(path, sizeof path, "%s/%s", db->dir, subs[i]) < (int)sizeof path)
            (void)db->io->list(db->io->ctx, path, clean_cb, &c); /* a missing dir: nothing */
    }
    idb_manifest_clear(&m);
    return c.deleted;
}
