/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_row.c
 * @brief Tests the schema (table and column validation, clone, record round trip and its
 *        refusals) and row values (encode/decode, defaults for columns added later, the write
 *        type check, append records).
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>

#include "idb_row.h"
#include "idb_schema.h"

static const idb_col_def COLS[] = {
    {.name = "id", .type = IDB_INT, .flags = IDB_COL_NOT_NULL},
    {.name = "name", .type = IDB_TEXT},
    {.name = "score", .type = IDB_REAL, .dflt = {.type = IDB_REAL, .r = 1.5}},
    {.name = "data", .type = IDB_BLOB},
};

static idb_schema *one_table(void)
{
    idb_schema *s = idb_schema_new();
    idb_table_def def = {.name = "t", .cols = COLS, .ncols = 4, .nkey = 1, .flags = IDB_KEY_AUTO};

    CHECK(s != NULL);
    CHECK_EQ_INT(idb_schema_add_table(s, &def), 0);
    return s;
}

static void table_checks(void)
{
    idb_schema *s = one_table();
    idb_col_def dup[2] = {{.name = "a", .type = IDB_INT}, {.name = "a", .type = IDB_INT}};
    idb_col_def bad_type = {.name = "a", .type = 9};
    idb_col_def bad_dflt = {.name = "a", .type = IDB_INT, .dflt = {.type = IDB_TEXT}};
    idb_table_def def = {.name = "t", .cols = COLS, .ncols = 4, .nkey = 1};
    const idb_stable *t = idb_schema_table(s, "t");

    CHECK(t && t->id == 1 && t->version == 1 && s->next_obj_id == 2 && s->gen == 1);
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_EEXIST);
    def.name = "u";
    def.nkey = 0;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA);
    def.nkey = 5;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA);
    def.nkey = 2;
    def.flags = IDB_KEY_AUTO; /* auto needs one int key */
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA);
    def.flags = IDB_TABLE_SQL;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA); /* SQL: one INT NOT NULL key */
    def.flags = 0;
    def.cols = dup;
    def.ncols = 2;
    def.nkey = 1;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA);
    def.cols = &bad_type;
    def.ncols = 1;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA);
    def.cols = &bad_dflt;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ETYPE);
    def.cols = COLS;
    def.name = "";
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_ESCHEMA);
    def.name = "u";
    def.reserved[2] = &def;
    CHECK_EQ_INT(idb_schema_add_table(s, &def), IDB_EARG);
    CHECK(s->ntables == 1 && s->gen == 1);
    idb_schema_free(s);
}

static void column_add(void)
{
    idb_schema *s = one_table();
    idb_col_def nn = {.name = "nn", .type = IDB_INT, .flags = IDB_COL_NOT_NULL};
    idb_col_def ok = {.name = "tag", .type = IDB_TEXT, .dflt = {.type = IDB_TEXT, .p = "x", .len = 1}};
    const idb_stable *t;

    CHECK_EQ_INT(idb_schema_add_column(s, "nope", &ok), IDB_ENOTFOUND);
    CHECK_EQ_INT(idb_schema_add_column(s, "t", &nn), IDB_ESCHEMA); /* NOT NULL, no default */
    ok.name = "name";
    CHECK_EQ_INT(idb_schema_add_column(s, "t", &ok), IDB_ESCHEMA); /* duplicate */
    ok.name = "tag";
    CHECK_EQ_INT(idb_schema_add_column(s, "t", &ok), 0);
    t = idb_schema_table(s, "t");
    CHECK(t->ncols == 5 && t->version == 2 && t->cols[4].added == 2);
    CHECK_EQ_INT(idb_stable_ncols_at(t, 1), 4);
    CHECK_EQ_INT(idb_stable_ncols_at(t, 2), 5);
    idb_schema_free(s);
}

static void schema_record(void)
{
    idb_schema *s = one_table(), *d = NULL, *c;
    idb_col_def tag = {.name = "tag", .type = IDB_BLOB, .dflt = {.type = IDB_BLOB, .p = "\0\1", .len = 2}};
    idb_table_def def2 = {.name = "kv", .cols = COLS + 1, .ncols = 2, .nkey = 1};
    idb_buf a = {0}, b = {0};
    int refused = 0;

    CHECK_EQ_INT(idb_schema_add_column(s, "t", &tag), 0);
    CHECK_EQ_INT(idb_schema_add_table(s, &def2), 0);
    c = idb_schema_clone(s);
    CHECK(c != NULL);
    idb_schema_encode(s, &a);
    CHECK_EQ_INT(idb_schema_decode(a.p, a.len, &d), 0);
    idb_schema_encode(d, &b);
    CHECK(a.len == b.len && memcmp(a.p, b.p, a.len) == 0);
    b.len = 0;
    idb_schema_encode(c, &b);
    CHECK(a.len == b.len && memcmp(a.p, b.p, a.len) == 0);
    CHECK(idb_schema_table(d, "kv")->id == 2 && idb_schema_table(d, "t")->cols[4].dflt.len == 2);
    idb_schema_free(d);
    /* every truncation, and a byte appended, are refused */
    for (size_t cut = 0; cut < a.len; cut++) {
        d = NULL;
        refused += idb_schema_decode(a.p, cut, &d) == IDB_ECORRUPT && d == NULL;
    }
    CHECK_EQ_INT(refused, (long long)a.len);
    idb_buf_put_u8(&a, 0);
    CHECK_EQ_INT(idb_schema_decode(a.p, a.len, &d), IDB_ECORRUPT);
    idb_schema_free(s);
    idb_schema_free(c);
    idb_buf_free(&a);
    idb_buf_free(&b);
}

static void rows(void)
{
    idb_schema *s = one_table();
    const idb_stable *t = idb_schema_table(s, "t");
    idb_val row[5] = {{.type = IDB_INT, .i = 9}, {.type = IDB_TEXT, .p = "hi", .len = 2},
                      {.type = IDB_REAL, .r = -2.25}, {.type = IDB_NULL}};
    idb_val out[5];
    idb_col_def tag = {.name = "tag", .type = IDB_TEXT, .dflt = {.type = IDB_TEXT, .p = "d", .len = 1}};
    idb_buf b = {0};

    CHECK_EQ_INT(idb_row_check(t, row, 4), 0);
    row[0].type = IDB_NULL;
    CHECK_EQ_INT(idb_row_check(t, row, 4), IDB_ETYPE); /* NOT NULL key */
    row[0].type = IDB_INT;
    row[2].type = IDB_INT;
    CHECK_EQ_INT(idb_row_check(t, row, 4), IDB_ETYPE);
    row[2].type = IDB_REAL;
    CHECK_EQ_INT(idb_row_check(t, row, 5), IDB_EARG);
    idb_row_encode(&b, t, row);
    CHECK_EQ_INT(idb_row_decode(t, b.p, b.len, out), 0);
    CHECK(out[1].type == IDB_TEXT && out[1].len == 2 && memcmp(out[1].p, "hi", 2) == 0);
    CHECK(out[2].type == IDB_REAL && out[2].r == -2.25 && out[3].type == IDB_NULL);
    for (size_t cut = 0; cut < b.len; cut++)
        CHECK_EQ_INT(idb_row_decode(t, b.p, cut, out), IDB_ECORRUPT);
    /* a column added later: the old row reads its default */
    CHECK_EQ_INT(idb_schema_add_column(s, "t", &tag), 0);
    t = idb_schema_table(s, "t");
    CHECK_EQ_INT(idb_row_decode(t, b.p, b.len, out), 0);
    CHECK(out[4].type == IDB_TEXT && out[4].len == 1 && ((const char *)out[4].p)[0] == 'd');
    /* a row from a version the table does not have yet is refused */
    b.p[0] = 3;
    CHECK_EQ_INT(idb_row_decode(t, b.p, b.len, out), IDB_ECORRUPT);
    /* a stored type that does not match its column is refused */
    b.len = 0;
    idb_buf_put_uvarint(&b, 1);
    idb_row_put_val(&b, &row[0]); /* an int where name (text) belongs */
    idb_row_put_val(&b, &row[2]);
    idb_row_put_val(&b, &row[3]);
    CHECK_EQ_INT(idb_row_decode(t, b.p, b.len, out), IDB_ECORRUPT);
    idb_buf_free(&b);
    idb_schema_free(s);
}

static void appends(void)
{
    idb_schema *s = one_table();
    const idb_stable *t = idb_schema_table(s, "t");
    idb_val row[4] = {{.type = IDB_INT, .i = 1}, {.type = IDB_TEXT, .p = "ab", .len = 2},
                      {.type = IDB_NULL}, {.type = IDB_NULL}};
    idb_append_piece p1[2] = {{1, "cd", 2}, {3, "\0x", 2}}, p2 = {1, "e", 1}, bad = {0, "k", 1};
    idb_buf r1 = {0}, r2 = {0}, rb = {0};
    idb_arena a = {0};
    const uint8_t *recs[2];
    size_t lens[2];

    idb_append_encode(&r1, p1, 2);
    idb_append_encode(&r2, &p2, 1);
    recs[0] = r1.p;
    lens[0] = r1.len;
    recs[1] = r2.p;
    lens[1] = r2.len;
    CHECK_EQ_INT(idb_row_apply_appends(t, row, recs, lens, 2, &a), 0);
    CHECK(row[1].len == 5 && memcmp(row[1].p, "abcde", 5) == 0);
    CHECK(row[3].type == IDB_BLOB && row[3].len == 2 && memcmp(row[3].p, "\0x", 2) == 0);
    idb_append_encode(&rb, &bad, 1); /* a key column */
    recs[0] = rb.p;
    lens[0] = rb.len;
    CHECK_EQ_INT(idb_row_apply_appends(t, row, recs, lens, 1, &a), IDB_ECORRUPT);
    bad.col = 2; /* a real column */
    rb.len = 0;
    idb_append_encode(&rb, &bad, 1);
    recs[0] = rb.p;
    CHECK_EQ_INT(idb_row_apply_appends(t, row, recs, lens, 1, &a), IDB_ECORRUPT);
    lens[0] = r1.len - 1;
    recs[0] = r1.p;
    CHECK_EQ_INT(idb_row_apply_appends(t, row, recs, lens, 1, &a), IDB_ECORRUPT);
    idb_buf_free(&r1);
    idb_buf_free(&r2);
    idb_buf_free(&rb);
    idb_arena_free(&a);
    idb_schema_free(s);
}

IDB_TEST_MAIN("test_idb_row")
{
    table_checks();
    column_add();
    schema_record();
    rows();
    appends();
    return 0;
}
