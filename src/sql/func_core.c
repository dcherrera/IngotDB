/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_core.c
 * @brief The core scalar functions (spec v2 §21.4, v3 §32.3) as SQLite 3.54.0's func.c defines
 *        them: typeof, length, octet_length, abs, instr, round, upper, lower, hex, unhex, quote,
 *        unicode, char, zeroblob, random, randomblob, sign, nullif, scalar min/max, the session
 *        functions, and the inline ones (coalesce, ifnull, iif, if, likely, unlikely, likelihood).
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/fmt_real.h"
#include "sql/func.h"
#include "sql/num.h"
#include "sql/parse.h"
#include "sql/utf8.h"

static const char hexdigits[] = "0123456789ABCDEF";

static void typeof_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    static const char *const names[] = {"integer", "real", "text", "blob", "null"};
    const char *n = names[argv[0]->type - 1];

    (void)argc;
    idb_sql_value_set_static(c->result, IDB_SQL_TEXT, n, (int)strlen(n));
}

static void length_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    switch (argv[0]->type) {
    case IDB_SQL_BLOB:
    case IDB_SQL_INTEGER:
    case IDB_SQL_FLOAT:
        idb_sql_value_set_int(c->result, idb_sql_value_bytes(argv[0]));
        break;
    case IDB_SQL_TEXT: {
        const unsigned char *z = (const unsigned char *)argv[0]->z, *z0 = z;
        for (;;) {
            if ((unsigned char)(z[0] - 1) < 0x7f) {
                z++;
            } else if (z[0] == 0) {
                break;
            } else {
                z++;
                while ((z[0] & 0xc0) == 0x80) {
                    z++;
                    z0++;
                }
            }
        }
        idb_sql_value_set_int(c->result, z - z0);
        break;
    }
    default:
        break;
    }
}

static void octet_length_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    if (argv[0]->type != IDB_SQL_NULL)
        idb_sql_value_set_int(c->result, idb_sql_value_bytes(argv[0]));
}

static void abs_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    if (argv[0]->type == IDB_SQL_INTEGER) {
        int64_t i = argv[0]->i;
        if (i == IDB_SQL_I64_MIN) {
            idb_sql_func_error(c, IDB_SQL_ERROR, "integer overflow");
            return;
        }
        idb_sql_value_set_int(c->result, i < 0 ? -i : i);
    } else if (argv[0]->type != IDB_SQL_NULL) {
        double r = idb_sql_value_double(argv[0]);
        idb_sql_value_set_real(c->result, r < 0 ? -r : r);
    }
}

static void instr_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_sql_value *h = argv[0], *nd = argv[1];
    int is_text, n = 1;

    (void)argc;
    if (h->type == IDB_SQL_NULL || nd->type == IDB_SQL_NULL)
        return;
    int nh = idb_sql_value_bytes(h), nn = idb_sql_value_bytes(nd);
    if (nn > 0) {
        const unsigned char *zh, *zn;
        if (idb_sql_value_expand(h) || idb_sql_value_expand(nd)) {
            idb_sql_func_result_rc(c, IDB_SQL_NOMEM);
            return;
        }
        /* text, or both blobs: bytes; one blob with a non-blob: both as text (same bytes) */
        is_text = !(h->type == IDB_SQL_BLOB && nd->type == IDB_SQL_BLOB);
        zh = (const unsigned char *)idb_sql_func_arg_text(c, h);
        zn = (const unsigned char *)idb_sql_func_arg_text(c, nd);
        if (!zh || !zn)
            return;
        while (nn <= nh && (zh[0] != zn[0] || memcmp(zh, zn, (size_t)nn) != 0)) {
            n++;
            do {
                nh--;
                zh++;
            } while (is_text && (zh[0] & 0xc0) == 0x80);
        }
        if (nn > nh)
            n = 0;
    }
    idb_sql_value_set_int(c->result, n);
}

static void round_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int64_t n = 0;
    double r;

    if (argc == 2) {
        if (argv[1]->type == IDB_SQL_NULL)
            return;
        n = idb_sql_value_int64(argv[1]);
        n = n > 30 ? 30 : n < 0 ? 0 : n;
    }
    if (argv[0]->type == IDB_SQL_NULL)
        return;
    r = idb_sql_value_double(argv[0]);
    if (r < -4503599627370496.0 || r > 4503599627370496.0) {
        /* no fractional part */
    } else if (n == 0) {
        r = (double)((int64_t)(r + (r < 0 ? -0.5 : 0.5)));
    } else {
        char buf[64];
        idb_sql_sbuf b;
        sb_init(&b, buf, sizeof buf);
        idb_sql_fmt_real(&b, r, 'f', (int)n, IDB_SQL_FMT_ALT2);
        idb_sql_atof(buf, &r);
    }
    idb_sql_value_set_real(c->result, r);
}

static void case_fn(idb_sql_func_ctx *c, idb_sql_value *v, int upper)
{
    const char *z = idb_sql_func_arg_text(c, v);
    if (!z)
        return;
    int n = idb_sql_value_bytes(v);
    char *out = idb_sql_func_malloc(c, n);
    if (!out)
        return;
    for (int i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)z[i];
        if (upper && ch >= 'a' && ch <= 'z')
            ch = (unsigned char)(ch - 32);
        else if (!upper && ch >= 'A' && ch <= 'Z')
            ch = (unsigned char)(ch + 32);
        out[i] = (char)ch;
    }
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, n));
}

static void upper_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    case_fn(c, argv[0], 1);
}

static void lower_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    case_fn(c, argv[0], 0);
}

static void hex_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    const unsigned char *p = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
    int n = idb_sql_value_bytes(argv[0]);
    if (c->rc)
        return;
    char *out = idb_sql_func_malloc(c, (int64_t)n * 2);
    if (!out)
        return;
    for (int i = 0; i < n; i++) {
        out[2 * i] = hexdigits[(p[i] >> 4) & 0xf];
        out[2 * i + 1] = hexdigits[p[i] & 0xf];
    }
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, (int64_t)n * 2));
}

static int str_contains_char(const unsigned char *z, int n, uint32_t ch)
{
    const unsigned char *end = z + n;

    while (z < end) {
        uint32_t t = z[0] < 0x80 ? *(z++) : idb_sql_utf8_read(&z);
        if (t == ch)
            return 1;
    }
    return 0;
}

static void unhex_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    const unsigned char *pass = (const unsigned char *)"";
    int npass = 0;
    const unsigned char *zh = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
    int nh = idb_sql_value_bytes(argv[0]);

    if (argc == 2) {
        pass = (const unsigned char *)idb_sql_func_arg_text(c, argv[1]);
        npass = idb_sql_value_bytes(argv[1]);
    }
    if (!zh || !pass)
        return;
    char *out = idb_sql_func_malloc(c, nh / 2 + 1), *p = out;
    if (!out)
        return;
    unsigned char ch, d;
    while ((ch = *zh) != 0) {
        while (!idb_sql_isxdigit(ch)) {
            uint32_t u = zh[0] < 0x80 ? *(zh++) : idb_sql_utf8_read(&zh);
            if (!str_contains_char(pass, npass, u)) {
                free(out);
                return;
            }
            ch = *zh;
            if (ch == 0)
                goto done;
        }
        zh++;
        d = *(zh++);
        if (!idb_sql_isxdigit(d)) {
            free(out);
            return;
        }
        *(p++) = (char)((idb_sql_hex_to_int(ch) << 4) | idb_sql_hex_to_int(d));
    }
done:
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_BLOB, out, p - out));
}

/* quote(): "%!0.17g" for REAL, X'..' for BLOB, '..' with '' for TEXT (up to a NUL), NULL. */
static void quote_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    idb_sql_value *v = argv[0];
    char num[64];
    (void)argc;

    switch (v->type) {
    case IDB_SQL_FLOAT: {
        idb_sql_sbuf b;
        sb_init(&b, num, sizeof num);
        idb_sql_fmt_real(&b, v->r, 'g', 17, IDB_SQL_FMT_ALT2 | IDB_SQL_FMT_ZEROPAD);
        idb_sql_func_result_rc(c, idb_sql_value_set_text(c->result, num, (int64_t)b.len));
        return;
    }
    case IDB_SQL_INTEGER:
        idb_sql_func_result_rc(c, idb_sql_value_set_text(c->result, num, idb_sql_i64_to_text(v->i, num)));
        return;
    case IDB_SQL_BLOB: {
        if (idb_sql_value_expand(v)) {
            idb_sql_func_result_rc(c, IDB_SQL_NOMEM);
            return;
        }
        char *out = idb_sql_func_malloc(c, (int64_t)v->n * 2 + 3);
        if (!out)
            return;
        out[0] = 'X';
        out[1] = '\'';
        for (int i = 0; i < v->n; i++) {
            out[2 + 2 * i] = hexdigits[((unsigned char)v->z[i] >> 4) & 0xf];
            out[3 + 2 * i] = hexdigits[(unsigned char)v->z[i] & 0xf];
        }
        out[2 + 2 * (int64_t)v->n] = '\'';
        idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, (int64_t)v->n * 2 + 3));
        return;
    }
    case IDB_SQL_TEXT: {
        size_t n = strlen(v->z), q = 0;
        for (size_t i = 0; i < n; i++)
            q += v->z[i] == '\'';
        char *out = idb_sql_func_malloc(c, (int64_t)(n + q + 2)), *o = out;
        if (!out)
            return;
        *o++ = '\'';
        for (size_t i = 0; i < n; i++) {
            *o++ = v->z[i];
            if (v->z[i] == '\'')
                *o++ = '\'';
        }
        *o++ = '\'';
        idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, o - out));
        return;
    }
    default:
        idb_sql_value_set_static(c->result, IDB_SQL_TEXT, "NULL", 4);
        return;
    }
}

static void unicode_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    const unsigned char *z = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
    if (z && z[0])
        idb_sql_value_set_int(c->result, idb_sql_utf8_read(&z));
}

static void char_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    char *out = idb_sql_func_malloc(c, (int64_t)argc * 4);
    unsigned char *o = (unsigned char *)out;

    if (!out)
        return;
    for (int i = 0; i < argc; i++) {
        int64_t x = idb_sql_value_int64(argv[i]);
        if (x < 0 || x > 0x10ffff)
            x = 0xfffd;
        o += idb_sql_utf8_write(o, (uint32_t)(x & 0x1fffff));
    }
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, (char *)o - out));
}

static void zeroblob_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    int64_t n = idb_sql_value_int64(argv[0]);
    idb_sql_func_result_rc(c, idb_sql_value_set_zeroblob(c->result, n < 0 ? 0 : n));
}

static void random_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    uint64_t u = idb_sql_func_random64(c->env);
    int64_t r;

    (void)argc;
    (void)argv;
    memcpy(&r, &u, sizeof r);
    if (r < 0)
        r = -(r & IDB_SQL_I64_MAX);
    idb_sql_value_set_int(c->result, r);
}

static void randomblob_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    int64_t n = idb_sql_value_int64(argv[0]);
    if (n < 1)
        n = 1;
    char *out = idb_sql_func_malloc(c, n);
    if (!out)
        return;
    for (int64_t i = 0; i < n; i += 8) {
        uint64_t u = idb_sql_func_random64(c->env);
        memcpy(out + i, &u, (size_t)(n - i < 8 ? n - i : 8));
    }
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_BLOB, out, n));
}

static void sign_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    int t = idb_sql_value_numeric_type(argv[0]);
    if (t != IDB_SQL_INTEGER && t != IDB_SQL_FLOAT)
        return;
    double x = idb_sql_value_double(argv[0]);
    idb_sql_value_set_int(c->result, x < 0.0 ? -1 : x > 0.0 ? 1 : 0);
}

static void nullif_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    if (idb_sql_value_compare(argv[0], argv[1], c->coll) != 0)
        idb_sql_func_result_rc(c, idb_sql_value_copy(c->result, argv[0]));
}

/* Scalar min (user 0) / max (user 1): NULL if any argument is NULL; ties take the later one. */
static void minmax_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int mask = c->def->user ? -1 : 0, best = 0;

    if (argv[0]->type == IDB_SQL_NULL)
        return;
    for (int i = 1; i < argc; i++) {
        if (argv[i]->type == IDB_SQL_NULL)
            return;
        if ((idb_sql_value_compare(argv[best], argv[i], c->coll) ^ mask) >= 0)
            best = i;
    }
    idb_sql_func_result_rc(c, idb_sql_value_copy(c->result, argv[best]));
}

static void last_insert_rowid_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    (void)argv;
    idb_sql_value_set_int(c->result, c->env ? c->env->last_insert_rowid : 0);
}

static void changes_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    (void)argv;
    idb_sql_value_set_int(c->result, c->env ? c->env->changes : 0);
}

static void total_changes_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    (void)argv;
    idb_sql_value_set_int(c->result, c->env ? c->env->total_changes : 0);
}

/* Inline functions: the evaluator runs them (no body is called). */
static void inline_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)c;
    (void)argc;
    (void)argv;
}

#define K IDB_SQL_FUNC_CONST
const idb_sql_func_def idb_sql_func_core[] = {
    {"typeof", 1, 1, K, 0, typeof_fn, NULL},
    {"length", 1, 1, K, 0, length_fn, NULL},
    {"octet_length", 1, 1, K, 0, octet_length_fn, NULL},
    {"abs", 1, 1, K, 0, abs_fn, NULL},
    {"instr", 2, 2, K, 0, instr_fn, NULL},
    {"round", 1, 1, K, 0, round_fn, NULL},
    {"round", 2, 2, K, 0, round_fn, NULL},
    {"upper", 1, 1, K, 0, upper_fn, NULL},
    {"lower", 1, 1, K, 0, lower_fn, NULL},
    {"hex", 1, 1, K, 0, hex_fn, NULL},
    {"unhex", 1, 1, K, 0, unhex_fn, NULL},
    {"unhex", 2, 2, K, 0, unhex_fn, NULL},
    {"quote", 1, 1, K, 0, quote_fn, NULL},
    {"unicode", 1, 1, K, 0, unicode_fn, NULL},
    {"char", 0, -1, K, 0, char_fn, NULL},
    {"zeroblob", 1, 1, K, 0, zeroblob_fn, NULL},
    {"random", 0, 0, 0, 0, random_fn, NULL},
    {"randomblob", 1, 1, 0, 0, randomblob_fn, NULL},
    {"sign", 1, 1, K, 0, sign_fn, NULL},
    {"nullif", 2, 2, K | IDB_SQL_FUNC_NEEDCOLL, 0, nullif_fn, NULL},
    {"min", 1, -1, K | IDB_SQL_FUNC_NEEDCOLL, 0, minmax_fn, NULL},
    {"max", 1, -1, K | IDB_SQL_FUNC_NEEDCOLL, 1, minmax_fn, NULL},
    {"last_insert_rowid", 0, 0, 0, 0, last_insert_rowid_fn, NULL},
    {"changes", 0, 0, 0, 0, changes_fn, NULL},
    {"total_changes", 0, 0, 0, 0, total_changes_fn, NULL},
    {"coalesce", 2, -1, K | IDB_SQL_FUNC_COALESCE, 0, inline_fn, NULL},
    {"ifnull", 2, 2, K | IDB_SQL_FUNC_COALESCE, 0, inline_fn, NULL},
    {"iif", 2, -1, K | IDB_SQL_FUNC_IIF, 0, inline_fn, NULL},
    {"if", 2, -1, K | IDB_SQL_FUNC_IIF, 0, inline_fn, NULL},
    {"unlikely", 1, 1, K | IDB_SQL_FUNC_UNLIKELY, 0, inline_fn, NULL},
    {"likelihood", 2, 2, K | IDB_SQL_FUNC_UNLIKELY, 0, inline_fn, NULL},
    {"likely", 1, 1, K | IDB_SQL_FUNC_UNLIKELY, 0, inline_fn, NULL},
};
const int idb_sql_func_core_count = (int)(sizeof idb_sql_func_core / sizeof idb_sql_func_core[0]);
