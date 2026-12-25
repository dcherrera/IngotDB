/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fts_unicode61_golden.h
 * @brief unicode61 cases with their expected tokens, shared by test_fts_unicode61 (checks IngotDB
 *        against them) and the oracle test (checks them against SQLite), plus the table fingerprint.
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * want: each token as "<folded bytes>:<start>:<end>;" in order; "!" = create must fail. No case
 * puts ';' or ':' inside a token. ntext -1 = strlen(text).
 */
#ifndef IDB_FTS_UNICODE61_GOLDEN_H
#define IDB_FTS_UNICODE61_GOLDEN_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct u61_golden {
    const char *opts[6];
    int nopt;
    const char *text;
    int ntext;
    const char *want;
};

static const struct u61_golden u61_golden[] = {
    {{0}, 0, "Hello, World", -1, "hello:0:5;world:7:12;"},
    {{0}, 0, "\xc3\x9cn\xc3\xaf" "c\xc3\xb6" "d\xc3\xa9 fa\xc3\xa7" "ade", -1, "unicode:0:11;facade:12:19;"},
    {{"remove_diacritics", "0"}, 2, "\xc3\x9cn\xc3\xaf" "c\xc3\xb6" "d\xc3\xa9 fa\xc3\xa7" "ade", -1,
     "\xc3\xbcn\xc3\xaf" "c\xc3\xb6" "d\xc3\xa9:0:11;fa\xc3\xa7" "ade:12:19;"},
    /* U+01D6 decomposes to U+00FC + mark: an indirect mapping, applied by 2 only */
    {{0}, 0, "\xc7\x96x", -1, "\xc7\x96x:0:3;"},
    {{"remove_diacritics", "2"}, 2, "\xc7\x96x", -1, "ux:0:3;"},
    /* a combining mark continues a token (and is dropped), but never starts one */
    {{0}, 0, "e\xcc\x81te", -1, "ete:0:5;"},
    {{"remove_diacritics", "0"}, 2, "e\xcc\x81te", -1, "e\xcc\x81te:0:5;"},
    {{0}, 0, "\xcc\x81" "abc", -1, "abc:2:5;"},
    /* inside the CJK First/Last range: no table entry, category 0, a token character */
    {{0}, 0, "\xe4\xb8\xad\xe6\x96\x87", -1, "\xe4\xb8\xad\xe6\x96\x87:0:6;"},
    {{"tokenchars", "-_"}, 2, "foo-bar_baz qux", -1, "foo-bar_baz:0:11;qux:12:15;"},
    {{"separators", "x\xc3\xa9"}, 2, "axb a\xc3\xa9" "b", -1, "a:0:1;b:2:3;a:4:5;b:7:8;"},
    {{"categories", "L*"}, 2, "abc123 def", -1, "abc:0:3;def:7:10;"},
    /* malformed UTF-8, read as the amalgamation reads it */
    {{0}, 0, "a\x80" "b", -1, "a:0:1;b:2:3;"},
    {{0}, 0, "a\xc3", -1, "a:0:1;"},
    {{0}, 0, "x\xc1\x81y", -1, "x:0:1;y:3:4;"},
    {{0}, 0, "x\xed\xa0\x80y", -1, "x:0:1;y:4:5;"},
    {{0}, 0, "a\xef\xbf\xbe" "b", -1, "a\xef\xbf\xbe" "b:0:5;"},
    /* folding above U+10000 (Deseret), plane 16, a sign that folds to ASCII */
    {{0}, 0, "\xf0\x90\x90\x80", -1, "\xf0\x90\x90\xa8:0:4;"},
    {{0}, 0, "\xf4\x80\x80\x80", -1, "\xf4\x80\x80\x80:0:4;"},
    {{0}, 0, "\xe2\x84\xaa", -1, "k:0:3;"},
    {{0}, 0, "\xc7\x85", -1, "\xc7\x86:0:2;"},
    {{0}, 0, "a\0b", 3, "a:0:1;b:2:3;"},
    /* a mark as a token character: alone it folds to nothing, an empty token */
    {{"categories", "L* Mn"}, 2, "\xcc\x81", -1, ":0:2;"},
    {{"tokenchars", "\xcc\x81"}, 2, "\xcc\x81" "a", -1, "a:2:3;"},
    {{"categories", ""}, 2, "abc", -1, ""},
    {{"Remove_Diacritics", "0", "TOKENCHARS", "."}, 4, "A.b", -1, "a.b:0:3;"},
    /* options FTS5 refuses */
    {{"remove_diacritics", "3"}, 2, "", -1, "!"},
    {{"remove_diacritics", "11"}, 2, "", -1, "!"},
    {{"foo", "1"}, 2, "", -1, "!"},
    {{"tokenchars"}, 1, "", -1, "!"},
    {{"categories", "Lx"}, 2, "", -1, "!"},
    {{"categories", "L"}, 2, "", -1, "!"},
    {{"categories", "L* Q*"}, 2, "", -1, "!"},
};

#define U61_GOLDEN_N ((int)(sizeof u61_golden / sizeof u61_golden[0]))

/* Append one token to a "<bytes>:<start>:<end>;" string (the callbacks of both tests). */
struct u61_out {
    char buf[8192];
    size_t len;
};

static inline void u61_out_add(struct u61_out *o, const char *tok, int n, int s, int e)
{
    if (o->len + (size_t)n + 32 > sizeof o->buf)
        return;
    memcpy(o->buf + o->len, tok, (size_t)n);
    o->len += (size_t)n;
    o->len += (size_t)snprintf(o->buf + o->len, sizeof o->buf - o->len, ":%d:%d;", s, e);
}

/* FNV-1a 64 over category, fold (0, 1, 2) and isdiacritic != 0 of every codepoint 0..0x10FFFF, as
 * little-endian 32-bit words. U61_TABLE_FINGERPRINT is the value both IngotDB's and SQLite's
 * functions give (the oracle test checks SQLite's against it). */
#define U61_TABLE_FINGERPRINT 0xa17c1b99ff6c8628ull

static inline void u61_fnv(uint64_t *h, int v)
{
    uint32_t u = (uint32_t)v;

    for (int i = 0; i < 4; i++) {
        *h ^= (u >> (8 * i)) & 0xFF;
        *h *= 0x100000001b3ull;
    }
}

#endif /* IDB_FTS_UNICODE61_GOLDEN_H */
