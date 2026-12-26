/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_each.c
 * @brief The json_each / json_tree table-valued functions as a cursor (SQLite 3.54.0's
 *        jsonEach* virtual table: xFilter = open, xNext, xEof, xColumn, xRowid), with every
 *        column (key, value, type, atom, id, parent, fullkey, path, json, root) as SQLite
 *        computes it, ids included (JSONB byte offsets) (json.h).
 *
 * @status Complete for the cursor; FROM json_each(...) reaches it in Phase 14b (the VM).
 * @issues None
 * @todo Phase 33b: jsonb_each / jsonb_tree (value as JSONB).
 */
#include <stdlib.h>
#include <string.h>

#include "sql/json.h"
#include "sql/num.h"

static char *dup_msg(const char *z)
{
    size_t n = strlen(z);
    char *m = malloc(n + 1);
    if (m)
        memcpy(m, z, n + 1);
    return m;
}

static int fail(char **errmsg, char *msg)
{
    free(*errmsg);
    *errmsg = msg;
    return msg ? IDB_SQL_ERROR : IDB_SQL_NOMEM;
}

static void reset(idb_json_each *cur)
{
    idb_json_reset(&cur->p);
    free(cur->text);
    idb_json_str_free(&cur->path);
    free(cur->parent);
    uint8_t recursive = cur->recursive;
    memset(cur, 0, sizeof *cur);
    cur->recursive = recursive;
}

void idb_json_each_close(idb_json_each *cur)
{
    reset(cur);
}

int idb_json_each_eof(const idb_json_each *cur)
{
    return cur->i >= cur->end;
}

int64_t idb_json_each_rowid(const idb_json_each *cur)
{
    return cur->rowid;
}

static int malformed_input(idb_json_each *cur, char **errmsg)
{
    reset(cur);
    return fail(errmsg, dup_msg("malformed JSON"));
}

static int bad_root(idb_json_each *cur, const char *root, char **errmsg)
{
    char *msg = idb_json_path_error_text(root, 0);
    reset(cur);
    return fail(errmsg, msg);
}

int idb_json_each_open(idb_json_each *cur, int recursive, idb_sql_value *json, idb_sql_value *root,
                       char **errmsg)
{
    uint32_t i, n, sz;
    int rc = 0;

    reset(cur);
    cur->recursive = (uint8_t)(recursive != 0);
    if (idb_json_arg_is_jsonb(json, &cur->p)) {
        if (!idb_json_make_editable(&cur->p, 0)) /* own a copy: the argument may go away */
            return IDB_SQL_NOMEM;
    } else {
        const char *z = idb_sql_value_text(json, &rc);
        if (rc)
            return IDB_SQL_NOMEM;
        if (!z)
            return IDB_SQL_OK; /* NULL: no rows */
        cur->ntext = idb_sql_value_bytes(json);
        cur->text = malloc((size_t)cur->ntext + 1);
        if (!cur->text)
            return IDB_SQL_NOMEM;
        memcpy(cur->text, z, (size_t)cur->ntext + 1);
        cur->p.json = cur->text;
        cur->p.njson = cur->ntext;
        if (idb_json_parse_text(&cur->p)) {
            if (cur->p.oom)
                return IDB_SQL_NOMEM;
            return malformed_input(cur, errmsg);
        }
    }
    if (root) {
        const char *zroot = idb_sql_value_text(root, &rc);
        if (rc)
            return IDB_SQL_NOMEM;
        if (!zroot)
            return IDB_SQL_OK;
        if (zroot[0] != '$')
            return bad_root(cur, zroot, errmsg);
        cur->nroot = (uint32_t)strlen(zroot);
        if (zroot[1] == 0) {
            i = cur->i = 0;
            cur->type = 0;
        } else {
            i = idb_json_lookup(&cur->p, 0, zroot + 1, 0);
            if (IDB_JSON_LOOKUP_ISERROR(i)) {
                if (i == IDB_JSON_LOOKUP_NOTFOUND) {
                    cur->i = cur->end = 0;
                    cur->type = 0;
                    return IDB_SQL_OK;
                }
                return bad_root(cur, zroot, errmsg);
            }
            if (cur->p.label) {
                cur->i = cur->p.label;
                cur->type = IDB_JSONB_OBJECT;
            } else {
                cur->i = i;
                cur->type = IDB_JSONB_ARRAY;
            }
        }
        idb_json_str_add(&cur->path, zroot, cur->nroot);
    } else {
        i = cur->i = 0;
        cur->type = 0;
        cur->nroot = 1;
        idb_json_str_add(&cur->path, "$", 1);
    }
    if (cur->path.err)
        return IDB_SQL_NOMEM;
    cur->nparent = 0;
    n = idb_json_payload(&cur->p, i, &sz);
    cur->end = i + n + sz;
    if ((cur->p.blob[i] & 0x0f) >= IDB_JSONB_ARRAY && !cur->recursive) {
        cur->i = i + n;
        cur->type = cur->p.blob[i] & 0x0f;
        cur->parent = calloc(1, sizeof *cur->parent);
        if (!cur->parent)
            return IDB_SQL_NOMEM;
        cur->nparent = cur->capparent = 1;
        cur->parent[0].key = 0;
        cur->parent[0].end = cur->end;
        cur->parent[0].head = cur->i;
        cur->parent[0].value = i;
    }
    return IDB_SQL_OK;
}

/* jsonSkipLabel: on an object member, the offset of its value. */
static uint32_t skip_label(idb_json_each *cur)
{
    if (cur->type != IDB_JSONB_OBJECT)
        return cur->i;
    uint32_t sz = 0, n = idb_json_payload(&cur->p, cur->i, &sz);
    sz += cur->i + n;
    return sz >= cur->p.nblob ? cur->i : sz;
}

/* jsonAppendPathName: "[N]" or ".key" / ".\"key\"" for the current element. */
static void append_path_name(idb_json_each *cur)
{
    if (cur->type == IDB_JSONB_ARRAY) {
        char buf[32];
        int len = snprintf(buf, sizeof buf, "[%lld]", (long long)cur->parent[cur->nparent - 1].key);
        idb_json_str_add(&cur->path, buf, (uint64_t)len);
        return;
    }
    uint32_t sz = 0, n = idb_json_payload(&cur->p, cur->i, &sz);
    const char *z = (const char *)&cur->p.blob[cur->i + n];
    int quote = sz == 0 || !idb_json_isalpha((unsigned char)z[0]);
    for (uint32_t k = 0; k < sz && !quote; k++)
        if (!idb_json_isalnum((unsigned char)z[k]))
            quote = 1;
    size_t len = strnlen(z, sz); /* "%.*s" stops at a NUL */
    if (quote) {
        idb_json_str_add(&cur->path, ".\"", 2);
        idb_json_str_add(&cur->path, z, len);
        idb_json_str_char(&cur->path, '"');
    } else {
        idb_json_str_char(&cur->path, '.');
        idb_json_str_add(&cur->path, z, len);
    }
}

int idb_json_each_next(idb_json_each *cur, char **errmsg)
{
    int rc = IDB_SQL_OK;

    if (cur->recursive) {
        uint32_t n, sz = 0, i = skip_label(cur);
        int level = 0;
        uint8_t x = cur->p.blob[i] & 0x0f;
        n = idb_json_payload(&cur->p, i, &sz);
        if (n == 0)
            return malformed_input(cur, errmsg);
        if (x == IDB_JSONB_OBJECT || x == IDB_JSONB_ARRAY) {
            if (cur->nparent >= cur->capparent) {
                uint64_t cap = (uint64_t)cur->capparent * 2 + 3;
                void *np = realloc(cur->parent, sizeof *cur->parent * (size_t)cap);
                if (!np)
                    return IDB_SQL_NOMEM;
                cur->parent = np;
                cur->capparent = (uint32_t)cap;
            }
            level = 1;
            idb_json_each_parent *pp = &cur->parent[cur->nparent];
            pp->head = cur->i;
            pp->value = i;
            pp->end = i + n + sz;
            pp->key = -1;
            pp->npath = (uint32_t)cur->path.n;
            if (cur->type && cur->nparent) {
                append_path_name(cur);
                if (cur->path.err)
                    rc = IDB_SQL_NOMEM;
            }
            cur->nparent++;
            cur->i = i + n;
        } else {
            cur->i = i + n + sz;
        }
        while (cur->nparent > 0 && cur->i >= cur->parent[cur->nparent - 1].end) {
            cur->nparent--;
            cur->path.n = cur->parent[cur->nparent].npath;
            level = 1;
        }
        if (level)
            cur->type = cur->nparent > 0
                            ? cur->p.blob[cur->parent[cur->nparent - 1].value] & 0x0f
                            : 0;
    } else {
        uint32_t sz = 0, i = skip_label(cur);
        uint32_t n = idb_json_payload(&cur->p, i, &sz);
        if (n == 0)
            return malformed_input(cur, errmsg);
        cur->i = i + n + sz;
    }
    if (cur->type == IDB_JSONB_ARRAY && cur->nparent)
        cur->parent[cur->nparent - 1].key++;
    cur->rowid++;
    return rc;
}

/* jsonEachPathLength: json_tree's first row names its root by the path up to the parent. */
static uint32_t path_length(idb_json_each *cur)
{
    uint32_t n = (uint32_t)cur->path.n;
    char *z = cur->path.z;

    if (cur->rowid == 0 && cur->recursive && n >= 2) {
        while (n > 1) {
            n--;
            if (z[n] == '[' || z[n] == '.') {
                uint32_t x, sz = 0;
                char saved = z[n];
                z[n] = 0;
                x = idb_json_lookup(&cur->p, 0, z + 1, 0);
                z[n] = saved;
                if (IDB_JSON_LOOKUP_ISERROR(x))
                    continue;
                if (x + idb_json_payload(&cur->p, x, &sz) == cur->i)
                    break;
            }
        }
    }
    return n;
}

static int col_text(idb_sql_value *out, const char *z, uint64_t n)
{
    return idb_sql_value_set_text(out, z ? z : "", (int64_t)n);
}

int idb_json_each_column(idb_json_each *cur, int col, idb_sql_value *out, char **errmsg)
{
    idb_sql_func_ctx c = {0};
    int rc = IDB_SQL_OK;

    c.result = out;
    idb_sql_value_set_null(out);
    switch (col) {
    case IDB_JEACH_KEY:
        if (cur->nparent == 0) {
            uint32_t n, j;
            if (cur->nroot == 1)
                break;
            j = path_length(cur);
            n = cur->nroot - j;
            if (n == 0)
                break;
            if (cur->path.z[j] == '[') {
                int64_t x;
                idb_sql_atoi64(&cur->path.z[j + 1], (int)n - 1, &x);
                idb_sql_value_set_int(out, x);
            } else if (cur->path.z[j + 1] == '"') {
                rc = col_text(out, &cur->path.z[j + 2], n - 3);
            } else {
                rc = col_text(out, &cur->path.z[j + 1], n - 1);
            }
            break;
        }
        if (cur->type == IDB_JSONB_OBJECT)
            idb_json_to_value(&cur->p, cur->i, &c, out);
        else
            idb_sql_value_set_int(out, cur->parent[cur->nparent - 1].key);
        break;
    case IDB_JEACH_VALUE: {
        uint32_t i = skip_label(cur);
        idb_json_to_value(&cur->p, i, &c, out);
        if (!c.rc && (cur->p.blob[i] & 0x0f) >= IDB_JSONB_ARRAY)
            idb_sql_value_set_subtype(out, IDB_JSON_SUBTYPE);
        break;
    }
    case IDB_JEACH_TYPE: {
        static const char *const names[16] = {"null", "true", "false", "integer", "integer",
                                              "real", "real", "text", "text", "text", "text",
                                              "array", "object", "", "", ""};
        const char *t = names[cur->p.blob[skip_label(cur)] & 0x0f];
        idb_sql_value_set_static(out, IDB_SQL_TEXT, t, (int)strlen(t));
        break;
    }
    case IDB_JEACH_ATOM: {
        uint32_t i = skip_label(cur);
        if ((cur->p.blob[i] & 0x0f) < IDB_JSONB_ARRAY)
            idb_json_to_value(&cur->p, i, &c, out);
        break;
    }
    case IDB_JEACH_ID:
        idb_sql_value_set_int(out, cur->i);
        break;
    case IDB_JEACH_PARENT:
        if (cur->nparent > 0 && cur->recursive)
            idb_sql_value_set_int(out, cur->parent[cur->nparent - 1].head);
        break;
    case IDB_JEACH_FULLKEY: {
        uint64_t base = cur->path.n;
        if (cur->nparent)
            append_path_name(cur);
        rc = cur->path.err ? IDB_SQL_NOMEM : col_text(out, cur->path.z, cur->path.n);
        cur->path.n = base;
        break;
    }
    case IDB_JEACH_PATH:
        rc = col_text(out, cur->path.z, path_length(cur));
        break;
    case IDB_JEACH_JSON:
        if (!cur->text)
            rc = idb_sql_value_set_blob(out, cur->p.blob, cur->p.nblob);
        else
            rc = col_text(out, cur->text, strlen(cur->text));
        break;
    default: /* root */
        rc = col_text(out, cur->path.z, cur->nroot);
        break;
    }
    if (c.rc) {
        rc = c.rc;
        fail(errmsg, dup_msg(c.errmsg ? c.errmsg : "out of memory"));
        free(c.errfree);
    }
    return rc;
}
