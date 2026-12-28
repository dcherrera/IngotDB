/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file tabinfo.c
 * @brief Implementation of tabinfo.h: a SQL table's columns, keys and indexes from its stored
 *        CREATE text and its v1 schema entry.
 *
 * @status Complete for Phase 14b.
 * @issues None
 * @todo None
 */
#include "sql/tabinfo.h"

#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "idb_key.h"
#include "sql/affinity.h"
#include "sql/fts_sql.h"
#include "sql/table.h"

int idb_sql_ieq(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
        if (!x)
            return 1;
    }
}

int idb_sql_tabinfo_column(const idb_sql_tabinfo *ti, const char *name)
{
    for (int j = 0; j < ti->ncols + (ti->fts ? 2 : 0); j++) {
        if (idb_sql_ieq(ti->cols[j].name, name))
            return j;
    }
    if (idb_sql_ieq(name, "rowid") || idb_sql_ieq(name, "oid") || idb_sql_ieq(name, "_rowid_"))
        return -1;
    return -2;
}

void idb_sql_tabinfo_free(idb_sql_tabinfo *ti)
{
    if (ti->parsed) {
        idb_sql_parsed_free(ti->parsed);
        free(ti->parsed);
    }
    ti->parsed = NULL;
}

static char *dup(idb_sql_arena *a, const char *s)
{
    return idb_sql_arena_strndup(a, s ? s : "", strlen(s ? s : ""));
}

static const idb_stable *find(const idb_schema *s, const char *name)
{
    for (int i = 0; i < s->ntables; i++) {
        if (idb_sql_ieq(s->tables[i].name, name))
            return &s->tables[i];
    }
    return NULL;
}

int idb_sql_tabinfo_load(idb_txn *t, idb_sql_arena *a, const char *name, idb_sql_tabinfo *out)
{
    idb_sql_parse_opts o = {.legacy_schema = 1};
    idb_sql_error e = {0};
    const idb_sql_create_table *ct;
    const idb_stable *st;
    int pk[IDB_KEY_MAXCOLS], npk = 0, rc;

    memset(out, 0, sizeof *out);
    out->ipk = -1;
    st = find(t->schema, name);
    if (!st)
        return IDB_ENOTFOUND;
    if (!(st->flags & IDB_TABLE_SQL) || !st->sql)
        return IDB_EARG;
    out->parsed = calloc(1, sizeof *out->parsed);
    if (!out->parsed)
        return IDB_ENOMEM;
    rc = idb_sql_parse(st->sql, -1, &o, out->parsed, &e);
    if (rc == IDB_SQL_OK && out->parsed->stmt && out->parsed->stmt->kind == IDB_SQL_STMT_CREATE_VTAB) {
        rc = idb_sql_fts_tabinfo(a, out->parsed, st->name, out);
        if (rc)
            idb_sql_tabinfo_free(out);
        return rc;
    }
    if (rc != IDB_SQL_OK || !out->parsed->stmt || out->parsed->stmt->kind != IDB_SQL_STMT_CREATE_TABLE) {
        idb_sql_tabinfo_free(out);
        return rc == IDB_SQL_NOMEM ? IDB_ENOMEM : IDB_ECORRUPT;
    }
    ct = &out->parsed->stmt->u.create_table;
    if (st->ncols != ct->ncolumns + 1) {
        idb_sql_tabinfo_free(out);
        return IDB_ECORRUPT;
    }
    rc = idb_sql_table_keys(t, st->name, &out->ipk, pk, &npk);
    if (rc) {
        idb_sql_tabinfo_free(out);
        return rc;
    }
    out->name = dup(a, st->name);
    out->ncols = ct->ncolumns;
    out->cols = idb_sql_arena_alloc(a, sizeof *out->cols * (size_t)(ct->ncolumns + 1));
    out->nidx = st->nidx;
    out->idx = idb_sql_arena_alloc(a, sizeof *out->idx * (size_t)(st->nidx + 1));
    if (!out->name || !out->cols || !out->idx) {
        idb_sql_tabinfo_free(out);
        return IDB_ENOMEM;
    }
    for (int j = 0; j < ct->ncolumns; j++) {
        const idb_sql_column *c = &ct->columns[j];
        idb_sql_colinfo *ci = &out->cols[j];

        ci->name = dup(a, c->name.z);
        ci->type = dup(a, c->type);
        ci->aff = idb_sql_column_affinity(c->type ? c->type : "");
        for (int k = 0; k < c->ncons; k++) {
            const idb_sql_col_constraint *cc = &c->cons[k];
            if (cc->kind == IDB_SQL_CC_NOT_NULL)
                ci->notnull = 1;
            else if (cc->kind == IDB_SQL_CC_DEFAULT)
                ci->dflt = cc->expr;
            else if (cc->kind == IDB_SQL_CC_CHECK)
                out->has_check = 1;
            else if (cc->kind == IDB_SQL_CC_PRIMARY_KEY && cc->autoincrement)
                out->autoinc = 1;
        }
    }
    for (int k = 0; k < ct->ncons; k++) {
        if (ct->cons[k].kind == IDB_SQL_TC_CHECK)
            out->has_check = 1;
        else if (ct->cons[k].kind == IDB_SQL_TC_PRIMARY_KEY && ct->cons[k].autoincrement)
            out->autoinc = 1;
    }
    for (int x = 0; x < st->nidx; x++) {
        const idb_sidx *s = &st->idx[x];
        idb_sql_idxinfo *ix = &out->idx[x];

        ix->name = dup(a, s->name);
        ix->unique = s->unique;
        ix->ncols = s->ncols;
        ix->scols = idb_sql_arena_alloc(a, sizeof *ix->scols * (size_t)(s->ncols + 1));
        if (!ix->name || !ix->scols) {
            idb_sql_tabinfo_free(out);
            return IDB_ENOMEM;
        }
        memcpy(ix->scols, s->cols, sizeof *ix->scols * (size_t)s->ncols);
    }
    if (npk) { /* the PRIMARY KEY's implicit index: the first unique one over exactly its columns */
        for (int x = 0; x < out->nidx; x++) {
            idb_sql_idxinfo *ix = &out->idx[x];
            int same = ix->unique && !st->idx[x].sql && ix->ncols == npk;
            for (int i = 0; same && i < npk; i++)
                same = ix->scols[i] == (pk[i] == out->ipk ? 0 : pk[i] + 1);
            if (same) {
                ix->primary = 1;
                break;
            }
        }
    }
    return 0;
}
