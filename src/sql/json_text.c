/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_text.c
 * @brief JSON text to JSONB (SQLite 3.54.0's jsonTranslateTextToBlob and
 *        jsonConvertTextToBlob): RFC 8259 plus the JSON5 SQLite accepts (comments, Unicode
 *        spaces, single quotes, unquoted keys, hexadecimal, +1, .5, 5., Infinity, NaN, trailing
 *        commas, JSON5 escapes), with the first error's offset kept (json.h).
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <string.h>

#include "sql/json.h"
#include "sql/num.h"

static int is_space(int c)
{
    return c == 0x09 || c == 0x0a || c == 0x0d || c == 0x20;
}

static size_t span_spaces(const char *z)
{
    size_t n = 0;
    while (is_space((unsigned char)z[n]))
        n++;
    return n;
}

/* jsonIsOk: bytes a JSON string holds as themselves. */
static int is_ok(int c)
{
    return c >= 0x20 && c != '"' && c != '\\' && c != '\'';
}

static int isdig(int c)
{
    return c >= '0' && c <= '9';
}

static int is4hex(const char *z)
{
    return idb_sql_isxdigit((unsigned char)z[0]) && idb_sql_isxdigit((unsigned char)z[1]) &&
           idb_sql_isxdigit((unsigned char)z[2]) && idb_sql_isxdigit((unsigned char)z[3]);
}

static int is2hex(const char *z)
{
    return idb_sql_isxdigit((unsigned char)z[0]) && idb_sql_isxdigit((unsigned char)z[1]);
}

static void append_byte(idb_json *p, uint8_t c)
{
    idb_json_append_node(p, c, 0, NULL);
}

/* json5Whitespace: JSON5 spaces, Unicode spaces and comments; the byte count. */
static uint32_t json5_space(const char *zin)
{
    const unsigned char *z = (const unsigned char *)zin;
    uint32_t n = 0;

    for (;;) {
        switch (z[n]) {
        case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x20:
            n++;
            continue;
        case '/':
            if (z[n + 1] == '*' && z[n + 2] != 0) {
                uint32_t j;
                for (j = n + 3; z[j] != '/' || z[j - 1] != '*'; j++)
                    if (z[j] == 0)
                        return n;
                n = j + 1;
                continue;
            }
            if (z[n + 1] == '/') {
                uint32_t j;
                unsigned char c;
                for (j = n + 2; (c = z[j]) != 0; j++) {
                    if (c == '\n' || c == '\r')
                        break;
                    if (c == 0xe2 && z[j + 1] == 0x80 && (z[j + 2] == 0xa8 || z[j + 2] == 0xa9)) {
                        j += 2;
                        break;
                    }
                }
                n = j;
                if (z[n])
                    n++;
                continue;
            }
            return n;
        case 0xc2:
            if (z[n + 1] == 0xa0) {
                n += 2;
                continue;
            }
            return n;
        case 0xe1:
            if (z[n + 1] == 0x9a && z[n + 2] == 0x80) {
                n += 3;
                continue;
            }
            return n;
        case 0xe2:
            if (z[n + 1] == 0x80) {
                unsigned char c = z[n + 2];
                if (c < 0x80)
                    return n;
                if (c <= 0x8a || c == 0xa8 || c == 0xa9 || c == 0xaf) {
                    n += 3;
                    continue;
                }
            } else if (z[n + 1] == 0x81 && z[n + 2] == 0x9f) {
                n += 3;
                continue;
            }
            return n;
        case 0xe3:
            if (z[n + 1] == 0x80 && z[n + 2] == 0x80) {
                n += 3;
                continue;
            }
            return n;
        case 0xef:
            if (z[n + 1] == 0xbb && z[n + 2] == 0xbf) {
                n += 3;
                continue;
            }
            return n;
        default:
            return n;
        }
    }
}

static int nocase_eq(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        int x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
        if (!x)
            return 1;
    }
    return 1;
}

/* NaN and infinity spellings SQLite accepts (aNanInfName). */
static const struct {
    char c1, c2;
    int n;
    int type;
    const char *match;
} nan_inf[] = {
    {'i', 'I', 3, IDB_JSONB_FLOAT, "inf"},  {'i', 'I', 8, IDB_JSONB_FLOAT, "infinity"},
    {'n', 'N', 3, IDB_JSONB_NULL, "NaN"},   {'q', 'Q', 4, IDB_JSONB_NULL, "QNaN"},
    {'s', 'S', 4, IDB_JSONB_NULL, "SNaN"},
};

static int is4hex_u(const char *z, int *op)
{
    if (z[0] != 'u' || !is4hex(&z[1]))
        return 0;
    *op = IDB_JSONB_TEXTJ;
    return 1;
}

static int parse_object(idb_json *p, uint32_t i);
static int parse_array(idb_json *p, uint32_t i);
static int parse_string(idb_json *p, uint32_t i);
static int parse_number(idb_json *p, uint32_t i, int t, int skip_head);

int idb_json_translate(idb_json *p, uint32_t i)
{
    const char *z = p->json;

    for (;;) {
        unsigned char c = (unsigned char)z[i];
        switch (c) {
        case '{':
            return parse_object(p, i);
        case '[':
            return parse_array(p, i);
        case '\'':
            p->nonstd = 1;
            return parse_string(p, i);
        case '"':
            return parse_string(p, i);
        case 't':
            if (strncmp(z + i, "true", 4) == 0 && !idb_json_isalnum((unsigned char)z[i + 4])) {
                append_byte(p, IDB_JSONB_TRUE);
                return (int)i + 4;
            }
            p->ierr = i;
            return -1;
        case 'f':
            if (strncmp(z + i, "false", 5) == 0 && !idb_json_isalnum((unsigned char)z[i + 5])) {
                append_byte(p, IDB_JSONB_FALSE);
                return (int)i + 5;
            }
            p->ierr = i;
            return -1;
        case '+':
            p->nonstd = 1;
            return parse_number(p, i, 0, 0);
        case '.':
            if (isdig((unsigned char)z[i + 1])) {
                p->nonstd = 1;
                return parse_number(p, i, 3, 1);
            }
            p->ierr = i;
            return -1;
        case '-': case '0': case '1': case '2': case '3': case '4': case '5': case '6':
        case '7': case '8': case '9':
            return parse_number(p, i, 0, 0);
        case '}':
            p->ierr = i;
            return -2;
        case ']':
            p->ierr = i;
            return -3;
        case ',':
            p->ierr = i;
            return -4;
        case ':':
            p->ierr = i;
            return -5;
        case 0:
            return 0;
        case 0x09: case 0x0a: case 0x0d: case 0x20:
            i += 1 + (uint32_t)span_spaces(&z[i + 1]);
            continue;
        case 0x0b: case 0x0c: case '/': case 0xc2: case 0xe1: case 0xe2: case 0xe3: case 0xef: {
            uint32_t j = json5_space(&z[i]);
            if (j > 0) {
                i += j;
                p->nonstd = 1;
                continue;
            }
            p->ierr = i;
            return -1;
        }
        case 'n':
            if (strncmp(z + i, "null", 4) == 0 && !idb_json_isalnum((unsigned char)z[i + 4])) {
                append_byte(p, IDB_JSONB_NULL);
                return (int)i + 4;
            }
            /* fall through */ /* to the NaN spellings */
        default:
            for (size_t k = 0; k < sizeof nan_inf / sizeof nan_inf[0]; k++) {
                int nn = nan_inf[k].n;
                if ((char)c != nan_inf[k].c1 && (char)c != nan_inf[k].c2)
                    continue;
                if (!nocase_eq(&z[i], nan_inf[k].match, nn))
                    continue;
                if (idb_json_isalnum((unsigned char)z[i + (uint32_t)nn]))
                    continue;
                if (nan_inf[k].type == IDB_JSONB_FLOAT)
                    idb_json_append_node(p, IDB_JSONB_FLOAT, 5, "9e999");
                else
                    append_byte(p, IDB_JSONB_NULL);
                p->nonstd = 1;
                return (int)i + nn;
            }
            p->ierr = i;
            return -1;
        }
    }
}

static int parse_object(idb_json *p, uint32_t i)
{
    const char *z = p->json;
    uint32_t this = p->nblob, start, j;
    int x;

    idb_json_append_node(p, IDB_JSONB_OBJECT, (uint64_t)p->njson - i, NULL);
    if (++p->depth > IDB_JSON_MAX_DEPTH) {
        p->ierr = i;
        return -1;
    }
    start = p->nblob;
    for (j = i + 1;; j++) {
        uint32_t iblob = p->nblob;
        x = idb_json_translate(p, j);
        if (x <= 0) {
            int op;
            if (x == -2) {
                j = p->ierr;
                if (p->nblob != start)
                    p->nonstd = 1;
                break;
            }
            j += json5_space(&z[j]);
            op = IDB_JSONB_TEXT;
            if (idb_json_id1((unsigned char)z[j]) || (z[j] == '\\' && is4hex_u(&z[j + 1], &op))) {
                uint32_t k = j + 1;
                while ((idb_json_id2((unsigned char)z[k]) && json5_space(&z[k]) == 0) ||
                       (z[k] == '\\' && is4hex_u(&z[k + 1], &op)))
                    k++;
                idb_json_append_node(p, (uint8_t)op, k - j, &z[j]);
                p->nonstd = 1;
                x = (int)k;
            } else {
                if (x != -1)
                    p->ierr = j;
                return -1;
            }
        }
        if (p->oom)
            return -1;
        int t = p->blob[iblob] & 0x0f;
        if (t < IDB_JSONB_TEXT || t > IDB_JSONB_TEXTRAW) {
            p->ierr = j;
            return -1;
        }
        j = (uint32_t)x;
        if (z[j] == ':') {
            j++;
        } else {
            int colon = 0;
            if (is_space((unsigned char)z[j])) {
                do
                    j++;
                while (is_space((unsigned char)z[j]));
                if (z[j] == ':') {
                    j++;
                    colon = 1;
                }
            }
            if (!colon) {
                x = idb_json_translate(p, j);
                if (x != -5) {
                    if (x != -1)
                        p->ierr = j;
                    return -1;
                }
                j = p->ierr + 1;
            }
        }
        x = idb_json_translate(p, j);
        if (x <= 0) {
            if (x != -1)
                p->ierr = j;
            return -1;
        }
        j = (uint32_t)x;
        if (z[j] == ',')
            continue;
        if (z[j] == '}')
            break;
        if (is_space((unsigned char)z[j])) {
            j += 1 + (uint32_t)span_spaces(&z[j + 1]);
            if (z[j] == ',')
                continue;
            if (z[j] == '}')
                break;
        }
        x = idb_json_translate(p, j);
        if (x == -4) {
            j = p->ierr;
            continue;
        }
        if (x == -2) {
            j = p->ierr;
            break;
        }
        p->ierr = j;
        return -1;
    }
    idb_json_set_payload_size(p, this, p->nblob - start);
    p->depth--;
    return (int)j + 1;
}

static int parse_array(idb_json *p, uint32_t i)
{
    const char *z = p->json;
    uint32_t this = p->nblob, start, j;
    int x;

    idb_json_append_node(p, IDB_JSONB_ARRAY, (uint64_t)p->njson - i, NULL);
    start = p->nblob;
    if (p->oom)
        return -1;
    if (++p->depth > IDB_JSON_MAX_DEPTH) {
        p->ierr = i;
        return -1;
    }
    for (j = i + 1;; j++) {
        x = idb_json_translate(p, j);
        if (x <= 0) {
            if (x == -3) {
                j = p->ierr;
                if (p->nblob != start)
                    p->nonstd = 1;
                break;
            }
            if (x != -1)
                p->ierr = j;
            return -1;
        }
        j = (uint32_t)x;
        if (z[j] == ',')
            continue;
        if (z[j] == ']')
            break;
        if (is_space((unsigned char)z[j])) {
            j += 1 + (uint32_t)span_spaces(&z[j + 1]);
            if (z[j] == ',')
                continue;
            if (z[j] == ']')
                break;
        }
        x = idb_json_translate(p, j);
        if (x == -4) {
            j = p->ierr;
            continue;
        }
        if (x == -3) {
            j = p->ierr;
            break;
        }
        p->ierr = j;
        return -1;
    }
    idb_json_set_payload_size(p, this, p->nblob - start);
    p->depth--;
    return (int)j + 1;
}

static int parse_string(idb_json *p, uint32_t i)
{
    const char *z = p->json;
    uint8_t op = IDB_JSONB_TEXT;
    char delim = z[i];
    uint32_t j = i + 1;

    for (;;) {
        while (is_ok((unsigned char)z[j]))
            j++;
        char c = z[j];
        if (c == delim)
            break;
        if (c == '\\') {
            c = z[++j];
            if (c == '"' || c == '\\' || c == '/' || c == 'b' || c == 'f' || c == 'n' ||
                c == 'r' || c == 't' || (c == 'u' && is4hex(&z[j + 1]))) {
                if (op == IDB_JSONB_TEXT)
                    op = IDB_JSONB_TEXTJ;
            } else if (c == '\'' || c == 'v' || c == '\n' ||
                       (c == '0' && !isdig((unsigned char)z[j + 1])) ||
                       ((unsigned char)c == 0xe2 && (unsigned char)z[j + 1] == 0x80 &&
                        ((unsigned char)z[j + 2] == 0xa8 || (unsigned char)z[j + 2] == 0xa9)) ||
                       (c == 'x' && is2hex(&z[j + 1]))) {
                op = IDB_JSONB_TEXT5;
                p->nonstd = 1;
            } else if (c == '\r') {
                if (z[j + 1] == '\n')
                    j++;
                op = IDB_JSONB_TEXT5;
                p->nonstd = 1;
            } else {
                p->ierr = j;
                return -1;
            }
        } else if ((unsigned char)c <= 0x1f) {
            if (c == 0) {
                p->ierr = j;
                return -1;
            }
            op = IDB_JSONB_TEXT5; /* controls: JSON5 only */
            p->nonstd = 1;
        } else if (c == '"') {
            op = IDB_JSONB_TEXT5; /* a '"' inside a '...' string */
        }
        j++;
    }
    idb_json_append_node(p, op, j - 1 - i, &z[i + 1]);
    return (int)j + 1;
}

/* t: bit 1 JSON5, bit 2 FLOAT. skip_head: start at the digit loop ('.5'). */
static int parse_number(idb_json *p, uint32_t i, int t, int skip_head)
{
    const char *z = p->json;
    int seen_e = 0;
    uint32_t j;
    char c = z[i];

    if (!skip_head && c <= '0') {
        if (c == '0') {
            if ((z[i + 1] == 'x' || z[i + 1] == 'X') && idb_sql_isxdigit((unsigned char)z[i + 2])) {
                p->nonstd = 1;
                t = 1;
                for (j = i + 3; idb_sql_isxdigit((unsigned char)z[j]); j++) {
                }
                goto finish;
            } else if (isdig((unsigned char)z[i + 1])) {
                p->ierr = i + 1;
                return -1;
            }
        } else {
            if (!isdig((unsigned char)z[i + 1])) {
                /* JSON5 "+Infinity" / "-Infinity", and in SQLite any case and "inf" */
                if ((z[i + 1] == 'I' || z[i + 1] == 'i') && nocase_eq(&z[i + 1], "inf", 3)) {
                    p->nonstd = 1;
                    if (z[i] == '-')
                        idb_json_append_node(p, IDB_JSONB_FLOAT, 6, "-9e999");
                    else
                        idb_json_append_node(p, IDB_JSONB_FLOAT, 5, "9e999");
                    return (int)i + (nocase_eq(&z[i + 4], "inity", 5) ? 9 : 4);
                }
                if (z[i + 1] == '.') {
                    p->nonstd = 1;
                    t |= 1;
                    goto digits;
                }
                p->ierr = i;
                return -1;
            }
            if (z[i + 1] == '0') {
                if (isdig((unsigned char)z[i + 2])) {
                    p->ierr = i + 1;
                    return -1;
                } else if ((z[i + 2] == 'x' || z[i + 2] == 'X') &&
                           idb_sql_isxdigit((unsigned char)z[i + 3])) {
                    p->nonstd = 1;
                    t |= 1;
                    for (j = i + 4; idb_sql_isxdigit((unsigned char)z[j]); j++) {
                    }
                    goto finish;
                }
            }
        }
    }
digits:
    for (j = i + 1;; j++) {
        c = z[j];
        if (isdig((unsigned char)c))
            continue;
        if (c == '.') {
            if (t & 2) {
                p->ierr = j;
                return -1;
            }
            t |= 2;
            continue;
        }
        if (c == 'e' || c == 'E') {
            if (z[j - 1] < '0') {
                if (z[j - 1] == '.' && j - 2 >= i && isdig((unsigned char)z[j - 2])) {
                    p->nonstd = 1;
                    t |= 1;
                } else {
                    p->ierr = j;
                    return -1;
                }
            }
            if (seen_e) {
                p->ierr = j;
                return -1;
            }
            t |= 2;
            seen_e = 1;
            c = z[j + 1];
            if (c == '+' || c == '-') {
                j++;
                c = z[j + 1];
            }
            if (c < '0' || c > '9') {
                p->ierr = j;
                return -1;
            }
            continue;
        }
        break;
    }
    if (z[j - 1] < '0') {
        if (z[j - 1] == '.' && j - 2 >= i && isdig((unsigned char)z[j - 2])) {
            p->nonstd = 1;
            t |= 1;
        } else {
            p->ierr = j;
            return -1;
        }
    }
finish:
    if (z[i] == '+')
        i++;
    idb_json_append_node(p, (uint8_t)(IDB_JSONB_INT + t), j - i, &z[i]);
    return (int)j;
}

int idb_json_parse_text(idb_json *p)
{
    const char *z = p->json;
    int i = idb_json_translate(p, 0);

    if (p->oom)
        i = -1;
    if (i > 0) {
        while (is_space((unsigned char)z[i]))
            i++;
        if (z[i]) {
            i += (int)json5_space(&z[i]);
            if (z[i]) {
                idb_json_reset(p);
                return 1;
            }
            p->nonstd = 1;
        }
    }
    if (i <= 0) {
        idb_json_reset(p);
        return 1;
    }
    return 0;
}
