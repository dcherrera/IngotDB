/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_schema.c
 * @brief Implementation of the schema: table and column validation, clone/free, and the schema
 *        record encode/decode.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_schema.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "idb_key.h"
#include "idb_row.h"

#define SCHEMA_FORMAT 1u      /* no objects: stores without triggers stay byte-identical */
#define SCHEMA_FORMAT_OBJS 2u /* with triggers (docs/format.md) */
#define SCHEMA_FORMAT_UVER 3u /* with a user_version (objects may be none) */

static atomic_ullong stamp_next;

static uint64_t new_stamp(void)
{
    return (uint64_t)atomic_fetch_add(&stamp_next, 1) + 1;
}

idb_schema *idb_schema_new(void)
{
    idb_schema *s = calloc(1, sizeof(*s));

    if (s) {
        s->next_obj_id = 1;
        s->stamp = new_stamp();
    }
    return s;
}

static void free_table(idb_stable *t)
{
    for (int c = 0; c < t->ncols; c++) {
        free(t->cols[c].name);
        if (t->cols[c].dflt.type == IDB_TEXT || t->cols[c].dflt.type == IDB_BLOB)
            free((void *)t->cols[c].dflt.p);
    }
    for (int i = 0; i < t->nidx; i++) {
        free(t->idx[i].name);
        free(t->idx[i].cols);
        free(t->idx[i].sql);
    }
    free(t->cols);
    free(t->idx);
    free(t->name);
    free(t->sql);
    memset(t, 0, sizeof(*t));
}

static void free_obj(idb_sobj *o)
{
    free(o->name);
    free(o->tbl);
    free(o->sql);
    memset(o, 0, sizeof(*o));
}

void idb_schema_free(idb_schema *s)
{
    while (s) {
        idb_schema *older = s->older;

        for (int i = 0; i < s->ntables; i++)
            free_table(&s->tables[i]);
        free(s->tables);
        for (int i = 0; i < s->nobjs; i++)
            free_obj(&s->objs[i]);
        free(s->objs);
        free(s);
        s = older;
    }
}

static char *dup_name(const char *p, size_t n)
{
    char *d = malloc(n + 1);

    if (d) {
        memcpy(d, p, n);
        d[n] = '\0';
    }
    return d;
}

/* Copy a default value, owning text/blob bytes. */
static int dup_val(idb_val *dst, const idb_val *src)
{
    *dst = *src;
    if (src->type != IDB_TEXT && src->type != IDB_BLOB)
        return 0;
    dst->p = dup_name(src->len ? src->p : "", src->len);
    return dst->p ? 0 : IDB_ENOMEM;
}

static int copy_table(idb_stable *d, const idb_stable *t)
{
    memset(d, 0, sizeof(*d));
    *d = *t;
    d->name = NULL;
    d->sql = NULL;
    d->cols = calloc((size_t)t->ncols, sizeof(*d->cols));
    d->idx = t->nidx ? calloc((size_t)t->nidx, sizeof(*d->idx)) : NULL;
    d->ncols = 0;
    d->nidx = 0;
    if (!d->cols || (t->nidx && !d->idx))
        return IDB_ENOMEM;
    d->name = dup_name(t->name, strlen(t->name));
    if (t->sql && !(d->sql = dup_name(t->sql, strlen(t->sql))))
        return IDB_ENOMEM;
    for (int c = 0; c < t->ncols; c++, d->ncols++) {
        d->cols[c] = t->cols[c];
        d->cols[c].name = dup_name(t->cols[c].name, strlen(t->cols[c].name));
        if (!d->cols[c].name || dup_val(&d->cols[c].dflt, &t->cols[c].dflt) != 0) {
            d->cols[c].dflt.type = IDB_NULL;
            d->ncols++;
            return IDB_ENOMEM;
        }
    }
    for (int i = 0; i < t->nidx; i++, d->nidx++) {
        d->idx[i] = t->idx[i];
        d->idx[i].name = dup_name(t->idx[i].name, strlen(t->idx[i].name));
        d->idx[i].cols = malloc((size_t)t->idx[i].ncols * sizeof(int));
        d->idx[i].sql = t->idx[i].sql ? dup_name(t->idx[i].sql, strlen(t->idx[i].sql)) : NULL;
        if (!d->idx[i].name || !d->idx[i].cols || (t->idx[i].sql && !d->idx[i].sql)) {
            d->nidx++;
            return IDB_ENOMEM;
        }
        memcpy(d->idx[i].cols, t->idx[i].cols, (size_t)t->idx[i].ncols * sizeof(int));
    }
    return d->name ? 0 : IDB_ENOMEM;
}

idb_schema *idb_schema_clone(const idb_schema *s)
{
    idb_schema *d = calloc(1, sizeof(*d));

    if (!d)
        return NULL;
    d->gen = s->gen;
    d->next_obj_id = s->next_obj_id;
    d->user_version = s->user_version;
    d->stamp = new_stamp();
    if (s->ntables) {
        d->tables = calloc((size_t)s->ntables, sizeof(*d->tables));
        if (!d->tables)
            goto fail;
    }
    for (int i = 0; i < s->ntables; i++) {
        d->ntables++;
        if (copy_table(&d->tables[i], &s->tables[i]) != 0)
            goto fail;
    }
    if (s->nobjs && !(d->objs = calloc((size_t)s->nobjs, sizeof(*d->objs))))
        goto fail;
    for (int i = 0; i < s->nobjs; i++) {
        const idb_sobj *o = &s->objs[i];
        idb_sobj *c = &d->objs[d->nobjs++];

        c->id = o->id;
        c->type = o->type;
        c->name = dup_name(o->name, strlen(o->name));
        c->tbl = dup_name(o->tbl, strlen(o->tbl));
        c->sql = dup_name(o->sql, strlen(o->sql));
        if (!c->name || !c->tbl || !c->sql)
            goto fail;
    }
    return d;
fail:
    idb_schema_free(d);
    return NULL;
}

const idb_stable *idb_schema_table(const idb_schema *s, const char *name)
{
    for (int i = 0; name && i < s->ntables; i++) {
        if (strcmp(s->tables[i].name, name) == 0)
            return &s->tables[i];
    }
    return NULL;
}

const idb_stable *idb_schema_table_by_id(const idb_schema *s, uint64_t id)
{
    for (int i = 0; i < s->ntables; i++) {
        if (s->tables[i].id == id)
            return &s->tables[i];
    }
    return NULL;
}

const idb_stable *idb_schema_owner(const idb_schema *s, uint64_t id, const idb_sidx **ix)
{
    if (ix)
        *ix = NULL;
    for (int i = 0; i < s->ntables; i++) {
        const idb_stable *t = &s->tables[i];

        if (t->id == id)
            return t;
        for (int x = 0; x < t->nidx; x++) {
            if (t->idx[x].id == id) {
                if (ix)
                    *ix = &t->idx[x];
                return t;
            }
        }
    }
    return NULL;
}

int idb_stable_ncols_at(const idb_stable *t, uint32_t v)
{
    int n = 0;

    while (n < t->ncols && t->cols[n].added <= v)
        n++;
    return n;
}

static int valid_name(const char *name)
{
    size_t n = name ? strlen(name) : 0;

    return n > 0 && n <= IDB_MAX_NAME;
}

/* A column definition on its own: name, type (dyn: 0 = any is allowed), flags, default. */
static int check_col(const idb_col_def *c, int dyn)
{
    if (!valid_name(c->name))
        return IDB_ESCHEMA;
    if (c->type < (dyn ? 0 : IDB_INT) || c->type > IDB_BLOB)
        return IDB_ESCHEMA;
    if (c->flags & ~(uint32_t)IDB_COL_FLAGS)
        return IDB_ESCHEMA;
    if ((c->flags & IDB_COL_SHUFFLE_MASK) &&
        ((c->type != IDB_TEXT && c->type != IDB_BLOB) ||
         (c->flags & IDB_COL_SHUFFLE_MASK) == IDB_COL_SHUFFLE_MASK))
        return IDB_ESCHEMA; /* one shuffle, on a text or blob column */
    if (c->dflt.type != IDB_NULL && c->type != 0 && c->dflt.type != c->type)
        return IDB_ETYPE;
    if (c->dflt.type < IDB_NULL || c->dflt.type > IDB_BLOB)
        return IDB_EARG;
    if ((c->dflt.type == IDB_TEXT || c->dflt.type == IDB_BLOB) && c->dflt.len && !c->dflt.p)
        return IDB_EARG;
    return 0;
}

static int check_table_def(const idb_table_def *def)
{
    int sql = (def->flags & IDB_TABLE_SQL) != 0, rc;

    if (!def->cols || def->reserved[0] || def->reserved[1] || def->reserved[2] ||
        def->reserved[3])
        return IDB_EARG;
    if (!valid_name(def->name) || def->flags & ~(uint32_t)(IDB_KEY_AUTO | IDB_TABLE_SQL))
        return IDB_ESCHEMA;
    if (sql && (def->nkey != 1 || def->cols[0].type != IDB_INT ||
                !(def->cols[0].flags & IDB_COL_NOT_NULL)))
        return IDB_ESCHEMA; /* the rowid */
    if (def->ncols < 1 || def->ncols > IDB_MAX_COLS || def->nkey < 1 ||
        def->nkey > def->ncols || def->nkey > IDB_KEY_MAXCOLS)
        return IDB_ESCHEMA;
    if ((def->flags & IDB_KEY_AUTO) && (def->nkey != 1 || def->cols[0].type != IDB_INT))
        return IDB_ESCHEMA;
    for (int c = 0; c < def->ncols; c++) {
        rc = check_col(&def->cols[c], sql && c >= def->nkey);
        if (rc)
            return rc;
        for (int o = 0; o < c && !sql; o++) {
            if (strcmp(def->cols[o].name, def->cols[c].name) == 0)
                return IDB_ESCHEMA;
        }
    }
    return 0;
}

int idb_schema_add_table(idb_schema *s, const idb_table_def *def)
{
    idb_stable *tables, *t;
    int rc = check_table_def(def);

    if (rc)
        return rc;
    if (idb_schema_table(s, def->name))
        return IDB_EEXIST;
    tables = realloc(s->tables, (size_t)(s->ntables + 1) * sizeof(*tables));
    if (!tables)
        return IDB_ENOMEM;
    s->tables = tables;
    t = &tables[s->ntables];
    memset(t, 0, sizeof(*t));
    t->cols = calloc((size_t)def->ncols, sizeof(*t->cols));
    t->name = dup_name(def->name, strlen(def->name));
    s->ntables++; /* counted now so a failure below is freed with the schema */
    if (!t->cols || !t->name)
        return IDB_ENOMEM;
    for (int c = 0; c < def->ncols; c++, t->ncols++) {
        t->cols[c].name = dup_name(def->cols[c].name, strlen(def->cols[c].name));
        t->cols[c].type = def->cols[c].type;
        t->cols[c].flags = def->cols[c].flags;
        t->cols[c].added = 1;
        if (!t->cols[c].name || dup_val(&t->cols[c].dflt, &def->cols[c].dflt) != 0) {
            t->cols[c].dflt.type = IDB_NULL;
            t->ncols++;
            return IDB_ENOMEM;
        }
    }
    t->id = s->next_obj_id++;
    t->flags = def->flags;
    t->nkey = def->nkey;
    t->version = 1;
    t->blob_inline_max = def->blob_inline_max;
    s->gen++;
    return 0;
}

int idb_schema_add_column(idb_schema *s, const char *table, const idb_col_def *col)
{
    idb_stable *t = (idb_stable *)idb_schema_table(s, table);
    idb_scol *cols;
    int rc;

    if (!t)
        return IDB_ENOTFOUND;
    rc = check_col(col, (t->flags & IDB_TABLE_SQL) != 0);
    if (rc)
        return rc;
    if ((col->flags & IDB_COL_NOT_NULL) && col->dflt.type == IDB_NULL)
        return IDB_ESCHEMA; /* old rows would read NULL */
    if (t->ncols >= IDB_MAX_COLS)
        return IDB_ESCHEMA;
    for (int c = 0; c < t->ncols && !(t->flags & IDB_TABLE_SQL); c++) {
        if (strcmp(t->cols[c].name, col->name) == 0)
            return IDB_ESCHEMA;
    }
    cols = realloc(t->cols, (size_t)(t->ncols + 1) * sizeof(*cols));
    if (!cols)
        return IDB_ENOMEM;
    t->cols = cols;
    memset(&cols[t->ncols], 0, sizeof(cols[0]));
    cols[t->ncols].name = dup_name(col->name, strlen(col->name));
    if (!cols[t->ncols].name || dup_val(&cols[t->ncols].dflt, &col->dflt) != 0) {
        free(cols[t->ncols].name);
        return IDB_ENOMEM;
    }
    cols[t->ncols].type = col->type;
    cols[t->ncols].flags = col->flags;
    cols[t->ncols].added = t->version + 1;
    t->ncols++;
    t->version++;
    s->gen++;
    return 0;
}

int idb_schema_add_index(idb_schema *s, const char *table, const char *name,
                         const char *const *cols, int ncols, int unique)
{
    const idb_stable *t = idb_schema_table(s, table);
    int pos[IDB_KEY_MAXCOLS];

    if (!t)
        return IDB_ENOTFOUND;
    if (!cols || ncols < 1 || ncols > IDB_KEY_MAXCOLS - t->nkey)
        return IDB_ESCHEMA;
    for (int c = 0; c < ncols; c++) {
        pos[c] = -1;
        for (int k = 0; cols[c] && k < t->ncols && pos[c] < 0; k++) {
            if (strcmp(t->cols[k].name, cols[c]) == 0)
                pos[c] = k;
        }
        if (pos[c] < 0)
            return valid_name(name) ? IDB_ENOTFOUND : IDB_ESCHEMA;
    }
    return idb_schema_add_index_cols(s, table, name, pos, ncols, unique);
}

int idb_schema_add_index_cols(idb_schema *s, const char *table, const char *name,
                              const int *cols, int ncols, int unique)
{
    idb_stable *t = (idb_stable *)idb_schema_table(s, table);
    idb_sidx *idx, *ix;

    if (!t)
        return IDB_ENOTFOUND;
    if (!valid_name(name) || !cols || ncols < 1 || ncols > IDB_KEY_MAXCOLS - t->nkey ||
        (unique != 0 && unique != 1))
        return IDB_ESCHEMA;
    for (int i = 0; i < s->ntables; i++) {
        for (int x = 0; x < s->tables[i].nidx; x++) {
            if (strcmp(s->tables[i].idx[x].name, name) == 0)
                return IDB_EEXIST;
        }
    }
    idx = realloc(t->idx, (size_t)(t->nidx + 1) * sizeof(*idx));
    if (!idx)
        return IDB_ENOMEM;
    t->idx = idx;
    ix = &idx[t->nidx];
    memset(ix, 0, sizeof(*ix));
    ix->cols = malloc((size_t)ncols * sizeof(int));
    ix->name = dup_name(name, strlen(name));
    if (!ix->cols || !ix->name) {
        free(ix->cols);
        free(ix->name);
        return IDB_ENOMEM;
    }
    for (int c = 0; c < ncols; c++) {
        int found = cols[c] >= 0 && cols[c] < t->ncols ? cols[c] : -1;

        for (int o = 0; o < c && found >= 0; o++) {
            if (ix->cols[o] == found)
                found = -2; /* the same column twice */
        }
        if (found < 0) {
            free(ix->cols);
            free(ix->name);
            return found == -1 ? IDB_ENOTFOUND : IDB_ESCHEMA;
        }
        ix->cols[c] = found;
    }
    ix->ncols = ncols;
    ix->unique = unique;
    ix->id = s->next_obj_id++;
    t->nidx++;
    s->gen++;
    return 0;
}

int idb_schema_set_sql(idb_schema *s, const char *table, const char *index, const char *sql,
                       size_t n)
{
    idb_stable *t = (idb_stable *)idb_schema_table(s, table);
    char **dst = NULL, *d;

    if (!t)
        return IDB_ENOTFOUND;
    if (!(t->flags & IDB_TABLE_SQL) || !sql || memchr(sql, 0, n))
        return IDB_ESCHEMA;
    if (!index)
        dst = &t->sql;
    for (int x = 0; index && x < t->nidx && !dst; x++) {
        if (strcmp(t->idx[x].name, index) == 0)
            dst = &t->idx[x].sql;
    }
    if (!dst)
        return IDB_ENOTFOUND;
    d = dup_name(sql, n);
    if (!d)
        return IDB_ENOMEM;
    free(*dst);
    *dst = d;
    return 0;
}

int idb_schema_add_obj(idb_schema *s, int type, const char *name, const char *tbl, const char *sql)
{
    idb_sobj *n, o = {0};

    if ((type != IDB_SOBJ_TRIGGER && type != IDB_SOBJ_VIEW) || !name || !*name || !tbl || !*tbl || !sql || !*sql)
        return IDB_EARG;
    for (int i = 0; i < s->nobjs; i++) {
        if (s->objs[i].type == type && strcmp(s->objs[i].name, name) == 0)
            return IDB_EEXIST;
    }
    n = realloc(s->objs, sizeof(*n) * (size_t)(s->nobjs + 1));
    if (!n)
        return IDB_ENOMEM;
    s->objs = n;
    o.type = type;
    o.name = dup_name(name, strlen(name));
    o.tbl = dup_name(tbl, strlen(tbl));
    o.sql = dup_name(sql, strlen(sql));
    if (!o.name || !o.tbl || !o.sql) {
        free_obj(&o);
        return IDB_ENOMEM;
    }
    o.id = s->next_obj_id++;
    s->objs[s->nobjs++] = o;
    s->gen++;
    return 0;
}

int idb_schema_drop_obj(idb_schema *s, int type, const char *name)
{
    for (int i = 0; i < s->nobjs; i++) {
        if (s->objs[i].type == type && strcmp(s->objs[i].name, name) == 0) {
            free_obj(&s->objs[i]);
            memmove(&s->objs[i], &s->objs[i + 1], sizeof(*s->objs) * (size_t)(s->nobjs - i - 1));
            s->nobjs--;
            s->gen++;
            return 0;
        }
    }
    return IDB_ENOTFOUND;
}

int idb_schema_drop_table(idb_schema *s, const char *name)
{
    for (int i = 0; i < s->ntables; i++) {
        if (strcmp(s->tables[i].name, name) == 0) {
            free_table(&s->tables[i]);
            memmove(&s->tables[i], &s->tables[i + 1], sizeof(*s->tables) * (size_t)(s->ntables - i - 1));
            s->ntables--;
            s->gen++;
            return 0;
        }
    }
    return IDB_ENOTFOUND;
}

int idb_schema_drop_index(idb_schema *s, const char *table, const char *name)
{
    idb_stable *t = (idb_stable *)idb_schema_table(s, table);

    for (int x = 0; t && x < t->nidx; x++) {
        if (strcmp(t->idx[x].name, name) == 0) {
            free(t->idx[x].name);
            free(t->idx[x].cols);
            free(t->idx[x].sql);
            memmove(&t->idx[x], &t->idx[x + 1], sizeof(*t->idx) * (size_t)(t->nidx - x - 1));
            t->nidx--;
            s->gen++;
            return 0;
        }
    }
    return IDB_ENOTFOUND;
}

int idb_schema_dropped(const idb_schema *s, uint64_t id)
{
    return id > 0 && id < s->next_obj_id && !idb_schema_owner(s, id, NULL);
}

/* ---- the schema record (docs/format.md, "Schema record") ---- */

void idb_schema_encode(const idb_schema *s, idb_buf *b)
{
    idb_buf_put_u32le(b, s->user_version ? SCHEMA_FORMAT_UVER : s->nobjs ? SCHEMA_FORMAT_OBJS : SCHEMA_FORMAT);
    idb_buf_put_uvarint(b, s->gen);
    idb_buf_put_uvarint(b, s->next_obj_id);
    idb_buf_put_uvarint(b, (uint64_t)s->ntables);
    for (int i = 0; i < s->ntables; i++) {
        const idb_stable *t = &s->tables[i];

        idb_buf_put_uvarint(b, t->id);
        idb_buf_put_str(b, t->name, strlen(t->name));
        idb_buf_put_u32le(b, t->flags);
        idb_buf_put_uvarint(b, (uint64_t)t->nkey);
        idb_buf_put_uvarint(b, t->version);
        idb_buf_put_uvarint(b, t->blob_inline_max);
        idb_buf_put_uvarint(b, (uint64_t)t->ncols);
        for (int c = 0; c < t->ncols; c++) {
            idb_buf_put_str(b, t->cols[c].name, strlen(t->cols[c].name));
            idb_buf_put_u8(b, (uint8_t)t->cols[c].type);
            idb_buf_put_u32le(b, t->cols[c].flags);
            idb_buf_put_uvarint(b, t->cols[c].added);
            idb_row_put_val(b, &t->cols[c].dflt);
        }
        idb_buf_put_uvarint(b, (uint64_t)t->nidx);
        for (int x = 0; x < t->nidx; x++) {
            const idb_sidx *ix = &t->idx[x];

            idb_buf_put_uvarint(b, ix->id);
            idb_buf_put_str(b, ix->name, strlen(ix->name));
            idb_buf_put_u8(b, (uint8_t)(ix->unique != 0));
            idb_buf_put_uvarint(b, (uint64_t)ix->ncols);
            for (int c = 0; c < ix->ncols; c++)
                idb_buf_put_uvarint(b, (uint64_t)ix->cols[c]);
        }
        if (t->flags & IDB_TABLE_SQL) { /* the CREATE texts ("" = none) */
            idb_buf_put_str(b, t->sql ? t->sql : "", t->sql ? strlen(t->sql) : 0);
            for (int x = 0; x < t->nidx; x++) {
                const char *q = t->idx[x].sql;

                idb_buf_put_str(b, q ? q : "", q ? strlen(q) : 0);
            }
        }
    }
    if (!s->nobjs && !s->user_version)
        return;
    idb_buf_put_uvarint(b, (uint64_t)s->nobjs);
    for (int i = 0; i < s->nobjs; i++) {
        const idb_sobj *o = &s->objs[i];

        idb_buf_put_uvarint(b, o->id);
        idb_buf_put_u8(b, (uint8_t)o->type);
        idb_buf_put_str(b, o->name, strlen(o->name));
        idb_buf_put_str(b, o->tbl, strlen(o->tbl));
        idb_buf_put_str(b, o->sql, strlen(o->sql));
    }
    if (s->user_version)
        idb_buf_put_u32le(b, (uint32_t)s->user_version);
}

/* An SQL text from the record ("" = none: *out NULL). */
static int rd_sql(idb_rd *r, char **out)
{
    size_t n;
    const uint8_t *p = idb_rd_str(r, &n);

    *out = NULL;
    if (!p || memchr(p, 0, n))
        return IDB_ECORRUPT;
    if (n == 0)
        return 0;
    *out = dup_name((const char *)p, n);
    return *out ? 0 : IDB_ENOMEM;
}

/* A name from the record: valid length, no NUL inside. NULL on error. */
static char *rd_name(idb_rd *r)
{
    size_t n;
    const uint8_t *p = idb_rd_str(r, &n);

    if (!p || n == 0 || n > IDB_MAX_NAME || memchr(p, 0, n))
        return NULL;
    return dup_name((const char *)p, n);
}

static int decode_col(idb_rd *r, const idb_stable *t, idb_scol *c, int pos)
{
    int sql = (t->flags & IDB_TABLE_SQL) != 0;
    idb_val v;

    c->name = rd_name(r);
    c->type = idb_rd_u8(r);
    c->flags = idb_rd_u32le(r);
    c->added = (uint32_t)idb_rd_uvarint(r);
    if (!c->name || r->bad || idb_row_get_val(r, &v) != 0)
        return IDB_ECORRUPT;
    if (c->type < (sql && pos >= t->nkey ? 0 : IDB_INT) || c->type > IDB_BLOB ||
        c->flags & ~(uint32_t)IDB_COL_FLAGS ||
        (c->flags & IDB_COL_SHUFFLE_MASK) == IDB_COL_SHUFFLE_MASK)
        return IDB_ECORRUPT;
    if (c->added < 1 || c->added > t->version || (pos < t->nkey && c->added != 1))
        return IDB_ECORRUPT;
    if (pos > 0 && c->added < t->cols[pos - 1].added)
        return IDB_ECORRUPT;
    if (v.type != IDB_NULL && c->type != 0 && v.type != c->type)
        return IDB_ECORRUPT;
    for (int o = 0; o < pos && !sql; o++) {
        if (strcmp(t->cols[o].name, c->name) == 0)
            return IDB_ECORRUPT;
    }
    return dup_val(&c->dflt, &v);
}

static int decode_index(idb_rd *r, const idb_stable *t, idb_sidx *ix)
{
    uint64_t n;

    ix->id = idb_rd_uvarint(r);
    ix->name = rd_name(r);
    ix->unique = idb_rd_u8(r);
    n = idb_rd_uvarint(r);
    if (!ix->name || r->bad || ix->unique > 1 || n < 1 || n > IDB_KEY_MAXCOLS)
        return IDB_ECORRUPT;
    ix->cols = malloc((size_t)n * sizeof(int));
    if (!ix->cols)
        return IDB_ENOMEM;
    for (uint64_t c = 0; c < n; c++, ix->ncols++) {
        uint64_t col = idb_rd_uvarint(r);

        if (r->bad || col >= (uint64_t)t->ncols)
            return IDB_ECORRUPT;
        ix->cols[c] = (int)col;
    }
    return 0;
}

static int decode_table(idb_rd *r, idb_stable *t)
{
    uint64_t nkey, version, ncols, nidx;
    int rc;

    t->id = idb_rd_uvarint(r);
    t->name = rd_name(r);
    t->flags = idb_rd_u32le(r);
    nkey = idb_rd_uvarint(r);
    version = idb_rd_uvarint(r);
    t->blob_inline_max = idb_rd_uvarint(r);
    ncols = idb_rd_uvarint(r);
    if (!t->name || r->bad || t->id == 0 || t->flags & ~(uint32_t)(IDB_KEY_AUTO | IDB_TABLE_SQL))
        return IDB_ECORRUPT;
    if (ncols < 1 || ncols > IDB_MAX_COLS || nkey < 1 || nkey > ncols ||
        nkey > IDB_KEY_MAXCOLS || version < 1 || version > UINT32_MAX)
        return IDB_ECORRUPT;
    t->nkey = (int)nkey;
    t->version = (uint32_t)version;
    t->cols = calloc((size_t)ncols, sizeof(*t->cols));
    if (!t->cols)
        return IDB_ENOMEM;
    for (int c = 0; c < (int)ncols; c++) {
        t->ncols++;
        rc = decode_col(r, t, &t->cols[c], c);
        if (rc)
            return rc;
    }
    if ((t->flags & (IDB_KEY_AUTO | IDB_TABLE_SQL)) && (t->nkey != 1 || t->cols[0].type != IDB_INT))
        return IDB_ECORRUPT;
    nidx = idb_rd_uvarint(r);
    if (r->bad || nidx > 4096)
        return IDB_ECORRUPT;
    t->idx = nidx ? calloc((size_t)nidx, sizeof(*t->idx)) : NULL;
    if (nidx && !t->idx)
        return IDB_ENOMEM;
    for (int x = 0; x < (int)nidx; x++) {
        t->nidx++;
        rc = decode_index(r, t, &t->idx[x]);
        if (rc)
            return rc;
    }
    if (!(t->flags & IDB_TABLE_SQL))
        return 0;
    rc = rd_sql(r, &t->sql);
    for (int x = 0; x < t->nidx && rc == 0; x++)
        rc = rd_sql(r, &t->idx[x].sql);
    return rc;
}

/* Ids unique (tables and indexes share one space) and below next_obj_id; table names and
 * index names unique. */
static int check_ids(const idb_schema *s)
{
    for (int i = 0; i < s->ntables; i++) {
        const idb_stable *t = &s->tables[i];
        const idb_sidx *self = NULL;

        if (t->id >= s->next_obj_id || idb_schema_owner(s, t->id, &self) != t || self)
            return IDB_ECORRUPT;
        for (int x = 0; x < t->nidx; x++) {
            const idb_sidx *ix = &t->idx[x];
            const idb_sidx *other = NULL;

            if (ix->id == 0 || ix->id >= s->next_obj_id || ix->ncols > IDB_KEY_MAXCOLS - t->nkey)
                return IDB_ECORRUPT;
            if (idb_schema_owner(s, ix->id, &other) != t || other != ix)
                return IDB_ECORRUPT; /* the id names an earlier table or index */
            for (int j = 0; j <= i; j++) {
                for (int y = 0; y < (j == i ? x : s->tables[j].nidx); y++) {
                    if (strcmp(s->tables[j].idx[y].name, ix->name) == 0)
                        return IDB_ECORRUPT;
                }
            }
        }
        for (int o = 0; o < i; o++) {
            if (s->tables[o].id == t->id || strcmp(s->tables[o].name, t->name) == 0)
                return IDB_ECORRUPT;
        }
    }
    for (int i = 0; i < s->nobjs; i++) { /* objects: ids of their own, one name per type */
        const idb_sobj *o = &s->objs[i];
        const idb_sidx *ix = NULL;

        if (o->id == 0 || o->id >= s->next_obj_id || (o->type != IDB_SOBJ_TRIGGER && o->type != IDB_SOBJ_VIEW) ||
            idb_schema_owner(s, o->id, &ix))
            return IDB_ECORRUPT;
        for (int j = 0; j < i; j++) {
            if (s->objs[j].id == o->id || (s->objs[j].type == o->type && strcmp(s->objs[j].name, o->name) == 0))
                return IDB_ECORRUPT;
        }
    }
    return 0;
}

/* The objects of a format-2 record (format 3: maybe none). */
static int decode_objs(idb_rd *r, idb_schema *s, int none_ok)
{
    uint64_t n = idb_rd_uvarint(r);
    int rc = 0;

    if (r->bad || (n == 0 && !none_ok) || n > 1000000 || n > idb_rd_left(r))
        return IDB_ECORRUPT;
    if (n == 0)
        return 0;
    s->objs = calloc((size_t)n, sizeof(*s->objs));
    if (!s->objs)
        return IDB_ENOMEM;
    for (int i = 0; i < (int)n && rc == 0; i++) {
        idb_sobj *o = &s->objs[s->nobjs++];

        o->id = idb_rd_uvarint(r);
        o->type = idb_rd_u8(r);
        rc = rd_sql(r, &o->name);
        if (rc == 0)
            rc = rd_sql(r, &o->tbl);
        if (rc == 0)
            rc = rd_sql(r, &o->sql);
        if (rc == 0 && (r->bad || !o->name || !o->tbl || !o->sql))
            rc = IDB_ECORRUPT;
    }
    return rc;
}

int idb_schema_decode(const uint8_t *p, size_t n, idb_schema **out)
{
    idb_rd r = idb_rd_init(p, n);
    idb_schema *s = calloc(1, sizeof(*s));
    uint64_t ntables;
    uint32_t format;
    int rc = IDB_ECORRUPT;

    *out = NULL;
    if (!s)
        return IDB_ENOMEM;
    s->stamp = new_stamp();
    format = idb_rd_u32le(&r);
    if (format != SCHEMA_FORMAT && format != SCHEMA_FORMAT_OBJS && format != SCHEMA_FORMAT_UVER)
        goto fail;
    s->gen = idb_rd_uvarint(&r);
    s->next_obj_id = idb_rd_uvarint(&r);
    ntables = idb_rd_uvarint(&r);
    if (r.bad || s->next_obj_id < 1 || ntables > 1000000 || ntables > idb_rd_left(&r))
        goto fail;
    s->tables = ntables ? calloc((size_t)ntables, sizeof(*s->tables)) : NULL;
    if (ntables && !s->tables) {
        rc = IDB_ENOMEM;
        goto fail;
    }
    for (int i = 0; i < (int)ntables; i++) {
        s->ntables++;
        rc = decode_table(&r, &s->tables[i]);
        if (rc)
            goto fail;
    }
    if (format != SCHEMA_FORMAT && (rc = decode_objs(&r, s, format == SCHEMA_FORMAT_UVER)) != 0)
        goto fail;
    rc = IDB_ECORRUPT;
    if (format == SCHEMA_FORMAT_UVER && (s->user_version = (int32_t)idb_rd_u32le(&r)) == 0)
        goto fail; /* a zero user_version writes format 1 or 2 */
    if (r.bad || idb_rd_left(&r) != 0 || check_ids(s) != 0)
        goto fail;
    *out = s;
    return 0;
fail:
    idb_schema_free(s);
    return rc;
}
