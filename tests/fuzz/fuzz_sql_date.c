/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_sql_date.c
 * @brief libFuzzer target for the date/time functions (spec v2 §21.4): the input is TAB-separated
 *        fields (the first byte picks the function, then the arguments as TEXT, a field that
 *        starts with '#' as the REAL it reads as). Built with ASan + UBSan; a crash, a leak, UB,
 *        a wrong result type or a datetime() whose text does not read back stably is a finding.
 *
 * @status Active (make fuzz-sql-date; seeds in tests/fuzz/date.seeds).
 * @issues None
 * @todo None
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sql/func.h"
#include "sql/num.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define MAX_ARGS 8

static const char *const names[] = {"date", "time", "datetime", "julianday", "unixepoch",
                                    "strftime", "timediff", "current_timestamp"};

static int64_t fixed_now(void *user)
{
    (void)user;
    return INT64_C(212664971045678);
}

/* Call name(argv) with a pinned clock; the result in out (rc returned). */
static int call(const char *name, int argc, idb_sql_value **argv, idb_sql_value *out)
{
    idb_sql_env env = {0};
    idb_sql_func_ctx c = {0};
    const idb_sql_func_def *d = idb_sql_func_lookup(name, argc, NULL);

    if (!d || !d->fn)
        return -1;
    env.now = fixed_now;
    env.max_length = 1 << 20;
    c.def = d;
    c.result = out;
    c.env = &env;
    idb_sql_value_set_null(out);
    d->fn(&c, argc, argv);
    if (c.rc && (!c.errmsg || !c.errmsg[0]))
        abort(); /* every error has a message */
    return c.rc;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    idb_sql_value vals[MAX_ARGS], *argv[MAX_ARGS], out, again;
    int argc = 0, nparsed;
    size_t i = 1, start;

    if (size == 0)
        return 0;
    const char *name = names[data[0] % 8];
    while (i <= size && argc < MAX_ARGS) {
        start = i;
        while (i < size && data[i] != '\t')
            i++;
        idb_sql_value_init(&vals[argc]);
        if (i > start && data[start] == '#') {
            char tmp[64];
            size_t n = i - start - 1 < sizeof tmp - 1 ? i - start - 1 : sizeof tmp - 1;
            double r = 0;
            memcpy(tmp, data + start + 1, n);
            tmp[n] = 0;
            idb_sql_atof(tmp, &r);
            idb_sql_value_set_real(&vals[argc], r);
        } else {
            idb_sql_value_set_text(&vals[argc], (const char *)data + start, (int64_t)(i - start));
        }
        argv[argc] = &vals[argc];
        argc++;
        i++;
        if (i > size)
            break;
    }
    nparsed = argc;
    if (data[0] % 8 == 7)
        argc = 0; /* current_timestamp takes no arguments */
    if (data[0] % 8 == 6 && argc != 2)
        argc = argc > 2 ? 2 : 0; /* timediff takes two */
    idb_sql_value_init(&out);
    idb_sql_value_init(&again);
    if (call(name, argc, argv, &out) == 0) {
        int t = out.type;
        if (strcmp(name, "julianday") == 0 ? t != IDB_SQL_FLOAT && t != IDB_SQL_NULL
            : strcmp(name, "unixepoch") == 0 ? t == IDB_SQL_TEXT || t == IDB_SQL_BLOB
                                              : t != IDB_SQL_TEXT && t != IDB_SQL_NULL)
            abort();
        if (strcmp(name, "datetime") == 0 && t == IDB_SQL_TEXT) {
            /* datetime's text reads back, and once read it is stable (a day past the month end is
             * kept with a modifier, as SQLite does, and normalized when read alone) */
            idb_sql_value *one = &out, twice;
            idb_sql_value_init(&twice);
            if (call("datetime", 1, &one, &again) != 0 || again.type != IDB_SQL_TEXT)
                abort();
            one = &again;
            if (call("datetime", 1, &one, &twice) != 0 || twice.type != IDB_SQL_TEXT ||
                twice.n != again.n || memcmp(twice.z, again.z, (size_t)again.n) != 0)
                abort();
            idb_sql_value_clear(&twice);
        }
    }
    idb_sql_value_clear(&out);
    idb_sql_value_clear(&again);
    for (int k = 0; k < nparsed; k++)
        idb_sql_value_clear(&vals[k]);
    return 0;
}
