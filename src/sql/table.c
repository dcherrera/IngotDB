/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file table.c
 * @brief Implementation of SQL tables on v1 storage (table.h): CREATE TABLE / CREATE INDEX to
 *        storage definitions, implicit indexes, rowids, the schema cookie, sqlite_schema rows.
 *
 * @status Complete (the refusals are listed in table.h)
 * @issues None
 * @todo None
 *
 * SQLite's rules followed here (3.54.0 build.c): the stored text is "CREATE TABLE " / "CREATE
 * [UNIQUE] INDEX " followed by the statement from the object's name token to its last token;
 * PRIMARY KEY on one column declared exactly "INTEGER" aliases the rowid, except the column
 * constraint form with DESC; implicit indexes are made in constraint order (column constraints,
 * then table constraints), named sqlite_autoindex_<table>_<n> with n = the table's index count
 * + 1, and one with the same columns as an earlier one is not made.
 */
#include "sql/table.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"
#include "idb_key.h"
#include "sql/parse.h"
#include "sql/tok.h"

typedef struct {
    int cols[IDB_KEY_MAXCOLS]; /* declared columns (-1 = the rowid) */
    int n;
} colset;

/* ---- small helpers ---- */

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int ieq(const char *a, const char *b)
{
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b))
        a++, b++;
    return lower((unsigned char)*a) == lower((unsigned char)*b);
}

static int reserved(const char *name)
{
    static const char p[] = "sqlite_";

    for (size_t i = 0; i < sizeof p - 1; i++) {
        if (lower((unsigned char)name[i]) != p[i])
            return 0;
    }
    return 1;
}

__attribute__((format(printf, 4, 5))) static int fail(char *msg, size_t cap, int rc, const char *fmt, ...)
{
    va_list ap;

    if (msg && cap) {
        va_start(ap, fmt);
        vsnprintf(msg, cap, fmt, ap);
        va_end(ap);
    }
    return rc;
}

static const idb_stable *find_table(const idb_schema *s, const char *name)
{
    for (int i = 0; i < s->ntables; i++) {
        if (ieq(s->tables[i].name, name))
            return &s->tables[i];
    }
    return NULL;
}

static const idb_sidx *find_index(const idb_schema *s, const char *name)
{
    for (int i = 0; i < s->ntables; i++) {
        for (int x = 0; x < s->tables[i].nidx; x++) {
            if (ieq(s->tables[i].idx[x].name, name))
                return &s->tables[i].idx[x];
        }
    }
    return NULL;
}

const char *idb_sql_table_name(const idb_txn *t, const char *name)
{
    const idb_stable *tab = t && name ? find_table(t->schema, name) : NULL;

    return tab ? tab->name : NULL;
}

uint64_t idb_sql_schema_cookie(const idb_txn *t)
{
    return t ? t->schema->stamp : 0;
}

/*
 * The stored text: prefix + the statement from its object name token to its last token
 * (SQLite's sNameToken .. last token). kind: TK_TABLE or TK_INDEX.
 */
char *idb_sql_stored_text(const char *sql, idb_sql_span span, int kind, const char *prefix)
{
    const unsigned char *z = (const unsigned char *)sql + span.off;
    int type[8], ntok = 0, i = 0, t;
    size_t off[8], last = 0, name, plen = strlen(prefix), len;
    char *out;

    for (size_t at = 0; at < span.len;) { /* the first 8 tokens, and where the last one ends */
        size_t n = idb_sql_get_token(z + at, &t);

        if (n == 0)
            break;
        if (t != TK_SPACE && t != TK_COMMENT) {
            if (ntok < 8) {
                type[ntok] = t;
                off[ntok++] = at;
            }
            last = at + n;
        }
        at += n;
    }
    while (i < ntok && type[i] != kind) /* CREATE [TEMP | UNIQUE] TABLE | INDEX */
        i++;
    i++;
    if (i + 2 < ntok && type[i] == TK_IF && type[i + 1] == TK_NOT && type[i + 2] == TK_EXISTS)
        i += 3;
    if (i + 2 < ntok && type[i + 1] == TK_DOT)
        i += 2; /* schema . name */
    if (i >= ntok)
        return NULL;
    name = off[i];
    len = plen + (last - name);
    out = malloc(len + 1);
    if (out) {
        memcpy(out, prefix, plen);
        memcpy(out + plen, z + name, last - name);
        out[len] = '\0';
    }
    return out;
}

/* The column name an index term or PRIMARY KEY term is (a name or a string, under any COLLATE
 * when skip_collate), or NULL. */
static const char *term_name(const idb_sql_expr *e, int skip_collate)
{
    while (e && e->kind == IDB_SQL_E_COLLATE && (skip_collate || ieq(e->names[0].z, "BINARY")))
        e = e->left;
    if (e && e->kind == IDB_SQL_E_ID && e->nnames == 1)
        return e->names[0].z;
    return e && e->kind == IDB_SQL_E_STRING ? e->text : NULL;
}

/* A declared column by name (ASCII case-insensitive), -1 = the rowid (rowid, oid, _rowid_ not
 * shadowed by a column), -2 = none. */
static int column_of(const idb_sql_create_table *ct, int ncols, const char *const *names,
                     const char *name)
{
    for (int j = 0; j < ncols; j++) {
        if (ieq(ct ? ct->columns[j].name.z : names[j], name))
            return j;
    }
    if (ieq(name, "rowid") || ieq(name, "oid") || ieq(name, "_rowid_"))
        return -1;
    return -2;
}

/* The column an index term names; else "unsupported". DESC is accepted and stored ascending
 * (it changes only the order of results without ORDER BY, spec §22.7). */
static int index_term(const idb_sql_item *it, const char **name, char *msg, size_t cap)
{
    *name = term_name(it->expr, 0);
    return *name ? 0
                 : fail(msg, cap, IDB_ESCHEMA, "unsupported: expressions or collations in an index");
}

/* ---- CREATE TABLE ---- */

typedef struct {
    const idb_sql_create_table *ct;
    int ipk;          /* the declared column aliasing the rowid, or -1 */
    int autoinc;
    int has_pk;
    colset idx[64];   /* implicit indexes in creation order */
    int nidx;
    colset pk;        /* a PRIMARY KEY that is not the rowid: its declared columns */
    char *msg;
    size_t cap;
} tbuild;

static int add_auto_index(tbuild *b, const colset *c)
{
    for (int x = 0; x < b->nidx; x++) {
        if (b->idx[x].n == c->n && memcmp(b->idx[x].cols, c->cols, (size_t)c->n * sizeof(int)) == 0)
            return 0; /* the same columns as an earlier one */
    }
    if (b->nidx == (int)(sizeof b->idx / sizeof b->idx[0]))
        return fail(b->msg, b->cap, IDB_ESCHEMA, "unsupported: more than 64 implicit indexes");
    b->idx[b->nidx++] = *c;
    return 0;
}

static int is_integer(const idb_sql_create_table *ct, int j)
{
    return j >= 0 && ieq(ct->columns[j].type, "INTEGER");
}

/* A PRIMARY KEY or UNIQUE constraint over items (table form) or over column col (column form,
 * sort = its ASC/DESC). */
static int constraint(tbuild *b, int pk, const idb_sql_list *items, int col, int sort, int autoinc)
{
    const idb_sql_create_table *ct = b->ct;
    colset c = {.n = 0};

    if (pk && b->has_pk)
        return fail(b->msg, b->cap, IDB_ESCHEMA, "table \"%s\" has more than one primary key",
                    ct->name.z);
    b->has_pk |= pk;
    if (items && pk && items->n == 1) { /* the table form: no DESC quirk */
        const char *name = term_name(items->items[0].expr, 1);
        int j = name ? column_of(ct, ct->ncolumns, NULL, name) : -2;

        if (is_integer(ct, j)) {
            b->ipk = j;
            b->autoinc = autoinc;
            return 0;
        }
    }
    for (int i = 0; items && i < items->n; i++) {
        const char *name;
        int j, rc = index_term(&items->items[i], &name, b->msg, b->cap);

        if (rc)
            return rc;
        if (c.n == IDB_KEY_MAXCOLS - 1)
            return fail(b->msg, b->cap, IDB_ESCHEMA, "unsupported: index too wide");
        j = column_of(ct, ct->ncolumns, NULL, name);
        if (j == -2)
            return fail(b->msg, b->cap, IDB_ENOTFOUND, "no such column: %s", name);
        c.cols[c.n++] = j;
    }
    if (!items) {
        c.cols[c.n++] = col;
        if (pk && is_integer(ct, col) && sort != IDB_SQL_SORT_DESC) {
            b->ipk = col;
            b->autoinc = autoinc;
            return 0;
        }
    }
    if (autoinc)
        return fail(b->msg, b->cap, IDB_ESCHEMA,
                    "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
    if (pk)
        b->pk = c;
    return add_auto_index(b, &c);
}

static int table_constraints(tbuild *b)
{
    const idb_sql_create_table *ct = b->ct;
    int rc = 0;

    for (int j = 0; j < ct->ncolumns && rc == 0; j++) {
        const idb_sql_column *col = &ct->columns[j];

        for (int k = 0; k < j; k++) {
            if (ieq(ct->columns[k].name.z, col->name.z))
                return fail(b->msg, b->cap, IDB_ESCHEMA, "duplicate column name: %s", col->name.z);
        }
        for (int k = 0; k < col->ncons && rc == 0; k++) {
            const idb_sql_col_constraint *cc = &col->cons[k];

            if (cc->kind == IDB_SQL_CC_PRIMARY_KEY)
                rc = constraint(b, 1, NULL, j, cc->sort, cc->autoincrement);
            else if (cc->kind == IDB_SQL_CC_UNIQUE)
                rc = constraint(b, 0, NULL, j, 0, 0);
            else if (cc->kind == IDB_SQL_CC_GENERATED)
                rc = fail(b->msg, b->cap, IDB_ESCHEMA, "unsupported: generated columns");
            else if (cc->kind == IDB_SQL_CC_COLLATE && !ieq(cc->name.z, "BINARY"))
                rc = fail(b->msg, b->cap, IDB_ESCHEMA, "unsupported: COLLATE %s", cc->name.z);
        }
    }
    for (int k = 0; k < ct->ncons && rc == 0; k++) {
        const idb_sql_table_constraint *tc = &ct->cons[k];

        if (tc->kind == IDB_SQL_TC_PRIMARY_KEY)
            rc = constraint(b, 1, tc->columns, 0, 0, tc->autoincrement);
        else if (tc->kind == IDB_SQL_TC_UNIQUE)
            rc = constraint(b, 0, tc->columns, 0, 0, 0);
    }
    return rc;
}

/* Storage column of declared column j (-1 = the rowid). */
static int storage_col(const tbuild *b, int j)
{
    return j < 0 || j == b->ipk ? 0 : j + 1;
}

static int install_table(idb_txn *t, tbuild *b, const char *text)
{
    const idb_sql_create_table *ct = b->ct;
    idb_col_def *cols = calloc((size_t)ct->ncolumns + 1, sizeof(*cols));
    idb_table_def def = {0};
    idb_schema *s = NULL;
    char name[IDB_MAX_NAME + 64];
    int rc = cols ? idb_txn_schema_edit(t, &s) : IDB_ENOMEM;

    if (rc) {
        free(cols);
        return rc;
    }
    cols[0] = (idb_col_def){.name = "rowid", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
    for (int j = 0; j < ct->ncolumns; j++)
        cols[j + 1] = (idb_col_def){.name = ct->columns[j].name.z, .type = 0};
    def.name = ct->name.z;
    def.cols = cols;
    def.ncols = ct->ncolumns + 1;
    def.nkey = 1;
    def.flags = IDB_TABLE_SQL | (b->autoinc ? IDB_KEY_AUTO : 0);
    rc = idb_schema_add_table(s, &def);
    if (rc == IDB_ESCHEMA && def.ncols > IDB_MAX_COLS)
        rc = fail(b->msg, b->cap, IDB_ESCHEMA, "too many columns on %s", ct->name.z);
    if (rc == 0)
        rc = idb_schema_set_sql(s, ct->name.z, NULL, text, strlen(text));
    for (int x = 0; x < b->nidx && rc == 0; x++) {
        int sc[IDB_KEY_MAXCOLS];

        for (int c = 0; c < b->idx[x].n; c++)
            sc[c] = storage_col(b, b->idx[x].cols[c]);
        snprintf(name, sizeof name, "sqlite_autoindex_%s_%d", ct->name.z, x + 1);
        rc = idb_schema_add_index_cols(s, ct->name.z, name, sc, b->idx[x].n, 1);
        if (rc == IDB_ESCHEMA)
            rc = fail(b->msg, b->cap, IDB_ESCHEMA, "unsupported: a column twice in one index");
    }
    free(cols);
    if (rc) {
        idb_schema_free(s);
        return rc;
    }
    return idb_txn_schema_set(t, s);
}

static int create_table(idb_txn *t, const idb_sql_parsed *p, char *msg, size_t cap)
{
    const idb_sql_create_table *ct = &p->stmt->u.create_table;
    tbuild *b;
    char *text;
    int rc;

    if (ct->temp)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: TEMP tables");
    if (ct->schema.z && !ieq(ct->schema.z, "main"))
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: attached databases");
    if (ct->options & IDB_SQL_TABLE_WITHOUT_ROWID)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: WITHOUT ROWID");
    if (ct->options & IDB_SQL_TABLE_STRICT)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: STRICT");
    if (ct->as_select)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: CREATE TABLE ... AS SELECT");
    if (reserved(ct->name.z))
        return fail(msg, cap, IDB_ESCHEMA, "object name reserved for internal use: %s", ct->name.z);
    if (find_table(t->schema, ct->name.z))
        return ct->if_not_exists ? 0
                                 : fail(msg, cap, IDB_EEXIST, "table %s already exists", ct->name.z);
    if (find_index(t->schema, ct->name.z))
        return fail(msg, cap, IDB_EEXIST, "there is already an index named %s", ct->name.z);
    b = calloc(1, sizeof(*b));
    if (!b)
        return IDB_ENOMEM;
    *b = (tbuild){.ct = ct, .ipk = -1, .msg = msg, .cap = cap};
    rc = table_constraints(b);
    text = rc ? NULL : idb_sql_stored_text(p->sql, p->stmt->text, TK_TABLE, "CREATE TABLE ");
    if (rc == 0)
        rc = text ? install_table(t, b, text) : IDB_ENOMEM;
    free(text);
    free(b);
    return rc;
}

/* The declared column of tab that aliases the rowid (-1 = none) and the declared columns of a
 * PRIMARY KEY that is not the rowid, from its stored text (the text is the truth; storage keeps
 * no copy of them). */
static int table_keys(const idb_stable *tab, int *ipk, int *pk, int *npk)
{
    idb_sql_parse_opts o = {.legacy_schema = 1};
    idb_sql_parsed p = {0};
    idb_sql_error e = {0};
    tbuild *b;
    int rc;

    *ipk = -1;
    if (npk)
        *npk = 0;
    if (!tab->sql)
        return IDB_ECORRUPT;
    rc = idb_sql_parse(tab->sql, -1, &o, &p, &e);
    if (rc != IDB_SQL_OK || !p.stmt || p.stmt->kind != IDB_SQL_STMT_CREATE_TABLE) {
        idb_sql_parsed_free(&p);
        return rc == IDB_SQL_NOMEM ? IDB_ENOMEM : IDB_ECORRUPT;
    }
    b = calloc(1, sizeof(*b));
    rc = b ? 0 : IDB_ENOMEM;
    if (b) {
        *b = (tbuild){.ct = &p.stmt->u.create_table, .ipk = -1};
        rc = table_constraints(b) ? IDB_ECORRUPT : 0;
        *ipk = b->ipk;
        if (npk) {
            for (int i = 0; i < b->pk.n; i++)
                pk[i] = b->pk.cols[i];
            *npk = b->pk.n;
        }
    }
    free(b);
    idb_sql_parsed_free(&p);
    return rc;
}

static int table_ipk(const idb_stable *tab, int *ipk)
{
    return table_keys(tab, ipk, NULL, NULL);
}

int idb_sql_table_keys(const idb_txn *t, const char *table, int *ipk, int *pk, int *npk)
{
    const idb_stable *tab = t && table ? find_table(t->schema, table) : NULL;

    if (!tab)
        return IDB_ENOTFOUND;
    if (!(tab->flags & IDB_TABLE_SQL))
        return IDB_EARG;
    return table_keys(tab, ipk, pk, npk);
}

/* ---- CREATE INDEX ---- */

static int unique_failed(const idb_stable *tab, const idb_sidx *ix, char *msg, size_t cap)
{
    char buf[1024];
    size_t n = 0;

    buf[0] = '\0';
    for (int c = 0; c < ix->ncols && n < sizeof buf; c++)
        n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%s.%s", c ? ", " : "", tab->name,
                              tab->cols[ix->cols[c]].name);
    return fail(msg, cap, IDB_EEXIST, "UNIQUE constraint failed: %s", buf);
}

static int create_index(idb_txn *t, const idb_sql_parsed *p, char *msg, size_t cap)
{
    const idb_sql_create_index *ci = &p->stmt->u.create_index;
    const idb_stable *tab;
    const char **names;
    int sc[IDB_KEY_MAXCOLS], ncols = 0, ipk, rc;
    idb_schema *s;
    char *text;

    if (ci->schema.z && !ieq(ci->schema.z, "main"))
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: attached databases");
    tab = find_table(t->schema, ci->table.z);
    if (!tab)
        return fail(msg, cap, IDB_ENOTFOUND, "no such table: main.%s", ci->table.z);
    if (!(tab->flags & IDB_TABLE_SQL))
        return fail(msg, cap, IDB_ESCHEMA, "table %s may not be indexed", tab->name);
    if (reserved(ci->name.z))
        return fail(msg, cap, IDB_ESCHEMA, "object name reserved for internal use: %s", ci->name.z);
    if (find_table(t->schema, ci->name.z))
        return fail(msg, cap, IDB_EEXIST, "there is already a table named %s", ci->name.z);
    if (find_index(t->schema, ci->name.z))
        return ci->if_not_exists ? 0
                                 : fail(msg, cap, IDB_EEXIST, "index %s already exists", ci->name.z);
    if (ci->where)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: partial indexes");
    if (!ci->columns || ci->columns->n > IDB_KEY_MAXCOLS - 1)
        return fail(msg, cap, IDB_ESCHEMA, "unsupported: index too wide");
    names = malloc((size_t)tab->ncols * sizeof(*names));
    if (!names)
        return IDB_ENOMEM;
    for (int c = 1; c < tab->ncols; c++)
        names[c - 1] = tab->cols[c].name;
    rc = 0;
    for (int i = 0; i < ci->columns->n && rc == 0; i++) {
        const char *name;
        int j;

        rc = index_term(&ci->columns->items[i], &name, msg, cap);
        if (rc)
            break;
        j = column_of(NULL, tab->ncols - 1, names, name);
        if (j == -2)
            rc = fail(msg, cap, IDB_ENOTFOUND, "no such column: %s", name);
        else
            sc[ncols++] = j < 0 ? 0 : j + 1;
    }
    free(names);
    if (rc)
        return rc;
    rc = table_ipk(tab, &ipk);
    if (rc)
        return rc;
    for (int c = 0; c < ncols; c++) {
        if (ipk >= 0 && sc[c] == ipk + 1)
            sc[c] = 0; /* the INTEGER PRIMARY KEY column holds NULL: its entries use the rowid */
    }
    text = idb_sql_stored_text(p->sql, p->stmt->text, TK_INDEX,
                       ci->unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ");
    rc = text ? idb_txn_schema_edit(t, &s) : IDB_ENOMEM;
    if (rc == 0) {
        rc = idb_schema_add_index_cols(s, tab->name, ci->name.z, sc, ncols, ci->unique != 0);
        if (rc == IDB_ESCHEMA)
            rc = fail(msg, cap, IDB_ESCHEMA, "unsupported: a column twice in one index");
        if (rc == 0)
            rc = idb_schema_set_sql(s, tab->name, ci->name.z, text, strlen(text));
        rc = rc ? (idb_schema_free(s), rc) : idb_txn_schema_set(t, s);
    }
    free(text);
    if (rc == 0) {
        tab = idb_schema_table(t->schema, tab->name);
        rc = idb_index_build(t, tab, &tab->idx[tab->nidx - 1]);
        if (rc == IDB_EEXIST)
            rc = unique_failed(tab, &tab->idx[tab->nidx - 1], msg, cap);
    }
    return rc;
}

/* ---- statements ---- */

static int run_ddl(idb_txn *t, const char *sql, int kind, char *msg, size_t cap)
{
    idb_sql_parsed p = {0};
    idb_sql_error e = {0};
    size_t mark;
    int rc;

    if (msg && cap)
        msg[0] = '\0';
    if (!t || !sql)
        return IDB_EARG;
    if (t->mode != IDB_WRITE)
        return IDB_EREADONLY;
    rc = idb_sql_parse(sql, -1, NULL, &p, &e);
    if (rc != IDB_SQL_OK) {
        rc = fail(msg, cap, rc == IDB_SQL_NOMEM ? IDB_ENOMEM : IDB_EARG, "%s", e.msg ? e.msg : "");
    } else if (!p.stmt || p.stmt->kind != kind) {
        rc = fail(msg, cap, IDB_EARG, "not a %s statement",
                  kind == IDB_SQL_STMT_CREATE_TABLE ? "CREATE TABLE" : "CREATE INDEX");
    } else {
        mark = idb_undo_call_begin(t);
        rc = kind == IDB_SQL_STMT_CREATE_TABLE ? create_table(t, &p, msg, cap)
                                               : create_index(t, &p, msg, cap);
        rc = idb_undo_call_end(t, mark, rc);
    }
    idb_sql_parsed_free(&p);
    return rc;
}

int idb_sql_table_create(idb_txn *t, const char *sql, char *msg, size_t cap)
{
    return run_ddl(t, sql, IDB_SQL_STMT_CREATE_TABLE, msg, cap);
}

int idb_sql_index_create(idb_txn *t, const char *sql, char *msg, size_t cap)
{
    return run_ddl(t, sql, IDB_SQL_STMT_CREATE_INDEX, msg, cap);
}

/* ---- rowids ---- */

int idb_sql_rowid_new(idb_txn *t, const char *table, int64_t *rowid)
{
    const idb_stable *tab;
    idb_range r = {0};
    idb_iter *it;
    idb_val v;
    int64_t top = 0, *ctr;
    int rc;

    if (rowid)
        *rowid = 0;
    if (!t || !table || !rowid)
        return IDB_EARG;
    tab = idb_schema_table(t->schema, table);
    if (!tab)
        return IDB_ENOTFOUND;
    if (!(tab->flags & IDB_TABLE_SQL))
        return IDB_EARG;
    r.table = tab->name;
    r.flags = IDB_RANGE_REVERSE;
    r.limit = 1;
    rc = idb_scan(t, &r, &it);
    if (rc)
        return rc;
    rc = idb_iter_next(it, &v, 1);
    idb_iter_free(it);
    if (rc < 0)
        return rc;
    if (rc == 1)
        top = v.i;
    if (tab->flags & IDB_KEY_AUTO) {
        ctr = idb_counter_find(&t->counters, tab->id);
        if (ctr && *ctr > top)
            top = *ctr;
        if (!ctr) {
            pthread_rwlock_rdlock(&t->db->rw);
            ctr = idb_counter_find(&t->db->counters, tab->id);
            if (ctr && *ctr > top)
                top = *ctr;
            pthread_rwlock_unlock(&t->db->rw);
        }
        if (top < 0)
            top = 0;
    }
    if (top == INT64_MAX)
        return IDB_EFULL;
    *rowid = rc == 1 || (tab->flags & IDB_KEY_AUTO) ? top + 1 : 1;
    return 0;
}

/* ---- sqlite_schema ---- */

int idb_sql_schema_rows(const idb_txn *t, idb_sql_schema_cb cb, void *arg)
{
    const idb_schema *s;
    uint64_t last = 0;

    if (!t || !cb)
        return IDB_EARG;
    s = t->schema;
    for (;;) { /* objects in id order = creation order */
        const idb_stable *best_t = NULL;
        const idb_sidx *best_x = NULL;
        const idb_sobj *best_o = NULL;
        uint64_t best = UINT64_MAX;
        int rc;

        for (int i = 0; i < s->ntables; i++) {
            const idb_stable *tab = &s->tables[i];

            if (!(tab->flags & IDB_TABLE_SQL))
                continue;
            if (tab->id > last && tab->id < best)
                best = tab->id, best_t = tab, best_x = NULL;
            for (int x = 0; x < tab->nidx; x++) {
                if (tab->idx[x].id > last && tab->idx[x].id < best)
                    best = tab->idx[x].id, best_t = tab, best_x = &tab->idx[x];
            }
        }
        for (int i = 0; i < s->nobjs; i++) { /* triggers and views */
            if (s->objs[i].id > last && s->objs[i].id < best)
                best = s->objs[i].id, best_o = &s->objs[i];
        }
        if (best_o && best == best_o->id) {
            last = best;
            rc = cb(arg, best_o->type == IDB_SOBJ_VIEW ? "view" : "trigger", best_o->name, best_o->tbl, best_o->sql);
            if (rc)
                return rc;
            continue;
        }
        if (!best_t)
            return 0;
        last = best;
        rc = best_x ? cb(arg, "index", best_x->name, best_t->name, best_x->sql)
                    : cb(arg, "table", best_t->name, best_t->name, best_t->sql);
        if (rc)
            return rc;
    }
}
