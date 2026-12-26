/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_json.c
 * @brief The JSON SQL functions (spec v2 §21.4, Phase 13): json, json_array, json_array_length,
 *        json_extract, -> and ->>, json_insert / json_replace / json_set / json_remove,
 *        json_object, json_patch, json_quote, json_type, json_valid, and the aggregates
 *        json_group_array / json_group_object, each as SQLite 3.54.0 computes it (json.h).
 *
 * @status Complete for Phase 13.
 * @issues None
 * @todo Phase 33b: jsonb_*, json_pretty, json_error_position, json_array_insert; Phase 32: the
 *       aggregates as window functions (SQLite's jsonGroupInverse).
 *
 * Arity is checked at run time where SQLite does (json_object, json_insert, ...): those names
 * take any number of arguments at prepare and raise their own message when called.
 */
#include <stdlib.h>
#include <string.h>

#include "sql/json.h"

/* ---- building JSON from SQL values ---- */

static void quote_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_json_str s;

    (void)argc;
    idb_json_str_init(&s);
    idb_json_append_value(&s, c, argv[0]);
    idb_json_result_str(c, &s, 1);
}

static void array_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_json_str s;

    idb_json_str_init(&s);
    idb_json_str_char(&s, '[');
    for (int i = 0; i < argc; i++) {
        idb_json_str_sep(&s);
        idb_json_append_value(&s, c, argv[i]);
    }
    idb_json_str_char(&s, ']');
    idb_json_result_str(c, &s, 1);
}

static void object_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_json_str s;

    if (argc & 1) {
        idb_sql_func_error(c, IDB_SQL_ERROR, "json_object() requires an even number of arguments");
        return;
    }
    idb_json_str_init(&s);
    idb_json_str_char(&s, '{');
    for (int i = 0; i < argc; i += 2) {
        if (argv[i]->type != IDB_SQL_TEXT) {
            idb_sql_func_error(c, IDB_SQL_ERROR, "json_object() labels must be TEXT");
            idb_json_str_free(&s);
            return;
        }
        idb_json_str_sep(&s);
        const char *z = idb_sql_func_arg_text(c, argv[i]);
        idb_json_str_quoted(&s, z, (uint32_t)argv[i]->n);
        idb_json_str_char(&s, ':');
        idb_json_append_value(&s, c, argv[i + 1]);
    }
    idb_json_str_char(&s, '}');
    idb_json_result_str(c, &s, 1);
}

/* ---- reading ---- */

static void array_length_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_json *p = idb_json_from_arg(c, argv[0], 0, 0, NULL);
    uint32_t i = 0;
    int err = 0;

    if (!p)
        return;
    if (argc == 2) {
        const char *path = idb_sql_func_arg_text(c, argv[1]);
        if (!path) {
            idb_json_free(p);
            return;
        }
        i = idb_json_lookup(p, 0, path[0] == '$' ? path + 1 : "@", 0);
        if (IDB_JSON_LOOKUP_ISERROR(i)) {
            if (i != IDB_JSON_LOOKUP_NOTFOUND)
                idb_json_path_error(c, path, i);
            err = 1;
            i = 0;
        }
    }
    if (!err)
        idb_sql_value_set_int(c->result, (p->blob[i] & 0x0f) == IDB_JSONB_ARRAY
                                             ? (int64_t)idb_json_array_count(p, i) : 0);
    idb_json_free(p);
}

static int all_alnum(const char *z, size_t n)
{
    size_t i;
    for (i = 0; i < n && (idb_json_isalnum((unsigned char)z[i]) || z[i] == '_'); i++) {
    }
    return i == n;
}

/* The abbreviated paths -> and ->> take: 5 = $[5], -1 = $[#-1], a = $.a, [5] = $[5],
 * anything else = $."anything else". */
static void abbreviated_path(idb_json_str *s, const idb_sql_value *arg, const char *path)
{
    size_t n = strlen(path);

    if (arg->type == IDB_SQL_INTEGER) {
        idb_json_str_char(s, '[');
        if (path[0] == '-')
            idb_json_str_char(s, '#');
        idb_json_str_add(s, path, n);
        idb_json_str_char(s, ']');
    } else if (all_alnum(path, n)) {
        idb_json_str_char(s, '.');
        idb_json_str_add(s, path, n);
    } else if (path[0] == '[' && n >= 3 && path[n - 1] == ']') {
        idb_json_str_add(s, path, n);
    } else {
        idb_json_str_add(s, ".\"", 2);
        idb_json_str_add(s, path, n);
        idb_json_str_char(s, '"');
    }
}

enum { EXTRACT = 0, ARROW = 1, ARROW2 = 2 }; /* user: json_extract, ->, ->> */

static void extract_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int mode = c->def->user;
    idb_json *p;
    idb_json_str out;

    if (argc < 2)
        return;
    p = idb_json_from_arg(c, argv[0], 0, 0, NULL);
    if (!p)
        return;
    idb_json_str_init(&out);
    if (argc > 2)
        idb_json_str_char(&out, '[');
    for (int i = 1; i < argc; i++) {
        const char *path = idb_sql_func_arg_text(c, argv[i]);
        uint32_t j;
        if (!path)
            goto done;
        if (path[0] == '$') {
            j = idb_json_lookup(p, 0, path + 1, 0);
        } else if (mode != EXTRACT) {
            idb_json_str full;
            idb_json_str_init(&full);
            abbreviated_path(&full, argv[i], path);
            if (full.err) {
                idb_json_str_free(&full);
                idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
                goto done;
            }
            j = idb_json_lookup(p, 0, full.z, 0);
            idb_json_str_free(&full);
        } else {
            idb_json_path_error(c, path, 0);
            goto done;
        }
        if (j < p->nblob) {
            if (argc > 2) {
                idb_json_str_sep(&out);
                idb_json_render(p, j, &out);
            } else if (mode == ARROW) {
                idb_json_str s;
                idb_json_str_init(&s);
                idb_json_render(p, j, &s);
                idb_json_result_str(c, &s, 1);
            } else {
                idb_json_to_value(p, j, c, c->result);
                if (mode == EXTRACT && !c->rc && (p->blob[j] & 0x0f) >= IDB_JSONB_ARRAY)
                    idb_sql_value_set_subtype(c->result, IDB_JSON_SUBTYPE);
            }
        } else if (j == IDB_JSON_LOOKUP_NOTFOUND) {
            if (argc == 2)
                goto done; /* NULL */
            idb_json_str_sep(&out);
            idb_json_str_add(&out, "null", 4);
        } else {
            idb_json_path_error(c, path, j);
            goto done;
        }
    }
    if (argc > 2) {
        idb_json_str_char(&out, ']');
        idb_json_result_str(c, &out, 1);
    }
done:
    idb_json_str_free(&out);
    idb_json_free(p);
}

static void type_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    static const char *const names[16] = {"null", "true", "false", "integer", "integer", "real",
                                          "real", "text", "text", "text", "text", "array",
                                          "object", "", "", ""};
    idb_json *p = idb_json_from_arg(c, argv[0], 0, 0, NULL);
    uint32_t i = 0;

    if (!p)
        return;
    if (argc == 2) {
        const char *path = idb_sql_func_arg_text(c, argv[1]);
        if (!path)
            goto done;
        if (path[0] != '$') {
            idb_json_path_error(c, path, 0);
            goto done;
        }
        i = idb_json_lookup(p, 0, path + 1, 0);
        if (IDB_JSON_LOOKUP_ISERROR(i)) {
            if (i != IDB_JSON_LOOKUP_NOTFOUND)
                idb_json_path_error(c, path, i);
            goto done;
        }
    }
    const char *t = names[p->blob[i] & 0x0f];
    idb_sql_value_set_static(c->result, IDB_SQL_TEXT, t, (int)strlen(t));
done:
    idb_json_free(p);
}

static void valid_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int flags = 1, res = 0;

    if (argc == 2) {
        int64_t f = idb_sql_value_int64(argv[1]);
        if (f < 1 || f > 15) {
            idb_sql_func_error(c, IDB_SQL_ERROR,
                               "FLAGS parameter to json_valid() must be between 1 and 15");
            return;
        }
        flags = (int)(f & 0x0f);
    }
    if (argv[0]->type == IDB_SQL_NULL)
        return;
    if (argv[0]->type == IDB_SQL_BLOB) {
        idb_json py = {0};
        if (idb_json_arg_is_jsonb(argv[0], &py)) {
            if (flags & 0x04) /* superficial: the test above is all */
                res = 1;
            else if (flags & 0x08)
                res = idb_json_validity(&py, 0, py.nblob, 1) == 0;
            idb_sql_value_set_int(c->result, res);
            return;
        }
        /* not JSONB: checked as text (SQLite's tag-20240123-a) */
    }
    if (flags & 0x03) {
        int nerr = 0;
        idb_json *p = idb_json_from_arg(c, argv[0], 0, 1, &nerr);
        if (!p)
            return; /* out of memory (raised) */
        if (!nerr && ((flags & 0x02) || !p->nonstd))
            res = 1;
        idb_json_free(p);
    }
    idb_sql_value_set_int(c->result, res);
}

/* ---- editing ---- */

/* json(X) and json_remove(X, PATH, ...). */
static void remove_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_json *p;
    const char *path = NULL;

    if (argc < 1)
        return;
    p = idb_json_from_arg(c, argv[0], argc > 1, 0, NULL);
    if (!p)
        return;
    for (int i = 1; i < argc; i++) {
        path = idb_sql_func_arg_text(c, argv[i]);
        if (!path)
            goto done;
        if (path[0] != '$') {
            idb_json_path_error(c, path, 0);
            goto done;
        }
        if (path[1] == 0)
            goto done; /* json_remove(j, '$') is NULL */
        p->edit = IDB_JEDIT_DEL;
        p->delta = 0;
        uint32_t rc = idb_json_lookup(p, 0, path + 1, 0);
        if (IDB_JSON_LOOKUP_ISERROR(rc) && rc != IDB_JSON_LOOKUP_NOTFOUND) {
            idb_json_path_error(c, path, rc);
            goto done;
        }
    }
    idb_json_result_parse(c, p);
done:
    idb_json_free(p);
}

/* json_insert (user IDB_JEDIT_INS), json_replace (REPL), json_set (SET). */
static void set_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int edit = c->def->user;
    const char *path = NULL;
    uint32_t rc = 0;
    idb_json *p;

    if (argc < 1)
        return;
    if ((argc & 1) == 0) {
        static const char *const msg[] = {"json_insert() needs an odd number of arguments",
                                          "json_replace() needs an odd number of arguments",
                                          "json_set() needs an odd number of arguments"};
        idb_sql_func_error(c, IDB_SQL_ERROR,
                           msg[edit == IDB_JEDIT_INS ? 0 : edit == IDB_JEDIT_REPL ? 1 : 2]);
        return;
    }
    p = idb_json_from_arg(c, argv[0], argc > 1, 0, NULL);
    if (!p)
        return;
    for (int i = 1; i < argc - 1; i += 2) {
        idb_json ax;
        if (argv[i]->type == IDB_SQL_NULL)
            continue;
        path = idb_sql_func_arg_text(c, argv[i]);
        if (!path)
            goto done;
        if (path[0] != '$') {
            rc = 0;
            goto path_error;
        }
        if (idb_json_arg_to_blob(c, argv[i + 1], &ax)) {
            idb_json_reset(&ax);
            goto done;
        }
        if (path[1] == 0) {
            if (edit == IDB_JEDIT_REPL || edit == IDB_JEDIT_SET)
                idb_json_edit(p, 0, p->nblob, ax.blob, ax.nblob);
            rc = 0;
        } else {
            p->edit = (uint8_t)edit;
            p->nins = ax.nblob;
            p->ins = ax.blob;
            p->delta = 0;
            p->depth = 0;
            rc = idb_json_lookup(p, 0, path + 1, 0);
        }
        idb_json_reset(&ax);
        p->ins = NULL;
        if (rc == IDB_JSON_LOOKUP_NOTFOUND)
            continue;
        if (IDB_JSON_LOOKUP_ISERROR(rc))
            goto path_error;
    }
    idb_json_result_parse(c, p);
    goto done;
path_error:
    idb_json_path_error(c, path, rc);
done:
    idb_json_free(p);
}

static void patch_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_json *target, *patch;

    (void)argc;
    target = idb_json_from_arg(c, argv[0], 1, 0, NULL);
    if (!target)
        return;
    patch = idb_json_from_arg(c, argv[1], 0, 0, NULL);
    if (patch) {
        int rc = idb_json_merge_patch(target, 0, patch, 0, 0);
        if (rc == 0)
            idb_json_result_parse(c, target);
        else if (rc == 3)
            idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
        else if (rc == 4)
            idb_sql_func_error(c, IDB_SQL_ERROR, "JSON nested too deep");
        else
            idb_sql_func_error(c, IDB_SQL_ERROR, "malformed JSON");
        idb_json_free(patch);
    }
    idb_json_free(target);
}

/* ---- aggregates ---- */

typedef struct {
    idb_json_str s;
    int started;
} group_state;

/* Errors SQLite raises inside a step (they stop the statement there). */
static void step_errors(idb_sql_func_ctx *c, const idb_json_str *s)
{
    if (s->err & IDB_JSTR_OOM)
        idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
    else if (s->err & IDB_JSTR_TOODEEP)
        idb_sql_func_error(c, IDB_SQL_ERROR, "JSON nested too deep");
    else if (s->err & IDB_JSTR_BLOB)
        idb_sql_func_error(c, IDB_SQL_ERROR, "JSON cannot hold BLOB values");
}

static void group_array_step(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    group_state *g = idb_sql_func_agg_context(c, sizeof *g);

    (void)argc;
    if (!g)
        return;
    if (!g->started) {
        g->started = 1;
        idb_json_str_char(&g->s, '[');
    } else if (g->s.n > 1) {
        idb_json_str_char(&g->s, ',');
    }
    uint8_t before = g->s.err;
    idb_json_append_value(&g->s, c, argv[0]);
    if (g->s.err != before)
        step_errors(c, &g->s);
}

/* The final value: s with close appended, or empty when no row was stepped. */
static void group_final(idb_sql_func_ctx *c, char close, const char *empty)
{
    group_state *g = idb_sql_func_agg_context(c, 0);

    if (!g || !g->started) {
        idb_sql_value_set_static(c->result, IDB_SQL_TEXT, empty, 2);
        idb_sql_value_set_subtype(c->result, IDB_JSON_SUBTYPE);
        if (g)
            idb_json_str_free(&g->s);
        return;
    }
    idb_json_str_char(&g->s, close);
    if (!g->s.err && g->s.z[0] == '@') {
        /* json_group_object with NULL labels: drop the "@" entries and their commas */
        char *z = g->s.z;
        uint64_t i, j;
        int in_str = 0;
        z[0] = '{';
        for (i = j = 1; i < g->s.n; i++) {
            char ch = z[i];
            if (ch == '"') {
                in_str = !in_str;
                z[j++] = '"';
            } else if (ch == '\\') {
                z[j++] = '\\';
                z[j++] = z[++i];
            } else if (ch == '@' && !in_str) {
                if (z[i + 1] == ',')
                    i++;
                else if (z[j - 1] == ',')
                    j--;
            } else {
                z[j++] = ch;
            }
        }
        z[j] = 0;
        g->s.n = j;
    }
    idb_json_result_str(c, &g->s, 1);
}

static void group_array_final(idb_sql_func_ctx *c)
{
    group_final(c, ']', "[]");
}

static void group_object_step(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    group_state *g = idb_sql_func_agg_context(c, sizeof *g);
    const char *z;

    (void)argc;
    if (!g)
        return;
    z = argv[0]->type == IDB_SQL_NULL ? NULL : idb_sql_func_arg_text(c, argv[0]);
    if (!z && argv[0]->type != IDB_SQL_NULL)
        return; /* out of memory */
    if (!g->started) {
        g->started = 1;
        idb_json_str_char(&g->s, '{');
    } else if (g->s.n > 1) {
        idb_json_str_char(&g->s, ',');
    }
    uint8_t before = g->s.err;
    if (z) {
        idb_json_str_quoted(&g->s, z, (uint32_t)strlen(z));
        idb_json_str_char(&g->s, ':');
        idb_json_append_value(&g->s, c, argv[1]);
    } else if (g->s.z) {
        g->s.z[0] = '@';
        idb_json_str_char(&g->s, '@');
    }
    if (g->s.err != before)
        step_errors(c, &g->s);
}

static void group_object_final(idb_sql_func_ctx *c)
{
    group_final(c, '}', "{}");
}

#define J IDB_SQL_FUNC_CONST
const idb_sql_func_def idb_sql_func_json[] = {
    {"json", 1, 1, J, 0, remove_fn, NULL},
    {"json_array", 0, -1, J, 0, array_fn, NULL},
    {"json_array_length", 1, 1, J, 0, array_length_fn, NULL},
    {"json_array_length", 2, 2, J, 0, array_length_fn, NULL},
    {"json_extract", 0, -1, J, EXTRACT, extract_fn, NULL},
    {"->", 2, 2, J, ARROW, extract_fn, NULL},
    {"->>", 2, 2, J, ARROW2, extract_fn, NULL},
    {"json_insert", 0, -1, J, IDB_JEDIT_INS, set_fn, NULL},
    {"json_object", 0, -1, J, 0, object_fn, NULL},
    {"json_patch", 2, 2, J, 0, patch_fn, NULL},
    {"json_quote", 1, 1, J, 0, quote_fn, NULL},
    {"json_remove", 0, -1, J, 0, remove_fn, NULL},
    {"json_replace", 0, -1, J, IDB_JEDIT_REPL, set_fn, NULL},
    {"json_set", 0, -1, J, IDB_JEDIT_SET, set_fn, NULL},
    {"json_type", 1, 1, J, 0, type_fn, NULL},
    {"json_type", 2, 2, J, 0, type_fn, NULL},
    {"json_valid", 1, 1, J, 0, valid_fn, NULL},
    {"json_valid", 2, 2, J, 0, valid_fn, NULL},
    {"json_group_array", 1, 1, IDB_SQL_FUNC_AGG, 0, group_array_step, group_array_final},
    {"json_group_object", 2, 2, IDB_SQL_FUNC_AGG, 0, group_object_step, group_object_final},
};
const int idb_sql_func_json_count = (int)(sizeof idb_sql_func_json / sizeof idb_sql_func_json[0]);
