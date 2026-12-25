/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file tok_unicode61.c
 * @brief The unicode61 tokenizer: SQLite 3.54.0's FTS5 unicode61, byte for byte, on tables
 *        generated from the same Unicode 6.1.0 data (tok_unicode61_tables.c).
 *
 * @status Complete: every codepoint and every option set the stores use match the SQLite oracle
 *         (make fts-oracle).
 * @issues None
 * @todo None
 *
 * Every step follows SQLite's fts5_tokenize.c and fts5_unicode2.c, including what is easy to get
 * "more right" and so wrong:
 *   - UTF-8 is read as the amalgamation's READ_UTF8 reads it (utf.c): a lead byte takes every
 *     continuation byte after it, overlong forms below 0x80 and surrogates become U+FFFD, a stray
 *     continuation byte is the codepoint of its own value, U+FFFE/U+FFFF pass through;
 *   - a token starts only at a token character, but once started it also takes combining marks
 *     (isdiacritic), which remove_diacritics then drops;
 *   - codepoints with no table entry (unassigned, or inside a UnicodeData First/Last range such as
 *     CJK ideographs, Hangul syllables, private use planes) are category 0, which every non-empty
 *     categories list includes: they are token characters;
 *   - tokenchars/separators entries outside ASCII are kept only when they change the codepoint's
 *     class and are not combining marks; the list is sorted as unsigned but searched as int.
 */
#include "fts/fts_tok.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "fts/tok_unicode61_tables.h"

#define CAT_LL 5
#define CAT_LU 9
#define CAT_LC 30

struct idb_tok {
    unsigned char ascii[128]; /* ASCII token characters */
    unsigned char cat[32];    /* token categories (index 0 = no table entry) */
    int remove_diacritics;    /* 0, 1 or 2 */
    int nexc;
    int32_t *exc; /* non-ASCII tokenchars/separators exceptions */
    char *fold;   /* token output buffer */
    int nfold;
};

/* ---- table lookups ---- */

int idb_u61_category(uint32_t cp)
{
    int res = -1, lo, hi, ret;
    uint16_t key;

    if (cp >= (1u << 20))
        return 0;
    lo = idb_u61_cat_block[cp >> 16];
    hi = idb_u61_cat_block[1 + (cp >> 16)];
    key = (uint16_t)(cp & 0xFFFF);
    while (hi > lo) {
        int mid = (hi + lo) / 2;

        if (key >= idb_u61_cat_map[mid]) {
            res = mid;
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (res < 0)
        return 0;
    if (key >= idb_u61_cat_map[res] + (idb_u61_cat_data[res] >> 5))
        return 0;
    ret = idb_u61_cat_data[res] & 0x1F;
    if (ret != CAT_LC)
        return ret;
    return ((key - idb_u61_cat_map[res]) & 0x01) ? CAT_LL : CAT_LU;
}

static int remove_diacritic(int c, int complex)
{
    unsigned int key = (((unsigned int)c) << 3) | 0x7u;
    int res = 0, lo = 0, hi = idb_u61_dia_n - 1;

    while (hi >= lo) {
        int mid = (hi + lo) / 2;

        if (key >= idb_u61_dia_key[mid]) {
            res = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (!complex && (idb_u61_dia_char[res] & 0x80))
        return c;
    return (c > (idb_u61_dia_key[res] >> 3) + (idb_u61_dia_key[res] & 0x07))
               ? c
               : (int)(idb_u61_dia_char[res] & 0x7F);
}

int idb_u61_fold(int c, int remove_diacritics)
{
    int ret = c;

    if (c < 128) {
        if (c >= 'A' && c <= 'Z')
            ret = c + ('a' - 'A');
    } else if (c < 65536) {
        int lo = 0, hi = idb_u61_fold_tab_n - 1, res = -1;
        const struct idb_u61_fold_entry *p;

        while (hi >= lo) {
            int mid = (hi + lo) / 2;

            if (c - idb_u61_fold_tab[mid].code >= 0) {
                res = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        p = &idb_u61_fold_tab[res]; /* res >= 0: the first entry is 'A' < 128 */
        if (c < p->code + p->count && 0 == (0x01 & p->flags & (p->code ^ c)))
            ret = (c + idb_u61_fold_off[p->flags >> 1]) & 0x0000FFFF;
        if (remove_diacritics)
            ret = remove_diacritic(ret, remove_diacritics == 2);
    } else {
        for (int i = 0; i < idb_u61_fold_high_n; i++) {
            const struct idb_u61_fold_high *h = &idb_u61_fold_high[i];

            if ((uint32_t)c >= h->first && (uint32_t)c < h->first + h->count) {
                ret = c + h->off;
                break;
            }
        }
    }
    return ret;
}

int idb_u61_isdiacritic(int c)
{
    if (c < idb_u61_mark_lo || c > idb_u61_mark_hi)
        return 0;
    return (c < idb_u61_mark_lo + 32)
               ? (idb_u61_mark_mask0 & ((uint32_t)1 << (c - idb_u61_mark_lo))) != 0
               : (idb_u61_mark_mask1 & ((uint32_t)1 << (c - idb_u61_mark_lo - 32))) != 0;
}

int idb_u61_cat_parse(const char *z, unsigned char a[32])
{
    static const struct {
        char major;
        const char *minors; /* second letters, in order */
        unsigned char idx[8];
    } groups[] = {
        {'C', "cfnso", {1, 2, 3, 4, 31}},
        {'L', "lmotuC", {5, 6, 7, 8, 9, 30}},
        {'M', "cen", {10, 11, 12}},
        {'N', "dlo", {13, 14, 15}},
        {'P', "cdefios", {16, 17, 18, 19, 20, 21, 22}},
        {'S', "ckmo", {23, 24, 25, 26}},
        {'Z', "lps", {27, 28, 29}},
    };

    a[0] = 1;
    for (size_t g = 0; g < sizeof groups / sizeof groups[0]; g++) {
        size_t n = strlen(groups[g].minors);

        if (z[0] != groups[g].major)
            continue;
        if (z[1] == '*') {
            for (size_t i = 0; i < n; i++)
                a[groups[g].idx[i]] = 1;
            return 0;
        }
        for (size_t i = 0; i < n; i++) {
            if (z[1] == groups[g].minors[i]) {
                a[groups[g].idx[i]] = 1;
                return 0;
            }
        }
        return 1;
    }
    return 1;
}

/* ---- UTF-8 (the amalgamation's READ_UTF8 / WRITE_UTF8) ---- */

static const unsigned char utf8_trans1[] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
};

static uint32_t read_utf8(const unsigned char **pz, const unsigned char *end)
{
    const unsigned char *z = *pz;
    uint32_t c = *(z++);

    if (c >= 0xc0) {
        c = utf8_trans1[c - 0xc0];
        while (z < end && (*z & 0xc0) == 0x80)
            c = (c << 6) + (0x3fu & *(z++));
        if (c < 0x80 || (c & 0xFFFFF800u) == 0xD800)
            c = 0xFFFD;
    }
    *pz = z;
    return c;
}

static char *write_utf8(char *out, uint32_t c)
{
    if (c < 0x00080) {
        *out++ = (char)(c & 0xFF);
    } else if (c < 0x00800) {
        *out++ = (char)(0xC0 + ((c >> 6) & 0x1F));
        *out++ = (char)(0x80 + (c & 0x3F));
    } else if (c < 0x10000) {
        *out++ = (char)(0xE0 + ((c >> 12) & 0x0F));
        *out++ = (char)(0x80 + ((c >> 6) & 0x3F));
        *out++ = (char)(0x80 + (c & 0x3F));
    } else {
        *out++ = (char)(0xF0 + ((c >> 18) & 0x07));
        *out++ = (char)(0x80 + ((c >> 12) & 0x3F));
        *out++ = (char)(0x80 + ((c >> 6) & 0x3F));
        *out++ = (char)(0x80 + (c & 0x3F));
    }
    return out;
}

/* ---- options ---- */

/* SQLite's sqlite3_stricmp: ASCII case folding only. */
static int ascii_ieq(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;

        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
        if (x == 0)
            return 1;
    }
}

static int is_exception(const idb_tok *p, int32_t c)
{
    int lo = 0, hi = p->nexc - 1;

    while (hi >= lo) {
        int mid = (hi + lo) / 2;

        if (c == p->exc[mid])
            return 1;
        if (c > p->exc[mid])
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return 0;
}

static int add_exceptions(idb_tok *p, const char *z, int tokenchars)
{
    size_t n = strlen(z);
    const unsigned char *s = (const unsigned char *)z, *end = s + n;
    int32_t *exc;
    int nnew;

    if (n == 0)
        return IDB_OK;
    exc = realloc(p->exc, (n + (size_t)p->nexc) * sizeof *exc);
    if (!exc)
        return IDB_ENOMEM;
    p->exc = exc;
    nnew = p->nexc;
    while (s < end) {
        uint32_t c = read_utf8(&s, end);

        if (c < 128) {
            p->ascii[c] = (unsigned char)tokenchars;
        } else if (p->cat[idb_u61_category(c)] != tokenchars &&
                   idb_u61_isdiacritic((int)c) == 0) {
            int i;

            for (i = 0; i < nnew; i++)
                if ((uint32_t)exc[i] > c)
                    break;
            memmove(&exc[i + 1], &exc[i], (size_t)(nnew - i) * sizeof *exc);
            exc[i] = (int32_t)c;
            nnew++;
        }
    }
    p->nexc = nnew;
    return IDB_OK;
}

static int set_categories(idb_tok *p, const char *z)
{
    int i = 0, t = 0;

    while (*z) {
        while (*z == ' ' || *z == '\t')
            z++;
        if (*z && idb_u61_cat_parse(z, p->cat))
            return IDB_EARG;
        while (*z != ' ' && *z != '\t' && *z != '\0')
            z++;
    }
    /* sqlite3Fts5UnicodeAscii: the ASCII table from the first category runs. */
    while (i < 128) {
        int tok = p->cat[idb_u61_cat_data[t] & 0x1F];
        int n = (idb_u61_cat_data[t] >> 5) + i;

        for (; i < 128 && i < n; i++)
            p->ascii[i] = (unsigned char)tok;
        t++;
    }
    p->ascii[0] = 0; /* NUL is never a token character */
    return IDB_OK;
}

static void u61_destroy(idb_tok *p)
{
    if (p) {
        free(p->exc);
        free(p->fold);
        free(p);
    }
}

static int u61_create(const char *const *argv, int argc, idb_tok **out)
{
    const char *cats = "L* N* Co";
    idb_tok *p;
    int rc = IDB_OK;

    *out = NULL;
    if (argc < 0 || argc % 2 || (argc && !argv))
        return IDB_EARG;
    for (int i = 0; i < argc; i++)
        if (!argv[i])
            return IDB_EARG;
    p = calloc(1, sizeof *p);
    if (!p)
        return IDB_ENOMEM;
    p->remove_diacritics = 1;
    p->nfold = 64;
    p->fold = malloc((size_t)p->nfold);
    if (!p->fold)
        rc = IDB_ENOMEM;
    for (int i = 0; rc == IDB_OK && i < argc; i += 2)
        if (ascii_ieq(argv[i], "categories"))
            cats = argv[i + 1];
    if (rc == IDB_OK)
        rc = set_categories(p, cats);
    for (int i = 0; rc == IDB_OK && i < argc; i += 2) {
        const char *v = argv[i + 1];

        if (ascii_ieq(argv[i], "remove_diacritics")) {
            if ((v[0] != '0' && v[0] != '1' && v[0] != '2') || v[1])
                rc = IDB_EARG;
            else
                p->remove_diacritics = v[0] - '0';
        } else if (ascii_ieq(argv[i], "tokenchars")) {
            rc = add_exceptions(p, v, 1);
        } else if (ascii_ieq(argv[i], "separators")) {
            rc = add_exceptions(p, v, 0);
        } else if (!ascii_ieq(argv[i], "categories")) {
            rc = IDB_EARG;
        }
    }
    if (rc != IDB_OK) {
        u61_destroy(p);
        return rc;
    }
    *out = p;
    return IDB_OK;
}

static int is_tokenchar(const idb_tok *p, uint32_t c)
{
    return p->cat[idb_u61_category(c)] ^ is_exception(p, (int32_t)c);
}

static int u61_tokenize(idb_tok *p, void *ctx, int flags, const char *text, int ntext,
                        const char *locale, int nlocale, idb_tok_cb cb)
{
    const unsigned char *z = (const unsigned char *)text;
    const unsigned char *end = z + (ntext > 0 ? ntext : 0);
    const unsigned char *a = p->ascii;
    int rc = IDB_OK;

    (void)flags;
    (void)locale;
    (void)nlocale;
    while (rc == IDB_OK) {
        char *out = p->fold;
        uint32_t c;
        int is = 0, ie = 0;

        /* Skip separators up to the first token character. */
        for (;;) {
            if (z >= end)
                return IDB_OK;
            if (*z & 0x80) {
                is = (int)(z - (const unsigned char *)text);
                c = read_utf8(&z, end);
                if (is_tokenchar(p, c))
                    goto non_ascii_tokenchar;
            } else {
                if (a[*z]) {
                    is = (int)(z - (const unsigned char *)text);
                    goto ascii_tokenchar;
                }
                z++;
            }
        }

        /* Take token characters (and, once inside a token, combining marks), folding them. */
        while (z < end) {
            if (out - p->fold > p->nfold - 6) {
                ptrdiff_t used = out - p->fold;
                char *grown = realloc(p->fold, (size_t)p->nfold * 2);

                if (!grown)
                    return IDB_ENOMEM;
                p->fold = grown;
                p->nfold *= 2;
                out = grown + used;
            }
            if (*z & 0x80) {
                c = read_utf8(&z, end);
                if (is_tokenchar(p, c) || idb_u61_isdiacritic((int)c)) {
                non_ascii_tokenchar:
                    c = (uint32_t)idb_u61_fold((int)c, p->remove_diacritics);
                    if (c)
                        out = write_utf8(out, c);
                } else {
                    break;
                }
            } else if (a[*z] == 0) {
                break;
            } else {
            ascii_tokenchar:
                *out++ = (char)((*z >= 'A' && *z <= 'Z') ? *z + 32 : *z);
                z++;
            }
            ie = (int)(z - (const unsigned char *)text);
        }

        rc = cb(ctx, 0, p->fold, (int)(out - p->fold), is, ie);
    }
    return rc == IDB_TOK_DONE ? IDB_OK : rc;
}

const idb_tokenizer idb_tok_unicode61 = {"unicode61", u61_create, u61_destroy, u61_tokenize};
