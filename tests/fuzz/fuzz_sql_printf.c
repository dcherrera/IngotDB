/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_sql_printf.c
 * @brief libFuzzer target for printf() / format() (spec v2 §21.4): the input is TAB-separated
 *        fields, the format first, then the arguments; a field's first byte picks its type (i
 *        INTEGER, r REAL, b BLOB, n NULL, anything else TEXT including that byte). Built with
 *        ASan + UBSan under a 1 MB SQLITE_LIMIT_LENGTH; a crash, a leak, UB, a non-TEXT result,
 *        an error other than TOOBIG, or a result at or over the limit is a finding.
 *
 * @status Active (make fuzz-sql-printf; seeds in tests/fuzz/printf.seeds).
 * @issues None
 * @todo None
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/func.h"
#include "sql/num.h"
#include "sql/parse.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define MAX_ARGS 8
#define LIMIT (1 << 20)

static void field_value(const uint8_t *z, size_t n, int first, idb_sql_value *v)
{
    char tmp[64];
    size_t k = n > 1 ? (n - 1 < sizeof tmp - 1 ? n - 1 : sizeof tmp - 1) : 0;

    if (!first && n > 0 && (z[0] == 'i' || z[0] == 'r')) {
        int64_t i = 0;
        double r = 0;
        memcpy(tmp, z + 1, k);
        tmp[k] = 0;
        if (z[0] == 'i') {
            idb_sql_atoi64(tmp, (int)k, &i);
            idb_sql_value_set_int(v, i);
        } else {
            idb_sql_atof(tmp, &r);
            idb_sql_value_set_real(v, r);
        }
    } else if (!first && n > 0 && z[0] == 'b') {
        idb_sql_value_set_blob(v, z + 1, (int64_t)n - 1);
    } else if (!first && n == 1 && z[0] == 'n') {
        idb_sql_value_set_null(v);
    } else {
        idb_sql_value_set_text(v, (const char *)z, (int64_t)n);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    idb_sql_value vals[MAX_ARGS], *argv[MAX_ARGS], out;
    idb_sql_env env = {0};
    idb_sql_func_ctx c = {0};
    int argc = 0;
    size_t i = 0;

    while (i <= size && argc < MAX_ARGS) {
        size_t start = i;
        while (i < size && data[i] != '\t')
            i++;
        idb_sql_value_init(&vals[argc]);
        field_value(data + start, i - start, argc == 0, &vals[argc]);
        argv[argc] = &vals[argc];
        argc++;
        i++;
    }
    env.max_length = LIMIT;
    idb_sql_value_init(&out);
    c.def = idb_sql_func_lookup("printf", argc, NULL);
    c.result = &out;
    c.env = &env;
    if (!c.def || !c.def->fn)
        abort();
    c.def->fn(&c, argc, argv);
    if (c.rc ? c.rc != IDB_SQL_TOOBIG || !c.errmsg
             : (out.type != IDB_SQL_TEXT && out.type != IDB_SQL_NULL) || out.n >= LIMIT)
        abort();
    idb_sql_value_clear(&out);
    for (int k = 0; k < argc; k++)
        idb_sql_value_clear(&vals[k]);
    return 0;
}
