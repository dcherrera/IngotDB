/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_config.c
 * @brief fts5(...) table options (fts.h), parsed as SQLite 3.54.0's fts5_config.c parses them:
 *        the same words, quotes, option-name prefixes, checks, order and messages.
 *
 * @status Complete for Phase 19b. Options Phase 40 builds parse as FTS5 parses them (so their
 *         errors are FTS5's), then the table is refused with "unsupported: ...".
 * @issues None
 * @todo Phase 40: prefix=, detail=column|none, columnsize=0, content='' (contentless),
 *       contentless_delete=1, contentless_unindexed=1, locale=1, tokendata=1, UNINDEXED, the
 *       ascii / porter / trigram tokenizers.
 *
 * FTS5 quirks kept: an option name may be any prefix of the option ("c" is content), tested in
 * FTS5's order; only ' ' is white space; a tokenize= word may be a bareword or a '...' literal
 * (FTS5's literal rules, numbers and x'..' included); column names may be quoted with " ' ` [.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fts/fts.h"

static char *dup(const char *z)
{
    size_t n = strlen(z) + 1;
    char *d = malloc(n);

    if (d)
        memcpy(d, z, n);
    return d;
}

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

/* sqlite3_strnicmp(a, b, n) == 0 */
static int nieq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i]))
            return 0;
        if (!a[i])
            return 1;
    }
    return 1;
}

static int bareword(char t)
{
    unsigned char c = (unsigned char)t;

    return (c & 0x80) || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_' || c == 0x1a;
}

static const char *skip_ws(const char *p)
{
    while (p && *p == ' ')
        p++;
    return p;
}

static const char *skip_bareword(const char *in)
{
    const char *p = in;

    while (bareword(*p))
        p++;
    return p == in ? NULL : p;
}

static int isdigit_(char a)
{
    return a >= '0' && a <= '9';
}

/* fts5ConfigSkipLiteral */
static const char *skip_literal(const char *in)
{
    const char *p = in;

    switch (*p) {
    case 'n': case 'N':
        return nieq("null", p, 4) ? p + 4 : NULL;
    case 'x': case 'X':
        p++;
        if (*p != '\'')
            return NULL;
        p++;
        while ((*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F') || (*p >= '0' && *p <= '9'))
            p++;
        if (*p == '\'' && ((p - in) % 2) == 0)
            return p + 1;
        return NULL;
    case '\'':
        p++;
        while (p) {
            if (*p == '\'') {
                p++;
                if (*p != '\'')
                    break;
            }
            p++;
            if (*p == 0)
                p = NULL;
        }
        return p;
    default:
        if (*p == '+' || *p == '-')
            p++;
        while (isdigit_(*p))
            p++;
        if (*p == '.' && isdigit_(p[1])) {
            p += 2;
            while (isdigit_(*p))
                p++;
        }
        return p == in ? NULL : p;
    }
}

static int openquote(char c)
{
    return c == '"' || c == '\'' || c == '[' || c == '`';
}

/* fts5Dequote: z[0] is an open quote; returns the offset just past the close quote. */
static int dequote_at(char *z)
{
    char q = z[0];
    int in = 1, out = 0;

    if (q == '[')
        q = ']';
    while (z[in]) {
        if (z[in] == q) {
            if (z[in + 1] != q) {
                in++;
                break;
            }
            in += 2;
            z[out++] = q;
        } else {
            z[out++] = z[in++];
        }
    }
    z[out] = '\0';
    return in;
}

static void dequote(char *z)
{
    if (openquote(z[0]))
        dequote_at(z);
}

/* fts5ConfigGobbleWord: *out = a dequoted copy of the first word; NULL = no word / no close
 * quote. */
static const char *gobble(const char *in, char **out, int *quoted, int *oom)
{
    size_t n = strlen(in);
    char *z = malloc(n + 1);
    const char *ret = NULL;

    *quoted = 0;
    *out = NULL;
    if (!z) {
        *oom = 1;
        return NULL;
    }
    memcpy(z, in, n + 1);
    if (openquote(z[0])) {
        ret = in + dequote_at(z);
        *quoted = 1;
    } else {
        ret = skip_bareword(in);
        if (ret)
            z[ret - in] = '\0';
    }
    if (!ret)
        free(z);
    else
        *out = z;
    return ret;
}

typedef struct {
    idb_fts_config *c;
    char *msg;
    size_t cap;
    int content_set, content_none, rowid_set, tok_set;
    int cdelete, cunindexed, columnsize, nprefix;
    const char *unsupported; /* the first Phase 40 option seen */
    char unsup_buf[96];
} parse_state;

__attribute__((format(printf, 2, 3))) static int fail(parse_state *s, const char *fmt, ...)
{
    va_list ap;

    if (s->msg && s->cap) {
        va_start(ap, fmt);
        vsnprintf(s->msg, s->cap, fmt, ap);
        va_end(ap);
    }
    return IDB_EARG;
}

static void unsupported(parse_state *s, const char *what)
{
    if (!s->unsupported) {
        snprintf(s->unsup_buf, sizeof s->unsup_buf, "%s", what);
        s->unsupported = s->unsup_buf;
    }
}

static int flag01(const char *arg)
{
    return (arg[0] == '0' || arg[0] == '1') && arg[1] == '\0';
}

/* fts5ConfigParseSpecial */
static int special(parse_state *s, const char *cmd, const char *arg)
{
    size_t n = strlen(cmd);

    if (nieq("prefix", cmd, n)) {
        const char *p = arg;
        int first = 1;
        for (;;) {
            int pre = 0;
            while (p[0] == ' ')
                p++;
            if (!first && p[0] == ',') {
                p++;
                while (p[0] == ' ')
                    p++;
            } else if (p[0] == '\0') {
                break;
            }
            if (p[0] < '0' || p[0] > '9')
                return fail(s, "malformed prefix=... directive");
            if (s->nprefix == 31)
                return fail(s, "too many prefix indexes (max %d)", 31);
            while (p[0] >= '0' && p[0] <= '9' && pre < 1000) {
                pre = pre * 10 + (p[0] - '0');
                p++;
            }
            if (pre <= 0 || pre >= 1000)
                return fail(s, "prefix length out of range (max 999)");
            s->nprefix++;
            first = 0;
        }
        if (s->nprefix)
            unsupported(s, "fts5 prefix=");
        return 0;
    }
    if (nieq("tokenize", cmd, n)) {
        const char *p = arg;
        size_t na = strlen(arg) + 1;
        char **words, *space;
        int nw = 0;
        if (s->tok_set)
            return fail(s, "multiple tokenize=... directives");
        words = calloc(na, sizeof(char *) + 2);
        if (!words)
            return IDB_ENOMEM;
        space = (char *)&words[na];
        while (p && *p) {
            const char *p2 = skip_ws(p);
            p = *p2 == '\'' ? skip_literal(p2) : skip_bareword(p2);
            if (p) {
                memcpy(space, p2, (size_t)(p - p2));
                space[p - p2] = '\0';
                words[nw++] = space;
                dequote(space);
                space += (p - p2) + 1;
                p = skip_ws(p);
            }
        }
        if (!p) {
            free(words);
            return fail(s, "parse error in tokenize directive");
        }
        s->c->tok = calloc((size_t)nw + 1, sizeof(char *));
        if (!s->c->tok) {
            free(words);
            return IDB_ENOMEM;
        }
        for (int i = 0; i < nw; i++) {
            s->c->tok[i] = dup(words[i]);
            if (!s->c->tok[i]) {
                free(words);
                return IDB_ENOMEM;
            }
            s->c->ntok = i + 1;
        }
        free(words);
        s->tok_set = 1;
        return 0;
    }
    if (nieq("content", cmd, n)) {
        if (s->content_set)
            return fail(s, "multiple content=... directives");
        s->content_set = 1;
        if (arg[0]) {
            s->c->external = 1;
            s->c->content = dup(arg);
            if (!s->c->content)
                return IDB_ENOMEM;
        } else {
            s->content_none = 1;
            unsupported(s, "contentless fts5 tables");
        }
        return 0;
    }
    if (nieq("contentless_delete", cmd, n)) {
        if (!flag01(arg))
            return fail(s, "malformed contentless_delete=... directive");
        s->cdelete = arg[0] == '1';
        return 0;
    }
    if (nieq("contentless_unindexed", cmd, n)) {
        if (!flag01(arg))
            return fail(s, "malformed contentless_delete=... directive");
        s->cunindexed = arg[0] == '1';
        return 0;
    }
    if (nieq("content_rowid", cmd, n)) {
        if (s->rowid_set)
            return fail(s, "multiple content_rowid=... directives");
        s->rowid_set = 1;
        s->c->content_rowid = dup(arg);
        return s->c->content_rowid ? 0 : IDB_ENOMEM;
    }
    if (nieq("columnsize", cmd, n)) {
        if (!flag01(arg))
            return fail(s, "malformed columnsize=... directive");
        s->columnsize = arg[0] == '1';
        if (!s->columnsize)
            unsupported(s, "fts5 columnsize=0");
        return 0;
    }
    if (nieq("locale", cmd, n)) {
        if (!flag01(arg))
            return fail(s, "malformed locale=... directive");
        if (arg[0] == '1')
            unsupported(s, "fts5 locale=1");
        return 0;
    }
    if (nieq("detail", cmd, n)) {
        static const char *const names[] = {"none", "full", "columns"};
        size_t na = strlen(arg);
        int hit = -1;
        for (int i = 0; i < 3; i++) {
            if (nieq(names[i], arg, na)) {
                if (hit >= 0)
                    return fail(s, "malformed detail=... directive");
                hit = i;
            }
        }
        if (hit < 0)
            return fail(s, "malformed detail=... directive");
        if (hit != 1)
            unsupported(s, "fts5 detail=none / detail=columns");
        return 0;
    }
    if (nieq("tokendata", cmd, n)) {
        if (!flag01(arg))
            return fail(s, "malformed tokendata=... directive");
        if (arg[0] == '1')
            unsupported(s, "fts5 tokendata=1");
        return 0;
    }
    return fail(s, "unrecognized option: \"%.*s\"", (int)n, cmd);
}

static int column(parse_state *s, char *col, const char *arg)
{
    if (ieq(col, "rank") || ieq(col, "rowid")) {
        int rc = fail(s, "reserved fts5 column name: %s", col);
        free(col);
        return rc;
    }
    s->c->cols[s->c->ncol++] = col;
    if (arg) {
        if (!ieq(arg, "unindexed"))
            return fail(s, "unrecognized column option: %s", arg);
        unsupported(s, "fts5 UNINDEXED columns");
    }
    return 0;
}

/* The tokenizer named by tok[0] (NULL / none: unicode61). */
static int check_tokenizer(parse_state *s)
{
    idb_fts_config *c = s->c;
    const char *name = c->ntok ? c->tok[0] : "unicode61";
    idb_tok *t = NULL;
    int rc;

    if (!ieq(name, "unicode61")) {
        if (ieq(name, "ascii") || ieq(name, "porter") || ieq(name, "trigram")) {
            unsupported(s, "the fts5 ascii / porter / trigram tokenizers");
            return 0;
        }
        return fail(s, "no such tokenizer: %s", name);
    }
    rc = idb_tok_unicode61.create((const char *const *)(c->ntok ? c->tok + 1 : NULL), c->ntok ? c->ntok - 1 : 0, &t);
    if (rc == IDB_ENOMEM)
        return rc;
    if (rc)
        return fail(s, "error in tokenizer constructor");
    idb_tok_unicode61.destroy(t);
    return 0;
}

int idb_fts_config_parse(const char *name, int nargs, const char *const *args, idb_fts_config *out,
                         char *msg, size_t cap)
{
    parse_state s;
    int rc = 0, oom = 0;

    memset(out, 0, sizeof *out);
    memset(&s, 0, sizeof s);
    s.c = out;
    s.msg = msg;
    s.cap = cap;
    s.columnsize = 1;
    if (msg && cap)
        msg[0] = '\0';
    out->name = dup(name);
    out->cols = calloc((size_t)nargs + 1, sizeof(char *));
    if (!out->name || !out->cols) {
        idb_fts_config_free(out);
        return IDB_ENOMEM;
    }
    if (ieq(name, "rank"))
        rc = fail(&s, "reserved fts5 table name: %s", name);
    for (int i = 0; rc == 0 && i < nargs; i++) {
        const char *orig = args[i], *z;
        char *one = NULL, *two = NULL;
        int option = 0, mustcol = 0, dummy;

        z = gobble(orig, &one, &mustcol, &oom);
        z = skip_ws(z);
        if (z && *z == '=') {
            option = 1;
            z++;
            if (mustcol)
                z = NULL;
        }
        z = skip_ws(z);
        if (z && z[0]) {
            z = gobble(z, &two, &dummy, &oom);
            if (z && z[0])
                z = NULL;
        }
        if (oom) {
            rc = IDB_ENOMEM;
        } else if (!z) {
            rc = fail(&s, "parse error in \"%s\"", orig);
        } else if (option) {
            rc = special(&s, one ? one : "", two ? two : "");
        } else {
            rc = column(&s, one, two);
            one = NULL;
        }
        free(one);
        free(two);
    }
    if (rc == 0 && s.cdelete && !s.content_none)
        rc = fail(&s, "contentless_delete=1 requires a contentless table");
    if (rc == 0 && s.cdelete && !s.columnsize)
        rc = fail(&s, "contentless_delete=1 is incompatible with columnsize=0");
    if (rc == 0 && s.cunindexed && !s.content_none)
        rc = fail(&s, "contentless_unindexed=1 requires a contentless table");
    if (rc == 0 && !out->content_rowid) {
        out->content_rowid = dup("rowid");
        if (!out->content_rowid)
            rc = IDB_ENOMEM;
    }
    if (rc == 0 && out->ncol > IDB_FTS_MAX_COLS)
        unsupported(&s, "more than 64 fts5 columns");
    if (rc == 0)
        rc = check_tokenizer(&s);
    if (rc == 0 && s.unsupported)
        rc = fail(&s, "unsupported: %s", s.unsupported);
    if (rc)
        idb_fts_config_free(out);
    return rc;
}

void idb_fts_config_free(idb_fts_config *c)
{
    if (!c)
        return;
    free(c->name);
    for (int i = 0; c->cols && i < c->ncol; i++)
        free(c->cols[i]);
    free(c->cols);
    free(c->content);
    free(c->content_rowid);
    for (int i = 0; c->tok && i < c->ntok; i++)
        free(c->tok[i]);
    free(c->tok);
    memset(c, 0, sizeof *c);
}

int idb_fts_config_column(const idb_fts_config *c, const char *name)
{
    for (int i = 0; i < c->ncol; i++) {
        if (ieq(c->cols[i], name))
            return i;
    }
    return -1;
}
