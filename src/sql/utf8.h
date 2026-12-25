/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file utf8.h
 * @brief SQLite 3.54.0's lenient UTF-8 reader (sqlite3Utf8Read): what the text functions and
 *        LIKE/GLOB see when they step through characters, invalid sequences included.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * A lead byte >= 0xc0 takes every following continuation byte (0x80-0xbf), however many; an
 * overlong result (< 0x80) or a surrogate becomes U+FFFD. A stray continuation byte is a
 * character of its own. Input is NUL-terminated: a NUL ends the text.
 */
#ifndef IDB_SQL_UTF8_H
#define IDB_SQL_UTF8_H

#include <stdint.h>

static inline uint32_t idb_sql_utf8_read(const unsigned char **pz)
{
    static const unsigned char trans1[] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
        0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
        0x1c, 0x1d, 0x1e, 0x1f, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
        0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
    };
    uint32_t c = *((*pz)++);

    if (c >= 0xc0) {
        c = trans1[c - 0xc0];
        while ((*(*pz) & 0xc0) == 0x80)
            c = (c << 6) + (0x3f & *((*pz)++));
        if (c < 0x80 || (c & 0xFFFFF800u) == 0xD800)
            c = 0xFFFD;
    }
    return c;
}

/** SQLITE_SKIP_UTF8: past one character. */
static inline const unsigned char *idb_sql_utf8_skip(const unsigned char *z)
{
    if (*(z++) >= 0xc0)
        while ((*z & 0xc0) == 0x80)
            z++;
    return z;
}

/** Write c as UTF-8 (SQLite's WRITE_UTF8; c <= 0x1fffff); returns bytes written (1-4). */
static inline int idb_sql_utf8_write(unsigned char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (unsigned char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (unsigned char)(0xC0 + ((c >> 6) & 0x1F));
        out[1] = (unsigned char)(0x80 + (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (unsigned char)(0xE0 + ((c >> 12) & 0x0F));
        out[1] = (unsigned char)(0x80 + ((c >> 6) & 0x3F));
        out[2] = (unsigned char)(0x80 + (c & 0x3F));
        return 3;
    }
    out[0] = (unsigned char)(0xF0 + ((c >> 18) & 0x07));
    out[1] = (unsigned char)(0x80 + ((c >> 12) & 0x3F));
    out[2] = (unsigned char)(0x80 + ((c >> 6) & 0x3F));
    out[3] = (unsigned char)(0x80 + (c & 0x3F));
    return 4;
}

#endif /* IDB_SQL_UTF8_H */
