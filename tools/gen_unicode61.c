/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file gen_unicode61.c
 * @brief Generates src/fts/tok_unicode61_tables.c (category, case-fold and diacritic tables of the
 *        unicode61 tokenizer) from the Unicode Character Database files SQLite's tables come from.
 *
 * @status Complete: reproduces SQLite 3.54.0's tables from Unicode 6.1.0 (make fts-tables-check).
 * @issues None
 * @todo None
 *
 * Usage: gen_unicode61 CaseFolding.txt UnicodeData.txt > src/fts/tok_unicode61_tables.c
 *
 * This is a C port of SQLite's ext/fts3/unicode/mkunicode.tcl (run with -fts5), the generator of
 * fts5_unicode2.c. The tables must match SQLite's exactly, quirks included, so each step follows the
 * Tcl one for one:
 *   - fold: CaseFolding.txt status C and S mappings, packed into (first, flags, count) runs with a
 *     step of 1 or 2 and a shared offset table; runs starting above U+10000 become a short list;
 *   - diacritics: UnicodeData.txt two-element canonical decompositions <letter> <mark> whose
 *     letter is ASCII (directly, or through an earlier mapping: "indirect", used only by
 *     remove_diacritics 2); upper-case codepoints are skipped (they are folded first). The marks
 *     themselves map to nothing. Runs of up to 8 codepoints with one result share an entry, and
 *     may skip over upper-case codepoints;
 *   - categories: every UnicodeData.txt line below U+100000 (range First/Last lines count as two
 *     single codepoints, so the codepoints between them have no entry: category 0), packed into
 *     runs of one category, plus "LC" runs that alternate Lu, Ll.
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CP 0x110000

/* Category numbers, in mkunicode.tcl's order (1-based; 0 = no entry). */
static const char *const cat_names[] = {
    "Cc", "Cf", "Cn", "Cs", "Ll", "Lm", "Lo", "Lt", "Lu", "Mc", "Me", "Mn", "Nd", "Nl", "No", "Pc",
    "Pd", "Pe", "Pf", "Pi", "Po", "Ps", "Sc", "Sk", "Sm", "So", "Zl", "Zp", "Zs", "LC", "Co",
};
enum { CAT_N = (int)(sizeof cat_names / sizeof cat_names[0]) };

static int32_t fold_to[MAX_CP]; /* CaseFolding C/S target, or -1 */

struct ud_line {
    uint32_t cp;
    int cat;          /* 1..CAT_N */
    char decomp[128]; /* field 5 as written */
};
static struct ud_line *ud;
static size_t ud_n, ud_cap;

static void die(const char *msg, const char *arg)
{
    fprintf(stderr, "gen_unicode61: %s%s%s\n", msg, arg ? ": " : "", arg ? arg : "");
    exit(1);
}

static int cat_number(const char *name)
{
    for (int i = 0; i < CAT_N; i++)
        if (strcmp(cat_names[i], name) == 0)
            return i + 1;
    die("unknown category", name);
    return 0;
}

static uint32_t hex(const char *s, const char *line)
{
    char *end;
    unsigned long v = strtoul(s, &end, 16);

    if (end == s || v >= MAX_CP)
        die("bad codepoint", line);
    return (uint32_t)v;
}

/* Split line at ';' into at most max fields (in place). Returns the field count. */
static int split(char *line, char **f, int max)
{
    int n = 0;

    f[n++] = line;
    for (char *p = line; *p; p++) {
        if (*p == ';') {
            *p = '\0';
            if (n == max)
                return max + 1;
            f[n++] = p + 1;
        }
    }
    return n;
}

static void trim(char *s)
{
    size_t n = strlen(s), i = 0;

    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    while (s[i] == ' ' || s[i] == '\t')
        i++;
    memmove(s, s + i, n - i + 1);
}

static void load_casefolding(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];

    if (!f)
        die("cannot open", path);
    for (uint32_t i = 0; i < MAX_CP; i++)
        fold_to[i] = -1;
    while (fgets(line, sizeof line, f)) {
        char *fl[8];

        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        if (split(line, fl, 8) < 3)
            die("bad CaseFolding line", line);
        trim(fl[1]);
        trim(fl[2]);
        if (strcmp(fl[1], "C") == 0 || strcmp(fl[1], "S") == 0) {
            if (strchr(fl[2], ' '))
                die("C/S mapping to more than one codepoint", fl[2]);
            fold_to[hex(fl[0], line)] = (int32_t)hex(fl[2], line);
        }
    }
    fclose(f);
}

static void load_unicodedata(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[1024];

    if (!f)
        die("cannot open", path);
    while (fgets(line, sizeof line, f)) {
        char *fl[16];
        struct ud_line *u;

        if (line[0] == '\n' || line[0] == '\r')
            continue;
        if (split(line, fl, 15) != 15)
            die("parse error", line);
        if (ud_n == ud_cap) {
            ud_cap = ud_cap ? ud_cap * 2 : 32768;
            ud = realloc(ud, ud_cap * sizeof *ud);
            if (!ud)
                die("out of memory", NULL);
        }
        u = &ud[ud_n++];
        u->cp = hex(fl[0], fl[0]);
        u->cat = cat_number(fl[2]);
        if (strlen(fl[5]) >= sizeof u->decomp)
            die("decomposition too long", fl[0]);
        strcpy(u->decomp, fl[5]);
    }
    fclose(f);
}

/* ---- diacritics (rd_load_unicodedata_text, print_rd, print_isdiacritic) ---- */

struct rd_map {
    uint32_t cp;
    char ch; /* lower-case ASCII letter, or 0 = remove */
    int indirect;
};
static struct rd_map *rd;
static size_t rd_n;

static int cmp_rd(const void *a, const void *b)
{
    const struct rd_map *x = a, *y = b;

    return (x->cp > y->cp) - (x->cp < y->cp);
}

static void build_rd(void)
{
    static int32_t mapping[MAX_CP]; /* accented codepoint -> its ASCII letter, or -1 */
    static unsigned char dia[MAX_CP];

    for (uint32_t i = 0; i < MAX_CP; i++)
        mapping[i] = -1;
    rd = calloc(ud_n + MAX_CP / 64, sizeof *rd);
    if (!rd)
        die("out of memory", NULL);
    for (size_t k = 0; k < ud_n; k++) {
        char tmp[128], *w0, *w1, *w2, *save = NULL;
        uint32_t cp = ud[k].cp, ascii, mark;
        int indirect = 0;

        strcpy(tmp, ud[k].decomp);
        w0 = strtok_r(tmp, " ", &save);
        w1 = w0 ? strtok_r(NULL, " ", &save) : NULL;
        w2 = w1 ? strtok_r(NULL, " ", &save) : NULL;
        if (!w0 || !w1 || w2)
            continue; /* Tcl: [llength] != 2 */
        for (const char *p = w0; *p; p++)
            if (!isxdigit((unsigned char)*p))
                goto next; /* "<compat>" etc. */
        ascii = hex(w0, w0);
        mark = hex(w1, w1);
        if (fold_to[cp] >= 0)
            continue; /* upper case: folded before this table is used */
        if (dia[mark] && mapping[ascii] >= 0) {
            ascii = (uint32_t)mapping[ascii];
            indirect = 1;
        }
        if ((ascii >= 'a' && ascii <= 'z') || (ascii >= 'A' && ascii <= 'Z')) {
            rd[rd_n].cp = cp;
            rd[rd_n].ch = (char)tolower((int)ascii);
            rd[rd_n].indirect = indirect;
            rd_n++;
            mapping[cp] = (int32_t)ascii;
            dia[mark] = 1;
        }
    next:;
    }
    for (uint32_t m = 0; m < MAX_CP; m++) {
        if (dia[m]) {
            rd[rd_n].cp = m;
            rd[rd_n].ch = 0;
            rd[rd_n].indirect = 0;
            rd_n++;
        }
    }
    qsort(rd, rd_n, sizeof *rd, cmp_rd);
    for (size_t i = 1; i < rd_n; i++)
        if (rd[i].cp == rd[i - 1].cp)
            die("codepoint both mapped and a mark", NULL);
}

static void print_rd(void)
{
    uint32_t first = rd[0].cp, nrange = 1;
    char cprev = rd[0].ch;
    int fprev = rd[0].indirect;
    unsigned long *keys = calloc(rd_n + 1, sizeof *keys);
    char *chars = calloc(rd_n + 1, 1);
    int *flags = calloc(rd_n + 1, sizeof *flags);
    size_t n = 0;

    if (!keys || !chars || !flags)
        die("out of memory", NULL);
    for (size_t k = 1; k <= rd_n; k++) {
        if (k < rd_n) {
            uint32_t i = rd[k].cp;

            if (cprev == rd[k].ch && fprev == rd[k].indirect) {
                uint32_t j;

                for (j = first + nrange; j < i; j++)
                    if (fold_to[j] < 0)
                        break;
                if (j == i && 1 + i - first <= 8) {
                    nrange = 1 + i - first;
                    continue;
                }
            }
        }
        keys[n] = ((unsigned long)first << 3) + nrange - 1;
        if (keys[n] > 0xFFFF)
            die("diacritic key does not fit 16 bits", NULL);
        chars[n] = cprev;
        flags[n] = fprev;
        n++;
        if (k < rd_n) {
            first = rd[k].cp;
            cprev = rd[k].ch;
            fprev = rd[k].indirect;
            nrange = 1;
        }
    }
    printf("/* Diacritic removal: entry i covers codepoints (key>>3) .. (key>>3)+(key&7); ch is the\n"
           "** ASCII letter, 0 to drop the codepoint, | 0x80 when only remove_diacritics 2 applies it. */\n");
    printf("const uint16_t idb_u61_dia_key[%zu] = {\n    0,", n + 1);
    for (size_t i = 0; i < n; i++)
        printf("%s%lu,", (i + 1) % 10 == 0 ? "\n    " : " ", keys[i]);
    printf("\n};\nconst unsigned char idb_u61_dia_char[%zu] = {\n    0,", n + 1);
    for (size_t i = 0; i < n; i++) {
        unsigned v = (unsigned char)chars[i] | (flags[i] ? 0x80u : 0u);

        printf("%s0x%02x,", (i + 1) % 12 == 0 ? "\n    " : " ", v);
    }
    printf("\n};\nconst int idb_u61_dia_n = %zu;\n\n", n + 1);
    free(keys);
    free(chars);
    free(flags);
}

static void print_isdiacritic(void)
{
    uint32_t lo = 0, hi = 0;
    uint64_t m0 = 0, m1 = 0;
    int any = 0;

    for (size_t k = 0; k < rd_n; k++) {
        if (rd[k].indirect || rd[k].ch || rd[k].cp == 0)
            continue;
        if (!any)
            lo = rd[k].cp;
        hi = rd[k].cp;
        any = 1;
    }
    for (size_t k = 0; k < rd_n; k++) {
        uint32_t i;

        if (rd[k].indirect || rd[k].ch || rd[k].cp == 0)
            continue;
        i = rd[k].cp - lo;
        if (i >= 64)
            die("diacritic marks span more than 64 codepoints", NULL);
        if (i < 32)
            m0 |= (uint64_t)1 << i;
        else
            m1 |= (uint64_t)1 << (i - 32);
    }
    printf("/* Combining marks the diacritic table drops: codepoints lo .. hi, bit (c - lo) of mask. */\n");
    printf("const int idb_u61_mark_lo = %u, idb_u61_mark_hi = %u;\n", lo, hi);
    printf("const uint32_t idb_u61_mark_mask0 = 0x%08llXu, idb_u61_mark_mask1 = 0x%08llXu;\n\n",
           (unsigned long long)m0, (unsigned long long)m1);
}

/* ---- case folding (tl_create_records, print_fold) ---- */

struct tl_rec {
    uint32_t first, incr, count;
    long off;
};

static void print_fold(void)
{
    static struct tl_rec rec[MAX_CP / 2];
    size_t nrec = 0;
    int have = 0;
    uint32_t first = 0, nincr = 0, nrange = 0;
    long noff = 0;
    unsigned long offs[256];
    size_t noffs = 0;

    for (uint32_t code = 0; code < MAX_CP; code++) {
        long mapping;

        if (fold_to[code] < 0)
            continue;
        mapping = fold_to[code];
        if (!have) {
            first = code;
            noff = mapping - (long)code;
            nrange = 1;
            nincr = 1;
            have = 1;
        } else {
            long diff = (long)code - ((long)first + (long)nincr * ((long)nrange - 1));

            if (nrange == 1 && (diff == 1 || diff == 2))
                nincr = (uint32_t)diff;
            if (diff != (long)nincr || mapping - (long)code != noff) {
                if (nrange == 1)
                    nincr = 1;
                rec[nrec++] = (struct tl_rec){first, nincr, nrange, noff};
                first = code;
                noff = mapping - (long)code;
                nrange = 1;
                nincr = 1;
            } else {
                nrange++;
            }
        }
    }
    rec[nrec++] = (struct tl_rec){first, nincr, nrange, noff};

    /* tl_generate_ioff_table: every distinct offset (negative + 65536), sorted. */
    for (size_t r = 0; r < nrec; r++) {
        unsigned long o = (unsigned long)(rec[r].off < 0 ? rec[r].off + 65536 : rec[r].off);
        size_t i;

        for (i = 0; i < noffs && offs[i] != o; i++)
            ;
        if (i == noffs) {
            if (noffs == 128)
                die("too many distinct fold offsets", NULL);
            offs[noffs++] = o;
        }
    }
    for (size_t i = 1; i < noffs; i++)
        for (size_t j = i; j > 0 && offs[j - 1] > offs[j]; j--) {
            unsigned long t = offs[j];

            offs[j] = offs[j - 1];
            offs[j - 1] = t;
        }

    printf("/* Case folding below U+10000: codepoints code .. code+count-1 (every second one when flags & 1)\n"
           "** fold to (c + idb_u61_fold_off[flags >> 1]) & 0xFFFF. */\n");
    printf("const struct idb_u61_fold_entry idb_u61_fold_tab[] = {\n");
    size_t col = 0, nent = 0;
    for (size_t r = 0; r < nrec; r++) {
        unsigned long o = (unsigned long)(rec[r].off < 0 ? rec[r].off + 65536 : rec[r].off);
        unsigned fl = 0, cnt = rec[r].count;
        size_t idx;

        if (rec[r].first > 65536)
            continue;
        if (rec[r].incr == 2) {
            fl = 1;
            cnt *= 2;
        }
        for (idx = 0; offs[idx] != o; idx++)
            ;
        fl += (unsigned)idx * 2;
        if (cnt > 255 || fl > 255 || rec[r].first > 0xFFFF)
            die("fold entry does not fit its fields", NULL);
        printf("%s{%u, %u, %u},", col == 0 ? "    " : " ", rec[r].first, fl, cnt);
        if (++col == 4) {
            printf("\n");
            col = 0;
        }
        nent++;
    }
    printf("%s};\nconst int idb_u61_fold_tab_n = %zu;\n", col ? "\n" : "", nent);
    printf("const uint16_t idb_u61_fold_off[%zu] = {\n   ", noffs);
    for (size_t i = 0; i < noffs; i++)
        printf(" %lu,%s", offs[i], (i + 1) % 10 == 0 && i + 1 < noffs ? "\n   " : "");
    printf("\n};\n\n");

    printf("/* Case folding above U+10000: codepoints first .. first+count-1 fold to c + off. */\n");
    printf("const struct idb_u61_fold_high idb_u61_fold_high[] = {\n");
    size_t nhigh = 0;
    for (size_t r = 0; r < nrec; r++) {
        if (rec[r].first <= 65536)
            continue;
        if (rec[r].incr == 2)
            die("fold run above U+10000 with step 2", NULL);
        printf("    {%u, %u, %ld},\n", rec[r].first, rec[r].count, rec[r].off);
        nhigh++;
    }
    if (nhigh == 0)
        die("no fold runs above U+10000 (the table must not be empty)", NULL);
    printf("};\nconst int idb_u61_fold_high_n = %zu;\n\n", nhigh);
}

/* ---- categories (print_categories) ---- */

static void print_categories(void)
{
    const int LC = cat_number("LC"), LU = cat_number("Lu"), LL = cat_number("Ll");
    struct ent {
        uint32_t cp;
        int cls;
        uint32_t n;
    } *e = calloc(ud_n + 1, sizeof *e);
    size_t ne = 0;
    uint32_t nrepeat = 0, first = ud[0].cp;
    int cls = ud[0].cat;
    long prev = -1;

    if (!e)
        die("out of memory", NULL);
    for (size_t k = 0; k < ud_n; k++) {
        uint32_t cp = ud[k].cp;
        int cl = ud[k].cat, bnew = 0;

        if (cp >= (1u << 20))
            continue;
        if ((long)cp != prev + 1)
            bnew = 1;
        else if (cl == cls || (cls == LC && cl == ((nrepeat & 1) ? LL : LU)))
            nrepeat++;
        else if (cls == LU && nrepeat == 1 && cl == LL) {
            cls = LC;
            nrepeat++;
        } else
            bnew = 1;
        if (bnew) {
            e[ne++] = (struct ent){first, cls, nrepeat};
            nrepeat = 1;
            first = cp;
            cls = cl;
        }
        prev = (long)cp;
    }
    if (nrepeat > 0)
        e[ne++] = (struct ent){first, cls, nrepeat};

    size_t block[17] = {0};
    for (size_t i = 0; i < ne; i++) {
        uint32_t b = e[i].cp >> 16;

        if (b > 0 && block[b] == 0)
            for (uint32_t j = 1; j <= b; j++)
                if (block[j] == 0)
                    block[j] = i;
    }
    for (int i = 1; i < 17; i++)
        if (block[i] == 0)
            block[i] = ne;

    printf("/* Categories below U+100000: entries block[cp >> 16] .. block[(cp >> 16) + 1] - 1 cover\n"
           "** (cp & 0xFFFF) from map[i] for data[i] >> 5 codepoints, category data[i] & 0x1F (LC = Lu, Ll\n"
           "** alternating). A codepoint with no entry is category 0. */\n");
    printf("const uint16_t idb_u61_cat_block[17] = {\n   ");
    for (int i = 0; i < 17; i++)
        printf(" %zu,%s", block[i], i == 9 ? "\n   " : "");
    printf("\n};\nconst uint16_t idb_u61_cat_map[%zu] = {", ne);
    for (size_t i = 0; i < ne; i++)
        printf("%s%u,", i % 10 == 0 ? "\n    " : " ", e[i].cp & 0xFFFF);
    printf("\n};\nconst uint16_t idb_u61_cat_data[%zu] = {", ne);
    for (size_t i = 0; i < ne; i++) {
        unsigned long v = ((unsigned long)e[i].n << 5) + (unsigned long)e[i].cls;

        if (v > 0xFFFF)
            die("category run does not fit 16 bits", NULL);
        printf("%s%lu,", i % 10 == 0 ? "\n    " : " ", v);
    }
    printf("\n};\n");
    free(e);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: gen_unicode61 CaseFolding.txt UnicodeData.txt\n");
        return 2;
    }
    load_casefolding(argv[1]);
    load_unicodedata(argv[2]);
    build_rd();

    printf("/* SPDX-License-Identifier: AGPL-3.0-or-later */\n"
           "/* Copyright (C) 2026 David (Corey) Herrera */\n"
           "/**\n"
           " * @file tok_unicode61_tables.c\n"
           " * @brief GENERATED by tools/gen_unicode61.c from Unicode 6.1.0 (the UCD version of SQLite\n"
           " *        3.54.0's unicode61 tables); do not edit. Regenerate: make fts-tables.\n"
           " *\n"
           " * @status Generated\n"
           " * @issues None\n"
           " * @todo None\n"
           " */\n"
           "#include \"fts/tok_unicode61_tables.h\"\n\n");
    print_rd();
    print_isdiacritic();
    print_fold();
    print_categories();
    return 0;
}
