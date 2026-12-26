/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_stream.c
 * @brief The json_each / json_tree differential case (test-only): a random document and root,
 *        the SQL SQLite runs for it, and the same scan run on IngotDB's cursor (json_each.c),
 *        both written in the bench's canonical form (expr_run.h).
 *
 * @status Test tool; shared by tests/test_sql_expr.c (digests) and tests/sql/expr_oracle.c.
 * @issues None
 * @todo Phase 14b: run the scan through the VM (FROM json_each(...)) instead of the cursor.
 */
#include <stdlib.h>
#include <string.h>

#include "sql/expr_run.h"
#include "sql/json.h"

/* Fixed scans the stream starts with: roots SQLite names oddly (json_tree's first row under a
 * member that is not its object's first key has key "a.c" and path "$"), quoted path names. */
static const struct {
    int recursive;
    const char *doc, *root;
} fixed[] = {
    {1, "{\"a\":{\"b\":1,\"c\":2}}", "$.a.c"},
    {1, "{\"x\":0,\"a\":{\"b\":1,\"c\":[5,6]}}", "$.a.c[1]"},
    {1, "{\"a\":{\"b\":1,\"c\":2}}", "$.a.b"},
    {0, "{\"a\":{\"b\":1,\"c\":2}}", "$.a.c"},
    {0, "{\"a b\":[1,{\"\xc3\xa9\":2}],\"\":3,\"1x\":4,\"x1\":5}", NULL},
    {1, "{\"a b\":[1,{\"\xc3\xa9\":2}],\"\":3,\"1x\":4,\"x1\":5}", NULL},
    {1, "[[1,[2,[3]]],{\"k\":{\"l\":[]}}]", "$[0][1]"},
    {1, "[[1,[2,[3]]],{\"k\":{\"l\":[]}}]", "$[1].k"},
    {0, "\"scalar\"", "$"},
    {1, "{\"a\":1}", "$.z"},
    {0, "[1,2]", "$[#-1]"},
    {1, "[1,2]", "$[#-1]"},
    {0, "[1,2]", "x"},
    {1, "{\"a\":[1,2]}", "$.a[\""},
};

void er_each_next(er_rng *r, long i, er_each_case *c)
{
    if (i >= 0 && i < (long)(sizeof fixed / sizeof fixed[0])) {
        c->recursive = fixed[i].recursive;
        c->is_blob = 0;
        er_buf_reset(&c->doc);
        er_buf_add(&c->doc, fixed[i].doc, strlen(fixed[i].doc));
        c->root_kind = fixed[i].root ? 1 : 0;
        er_buf_reset(&c->root);
        if (fixed[i].root)
            er_buf_add(&c->root, fixed[i].root, strlen(fixed[i].root));
        return;
    }
    c->recursive = er_below(r, 2);
    er_gen_json_doc(r, &c->doc, &c->is_blob);
    c->root_kind = er_below(r, 10) < 4 ? 0 : er_below(r, 12) == 0 ? 2 : 1;
    if (c->root_kind == 1)
        er_gen_json_path(r, &c->root);
}

void er_each_sql(const er_each_case *c, er_buf *sql)
{
    er_buf_reset(sql);
    er_buf_printf(sql, "SELECT key, value, type, atom, id, parent, fullkey, path, json, root, "
                       "json_array(value) FROM %s(?1%s)",
                  c->recursive ? "json_tree" : "json_each", c->root_kind ? ", ?2" : "");
}

int er_each_params(const er_each_case *c, idb_sql_value *params)
{
    idb_sql_value_init(&params[0]);
    idb_sql_value_init(&params[1]);
    if (c->is_blob)
        idb_sql_value_set_blob(&params[0], c->doc.z, (int64_t)c->doc.n);
    else
        idb_sql_value_set_text(&params[0], c->doc.z, (int64_t)c->doc.n);
    if (c->root_kind == 1)
        idb_sql_value_set_text(&params[1], c->root.z, (int64_t)c->root.n);
    return c->root_kind ? 2 : 1;
}

void er_each_free(er_each_case *c)
{
    er_buf_free(&c->doc);
    er_buf_free(&c->root);
}

void er_run_each_ingot(const er_each_case *c, er_buf *out)
{
    idb_sql_value params[2], vals[11];
    idb_json_each cur = {0};
    char *err = NULL;
    int rc, np = er_each_params(c, params);
    const idb_sql_func_def *jarray = idb_sql_func_lookup("json_array", 1, NULL);

    er_buf_reset(out);
    er_buf_add(out, "ok", 2);
    for (int i = 0; i < 11; i++)
        idb_sql_value_init(&vals[i]);
    rc = idb_json_each_open(&cur, c->recursive, &params[0], np == 2 ? &params[1] : NULL, &err);
    while (!rc && !idb_json_each_eof(&cur)) {
        for (int i = 0; i < 10 && !rc; i++)
            rc = idb_json_each_column(&cur, i, &vals[i], &err);
        if (!rc) { /* json_array(value): the value column keeps its JSON subtype */
            idb_sql_func_ctx fc = {0};
            idb_sql_value *argv[1] = {&vals[IDB_JEACH_VALUE]};
            fc.def = jarray;
            fc.result = &vals[10];
            idb_sql_value_set_null(&vals[10]);
            jarray->fn(&fc, 1, argv);
            rc = fc.rc;
            if (rc) {
                free(err);
                err = NULL;
                size_t n = strlen(fc.errmsg) + 1;
                err = malloc(n);
                if (err)
                    memcpy(err, fc.errmsg, n);
            }
            free(fc.errfree);
        }
        if (rc)
            break;
        er_buf_add(out, "[", 1);
        for (int i = 0; i < 11; i++) {
            if (i)
                er_buf_add(out, ",", 1);
            er_buf_value(out, &vals[i]);
        }
        er_buf_add(out, "]", 1);
        rc = idb_json_each_next(&cur, &err);
    }
    if (rc)
        er_buf_printf(out, " error: %s", err ? err : "out of memory");
    free(err);
    idb_json_each_close(&cur);
    for (int i = 0; i < 11; i++)
        idb_sql_value_clear(&vals[i]);
    idb_sql_value_clear(&params[0]);
    idb_sql_value_clear(&params[1]);
}
