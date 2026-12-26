/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_render.c
 * @brief JSONB to minified JSON text (jsonTranslateBlobToText), escapes and label equality, and
 *        the boundary with SQL values: an element as an SQL value (jsonReturnFromBlob), an SQL
 *        value as JSON (jsonAppendSqlValue, jsonFunctionArgToBlob), a function argument parsed
 *        as JSON (jsonParseFuncArg) and the function's JSON result (json.h).
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/fmt_real.h"
#include "sql/json.h"
#include "sql/num.h"

static int is_ok(int c)
{
    return c >= 0x20 && c != '"' && c != '\\' && c != '\'';
}

/* jsonStringTooDeep: the error, and the text so far dropped (back to the static buffer). */
static void too_deep(idb_json_str *s)
{
    s->err |= IDB_JSTR_TOODEEP;
    s->n = 0;
    s->dyn = 0;
}

/* The TEXT5 payload with its JSON5 escapes rewritten as RFC 8259 ones. */
static void render_text5(const char *zin, uint32_t sz, idb_json_str *out)
{
    idb_json_str_char(out, '"');
    while (sz > 0) {
        uint32_t k;
        for (k = 0; k < sz && (is_ok((unsigned char)zin[k]) || zin[k] == '\''); k++) {
        }
        if (k > 0) {
            idb_json_str_add(out, zin, k);
            if (k >= sz)
                break;
            zin += k;
            sz -= k;
        }
        if (zin[0] == '"') {
            idb_json_str_add(out, "\\\"", 2);
            zin++;
            sz--;
            continue;
        }
        if ((unsigned char)zin[0] <= 0x1f) {
            if (out->n + 7 > IDB_JSON_STR_STATIC)
                out->dyn = 1;
            idb_json_str_control(out, (unsigned char)zin[0]);
            zin++;
            sz--;
            continue;
        }
        if (sz < 2) { /* a lone backslash at the end */
            out->err |= IDB_JSTR_MALFORMED;
            break;
        }
        switch ((unsigned char)zin[1]) {
        case '\'':
            idb_json_str_char(out, '\'');
            break;
        case 'v':
            idb_json_str_add(out, "\\u000b", 6);
            break;
        case 'x':
            if (sz < 4) {
                out->err |= IDB_JSTR_MALFORMED;
                sz = 2;
                break;
            }
            idb_json_str_add(out, "\\u00", 4);
            idb_json_str_add(out, &zin[2], 2);
            zin += 2;
            sz -= 2;
            break;
        case '0':
            idb_json_str_add(out, "\\u0000", 6);
            break;
        case '\r':
            if (sz > 2 && zin[2] == '\n') {
                zin++;
                sz--;
            }
            break;
        case '\n':
            break;
        case 0xe2: /* '\' before U+2028 / U+2029 is a line continuation */
            if (sz < 4 || (unsigned char)zin[2] != 0x80 ||
                ((unsigned char)zin[3] != 0xa8 && (unsigned char)zin[3] != 0xa9)) {
                out->err |= IDB_JSTR_MALFORMED;
                sz = 2;
                break;
            }
            zin += 2;
            sz -= 2;
            break;
        default:
            idb_json_str_add(out, zin, 2);
            break;
        }
        zin += 2;
        sz -= 2;
    }
    idb_json_str_char(out, '"');
}

uint32_t idb_json_render(idb_json *p, uint32_t i, idb_json_str *out)
{
    uint32_t sz, n, j, end;
    const char *pay;

    n = idb_json_payload(p, i, &sz);
    if (n == 0) {
        out->err |= IDB_JSTR_MALFORMED;
        return p->nblob + 1;
    }
    pay = (const char *)&p->blob[i + n];
    switch (p->blob[i] & 0x0f) {
    case IDB_JSONB_NULL:
        idb_json_str_add(out, "null", 4);
        return i + 1;
    case IDB_JSONB_TRUE:
        idb_json_str_add(out, "true", 4);
        return i + 1;
    case IDB_JSONB_FALSE:
        idb_json_str_add(out, "false", 5);
        return i + 1;
    case IDB_JSONB_INT:
    case IDB_JSONB_FLOAT:
        if (sz == 0)
            goto malformed;
        idb_json_str_add(out, pay, sz);
        break;
    case IDB_JSONB_INT5: { /* hexadecimal */
        uint32_t k = 2;
        uint64_t u = 0;
        int overflow = 0;
        char num[24];
        if (sz == 0)
            goto malformed;
        if (pay[0] == '-') {
            idb_json_str_char(out, '-');
            k++;
        } else if (pay[0] == '+') {
            k++;
        }
        for (; k < sz; k++) {
            if (!idb_sql_isxdigit((unsigned char)pay[k])) {
                out->err |= IDB_JSTR_MALFORMED;
                break;
            } else if ((u >> 60) != 0) {
                overflow = 1;
            } else {
                u = u * 16 + (uint64_t)idb_sql_hex_to_int((unsigned char)pay[k]);
            }
        }
        out->dyn = 1; /* jsonPrintf(100, ...) always outgrows the static buffer */
        if (overflow) {
            idb_json_str_raw(out, "9.0e999", 7);
        } else {
            int len = 0;
            char rev[24];
            do
                rev[len++] = (char)('0' + u % 10);
            while ((u /= 10) != 0);
            for (int q = 0; q < len; q++)
                num[q] = rev[len - 1 - q];
            idb_json_str_raw(out, num, (uint64_t)len);
        }
        break;
    }
    case IDB_JSONB_FLOAT5: { /* digits missing beside the '.' */
        uint32_t k = 0;
        if (sz == 0)
            goto malformed;
        if (pay[0] == '-') {
            idb_json_str_char(out, '-');
            if (sz <= 1)
                goto malformed;
            k = 1;
        }
        if (pay[k] == '.')
            idb_json_str_char(out, '0');
        for (; k < sz; k++) {
            idb_json_str_char(out, pay[k]);
            if (pay[k] == '.' && (k + 1 == sz || !idb_sql_isdigit((unsigned char)pay[k + 1])))
                idb_json_str_char(out, '0');
        }
        break;
    }
    case IDB_JSONB_TEXT:
    case IDB_JSONB_TEXTJ:
        if (out->n + sz + 2 > IDB_JSON_STR_STATIC)
            out->dyn = 1;
        idb_json_str_raw(out, "\"", 1);
        idb_json_str_raw(out, pay, sz);
        idb_json_str_raw(out, "\"", 1);
        break;
    case IDB_JSONB_TEXT5:
        render_text5(pay, sz, out);
        break;
    case IDB_JSONB_TEXTRAW:
        idb_json_str_quoted(out, pay, sz);
        break;
    case IDB_JSONB_ARRAY:
    case IDB_JSONB_OBJECT: {
        int obj = (p->blob[i] & 0x0f) == IDB_JSONB_OBJECT, x = 0;
        idb_json_str_char(out, obj ? '{' : '[');
        j = i + n;
        end = j + sz;
        if (++p->depth > IDB_JSON_MAX_DEPTH)
            too_deep(out);
        while (j < end && out->err == 0) {
            j = idb_json_render(p, j, out);
            idb_json_str_char(out, obj ? ((x++ & 1) ? ',' : ':') : ',');
        }
        p->depth--;
        if ((obj && (x & 1) != 0) || j > end)
            out->err |= IDB_JSTR_MALFORMED;
        if (sz > 0)
            idb_json_str_trim(out);
        idb_json_str_char(out, obj ? '}' : ']');
        break;
    }
    default:
    malformed:
        out->err |= IDB_JSTR_MALFORMED;
        break;
    }
    return i + n + sz;
}

/* jsonBytesToBypass: escaped newlines (\ LF, \ CR, \ CR LF, \ U+2028, \ U+2029) at z. */
static uint32_t bypass(const char *z, uint32_t n)
{
    uint32_t i = 0;

    while (i + 1 < n) {
        if (z[i] != '\\')
            return i;
        if (z[i + 1] == '\n') {
            i += 2;
            continue;
        }
        if (z[i + 1] == '\r') {
            i += (i + 2 < n && z[i + 2] == '\n') ? 3 : 2;
            continue;
        }
        if ((unsigned char)z[i + 1] == 0xe2 && i + 3 < n && (unsigned char)z[i + 2] == 0x80 &&
            ((unsigned char)z[i + 3] == 0xa8 || (unsigned char)z[i + 3] == 0xa9)) {
            i += 4;
            continue;
        }
        break;
    }
    return i;
}

/* sqlite3Utf8ReadLimited: one character from at most n (and 4) bytes. */
static uint32_t utf8_read_limited(const unsigned char *z, uint32_t n, uint32_t *out)
{
    static const unsigned char trans1[] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
        0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
        0x1c, 0x1d, 0x1e, 0x1f, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
        0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
    };
    uint32_t c = z[0], i = 1;

    if (c >= 0xc0) {
        c = trans1[c - 0xc0];
        if (n > 4)
            n = 4;
        while (i < n && (z[i] & 0xc0) == 0x80) {
            c = (c << 6) + (0x3fu & z[i]);
            i++;
        }
    }
    *out = c;
    return i;
}

static uint32_t hex4(const char *z)
{
    return ((uint32_t)idb_sql_hex_to_int((unsigned char)z[0]) << 12) +
           ((uint32_t)idb_sql_hex_to_int((unsigned char)z[1]) << 8) +
           ((uint32_t)idb_sql_hex_to_int((unsigned char)z[2]) << 4) +
           (uint32_t)idb_sql_hex_to_int((unsigned char)z[3]);
}

uint32_t idb_json_unescape(const char *z, uint32_t n, uint32_t *out)
{
    if (n < 2) {
        *out = IDB_JSON_INVALID_CHAR;
        return n;
    }
    switch ((unsigned char)z[1]) {
    case 'u': {
        uint32_t v, lo;
        if (n < 6) {
            *out = IDB_JSON_INVALID_CHAR;
            return n;
        }
        v = hex4(&z[2]);
        if ((v & 0xfc00) == 0xd800 && n >= 12 && z[6] == '\\' && z[7] == 'u' &&
            ((lo = hex4(&z[8])) & 0xfc00) == 0xdc00) {
            *out = ((v & 0x3ff) << 10) + (lo & 0x3ff) + 0x10000;
            return 12;
        }
        *out = v;
        return 6;
    }
    case 'b': *out = '\b'; return 2;
    case 'f': *out = '\f'; return 2;
    case 'n': *out = '\n'; return 2;
    case 'r': *out = '\r'; return 2;
    case 't': *out = '\t'; return 2;
    case 'v': *out = '\v'; return 2;
    case '0': /* \0 must not be followed by a digit (fixed in SQLite 3.50) */
        *out = (n > 2 && idb_sql_isdigit((unsigned char)z[2])) ? IDB_JSON_INVALID_CHAR : 0;
        return 2;
    case '\'': case '"': case '/': case '\\':
        *out = (unsigned char)z[1];
        return 2;
    case 'x':
        if (n < 4) {
            *out = IDB_JSON_INVALID_CHAR;
            return n;
        }
        *out = ((uint32_t)idb_sql_hex_to_int((unsigned char)z[2]) << 4) |
               (uint32_t)idb_sql_hex_to_int((unsigned char)z[3]);
        return 4;
    case 0xe2: case '\r': case '\n': {
        uint32_t skip = bypass(z, n);
        if (skip == 0) {
            *out = IDB_JSON_INVALID_CHAR;
            return n;
        }
        if (skip == n) {
            *out = 0;
            return n;
        }
        if (z[skip] == '\\')
            return skip + idb_json_unescape(&z[skip], n - skip, out);
        return skip + utf8_read_limited((const unsigned char *)&z[skip], n - skip, out);
    }
    default:
        *out = IDB_JSON_INVALID_CHAR;
        return 2;
    }
}

/* One character of a label: raw, UTF-8 decoded from 0xc0 up, or an escape. */
static uint32_t label_char(const char **z, uint32_t *n, int raw)
{
    uint32_t c;

    if (*n == 0)
        return 0;
    if (raw || (*z)[0] != '\\') {
        c = (unsigned char)(*z)[0];
        if (c >= 0xc0) {
            uint32_t sz = utf8_read_limited((const unsigned char *)*z, *n, &c);
            *z += sz;
            *n -= sz;
        } else {
            (*z)++;
            (*n)--;
        }
        return c;
    }
    uint32_t len = idb_json_unescape(*z, *n, &c);
    *z += len;
    *n -= len;
    return c;
}

int idb_json_label_eq(const char *a, uint32_t na, int rawa, const char *b, uint32_t nb, int rawb)
{
    if (rawa && rawb)
        return na == nb && memcmp(a, b, na) == 0;
    for (;;) {
        uint32_t ca = label_char(&a, &na, rawa), cb = label_char(&b, &nb, rawb);
        if (ca != cb)
            return 0;
        if (ca == 0)
            return 1;
    }
}

/* ---- the SQL boundary ---- */

static void malformed(idb_sql_func_ctx *c)
{
    idb_sql_func_error(c, IDB_SQL_ERROR, "malformed JSON");
}

static void nomem(idb_sql_func_ctx *c)
{
    idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
}

/* The number payload z (sz bytes) as a REAL (sqlite3AtoF on a NUL-terminated copy). */
static int to_double(const char *z, uint32_t sz, idb_sql_func_ctx *c, idb_sql_value *out)
{
    char *t = malloc((size_t)sz + 1);
    double r;

    if (!t) {
        nomem(c);
        return -1;
    }
    memcpy(t, z, sz);
    t[sz] = 0;
    int rc = idb_sql_atof(t, &r);
    free(t);
    if (rc <= 0) {
        malformed(c);
        return -1;
    }
    idb_sql_value_set_real(out, r);
    return 0;
}

/* The TEXTJ / TEXT5 payload with its escapes decoded to UTF-8 (bad escapes dropped). */
static void unescape_text(const char *z, uint32_t sz, idb_sql_func_ctx *c, idb_sql_value *out)
{
    char *o = malloc((size_t)sz + 1);
    uint32_t in, n = 0;

    if (!o) {
        nomem(c);
        return;
    }
    for (in = 0; in < sz; in++) {
        if (z[in] != '\\') {
            o[n++] = z[in];
            continue;
        }
        uint32_t v, len = idb_json_unescape(&z[in], sz - in, &v);
        if (v <= 0x7f) {
            o[n++] = (char)v;
        } else if (v <= 0x7ff) {
            o[n++] = (char)(0xc0 | (v >> 6));
            o[n++] = (char)(0x80 | (v & 0x3f));
        } else if (v < 0x10000) {
            o[n++] = (char)(0xe0 | (v >> 12));
            o[n++] = (char)(0x80 | ((v >> 6) & 0x3f));
            o[n++] = (char)(0x80 | (v & 0x3f));
        } else if (v != IDB_JSON_INVALID_CHAR) {
            o[n++] = (char)(0xf0 | (v >> 18));
            o[n++] = (char)(0x80 | ((v >> 12) & 0x3f));
            o[n++] = (char)(0x80 | ((v >> 6) & 0x3f));
            o[n++] = (char)(0x80 | (v & 0x3f));
        }
        in += len - 1;
    }
    idb_sql_func_result_rc(c, idb_sql_value_take(out, IDB_SQL_TEXT, o, n));
}

void idb_json_to_value(idb_json *p, uint32_t i, idb_sql_func_ctx *c, idb_sql_value *out)
{
    uint32_t n, sz;

    n = idb_json_payload(p, i, &sz);
    if (n == 0) {
        malformed(c);
        return;
    }
    const char *pay = (const char *)&p->blob[i + n];
    switch (p->blob[i] & 0x0f) {
    case IDB_JSONB_NULL:
        if (sz)
            goto bad;
        idb_sql_value_set_null(out);
        break;
    case IDB_JSONB_TRUE:
    case IDB_JSONB_FALSE:
        if (sz)
            goto bad;
        idb_sql_value_set_int(out, (p->blob[i] & 0x0f) == IDB_JSONB_TRUE);
        break;
    case IDB_JSONB_INT5:
    case IDB_JSONB_INT: {
        int64_t v = 0;
        int neg = 0;
        if (sz == 0)
            goto bad;
        if (pay[0] == '-') {
            if (sz < 2)
                goto bad;
            neg = 1;
        }
        char *t = malloc((size_t)sz + 1);
        if (!t) {
            nomem(c);
            return;
        }
        memcpy(t, pay + neg, sz - (uint32_t)neg);
        t[sz - (uint32_t)neg] = 0;
        int rc = idb_sql_dec_or_hex_to_i64(t, &v);
        free(t);
        if (rc == 0) {
            if (v < 0) { /* 16 hex digits, top bit set: a positive value too big for i64 */
                double r = (double)(uint64_t)v;
                idb_sql_value_set_real(out, neg ? -r : r);
            } else {
                idb_sql_value_set_int(out, neg ? -v : v);
            }
        } else if (rc == 3 && neg) {
            idb_sql_value_set_int(out, INT64_MIN);
        } else if (rc == 1) {
            goto bad;
        } else {
            to_double(pay, sz, c, out);
        }
        break;
    }
    case IDB_JSONB_FLOAT5:
    case IDB_JSONB_FLOAT:
        if (sz == 0)
            goto bad;
        to_double(pay, sz, c, out);
        break;
    case IDB_JSONB_TEXTRAW:
    case IDB_JSONB_TEXT:
        idb_sql_func_result_rc(c, idb_sql_value_set_text(out, pay, sz));
        break;
    case IDB_JSONB_TEXT5:
    case IDB_JSONB_TEXTJ:
        unescape_text(pay, sz, c, out);
        break;
    case IDB_JSONB_ARRAY:
    case IDB_JSONB_OBJECT: {
        idb_json x = {0};
        idb_json_str s;
        x.blob = &p->blob[i];
        x.nblob = sz + n;
        idb_json_str_init(&s);
        idb_json_render(&x, 0, &s);
        idb_sql_value *saved = c->result;
        c->result = out;
        idb_json_result_str(c, &s, 0);
        c->result = saved;
        break;
    }
    default:
        goto bad;
    }
    return;
bad:
    malformed(c);
}

void idb_json_result_str(idb_sql_func_ctx *c, idb_json_str *s, int json)
{
    if (s->err & IDB_JSTR_OOM)
        nomem(c);
    else if (s->err & IDB_JSTR_TOODEEP)
        idb_sql_func_error(c, IDB_SQL_ERROR, "JSON nested too deep");
    else if (s->err & IDB_JSTR_MALFORMED)
        malformed(c);
    else if (s->err & IDB_JSTR_BLOB)
        idb_sql_func_error(c, IDB_SQL_ERROR, "JSON cannot hold BLOB values");
    if (s->err) {
        idb_json_str_free(s);
        return;
    }
    if (!s->z) {
        idb_sql_value_set_text(c->result, "", 0);
    } else {
        idb_sql_func_result_rc(c, idb_sql_value_take(c->result, IDB_SQL_TEXT, s->z, (int64_t)s->n));
        s->z = NULL;
    }
    idb_json_str_free(s);
    if (json && !c->rc)
        idb_sql_value_set_subtype(c->result, IDB_JSON_SUBTYPE);
}

void idb_json_append_value(idb_json_str *s, idb_sql_func_ctx *c, idb_sql_value *v)
{
    switch (v->type) {
    case IDB_SQL_NULL:
        idb_json_str_add(s, "null", 4);
        break;
    case IDB_SQL_FLOAT: {
        char buf[100];
        idb_sql_sbuf sb;
        sb_init(&sb, buf, sizeof buf);
        idb_sql_fmt_real(&sb, v->r, 'g', 17, IDB_SQL_FMT_ALT2 | IDB_SQL_FMT_ZEROPAD);
        idb_json_str_add(s, buf, sb.len < sizeof buf ? sb.len : sizeof buf - 1);
        break;
    }
    case IDB_SQL_INTEGER:
    case IDB_SQL_TEXT: {
        const char *z = idb_sql_func_arg_text(c, v);
        if (!z)
            return;
        if (v->type == IDB_SQL_TEXT && v->subtype != IDB_JSON_SUBTYPE)
            idb_json_str_quoted(s, z, (uint32_t)v->n);
        else
            idb_json_str_add(s, z, (uint64_t)idb_sql_value_bytes(v));
        break;
    }
    default: {
        idb_json px = {0};
        if (idb_json_arg_is_jsonb(v, &px)) {
            idb_json_render(&px, 0, s);
        } else if (s->err == 0) {
            s->err = IDB_JSTR_BLOB;
            s->n = 0;
            s->dyn = 0;
        }
        break;
    }
    }
}

int idb_json_arg_to_blob(idb_sql_func_ctx *c, idb_sql_value *v, idb_json *p)
{
    static uint8_t null_blob[] = {0x00};

    memset(p, 0, sizeof *p);
    switch (v->type) {
    default:
        p->blob = null_blob;
        p->nblob = 1;
        return 0;
    case IDB_SQL_BLOB:
        if (!idb_json_arg_is_jsonb(v, p)) {
            idb_sql_func_error(c, IDB_SQL_ERROR, "JSON cannot hold BLOB values");
            return 1;
        }
        break;
    case IDB_SQL_TEXT: {
        const char *z = idb_sql_func_arg_text(c, v);
        if (!z)
            return 1;
        if (v->subtype == IDB_JSON_SUBTYPE) {
            p->json = z;
            p->njson = v->n;
            if (idb_json_parse_text(p)) {
                if (p->oom)
                    nomem(c);
                else
                    malformed(c);
                idb_json_reset(p);
                memset(p, 0, sizeof *p);
                return 1;
            }
        } else {
            idb_json_append_node(p, IDB_JSONB_TEXTRAW, (uint64_t)v->n, z);
        }
        break;
    }
    case IDB_SQL_FLOAT:
    case IDB_SQL_INTEGER: {
        const char *z = idb_sql_func_arg_text(c, v);
        if (!z)
            return 1;
        uint32_t n = (uint32_t)idb_sql_value_bytes(v);
        if (v->type == IDB_SQL_INTEGER)
            idb_json_append_node(p, IDB_JSONB_INT, n, z);
        else if (z[0] == 'I')
            idb_json_append_node(p, IDB_JSONB_FLOAT, 5, "9e999");
        else if (z[0] == '-' && z[1] == 'I')
            idb_json_append_node(p, IDB_JSONB_FLOAT, 6, "-9e999");
        else
            idb_json_append_node(p, IDB_JSONB_FLOAT, n, z);
        break;
    }
    }
    if (p->oom) {
        nomem(c);
        return 1;
    }
    return 0;
}

void idb_json_free(idb_json *p)
{
    if (p) {
        idb_json_reset(p);
        free(p);
    }
}

idb_json *idb_json_from_arg(idb_sql_func_ctx *c, idb_sql_value *v, int editable,
                            int keep_error, int *nerr)
{
    idb_json *p;

    if (nerr)
        *nerr = 0;
    if (v->type == IDB_SQL_NULL)
        return NULL;
    p = calloc(1, sizeof *p);
    if (!p) {
        nomem(c);
        return NULL;
    }
    if (idb_json_cache_find(c, v, editable, p)) {
        if (p->oom) {
            idb_json_free(p);
            nomem(c);
            return NULL;
        }
        return p;
    }
    if (v->type == IDB_SQL_BLOB && idb_json_arg_is_jsonb(v, p)) {
        if (editable && !idb_json_make_editable(p, 0)) {
            idb_json_free(p);
            nomem(c);
            return NULL;
        }
        return p;
    }
    /* Not JSONB: the bytes are read as JSON text (SQLite's tag-20240123-a). */
    p->json = idb_sql_func_arg_text(c, v);
    p->njson = idb_sql_value_bytes(v);
    if (!p->json) {
        idb_json_free(p);
        return NULL;
    }
    if (p->njson == 0 || idb_json_parse_text(p)) {
        if (keep_error && !p->oom) {
            *nerr = 1;
            return p;
        }
        if (p->oom)
            nomem(c);
        else
            malformed(c);
        idb_json_free(p);
        return NULL;
    }
    idb_json_cache_add(c, p->json, p->njson, p);
    p->cached = (uint8_t)!editable; /* SQLite hands back the cache entry itself */
    return p;
}

void idb_json_result_parse(idb_sql_func_ctx *c, idb_json *p)
{
    idb_json_str s;

    if (p->oom) {
        nomem(c);
        return;
    }
    idb_json_str_init(&s);
    p->delta = 0;
    idb_json_render(p, 0, &s);
    if (s.n >= IDB_JSON_STR_STATIC) /* jsonStringTerminate's check */
        s.dyn = 1;
    if (!s.err && s.dyn && !p->cached && p->nalloc > 0) /* jsonReturnString caches it */
        idb_json_cache_add(c, s.z, (int)s.n, p);
    idb_json_result_str(c, &s, 1);
}
