/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_blob.c
 * @brief The JSONB bytes (header codec, growth, the validity check, the "is this BLOB JSONB"
 *        test) and the output string the renderers write into, with SQLite's JsonString
 *        growth checks (json.h).
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdlib.h>
#include <string.h>

#include "sql/json.h"
#include "sql/num.h"

/* jsonIsOk: bytes a JSON string holds as themselves (not controls, '"', '\\' or '\''). */
static int is_ok(int c)
{
    return c >= 0x20 && c != '"' && c != '\\' && c != '\'';
}

/* sqlite3CtypeMap bits: 0x02 alpha, 0x04 digit, 0x40 '$', '_' and every byte >= 0x80. */
int idb_json_isalpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

int idb_json_isalnum(int c)
{
    return idb_json_isalpha(c) || (c >= '0' && c <= '9');
}

static int is_id_extra(int c)
{
    return c == '$' || c == '_' || c >= 0x80;
}

int idb_json_id1(int c)
{
    return idb_json_isalpha(c) || is_id_extra(c);
}

int idb_json_id2(int c)
{
    return idb_json_isalnum(c) || is_id_extra(c);
}

/* ---- output string ---- */

void idb_json_str_init(idb_json_str *s)
{
    memset(s, 0, sizeof *s);
}

void idb_json_str_free(idb_json_str *s)
{
    free(s->z);
    memset(s, 0, sizeof *s);
}

/* Room for n more bytes plus a NUL. */
static int grow(idb_json_str *s, uint64_t n)
{
    if (s->err & IDB_JSTR_OOM)
        return 1;
    if (s->n + n + 1 <= s->cap)
        return 0;
    uint64_t cap = s->cap ? s->cap * 2 : 100;
    if (cap < s->n + n + 1)
        cap = s->n + n + 101;
    char *z = cap < SIZE_MAX ? realloc(s->z, (size_t)cap) : NULL;
    if (!z) {
        s->err |= IDB_JSTR_OOM;
        return 1;
    }
    s->z = z;
    s->cap = cap;
    return 0;
}

void idb_json_str_raw(idb_json_str *s, const char *z, uint64_t n)
{
    if (n == 0 || grow(s, n))
        return;
    memcpy(s->z + s->n, z, (size_t)n);
    s->n += n;
    s->z[s->n] = 0;
}

void idb_json_str_add(idb_json_str *s, const char *z, uint64_t n)
{
    if (n > 0 && s->n + n >= IDB_JSON_STR_STATIC)
        s->dyn = 1;
    idb_json_str_raw(s, z, n);
}

void idb_json_str_char(idb_json_str *s, char c)
{
    if (s->n >= IDB_JSON_STR_STATIC)
        s->dyn = 1;
    idb_json_str_raw(s, &c, 1);
}

void idb_json_str_trim(idb_json_str *s)
{
    if (s->err == 0 && s->n > 0)
        s->z[--s->n] = 0;
}

void idb_json_str_sep(idb_json_str *s)
{
    if (s->n == 0)
        return;
    char c = s->z[s->n - 1];
    if (c != '[' && c != '{')
        idb_json_str_char(s, ',');
}

/* jsonAppendControlChar: \b \t \n \f \r, the rest as \u00XX (no growth check: the callers
 * make SQLite's). */
void idb_json_str_control(idb_json_str *s, unsigned c)
{
    static const char special[32] = {0, 0, 0, 0, 0, 0, 0, 0, 'b', 't', 'n', 0, 'f', 'r'};
    char buf[6] = {'\\', 'u', '0', '0', 0, 0};

    if (special[c]) {
        buf[1] = special[c];
        idb_json_str_raw(s, buf, 2);
        return;
    }
    buf[4] = "0123456789abcdef"[c >> 4];
    buf[5] = "0123456789abcdef"[c & 0xf];
    idb_json_str_raw(s, buf, 6);
}

/* jsonAppendString, its growth checks included (one up front, one per escape). */
void idb_json_str_quoted(idb_json_str *s, const char *zin, uint32_t n)
{
    const unsigned char *z = (const unsigned char *)zin;

    if (!z)
        return;
    if (n + s->n + 2 >= IDB_JSON_STR_STATIC)
        s->dyn = 1;
    idb_json_str_raw(s, "\"", 1);
    while (n > 0) {
        uint32_t k = 0;
        while (k < n && (is_ok(z[k]) || z[k] == '\''))
            k++;
        idb_json_str_raw(s, (const char *)z, k);
        if (k >= n)
            break;
        z += k;
        n -= k;
        if (z[0] == '"' || z[0] == '\\') {
            char e[2] = {'\\', (char)z[0]};
            if (s->n + n + 3 > IDB_JSON_STR_STATIC)
                s->dyn = 1;
            idb_json_str_raw(s, e, 2);
        } else {
            if (s->n + n + 7 > IDB_JSON_STR_STATIC)
                s->dyn = 1;
            idb_json_str_control(s, z[0]);
        }
        z++;
        n--;
    }
    idb_json_str_raw(s, "\"", 1);
}

/* ---- JSONB bytes ---- */

void idb_json_reset(idb_json *p)
{
    if (p->nalloc)
        free(p->blob);
    p->blob = NULL;
    p->nblob = p->nalloc = 0;
}

/* jsonBlobExpand */
static int expand(idb_json *p, uint64_t n)
{
    uint64_t t = p->nalloc ? (uint64_t)p->nalloc * 2 : 100;
    if (t < n)
        t = n + 100;
    if (t > 0x7fffffffu) {
        p->oom = 1;
        return 1;
    }
    uint8_t *b = realloc(p->nalloc ? p->blob : NULL, (size_t)t);
    if (!b) {
        p->oom = 1;
        return 1;
    }
    p->blob = b;
    p->nalloc = (uint32_t)t;
    return 0;
}

int idb_json_make_editable(idb_json *p, uint32_t extra)
{
    if (p->oom)
        return 0;
    if (p->nalloc > 0)
        return 1;
    uint8_t *old = p->blob;
    p->blob = NULL;
    if (expand(p, (uint64_t)p->nblob + extra))
        return 0;
    if (p->nblob)
        memcpy(p->blob, old, p->nblob);
    return 1;
}

void idb_json_append_node(idb_json *p, uint8_t type, uint64_t sz, const void *payload)
{
    if ((uint64_t)p->nblob + sz + 9 > p->nalloc && expand(p, (uint64_t)p->nblob + sz + 9))
        return;
    uint8_t *a = &p->blob[p->nblob];
    if (sz <= 11) {
        a[0] = (uint8_t)(type | (sz << 4));
        p->nblob += 1;
    } else if (sz <= 0xff) {
        a[0] = (uint8_t)(type | 0xc0);
        a[1] = (uint8_t)sz;
        p->nblob += 2;
    } else if (sz <= 0xffff) {
        a[0] = (uint8_t)(type | 0xd0);
        a[1] = (uint8_t)(sz >> 8);
        a[2] = (uint8_t)sz;
        p->nblob += 3;
    } else {
        a[0] = (uint8_t)(type | 0xe0);
        a[1] = (uint8_t)(sz >> 24);
        a[2] = (uint8_t)(sz >> 16);
        a[3] = (uint8_t)(sz >> 8);
        a[4] = (uint8_t)sz;
        p->nblob += 5;
    }
    if (payload) {
        memcpy(&p->blob[p->nblob], payload, (size_t)sz);
        p->nblob += (uint32_t)sz;
    }
}

int idb_json_set_payload_size(idb_json *p, uint32_t i, uint32_t sz)
{
    if (p->oom)
        return 0;
    uint8_t *a = &p->blob[i];
    int st = a[0] >> 4;
    int extra = st <= 11 ? 0 : st == 12 ? 1 : st == 13 ? 2 : st == 14 ? 4 : 8;
    int need = sz <= 11 ? 0 : sz <= 0xff ? 1 : sz <= 0xffff ? 2 : 4;
    int delta = need - extra;
    if (delta) {
        uint64_t size = (uint64_t)((int64_t)p->nblob + delta);
        if (delta > 0) {
            if (size > p->nalloc && expand(p, size))
                return 0;
            a = &p->blob[i];
            memmove(&a[1 + delta], &a[1], p->nblob - (i + 1));
        } else {
            memmove(&a[1], &a[1 - delta], p->nblob - (uint32_t)((int)(i + 1) - delta));
        }
        p->nblob = (uint32_t)size;
    }
    if (need == 0) {
        a[0] = (uint8_t)((a[0] & 0x0f) | (sz << 4));
    } else if (need == 1) {
        a[0] = (uint8_t)((a[0] & 0x0f) | 0xc0);
        a[1] = (uint8_t)sz;
    } else if (need == 2) {
        a[0] = (uint8_t)((a[0] & 0x0f) | 0xd0);
        a[1] = (uint8_t)(sz >> 8);
        a[2] = (uint8_t)sz;
    } else {
        a[0] = (uint8_t)((a[0] & 0x0f) | 0xe0);
        a[1] = (uint8_t)(sz >> 24);
        a[2] = (uint8_t)(sz >> 16);
        a[3] = (uint8_t)(sz >> 8);
        a[4] = (uint8_t)sz;
    }
    return delta;
}

/* jsonbPayloadSize: the size must fit in nblob, or in nblob - delta while an edit runs. */
uint32_t idb_json_payload(const idb_json *p, uint32_t i, uint32_t *psz)
{
    uint32_t sz, n;
    const uint8_t *b = p->blob;

    *psz = 0;
    if (i >= p->nblob)
        return 0;
    int x = b[i] >> 4;
    if (x <= 11) {
        sz = (uint32_t)x;
        n = 1;
    } else if (x == 12) {
        if (i + 1 >= p->nblob)
            return 0;
        sz = b[i + 1];
        n = 2;
    } else if (x == 13) {
        if (i + 2 >= p->nblob)
            return 0;
        sz = ((uint32_t)b[i + 1] << 8) + b[i + 2];
        n = 3;
    } else if (x == 14) {
        if (i + 4 >= p->nblob)
            return 0;
        sz = ((uint32_t)b[i + 1] << 24) + ((uint32_t)b[i + 2] << 16) + ((uint32_t)b[i + 3] << 8) +
             b[i + 4];
        n = 5;
    } else {
        if (i + 8 >= p->nblob || b[i + 1] || b[i + 2] || b[i + 3] || b[i + 4])
            return 0;
        sz = ((uint32_t)b[i + 5] << 24) + ((uint32_t)b[i + 6] << 16) + ((uint32_t)b[i + 7] << 8) +
             b[i + 8];
        n = 9;
    }
    if ((int64_t)i + sz + n > p->nblob && (int64_t)i + sz + n > (int64_t)p->nblob - p->delta)
        return 0;
    *psz = sz;
    return n;
}

static int is4hex(const char *z)
{
    return idb_sql_isxdigit((unsigned char)z[0]) && idb_sql_isxdigit((unsigned char)z[1]) &&
           idb_sql_isxdigit((unsigned char)z[2]) && idb_sql_isxdigit((unsigned char)z[3]);
}

static int isdig(int c)
{
    return c >= '0' && c <= '9';
}

uint32_t idb_json_validity(const idb_json *p, uint32_t i, uint32_t end, uint32_t depth)
{
    uint32_t n, sz = 0, j, k;
    const uint8_t *z = p->blob;

    if (depth > IDB_JSON_MAX_DEPTH)
        return i + 1;
    n = idb_json_payload(p, i, &sz);
    if (n == 0 || i + n + sz != end)
        return i + 1;
    int x = z[i] & 0x0f;
    switch (x) {
    case IDB_JSONB_NULL:
    case IDB_JSONB_TRUE:
    case IDB_JSONB_FALSE:
        return n + sz == 1 ? 0 : i + 1;
    case IDB_JSONB_INT:
        if (sz < 1)
            return i + 1;
        j = i + n;
        if (z[j] == '-') {
            j++;
            if (sz < 2)
                return i + 1;
        }
        for (k = i + n + sz; j < k; j++)
            if (!isdig(z[j]))
                return j + 1;
        return 0;
    case IDB_JSONB_INT5:
        if (sz < 3)
            return i + 1;
        j = i + n;
        if (z[j] == '-') {
            if (sz < 4)
                return i + 1;
            j++;
        }
        if (z[j] != '0')
            return i + 1;
        if (z[j + 1] != 'x' && z[j + 1] != 'X')
            return j + 2;
        for (j += 2, k = i + n + sz; j < k; j++)
            if (!idb_sql_isxdigit(z[j]))
                return j + 1;
        return 0;
    case IDB_JSONB_FLOAT:
    case IDB_JSONB_FLOAT5: {
        int seen = 0; /* 1: '.' seen, 2: 'e' seen */
        if (sz < 2)
            return i + 1;
        j = i + n;
        k = j + sz;
        if (z[j] == '-') {
            j++;
            if (sz < 3)
                return i + 1;
        }
        if (z[j] == '.') {
            if (x == IDB_JSONB_FLOAT || !isdig(z[j + 1]))
                return j + 1;
            j += 2;
            seen = 1;
        } else if (z[j] == '0' && x == IDB_JSONB_FLOAT) {
            if (j + 3 > k)
                return j + 1;
            if (z[j + 1] != '.' && z[j + 1] != 'e' && z[j + 1] != 'E')
                return j + 1;
            j++;
        }
        for (; j < k; j++) {
            if (isdig(z[j]))
                continue;
            if (z[j] == '.') {
                if (seen > 0)
                    return j + 1;
                if (x == IDB_JSONB_FLOAT && (j == k - 1 || !isdig(z[j + 1])))
                    return j + 1;
                seen = 1;
                continue;
            }
            if (z[j] == 'e' || z[j] == 'E') {
                if (seen == 2 || j == k - 1)
                    return j + 1;
                if (z[j + 1] == '+' || z[j + 1] == '-') {
                    j++;
                    if (j == k - 1)
                        return j + 1;
                }
                seen = 2;
                continue;
            }
            return j + 1;
        }
        return seen == 0 ? i + 1 : 0;
    }
    case IDB_JSONB_TEXT:
        for (j = i + n, k = j + sz; j < k; j++)
            if (!is_ok(z[j]) && z[j] != '\'')
                return j + 1;
        return 0;
    case IDB_JSONB_TEXTJ:
    case IDB_JSONB_TEXT5:
        for (j = i + n, k = j + sz; j < k; j++) {
            if (is_ok(z[j]) || z[j] == '\'')
                continue;
            if (z[j] == '"') {
                if (x == IDB_JSONB_TEXTJ)
                    return j + 1;
            } else if (z[j] <= 0x1f) {
                if (x == IDB_JSONB_TEXTJ) /* controls are allowed in JSON5 strings */
                    return j + 1;
            } else if (z[j] != '\\' || j + 1 >= k) {
                return j + 1;
            } else if (strchr("\"\\/bfnrt", z[j + 1]) != NULL) {
                /* (a NUL after the backslash matches too, as in SQLite) */
                j++;
            } else if (z[j + 1] == 'u') {
                if (j + 5 >= k || !is4hex((const char *)&z[j + 2]))
                    return j + 1;
                j++;
            } else if (x != IDB_JSONB_TEXT5) {
                return j + 1;
            } else {
                uint32_t c = 0;
                uint32_t szc = idb_json_unescape((const char *)&z[j], k - j, &c);
                if (c == IDB_JSON_INVALID_CHAR)
                    return j + 1;
                j += szc - 1;
            }
        }
        return 0;
    case IDB_JSONB_TEXTRAW:
        return 0;
    case IDB_JSONB_ARRAY:
    case IDB_JSONB_OBJECT: {
        uint32_t cnt = 0, sub;
        for (j = i + n, k = j + sz; j < k;) {
            sz = 0;
            n = idb_json_payload(p, j, &sz);
            if (n == 0 || j + n + sz > k)
                return j + 1;
            if (x == IDB_JSONB_OBJECT && (cnt & 1) == 0) {
                int t = z[j] & 0x0f;
                if (t < IDB_JSONB_TEXT || t > IDB_JSONB_TEXTRAW)
                    return j + 1;
            }
            sub = idb_json_validity(p, j, j + n + sz, depth + 1);
            if (sub)
                return sub;
            cnt++;
            j += n + sz;
        }
        if (x == IDB_JSONB_OBJECT && (cnt & 1) != 0)
            return j + 1;
        return 0;
    }
    default:
        return i + 1;
    }
}

int idb_json_arg_is_jsonb(idb_sql_value *v, idb_json *p)
{
    uint32_t n, sz = 0;
    uint8_t c;

    if (v->type != IDB_SQL_BLOB || idb_sql_value_expand(v))
        return 0;
    p->blob = (uint8_t *)v->z;
    p->nblob = (uint32_t)v->n;
    p->nalloc = 0;
    if (p->nblob > 0 && ((c = p->blob[0]) & 0x0f) <= IDB_JSONB_OBJECT &&
        (n = idb_json_payload(p, 0, &sz)) > 0 && sz + n == p->nblob &&
        ((c & 0x0f) > IDB_JSONB_FALSE || sz == 0) &&
        (sz > 7 || (c != 0x7b && c != 0x5b && !isdig(c)) ||
         idb_json_validity(p, 0, p->nblob, 1) == 0))
        return 1;
    p->blob = NULL;
    p->nblob = 0;
    return 0;
}

