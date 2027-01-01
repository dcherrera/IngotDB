/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_kill_work.h
 * @brief The kill -9 suite's workload (spec §14.2 suite 2): transaction n's operations come
 *        from (seed, n) alone, so the child that runs them and the parent's in-memory model
 *        that checks them agree without talking. Plus the model itself.
 *
 * @status Used by test_idb_kill.
 * @issues None
 * @todo None
 *
 * Tables: r (k INT key, v INT, s TEXT, b BLOB; values above 2 KiB go to blob extents),
 * m (k INT key, n INT: row 0 holds the last committed transaction number) and ids (id INT
 * IDB_KEY_AUTO, n INT: one row per idb_next_id call, holding the transaction that made it).
 * Transaction n: 1-6 operations on r (put, update v, append to s, delete) or next_id, then
 * m[0] = n. Before some transactions a junk transaction runs the same kinds of operations and
 * rolls back. Text and blob bytes are a function of (h, len), so a value is two numbers.
 */
#ifndef IDB_TEST_KILL_WORK_H
#define IDB_TEST_KILL_WORK_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ingotdb.h"
#include "test_rng.h"

#define KW_NKEYS 48
#define KW_MAX_OPS 6
#define KW_INLINE_MAX 2048 /* r's blob_inline_max: bigger text and blobs go to extents */

enum { KW_PUT, KW_UPDATE, KW_APPEND, KW_DELETE, KW_NEXT_ID };

typedef struct {
    int kind;
    int k;
    int64_t v;
    uint64_t sh, bh;  /* byte patterns of s and b */
    uint32_t sl, bl;  /* their lengths: put s = NULL when sl = 0, b = NULL when bl = 0;
                         append adds sl bytes of sh */
} kw_op;

typedef struct {
    int nops;
    kw_op ops[KW_MAX_OPS];
} kw_txn;

static const idb_col_def KW_R[] = {{.name = "k", .type = IDB_INT}, {.name = "v", .type = IDB_INT},
                                   {.name = "s", .type = IDB_TEXT}, {.name = "b", .type = IDB_BLOB}};
static const idb_col_def KW_M[] = {{.name = "k", .type = IDB_INT}, {.name = "n", .type = IDB_INT}};
static const idb_col_def KW_IDS[] = {{.name = "id", .type = IDB_INT}, {.name = "n", .type = IDB_INT}};

static inline uint8_t kw_byte(uint64_t h, size_t i, int text)
{
    uint64_t z = (h ^ (uint64_t)(i / 8)) * UINT64_C(0x9E3779B97F4A7C15);
    uint8_t b;

    z ^= z >> 29;
    b = (uint8_t)(z >> (8 * (i % 8)));
    return text ? (uint8_t)('a' + b % 26) : b;
}

static inline void kw_fill(uint8_t *p, uint64_t h, size_t len, int text)
{
    for (size_t i = 0; i < len; i++)
        p[i] = kw_byte(h, i, text);
}

/* Operations of transaction n (junk = the rolled-back one that may run before it). */
static inline void kw_gen(uint64_t seed, uint64_t n, int junk, kw_txn *t)
{
    test_rng r;

    r.s = seed * UINT64_C(0x100000001B3) ^ n * UINT64_C(0xD6E8FEB86659FD93) ^ (uint64_t)junk;
    t->nops = 1 + (int)rng_below(&r, KW_MAX_OPS);
    for (int i = 0; i < t->nops; i++) {
        kw_op *o = &t->ops[i];
        uint64_t p = rng_below(&r, 100);

        memset(o, 0, sizeof *o);
        o->k = (int)rng_below(&r, KW_NKEYS);
        o->kind = p < 35 ? KW_PUT : p < 55 ? KW_UPDATE : p < 80 ? KW_APPEND : p < 90 ? KW_DELETE
                                                                              : KW_NEXT_ID;
        o->v = (int64_t)(rng_next(&r) >> 1);
        o->sh = rng_next(&r);
        o->bh = rng_next(&r);
        if (o->kind == KW_PUT) {
            o->sl = rng_below(&r, 5) ? (uint32_t)rng_below(&r, 400) : 0;
            o->bl = rng_below(&r, 5) == 0 ? 3000 + (uint32_t)rng_below(&r, 14000) : 0;
        } else if (o->kind == KW_APPEND) {
            o->sl = 1 + (uint32_t)rng_below(&r, 600);
        }
    }
}

/* Does a junk transaction run before transaction n? */
static inline int kw_has_junk(uint64_t seed, uint64_t n)
{
    test_rng r;

    r.s = seed ^ n * UINT64_C(0xA0761D6478BD642F);

    return rng_below(&r, 8) == 0;
}

/* ---- running a transaction's operations (the child) ---- */

#define KW_I(x) ((idb_val){.type = IDB_INT, .i = (x)})

/* Apply t's operations and m[0] = n in the open write transaction w. bytes: scratch for the
 * largest value. @return 0 or the first real error (ENOTFOUND of update/append is no error) */
static inline int kw_run(idb_txn *w, const kw_txn *t, uint64_t n, uint8_t *sbuf, uint8_t *bbuf)
{
    int rc = 0;

    for (int i = 0; i < t->nops && rc == 0; i++) {
        const kw_op *o = &t->ops[i];
        idb_val key = KW_I(o->k);

        switch (o->kind) {
        case KW_PUT: {
            idb_val row[4] = {key, KW_I(o->v), {.type = IDB_NULL}, {.type = IDB_NULL}};

            if (o->sl) {
                kw_fill(sbuf, o->sh, o->sl, 1);
                row[2] = (idb_val){.type = IDB_TEXT, .p = sbuf, .len = o->sl};
            }
            if (o->bl) {
                kw_fill(bbuf, o->bh, o->bl, 0);
                row[3] = (idb_val){.type = IDB_BLOB, .p = bbuf, .len = o->bl};
            }
            rc = idb_put(w, "r", row, 4);
            break;
        }
        case KW_UPDATE: {
            int col = 1;
            idb_val v = KW_I(o->v);

            rc = idb_update(w, "r", &key, &col, &v, 1);
            rc = rc == IDB_ENOTFOUND ? 0 : rc;
            break;
        }
        case KW_APPEND:
            kw_fill(sbuf, o->sh, o->sl, 1);
            rc = idb_append(w, "r", &key, 2, sbuf, o->sl);
            rc = rc == IDB_ENOTFOUND ? 0 : rc;
            break;
        case KW_DELETE:
            rc = idb_delete(w, "r", &key);
            rc = rc < 0 ? rc : 0;
            break;
        default: {
            int64_t id;
            idb_val row[2];

            rc = idb_next_id(w, "ids", &id);
            if (rc == 0) {
                row[0] = KW_I(id);
                row[1] = KW_I((int64_t)n);
                rc = idb_put_new(w, "ids", row, 2);
            }
            break;
        }
        }
    }
    if (rc == 0) {
        idb_val row[2] = {KW_I(0), KW_I((int64_t)n)};

        rc = idb_put(w, "m", row, 2);
    }
    return rc;
}

/* ---- the model (the parent) ---- */

typedef struct {
    int present;
    int64_t v;
    uint8_t *s;      /* NULL with snull */
    size_t slen, scap;
    int snull;
    uint64_t bh;
    uint32_t bl;     /* 0 = NULL */
} kw_row;

typedef struct {
    kw_row r[KW_NKEYS];
    uint64_t n;      /* transactions applied: the store should be at exactly this one */
    uint64_t *ids;   /* per idb_next_id call, in order: its transaction */
    size_t nids, capids;
    int oom;
} kw_model;

static inline void kw_model_init(kw_model *m)
{
    memset(m, 0, sizeof *m);
    for (int i = 0; i < KW_NKEYS; i++)
        m->r[i].snull = 1;
}

static inline void kw_model_free(kw_model *m)
{
    for (int i = 0; i < KW_NKEYS; i++)
        free(m->r[i].s);
    free(m->ids);
    memset(m, 0, sizeof *m);
}

static inline void kw_s_add(kw_model *m, kw_row *row, uint64_t h, uint32_t len)
{
    if (row->slen + len > row->scap) {
        size_t cap = (row->slen + len) * 2;
        uint8_t *p = realloc(row->s, cap);

        if (!p) {
            m->oom = 1;
            return;
        }
        row->s = p;
        row->scap = cap;
    }
    kw_fill(row->s + row->slen, h, len, 1);
    row->slen += len;
    row->snull = 0;
}

/* Apply transaction n (= m->n + 1) to the model. */
static inline void kw_model_apply(kw_model *m, uint64_t seed)
{
    kw_txn t;
    uint64_t n = m->n + 1;

    kw_gen(seed, n, 0, &t);
    for (int i = 0; i < t.nops; i++) {
        const kw_op *o = &t.ops[i];
        kw_row *row = &m->r[o->k];

        switch (o->kind) {
        case KW_PUT:
            row->present = 1;
            row->v = o->v;
            row->slen = 0;
            row->snull = 1;
            if (o->sl)
                kw_s_add(m, row, o->sh, o->sl);
            row->bh = o->bh;
            row->bl = o->bl;
            break;
        case KW_UPDATE:
            if (row->present)
                row->v = o->v;
            break;
        case KW_APPEND:
            if (row->present)
                kw_s_add(m, row, o->sh, o->sl);
            break;
        case KW_DELETE:
            row->present = 0;
            break;
        default:
            if (m->nids == m->capids) {
                size_t cap = m->capids ? m->capids * 2 : 1024;
                uint64_t *p = realloc(m->ids, cap * sizeof *p);

                if (!p) {
                    m->oom = 1;
                    break;
                }
                m->ids = p;
                m->capids = cap;
            }
            m->ids[m->nids++] = n;
            break;
        }
    }
    m->n = n;
}

#endif /* IDB_TEST_KILL_WORK_H */
