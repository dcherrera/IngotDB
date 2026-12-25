/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file func_text.c
 * @brief Text functions (spec v2 §22.5): like, glob (also the LIKE / GLOB operators), trim,
 *        ltrim, rtrim, replace, substr / substring, concat, concat_ws; SQLite 3.54.0's func.c.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * LIKE folds ASCII letters only; GLOB is case-sensitive with [...] sets; both read characters
 * with SQLite's lenient UTF-8 reader and stop at a NUL. Pattern length is capped at
 * SQLITE_LIMIT_LIKE_PATTERN_LENGTH (50000 bytes), as SQLite does.
 */
#include <stdlib.h>
#include <string.h>

#include "sql/func.h"
#include "sql/num.h"
#include "sql/parse.h"
#include "sql/utf8.h"

#define LIKE_PATTERN_MAX 50000

enum { MATCH = 0, NOMATCH = 1, NOWILDCARDMATCH = 2 };

typedef struct {
    uint32_t match_all, match_one, match_set; /* '%' or '*', '_' or '?', '[' or 0 */
    int nocase;
} pattern_info;

static uint32_t rd(const unsigned char **z)
{
    return (*z)[0] < 0x80 ? *((*z)++) : idb_sql_utf8_read(z);
}

static int to_lower(uint32_t c)
{
    return c >= 'A' && c <= 'Z' ? (int)c + 32 : (int)c;
}

static int to_upper(uint32_t c)
{
    return c >= 'a' && c <= 'z' ? (int)c - 32 : (int)c;
}

static int pattern_compare(const unsigned char *pat, const unsigned char *str,
                           const pattern_info *pi, uint32_t other);

/* "*" / "%" in the pattern: try every place the rest can start. */
static int match_star(const unsigned char *pat, const unsigned char *str, const pattern_info *pi,
                      uint32_t other)
{
    uint32_t c, c2;

    while ((c = rd(&pat)) == pi->match_all || (c == pi->match_one && pi->match_one != 0)) {
        if (c == pi->match_one && idb_sql_utf8_read(&str) == 0)
            return NOWILDCARDMATCH;
    }
    if (c == 0)
        return MATCH;
    if (c == other) {
        if (pi->match_set == 0) {
            c = idb_sql_utf8_read(&pat);
            if (c == 0)
                return NOWILDCARDMATCH;
        } else {
            while (*str) {
                int m = pattern_compare(&pat[-1], str, pi, other);
                if (m != NOMATCH)
                    return m;
                str = idb_sql_utf8_skip(str);
            }
            return NOWILDCARDMATCH;
        }
    }
    if (c < 0x80) {
        char stop[3];
        if (pi->nocase) {
            stop[0] = (char)to_upper(c);
            stop[1] = (char)to_lower(c);
            stop[2] = 0;
        } else {
            stop[0] = (char)c;
            stop[1] = 0;
        }
        for (;;) {
            str += strcspn((const char *)str, stop);
            if (str[0] == 0)
                break;
            str++;
            int m = pattern_compare(pat, str, pi, other);
            if (m != NOMATCH)
                return m;
        }
    } else {
        while ((c2 = rd(&str)) != 0) {
            if (c2 != c)
                continue;
            int m = pattern_compare(pat, str, pi, other);
            if (m != NOMATCH)
                return m;
        }
    }
    return NOWILDCARDMATCH;
}

/* A GLOB "[...]" set at pat (just past '['): 1 when c is in it; *ok = 0 if the set never closes. */
static int match_set(const unsigned char **pp, uint32_t c, int *ok)
{
    const unsigned char *pat = *pp;
    uint32_t prior = 0, c2 = idb_sql_utf8_read(&pat);
    int seen = 0, invert = 0;

    if (c2 == '^') {
        invert = 1;
        c2 = idb_sql_utf8_read(&pat);
    }
    if (c2 == ']') {
        if (c == ']')
            seen = 1;
        c2 = idb_sql_utf8_read(&pat);
    }
    while (c2 && c2 != ']') {
        if (c2 == '-' && pat[0] != ']' && pat[0] != 0 && prior > 0) {
            c2 = idb_sql_utf8_read(&pat);
            if (c >= prior && c <= c2)
                seen = 1;
            prior = 0;
        } else {
            if (c == c2)
                seen = 1;
            prior = c2;
        }
        c2 = idb_sql_utf8_read(&pat);
    }
    *pp = pat;
    *ok = c2 != 0;
    return seen ^ invert;
}

static int pattern_compare(const unsigned char *pat, const unsigned char *str,
                           const pattern_info *pi, uint32_t other)
{
    const unsigned char *escaped = NULL;
    uint32_t c, c2;

    while ((c = rd(&pat)) != 0) {
        if (c == pi->match_all)
            return match_star(pat, str, pi, other);
        if (c == other) {
            if (pi->match_set == 0) {
                c = idb_sql_utf8_read(&pat);
                if (c == 0)
                    return NOMATCH;
                escaped = pat;
            } else {
                int ok;
                c = idb_sql_utf8_read(&str);
                if (c == 0)
                    return NOMATCH;
                if (!match_set(&pat, c, &ok) || !ok)
                    return NOMATCH;
                continue;
            }
        }
        c2 = rd(&str);
        if (c == c2)
            continue;
        if (pi->nocase && to_lower(c) == to_lower(c2) && c < 0x80 && c2 < 0x80)
            continue;
        if (c == pi->match_one && pat != escaped && c2 != 0)
            continue;
        return NOMATCH;
    }
    return *str == 0 ? MATCH : NOMATCH;
}

/* like(pattern, string [, escape]) (user 0) and glob(pattern, string) (user 1). */
static void like_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    pattern_info pi = c->def->user ? (pattern_info){'*', '?', '[', 0} : (pattern_info){'%', '_', 0, 1};
    uint32_t escape;

    if (idb_sql_value_bytes(argv[0]) > LIKE_PATTERN_MAX) {
        idb_sql_func_error(c, IDB_SQL_ERROR, "LIKE or GLOB pattern too complex");
        return;
    }
    if (argc == 3) {
        const unsigned char *e = (const unsigned char *)idb_sql_func_arg_text(c, argv[2]);
        if (!e)
            return;
        int nchars = 0;
        for (const unsigned char *z = e; *z; z = idb_sql_utf8_skip(z))
            nchars++;
        if (nchars != 1) {
            idb_sql_func_error(c, IDB_SQL_ERROR, "ESCAPE expression must be a single character");
            return;
        }
        escape = idb_sql_utf8_read(&e);
        if (escape == pi.match_all)
            pi.match_all = 0;
        if (escape == pi.match_one)
            pi.match_one = 0;
    } else {
        escape = pi.match_set;
    }
    const unsigned char *pat = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
    const unsigned char *str = (const unsigned char *)idb_sql_func_arg_text(c, argv[1]);
    if (pat && str)
        idb_sql_value_set_int(c->result, pattern_compare(pat, str, &pi, escape) == MATCH);
}

/* trim (user 3), ltrim (1), rtrim (2): remove characters of the set (default " ") from the ends. */
static void trim_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    static const unsigned char space[] = " ";
    const unsigned char *in, *set = space, *chars[64], **azchar = chars;
    unsigned lens[64], *alen = lens;
    unsigned nin;
    int nchar = 1, side = c->def->user;

    if (argv[0]->type == IDB_SQL_NULL)
        return;
    in = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
    if (!in)
        return;
    nin = (unsigned)idb_sql_value_bytes(argv[0]);
    if (argc == 2) {
        set = (const unsigned char *)idb_sql_func_arg_text(c, argv[1]);
        if (!set)
            return;
        nchar = 0;
        for (const unsigned char *z = set; *z; z = idb_sql_utf8_skip(z))
            nchar++;
        if (nchar > 64) {
            azchar = malloc((size_t)nchar * (sizeof *azchar + sizeof *alen));
            if (!azchar) {
                idb_sql_func_result_rc(c, IDB_SQL_NOMEM);
                return;
            }
            alen = (unsigned *)(void *)(azchar + nchar);
        }
    }
    const unsigned char *z = set;
    for (int i = 0; i < nchar; i++) {
        azchar[i] = z;
        z = idb_sql_utf8_skip(z);
        alen[i] = (unsigned)(z - azchar[i]);
    }
    if (nchar > 0) {
        int i;
        while ((side & 1) && nin > 0) {
            for (i = 0; i < nchar && !(alen[i] <= nin && memcmp(in, azchar[i], alen[i]) == 0); i++) {
            }
            if (i >= nchar)
                break;
            in += alen[i];
            nin -= alen[i];
        }
        while ((side & 2) && nin > 0) {
            for (i = 0; i < nchar && !(alen[i] <= nin && memcmp(&in[nin - alen[i]], azchar[i], alen[i]) == 0); i++) {
            }
            if (i >= nchar)
                break;
            nin -= alen[i];
        }
    }
    if (azchar != chars)
        free(azchar);
    idb_sql_func_result_rc(c, idb_sql_value_set_text(c->result, (const char *)in, nin));
}

static void replace_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    (void)argc;
    const unsigned char *str = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
    if (!str)
        return;
    int nstr = idb_sql_value_bytes(argv[0]);
    const unsigned char *pat = (const unsigned char *)idb_sql_func_arg_text(c, argv[1]);
    if (!pat)
        return;
    if (pat[0] == 0) {
        idb_sql_func_result_rc(c, idb_sql_value_set_text(c->result, (const char *)str, nstr));
        return;
    }
    int npat = idb_sql_value_bytes(argv[1]);
    const unsigned char *rep = (const unsigned char *)idb_sql_func_arg_text(c, argv[2]);
    if (!rep)
        return;
    int nrep = idb_sql_value_bytes(argv[2]);
    int64_t count = 0, nout, i, j;

    for (i = 0; i <= (int64_t)nstr - npat; i++) {
        if (str[i] == pat[0] && memcmp(&str[i], pat, (size_t)npat) == 0) {
            count++;
            i += npat - 1;
        }
    }
    nout = nstr + count * (nrep - npat);
    char *out = idb_sql_func_malloc(c, nout);
    if (!out)
        return;
    for (i = j = 0; i <= (int64_t)nstr - npat; i++) {
        if (str[i] != pat[0] || memcmp(&str[i], pat, (size_t)npat) != 0) {
            out[j++] = (char)str[i];
        } else {
            memcpy(&out[j], rep, (size_t)nrep);
            j += nrep;
            i += npat - 1;
        }
    }
    memcpy(&out[j], &str[i], (size_t)(nstr - i));
    j += nstr - i;
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, j));
}

/* Skip n characters of text the way substr counts them (stops at a NUL). */
static const unsigned char *skip_chars(const unsigned char *z, int64_t n)
{
    for (; n > 0; n--) {
        if ((unsigned char)(z[0] - 1) < 0x7f) {
            z++;
        } else if (z[0] == 0) {
            break;
        } else {
            do
                z++;
            while ((z[0] & 0xc0) == 0x80);
        }
    }
    return z;
}

static void substr_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    const unsigned char *z;
    int64_t p1, p2, len = 0;
    int type0 = argv[0]->type;

    p1 = idb_sql_value_int64(argv[1]);
    if (type0 == IDB_SQL_BLOB) {
        if (idb_sql_value_expand(argv[0])) {
            idb_sql_func_result_rc(c, IDB_SQL_NOMEM);
            return;
        }
        len = argv[0]->n;
        z = (const unsigned char *)argv[0]->z;
        if (len == 0)
            return; /* sqlite3_value_blob of an empty blob is NULL */
    } else {
        z = (const unsigned char *)idb_sql_func_arg_text(c, argv[0]);
        if (!z)
            return;
        if (p1 < 0)
            for (const unsigned char *z2 = z; *z2; len++)
                z2 = idb_sql_utf8_skip(z2);
    }
    if (argc == 3) {
        p2 = idb_sql_value_int64(argv[2]);
        if (p2 == 0 && argv[2]->type == IDB_SQL_NULL)
            return;
    } else {
        p2 = IDB_SQL_I64_MAX;
    }
    if (p1 == 0 && argv[1]->type == IDB_SQL_NULL)
        return;
    if (p1 < 0) {
        p1 += len;
        if (p1 < 0) {
            p2 = p2 < 0 ? 0 : p2 + p1;
            p1 = 0;
        }
    } else if (p1 > 0) {
        p1--;
    } else if (p2 > 0) {
        p2--;
    }
    if (p2 < 0) {
        p2 = p2 < -p1 ? p1 : -p2;
        p1 -= p2;
    }
    if (type0 != IDB_SQL_BLOB) {
        z = skip_chars(z, p1);
        const unsigned char *z2 = skip_chars(z, p2);
        idb_sql_func_result_rc(c, idb_sql_value_set_text(c->result, (const char *)z, z2 - z));
    } else {
        if (p1 >= len)
            p1 = p2 = 0;
        else if (p2 > len - p1)
            p2 = len - p1;
        idb_sql_func_result_rc(c, idb_sql_value_set_blob(c->result, z ? z + p1 : z, p2));
    }
}

static void concat_core(idb_sql_func_ctx *c, int argc, idb_sql_value **argv, const char *sep,
                        int nsep)
{
    int64_t n = 0, j = 0;
    int any = 0;

    for (int i = 0; i < argc; i++)
        n += idb_sql_value_bytes(argv[i]);
    n += (int64_t)(argc - 1) * nsep;
    char *out = idb_sql_func_malloc(c, n);
    if (!out)
        return;
    for (int i = 0; i < argc; i++) {
        if (argv[i]->type == IDB_SQL_NULL)
            continue;
        int k = idb_sql_value_bytes(argv[i]);
        const char *v = idb_sql_func_arg_text(c, argv[i]);
        if (!v) {
            free(out);
            return;
        }
        if (any && nsep > 0) {
            memcpy(&out[j], sep, (size_t)nsep);
            j += nsep;
        }
        memcpy(&out[j], v, (size_t)k);
        j += k;
        any = 1;
    }
    idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, out, j));
}

static void concat_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    concat_core(c, argc, argv, "", 0);
}

static void concat_ws_fn(idb_sql_func_ctx *c, int argc, idb_sql_value **argv)
{
    int nsep = idb_sql_value_bytes(argv[0]);
    const char *sep = idb_sql_func_arg_text(c, argv[0]);

    if (sep)
        concat_core(c, argc - 1, argv + 1, sep, nsep);
}

#define K IDB_SQL_FUNC_CONST
const idb_sql_func_def idb_sql_func_text[] = {
    {"like", 2, 2, K, 0, like_fn, NULL},
    {"like", 3, 3, K, 0, like_fn, NULL},
    {"glob", 2, 2, K, 1, like_fn, NULL},
    {"ltrim", 1, 1, K, 1, trim_fn, NULL},
    {"ltrim", 2, 2, K, 1, trim_fn, NULL},
    {"rtrim", 1, 1, K, 2, trim_fn, NULL},
    {"rtrim", 2, 2, K, 2, trim_fn, NULL},
    {"trim", 1, 1, K, 3, trim_fn, NULL},
    {"trim", 2, 2, K, 3, trim_fn, NULL},
    {"replace", 3, 3, K, 0, replace_fn, NULL},
    {"substr", 2, 2, K, 0, substr_fn, NULL},
    {"substr", 3, 3, K, 0, substr_fn, NULL},
    {"substring", 2, 2, K, 0, substr_fn, NULL},
    {"substring", 3, 3, K, 0, substr_fn, NULL},
    {"concat", 1, -1, K, 0, concat_fn, NULL},
    {"concat_ws", 2, -1, K, 0, concat_ws_fn, NULL},
};
const int idb_sql_func_text_count = (int)(sizeof idb_sql_func_text / sizeof idb_sql_func_text[0]);
