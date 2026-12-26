/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_sql_json.c
 * @brief libFuzzer target for the JSON layer (Phase 13): the input is "doc \x1f path \x1f
 *        value \x1f doc2"; every JSON function runs on it (doc as TEXT and as BLOB, so random
 *        JSONB too), and json_each / json_tree read every column. Built with ASan + UBSan; a
 *        crash, a leak or UB is a finding, and so is a broken invariant:
 *        - JSONB the text parser writes passes the JSONB validity check (SQLite asserts this);
 *        - json() is idempotent: json(json(x)) == json(x) for text x, and its output is
 *          RFC 8259 JSON (json_valid(out, 1) is 1);
 *        - every error carries a message.
 *
 * @status Active (make fuzz-sql-json; seeds from tests/sql/expr/json.sql).
 * @issues None
 * @todo None
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/func.h"
#include "sql/json.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* Call name(args) through the registry; the result in out. Returns the error code. */
static int call(const char *name, idb_sql_value **argv, int argc, idb_sql_value *out)
{
    const idb_sql_func_def *def = idb_sql_func_lookup(name, argc, NULL);
    idb_sql_func_ctx c = {0};

    if (!def || !def->fn)
        abort();
    c.def = def;
    c.result = out;
    idb_sql_value_set_null(out);
    if (def->flags & IDB_SQL_FUNC_AGG) {
        def->fn(&c, argc, argv);
        if (!c.rc)
            def->fn(&c, argc, argv);
        int rc = c.rc;
        const char *msg = c.errmsg;
        idb_sql_func_agg_finish(&c); /* also releases the state after a step error */
        if (rc) {
            c.rc = rc;
            c.errmsg = msg;
        }
    } else {
        def->fn(&c, argc, argv);
    }
    if (c.rc && (!c.errmsg || !c.errmsg[0]))
        abort(); /* every error has a message */
    free(c.errfree);
    return c.rc;
}

static void check_parse(const char *z, int n)
{
    idb_json p = {0};

    p.json = z;
    p.njson = n;
    if (idb_json_parse_text(&p) == 0 && idb_json_validity(&p, 0, p.nblob, 0) != 0) {
        fprintf(stderr, "parser wrote invalid JSONB for: %.*s\n", n, z);
        abort();
    }
    idb_json_reset(&p);
}

static void scan(idb_sql_value *doc, idb_sql_value *root, int recursive)
{
    idb_json_each cur = {0};
    idb_sql_value v;
    char *err = NULL;
    int rows = 0;

    idb_sql_value_init(&v);
    int rc = idb_json_each_open(&cur, recursive, doc, root, &err);
    while (!rc && !idb_json_each_eof(&cur) && rows++ < 4096) {
        for (int col = 0; col < 10 && !rc; col++)
            rc = idb_json_each_column(&cur, col, &v, &err);
        if (!rc)
            rc = idb_json_each_next(&cur, &err);
    }
    if (rc == IDB_SQL_ERROR && (!err || !err[0]))
        abort();
    free(err);
    idb_json_each_close(&cur);
    idb_sql_value_clear(&v);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const char *piece[4] = {"", "$", "1", "{}"};
    size_t len[4] = {0, 1, 1, 2};
    size_t at = 0;
    idb_sql_value tdoc, bdoc, path, val, jval, doc2, key, out, out2;

    for (int k = 0; k < 4 && at <= size; k++) {
        const uint8_t *end = memchr(data + at, 0x1f, size - at);
        size_t n = end ? (size_t)(end - (data + at)) : size - at;
        piece[k] = (const char *)data + at;
        len[k] = n;
        at += n + 1;
        if (!end)
            break;
    }
    idb_sql_value *vs[] = {&tdoc, &bdoc, &path, &val, &jval, &doc2, &key, &out, &out2};
    for (size_t i = 0; i < sizeof vs / sizeof vs[0]; i++)
        idb_sql_value_init(vs[i]);
    idb_sql_value_set_text(&tdoc, piece[0], (int64_t)len[0]);
    idb_sql_value_set_blob(&bdoc, piece[0], (int64_t)len[0]);
    idb_sql_value_set_text(&path, piece[1], (int64_t)len[1]);
    idb_sql_value_set_text(&val, piece[2], (int64_t)len[2]);
    idb_sql_value_set_text(&jval, piece[2], (int64_t)len[2]);
    idb_sql_value_set_subtype(&jval, IDB_JSON_SUBTYPE);
    idb_sql_value_set_text(&doc2, piece[3], (int64_t)len[3]);
    idb_sql_value_set_text(&key, "k", 1);

    check_parse(tdoc.z, tdoc.n);
    check_parse(doc2.z, doc2.n);
    for (int d = 0; d < 2; d++) {
        idb_sql_value *doc = d ? &bdoc : &tdoc;
        idb_sql_value *a1[] = {doc}, *a2[] = {doc, &path}, *a3[] = {doc, &path, &val};
        idb_sql_value *a3j[] = {doc, &path, &jval}, *a5[] = {doc, &path, &jval, &path, &bdoc};
        idb_sql_value *ap[] = {doc, &doc2}, *ak[] = {&key, doc}, *ae[] = {doc, &path, &doc2};
        call("json", a1, 1, &out);
        call("json_valid", a1, 1, &out);
        for (int f = 1; f <= 15; f++) {
            idb_sql_value fl;
            idb_sql_value_init(&fl);
            idb_sql_value_set_int(&fl, f);
            idb_sql_value *af[] = {doc, &fl};
            call("json_valid", af, 2, &out);
        }
        call("json_type", a1, 1, &out);
        call("json_type", a2, 2, &out);
        call("json_extract", a2, 2, &out);
        call("json_extract", ae, 3, &out);
        call("->", a2, 2, &out);
        call("->>", a2, 2, &out);
        call("->", ap, 2, &out);
        call("json_array_length", a1, 1, &out);
        call("json_array_length", a2, 2, &out);
        call("json_insert", a3, 3, &out);
        call("json_replace", a3j, 3, &out);
        call("json_set", a5, 5, &out);
        call("json_set", a2, 2, &out);
        call("json_remove", a2, 2, &out);
        call("json_patch", ap, 2, &out);
        call("json_array", a2, 2, &out);
        call("json_object", ak, 2, &out);
        call("json_quote", a1, 1, &out);
        call("json_group_array", a1, 1, &out);
        call("json_group_object", ak, 2, &out);
        for (int rec = 0; rec < 2; rec++) {
            scan(doc, NULL, rec);
            scan(doc, &path, rec);
        }
    }
    /* json() is idempotent on what it accepts */
    idb_sql_value *t1[] = {&tdoc};
    if (call("json", t1, 1, &out) == IDB_SQL_OK && out.type == IDB_SQL_TEXT) {
        idb_sql_value *t2[] = {&out};
        if (call("json", t2, 1, &out2) != IDB_SQL_OK || out2.type != IDB_SQL_TEXT ||
            out2.n != out.n || memcmp(out2.z, out.z, (size_t)out.n) != 0) {
            fprintf(stderr, "json() not idempotent: %.*s -> %.*s\n", out.n, out.z, out2.n, out2.z);
            abort();
        }
        if (call("json_valid", t2, 1, &out2) != IDB_SQL_OK || out2.type != IDB_SQL_INTEGER ||
            out2.i != 1) {
            fprintf(stderr, "json() output is not RFC 8259 JSON: %.*s\n", out.n, out.z);
            abort();
        }
    }
    for (size_t i = 0; i < sizeof vs / sizeof vs[0]; i++)
        idb_sql_value_clear(vs[i]);
    return 0;
}
