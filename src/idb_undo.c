/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_undo.c
 * @brief Implementation of a write transaction's undo log (spec v2 §23.6): every overlay change,
 *        id counter change and schema change it makes, so savepoints (idb_savepoint,
 *        idb_savepoint_rollback, idb_savepoint_release) and each row call's own implicit
 *        savepoint can take changes back; and the overlay cap.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * The log records only while something could roll back to it: an open savepoint, or a row call
 * in progress (its implicit mark; a call that fails takes back everything it did, so a failed
 * call changes nothing). With no savepoint open the log is emptied after each call: a whole
 * transaction's rollback drops the overlay instead.
 *
 * Schemas: every schema a transaction installs (idb_txn_schema_set) stays owned by the
 * transaction until it ends, also after a rollback took it back, so table pointers handed out
 * from it never dangle while the transaction lives.
 */
#include "idb_internal.h"

#include <stdlib.h>
#include <string.h>

size_t idb_overlay_cap = IDB_OVERLAY_CAP;

enum { UNDO_MEM = 1, UNDO_COUNTER, UNDO_SCHEMA };

struct idb_undo_ent {
    int kind;
    idb_mem_undo_rec mem;       /* UNDO_MEM */
    uint64_t table_id;          /* UNDO_COUNTER: the counter, whether it was set, its value */
    int existed;
    int64_t last;
    idb_schema *schema;         /* UNDO_SCHEMA: the schema installed before (NULL = none) */
};

static int logging(const idb_txn *t)
{
    return t->undo.nmarks > 0 || t->undo.calls > 0;
}

/* A new entry at the log's end (not counted until the caller fills it), or NULL. */
static idb_undo_ent *push(idb_txn *t)
{
    idb_undo *u = &t->undo;

    if (u->n == u->cap) {
        size_t cap = u->cap ? u->cap * 2 : 64;
        idb_undo_ent *v = realloc(u->v, cap * sizeof(*v));

        if (!v)
            return NULL;
        u->v = v;
        u->cap = cap;
    }
    memset(&u->v[u->n], 0, sizeof(u->v[0]));
    return &u->v[u->n];
}

static void counter_remove(idb_counters *c, uint64_t table_id)
{
    for (int i = 0; i < c->n; i++) {
        if (c->v[i].table_id == table_id) {
            memmove(&c->v[i], &c->v[i + 1], (size_t)(c->n - i - 1) * sizeof(c->v[0]));
            c->n--;
            return;
        }
    }
}

/* Take back the log's entries above length n, newest first. */
static void undo_to(idb_txn *t, size_t n)
{
    idb_undo *u = &t->undo;

    while (u->n > n) {
        idb_undo_ent *e = &u->v[--u->n];

        switch (e->kind) {
        case UNDO_MEM:
            idb_mem_undo(t->overlay, &e->mem);
            break;
        case UNDO_COUNTER:
            if (e->existed)
                idb_counter_set(&t->counters, e->table_id, e->last); /* present: cannot fail */
            else
                counter_remove(&t->counters, e->table_id);
            break;
        case UNDO_SCHEMA:
            t->new_schema = e->schema;
            t->schema = e->schema ? e->schema : t->snap_schema;
            break;
        }
    }
}

void idb_undo_free(idb_txn *t)
{
    idb_undo *u = &t->undo;

    free(u->v);
    free(u->marks);
    for (int i = 0; i < u->nschemas; i++)
        idb_schema_free(u->schemas[i]);
    free(u->schemas);
    memset(u, 0, sizeof(*u));
    t->new_schema = NULL; /* one of u->schemas */
}

/* ---- the changes the log records ---- */

int idb_overlay_add(idb_txn *t, const uint8_t *key, size_t klen, int kind, const void *val,
                    size_t vlen)
{
    idb_undo_ent *e = NULL;
    int rc;

    if (idb_mem_bytes(t->overlay) + klen + vlen + 256 > idb_overlay_cap)
        return IDB_ENOMEM; /* spec §23.6: the overlay is capped */
    if (logging(t)) {
        e = push(t);
        if (!e)
            return IDB_ENOMEM;
        e->kind = UNDO_MEM;
    }
    rc = idb_mem_add_undo(t->overlay, key, klen, t->snap + 1, kind, val, vlen,
                          e ? &e->mem : NULL);
    if (rc == 0 && e)
        t->undo.n++;
    return rc;
}

int idb_txn_counter_set(idb_txn *t, uint64_t table_id, int64_t last)
{
    int64_t *p = idb_counter_find(&t->counters, table_id);
    idb_undo_ent *e = NULL;
    int rc;

    if (logging(t)) {
        e = push(t);
        if (!e)
            return IDB_ENOMEM;
        *e = (idb_undo_ent){.kind = UNDO_COUNTER, .table_id = table_id, .existed = p != NULL,
                            .last = p ? *p : 0};
    }
    rc = idb_counter_set(&t->counters, table_id, last);
    if (rc == 0 && e)
        t->undo.n++;
    return rc;
}

int idb_txn_counter_restore(idb_txn *t, uint64_t table_id, int existed, int64_t last)
{
    int64_t *p = idb_counter_find(&t->counters, table_id);
    idb_undo_ent *e = NULL;

    if (existed)
        return idb_txn_counter_set(t, table_id, last);
    if (!p)
        return 0;
    if (logging(t)) {
        e = push(t);
        if (!e)
            return IDB_ENOMEM;
        *e = (idb_undo_ent){.kind = UNDO_COUNTER, .table_id = table_id, .existed = 1, .last = *p};
        t->undo.n++;
    }
    counter_remove(&t->counters, table_id);
    return 0;
}

int idb_txn_schema_edit(idb_txn *t, idb_schema **edit)
{
    idb_undo *u = &t->undo;

    *edit = NULL;
    if (u->nschemas == u->capschemas) {
        int cap = u->capschemas ? u->capschemas * 2 : 4;
        idb_schema **v = realloc(u->schemas, (size_t)cap * sizeof(*v));

        if (!v)
            return IDB_ENOMEM;
        u->schemas = v;
        u->capschemas = cap;
    }
    *edit = idb_schema_clone(t->schema);
    return *edit ? 0 : IDB_ENOMEM;
}

int idb_txn_schema_set(idb_txn *t, idb_schema *edit)
{
    idb_undo *u = &t->undo;
    idb_undo_ent *e = NULL;

    if (logging(t)) {
        e = push(t);
        if (!e) {
            idb_schema_free(edit);
            return IDB_ENOMEM;
        }
        *e = (idb_undo_ent){.kind = UNDO_SCHEMA, .schema = t->new_schema};
        u->n++;
    }
    u->schemas[u->nschemas++] = edit; /* room made by idb_txn_schema_edit */
    edit->gen = t->snap_schema->gen + 1; /* one schema frame per transaction */
    t->new_schema = edit;
    t->schema = edit;
    return 0;
}

/* ---- each row call's implicit savepoint ---- */

size_t idb_undo_call_begin(idb_txn *t)
{
    t->undo.calls++;
    return t->undo.n;
}

int idb_undo_call_end(idb_txn *t, size_t mark, int rc)
{
    idb_undo *u = &t->undo;

    if (rc < 0)
        undo_to(t, mark);
    u->calls--;
    if (!logging(t))
        u->n = 0; /* nothing can roll back to these entries any more */
    return rc;
}

/* ---- savepoints (public) ---- */

int idb_savepoint(idb_txn *t, int *sp)
{
    idb_undo *u;

    if (sp)
        *sp = 0;
    if (!t || !sp)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    u = &t->undo;
    if (u->nmarks == u->capmarks) {
        int cap = u->capmarks ? u->capmarks * 2 : 8;
        size_t *v = realloc(u->marks, (size_t)cap * sizeof(*v));

        if (!v)
            return IDB_ENOMEM;
        u->marks = v;
        u->capmarks = cap;
    }
    u->marks[u->nmarks++] = u->n;
    *sp = u->nmarks;
    return 0;
}

int idb_savepoint_rollback(idb_txn *t, int sp)
{
    if (!t || t->mode != IDB_WRITE || sp < 1 || sp > t->undo.nmarks)
        return IDB_EARG;
    undo_to(t, t->undo.marks[sp - 1]);
    t->undo.nmarks = sp; /* sp stays open; the ones inside it are gone */
    return 0;
}

int idb_savepoint_release(idb_txn *t, int sp)
{
    if (!t || t->mode != IDB_WRITE || sp < 1 || sp > t->undo.nmarks)
        return IDB_EARG;
    t->undo.nmarks = sp - 1;
    if (!logging(t))
        t->undo.n = 0;
    return 0;
}
