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

/* ---- constraints (SQLite 3.54.0 build.c: sqlite3AddCheckConstraint, sqlite3CreateForeignKey) ---- */

/* A span's text with the surrounding white space trimmed (sqlite3DbSpanDup). */
static const char *span_text(idb_sql_arena *a, const char *sql, idb_sql_span sp)
{
    const char *z = sql + sp.off;
    size_t n = sp.len;

    while (n && (*z == ' ' || *z == '\t' || *z == '\n' || *z == '\f' || *z == '\r'))
        z++, n--;
    while (n && (z[n - 1] == ' ' || z[n - 1] == '\t' || z[n - 1] == '\n' || z[n - 1] == '\f' || z[n - 1] == '\r'))
        n--;
    return idb_sql_arena_strndup(a, z, n);
}

static int add_check(idb_sql_arena *a, idb_sql_tabinfo *out, int *cap, const idb_sql_expr *e, const char *name)
{
    if (out->nchecks == *cap) {
        int n = *cap ? *cap * 2 : 8;
        idb_sql_checkinfo *c = idb_sql_arena_alloc(a, sizeof *c * (size_t)n);
        if (!c)
            return IDB_ENOMEM;
        if (out->nchecks)
            memcpy(c, out->checks, sizeof *c * (size_t)out->nchecks);
        out->checks = c;
        *cap = n;
    }
    out->checks[out->nchecks++] = (idb_sql_checkinfo){e, name};
    return name ? 0 : IDB_ENOMEM;
}

static int add_fk(idb_sql_arena *a, idb_sql_tabinfo *out, int *cap, const idb_sql_fk *fk, const int *cols, int n)
{
    idb_sql_fkinfo *f;

    if (out->nfks == *cap) {
        int c = *cap ? *cap * 2 : 8;
        idb_sql_fkinfo *x = idb_sql_arena_alloc(a, sizeof *x * (size_t)c);
        if (!x)
            return IDB_ENOMEM;
        if (out->nfks)
            memcpy(x, out->fks, sizeof *x * (size_t)out->nfks);
        out->fks = x;
        *cap = c;
    }
    f = &out->fks[out->nfks++];
    memset(f, 0, sizeof *f);
    f->ncols = n;
    f->cols = idb_sql_arena_alloc(a, sizeof *f->cols * (size_t)n);
    f->parent = dup(a, fk->table.z);
    if (!f->cols || !f->parent)
        return IDB_ENOMEM;
    memcpy(f->cols, cols, sizeof *cols * (size_t)n);
    if (fk->has_columns) {
        f->pcols = idb_sql_arena_alloc(a, sizeof *f->pcols * (size_t)n);
        if (!f->pcols)
            return IDB_ENOMEM;
        for (int i = 0; i < n; i++) {
            f->pcols[i] = dup(a, i < fk->ncolumns ? fk->columns[i].z : "");
            if (!f->pcols[i])
                return IDB_ENOMEM;
        }
    }
    f->on_delete = fk->on_delete == IDB_SQL_FK_NO_ACTION ? IDB_SQL_FK_NONE : fk->on_delete;
    f->on_update = fk->on_update == IDB_SQL_FK_NO_ACTION ? IDB_SQL_FK_NONE : fk->on_update;
    return 0;
}

static int column_named(const idb_sql_create_table *ct, const char *name)
{
    for (int j = 0; j < ct->ncolumns; j++) {
        if (idb_sql_ieq(ct->columns[j].name.z, name))
            return j;
    }
    return -1;
}

/* The ON CONFLICT of the implicit index over storage columns cols[0..n) (the first constraint
 * that made it, or a later one with the same columns when the first had none). */
static void index_conflict(idb_sql_tabinfo *out, const int *cols, int n, int conflict)
{
    for (int x = 0; x < out->nidx; x++) {
        idb_sql_idxinfo *ix = &out->idx[x];
        int same = ix->unique && ix->ncols == n && !ix->explicit_sql;
        for (int i = 0; same && i < n; i++)
            same = ix->scols[i] == cols[i];
        if (same) {
            if (!ix->onerror)
                ix->onerror = conflict;
            return;
        }
    }
}

/* CHECK names, ON CONFLICT clauses, FOREIGN KEYs from the CREATE TABLE tree. */
static int constraints(idb_sql_arena *a, const char *sql, const idb_sql_create_table *ct, idb_sql_tabinfo *out)
{
    const char *cname = NULL; /* the last CONSTRAINT name (SQLite's pParse->constraintName) */
    int capc = 0, capf = 0, rc = 0;

    for (int j = 0; j < ct->ncolumns && !rc; j++) {
        const idb_sql_column *c = &ct->columns[j];
        cname = NULL; /* sqlite3AddColumn clears it */
        for (int k = 0; k < c->ncons && !rc; k++) {
            const idb_sql_col_constraint *cc = &c->cons[k];
            int one = j == out->ipk ? 0 : j + 1;
            switch (cc->kind) {
            case IDB_SQL_CC_NAME:
                cname = cc->name.z;
                break;
            case IDB_SQL_CC_NOT_NULL:
                out->cols[j].notnull_conf = cc->conflict;
                break;
            case IDB_SQL_CC_DEFAULT:
                out->cols[j].dflt_text = span_text(a, sql, cc->text);
                out->cols[j].dflt_name = cc->expr && cc->expr->kind == IDB_SQL_E_ID && cc->expr->nnames == 1 &&
                                         !(cc->text.off > 0 && sql[cc->text.off - 1] == '(') &&
                                         !idb_sql_ieq(cc->expr->names[0].z, "true") &&
                                         !idb_sql_ieq(cc->expr->names[0].z, "false");
                rc = out->cols[j].dflt_text ? 0 : IDB_ENOMEM;
                break;
            case IDB_SQL_CC_CHECK:
                rc = add_check(a, out, &capc, cc->expr, cname ? dup(a, cname) : span_text(a, sql, cc->text));
                break;
            case IDB_SQL_CC_PRIMARY_KEY:
                if (j == out->ipk)
                    out->keyconf = cc->conflict;
                else
                    index_conflict(out, &one, 1, cc->conflict);
                break;
            case IDB_SQL_CC_UNIQUE:
                index_conflict(out, &one, 1, cc->conflict);
                break;
            case IDB_SQL_CC_REFERENCES:
                rc = add_fk(a, out, &capf, &cc->fk, &j, 1);
                break;
            default:
                break;
            }
        }
    }
    for (int k = 0; k < ct->ncons && !rc; k++) {
        const idb_sql_table_constraint *tc = &ct->cons[k];
        int cols[IDB_KEY_MAXCOLS], n = 0;

        if (tc->comma_before && k > 0)
            cname = NULL; /* tconscomma */
        if (tc->kind == IDB_SQL_TC_NAME) {
            cname = tc->name.z;
        } else if (tc->kind == IDB_SQL_TC_CHECK) {
            rc = add_check(a, out, &capc, tc->expr, cname ? dup(a, cname) : span_text(a, sql, tc->text));
        } else if (tc->kind == IDB_SQL_TC_PRIMARY_KEY || tc->kind == IDB_SQL_TC_UNIQUE) {
            for (int i = 0; tc->columns && i < tc->columns->n && n < IDB_KEY_MAXCOLS; i++) {
                const idb_sql_expr *e = tc->columns->items[i].expr;
                while (e && e->kind == IDB_SQL_E_COLLATE)
                    e = e->left;
                int j = e && e->kind == IDB_SQL_E_ID ? column_named(ct, e->names[e->nnames - 1].z)
                        : e && e->kind == IDB_SQL_E_STRING ? column_named(ct, e->text) : -1;
                cols[n++] = j == out->ipk ? 0 : j + 1;
            }
            if (tc->kind == IDB_SQL_TC_PRIMARY_KEY && n == 1 && cols[0] == 0 && out->ipk >= 0)
                out->keyconf = tc->conflict;
            else
                index_conflict(out, cols, n, tc->conflict);
        } else if (tc->kind == IDB_SQL_TC_FOREIGN_KEY) {
            for (int i = 0; tc->columns && i < tc->columns->n && n < IDB_KEY_MAXCOLS; i++) {
                const char *nm = tc->columns->items[i].name.z;
                cols[n++] = nm ? column_named(ct, nm) : -1;
            }
            for (int i = 0; i < n; i++) {
                if (cols[i] < 0)
                    return IDB_ECORRUPT; /* CREATE TABLE refuses it (table.c) */
            }
            rc = add_fk(a, out, &capf, &tc->fk, cols, n);
        }
    }
    return rc;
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
            else if (cc->kind == IDB_SQL_CC_PRIMARY_KEY && cc->autoincrement)
                out->autoinc = 1;
        }
    }
    for (int k = 0; k < ct->ncons; k++) {
        if (ct->cons[k].kind == IDB_SQL_TC_PRIMARY_KEY && ct->cons[k].autoincrement)
            out->autoinc = 1;
    }
    for (int x = 0; x < st->nidx; x++) {
        const idb_sidx *s = &st->idx[x];
        idb_sql_idxinfo *ix = &out->idx[x];

        ix->name = dup(a, s->name);
        ix->unique = s->unique;
        ix->explicit_sql = s->sql != NULL;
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
    rc = constraints(a, out->parsed->sql, ct, out);
    if (rc)
        idb_sql_tabinfo_free(out);
    return rc;
}
