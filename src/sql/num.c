/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file num.c
 * @brief SQLite 3.54.0's number conversions (num.h), ported step for step.
 *
 * @status Complete.
 * @issues None
 * @todo None
 *
 * The 128-bit products use the portable 32-bit-limb forms SQLite falls back to (same results as
 * its __uint128_t path; -pedantic rejects __int128). powerOfTen's tables are SQLite's
 * (tool/mkfptab.c --round output).
 */
#include <math.h>
#include <string.h>

#include "sql/num.h"

#define U64_BIT(n) (((uint64_t)1) << (n))
#define POW10_FIRST (-348)
#define POW10_LAST 347
#define LARGEST_U64 UINT64_MAX

int idb_sql_isspace(int c)
{
    return c == ' ' || (c >= 0x09 && c <= 0x0d);
}

int idb_sql_isdigit(int c)
{
    return c >= '0' && c <= '9';
}

int idb_sql_isxdigit(int c)
{
    return idb_sql_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int idb_sql_hex_to_int(int h)
{
    h += 9 * (1 & (h >> 6));
    return h & 0xf;
}

static uint64_t mul128(uint64_t a, uint64_t b, uint64_t *lo)
{
    uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t a0b0 = a0 * b0, a1b1 = a1 * b1, a0b1 = a0 * b1, a1b0 = a1 * b0;
    uint64_t t = (a0b0 >> 32) + (uint32_t)a0b1 + (uint32_t)a1b0;

    *lo = (a0b0 & 0xffffffffu) | (t << 32);
    return a1b1 + (a0b1 >> 32) + (a1b0 >> 32) + (t >> 32);
}

/* Upper 96 bits of ((a << 32) + alo) * b: returns the top 64, *lo the next 32. */
static uint64_t mul160(uint64_t a, uint32_t alo, uint64_t b, uint32_t *lo)
{
    uint64_t x2 = a >> 32, x1 = a & 0xffffffff, x0 = alo, y1 = b >> 32, y0 = b & 0xffffffff;
    uint64_t x2y1 = x2 * y1, r4 = x2y1 >> 32, x2y0 = x2 * y0, x1y1 = x1 * y1;
    uint64_t r3 = (x2y1 & 0xffffffff) + (x2y0 >> 32) + (x1y1 >> 32);
    uint64_t x1y0 = x1 * y0, x0y1 = x0 * y1;
    uint64_t r2 = (x2y0 & 0xffffffff) + (x1y1 & 0xffffffff) + (x1y0 >> 32) + (x0y1 >> 32);
    uint64_t x0y0 = x0 * y0;
    uint64_t r1 = (x1y0 & 0xffffffff) + (x0y1 & 0xffffffff) + (x0y0 >> 32);

    r2 += r1 >> 32;
    r3 += r2 >> 32;
    *lo = (uint32_t)(r2 & 0xffffffff);
    return (r4 << 32) + r3;
}

/* The top 64 bits of 10^p (p in POW10_FIRST..POW10_LAST); *lo the next 32 bits. */
static uint64_t power_of_ten(int p, uint32_t *lo)
{
    static const uint64_t base[] = {
        0x8000000000000000u, 0xa000000000000000u, 0xc800000000000000u, 0xfa00000000000000u,
        0x9c40000000000000u, 0xc350000000000000u, 0xf424000000000000u, 0x9896800000000000u,
        0xbebc200000000000u, 0xee6b280000000000u, 0x9502f90000000000u, 0xba43b74000000000u,
        0xe8d4a51000000000u, 0x9184e72a00000000u, 0xb5e620f480000000u, 0xe35fa931a0000000u,
        0x8e1bc9bf04000000u, 0xb1a2bc2ec5000000u, 0xde0b6b3a76400000u, 0x8ac7230489e80000u,
        0xad78ebc5ac620000u, 0xd8d726b7177a8000u, 0x878678326eac9000u, 0xa968163f0a57b400u,
        0xd3c21bcecceda100u, 0x84595161401484a0u, 0xa56fa5b99019a5c8u,
    };
    static const uint64_t scale[] = {
        0x8049a4ac0c5811aeu, 0xcf42894a5dce35eau, 0xa76c582338ed2621u, 0x873e4f75e2224e68u,
        0xda7f5bf590966848u, 0xb080392cc4349decu, 0x8e938662882af53eu, 0xe65829b3046b0afau,
        0xba121a4650e4ddebu, 0x964e858c91ba2655u, 0xf2d56790ab41c2a2u, 0xc428d05aa4751e4cu,
        0x9e74d1b791e07e48u, 0xccccccccccccccccu, 0xcecb8f27f4200f3au, 0xa70c3c40a64e6c51u,
        0x86f0ac99b4e8dafdu, 0xda01ee641a708de9u, 0xb01ae745b101e9e4u, 0x8e41ade9fbebc27du,
        0xe5d3ef282a242e81u, 0xb9a74a0637ce2ee1u, 0x95f83d0a1fb69cd9u, 0xf24a01a73cf2dccfu,
        0xc3b8358109e84f07u, 0x9e19db92b4e31ba9u,
    };
    static const uint32_t scale_lo[] = {
        0x205b896d, 0x52064cad, 0xaf2af2b8, 0x5a7744a7, 0xaf39a475, 0xbd8d794e, 0x547eb47b,
        0x0cb4a5a3, 0x92f34d62, 0x3a6a07f9, 0xfae27299, 0xaa97e14c, 0x775ea265, 0xcccccccc,
        0x00000000, 0x999090b6, 0x69a028bb, 0xe80e6f48, 0x5ec05dd0, 0x14588f14, 0x8f1668c9,
        0x6d953e2c, 0x4abdaf10, 0xbc633b39, 0x0a862f81, 0x6c07a2c2,
    };
    int g, n;
    uint64_t s, x;
    uint32_t l;

    if (p < 0) {
        if (p == -1) {
            *lo = scale_lo[13];
            return scale[13];
        }
        g = p / 27;
        n = p % 27;
        if (n) {
            g--;
            n += 27;
        }
    } else if (p < 27) {
        *lo = 0;
        return base[p];
    } else {
        g = p / 27;
        n = p % 27;
    }
    s = scale[g + 13];
    if (n == 0) {
        *lo = scale_lo[g + 13];
        return s;
    }
    x = mul160(s, scale_lo[g + 13], base[n], &l);
    if ((U64_BIT(63) & x) == 0) {
        x = x << 1 | ((l >> 31) & 1);
        l = (l << 1) | 1;
    }
    *lo = l;
    return x;
}

static int pwr10to2(int p) { return (p * 108853) >> 15; }
static int pwr2to10(int p) { return (p * 78913) >> 18; }

static int clz64(uint64_t m)
{
    int n = 0;

    if (m <= 0x00000000ffffffffu) { n += 32; m <<= 32; }
    if (m <= 0x0000ffffffffffffu) { n += 16; m <<= 16; }
    if (m <= 0x00ffffffffffffffu) { n += 8; m <<= 8; }
    if (m <= 0x0fffffffffffffffu) { n += 4; m <<= 4; }
    if (m <= 0x3fffffffffffffffu) { n += 2; m <<= 2; }
    if (m <= 0x7fffffffffffffffu) { n += 1; }
    return n;
}

/* m * 2^e (m's top bit set) ~= *d * 10^*p with at least n significant digits. */
static void fp2_to_10(uint64_t m, int e, int n, uint64_t *d, int *p10)
{
    uint32_t d2;
    uint64_t h, d1;
    int p = n - 1 - pwr2to10(e + 63);

    h = mul128(m, power_of_ten(p, &d2), &d1);
    if (n == 18) {
        h >>= -(e + pwr10to2(p) + 2);
        *d = (h + ((h << 1) & 2)) >> 1;
    } else {
        *d = h >> -(e + pwr10to2(p) + 1);
    }
    *p10 = -p;
}

double idb_sql_fp10_to_double(uint64_t d, int p)
{
    int b, lp, e, adj, s;
    uint32_t pwr10l, mid1;
    uint64_t pwr10h, x, hi, lo, sticky, u, m;
    double r;

    if (p < POW10_FIRST)
        return 0.0;
    if (p > POW10_LAST)
        return (double)INFINITY;
    b = 64 - clz64(d);
    lp = pwr10to2(p);
    e = 53 - b - lp;
    if (e > 1074) {
        if (e >= 1130)
            return 0.0;
        e = 1074;
    }
    s = -(e - (64 - b) + lp + 3);
    pwr10h = power_of_ten(p, &pwr10l);
    if (pwr10l != 0) {
        pwr10h++;
        pwr10l = ~pwr10l;
    }
    x = d << (64 - b);
    hi = mul128(x, pwr10h, &lo);
    mid1 = (uint32_t)(lo >> 32);
    sticky = 1;
    if ((hi & (U64_BIT(s) - 1)) == 0) {
        uint32_t mid2 = (uint32_t)(mul128(x, ((uint64_t)pwr10l) << 32, &lo) >> 32);
        sticky = (mid1 - mid2 > 1);
        hi -= mid1 < mid2;
    }
    u = (hi >> s) | sticky;
    adj = (u >= U64_BIT(55) - 2);
    if (adj) {
        u = (u >> adj) | (u & 1);
        e -= adj;
    }
    m = (u + 1 + ((u >> 2) & 1)) >> 2;
    if (e <= -972)
        return (double)INFINITY;
    if ((m & U64_BIT(52)) != 0)
        m = (m & ~U64_BIT(52)) | ((uint64_t)(1075 - e) << 52);
    memcpy(&r, &m, 8);
    return r;
}

/* The integer part: digits into *s (stopping at ~19), extra digits counted in *d. */
static const unsigned char *atof_integer(const unsigned char *z, unsigned v, uint64_t *s, int *d,
                                         int *state)
{
    *state = 1;
    *s = v;
    z++;
    while ((v = (unsigned)z[0] - '0') < 10) {
        *s = *s * 10 + v;
        z++;
        if (*s >= (LARGEST_U64 - 9) / 10) {
            *state = 9;
            while (idb_sql_isdigit(z[0])) {
                z++;
                (*d)++;
            }
            break;
        }
    }
    return z;
}

static const unsigned char *atof_exponent(const unsigned char *z, int *d, int *state)
{
    int esign = 1;
    unsigned v;

    z++;
    if (*z == '-') {
        esign = -1;
        z++;
    } else if (*z == '+') {
        z++;
    }
    if ((v = (unsigned)z[0] - '0') < 10) {
        int ex = (int)v;
        z++;
        *state |= 2;
        while ((v = (unsigned)z[0] - '0') < 10) {
            ex = ex < 10000 ? ex * 10 + (int)v : 10000;
            z++;
        }
        *d += esign * ex;
    } else {
        z--; /* leave z at 'e', '+' or '-' so the return says "prefix only" */
    }
    return z;
}

int idb_sql_atof(const char *zin, double *out)
{
    const unsigned char *z = (const unsigned char *)zin;
    int neg = 0, d = 0, state = 0;
    uint64_t s = 0;
    unsigned v;

    for (;;) {
        if ((v = (unsigned)z[0] - '0') < 10) {
            z = atof_integer(z, v, &s, &d, &state);
        } else if (z[0] == '-' || z[0] == '+') {
            neg = z[0] == '-';
            z++;
            if ((v = (unsigned)z[0] - '0') < 10)
                z = atof_integer(z, v, &s, &d, &state);
        } else if (idb_sql_isspace(z[0])) {
            do
                z++;
            while (idb_sql_isspace(z[0]));
            continue;
        }
        break;
    }
    if (*z == '.') {
        z++;
        if (idb_sql_isdigit(z[0])) {
            state |= 1;
            do {
                if (s < (LARGEST_U64 - 9) / 10) {
                    s = s * 10 + (uint64_t)(z[0] - '0');
                    d--;
                } else {
                    state = 11;
                }
            } while (idb_sql_isdigit(*++z));
        } else if (state == 0) {
            *out = 0.0;
            return 0;
        }
        state |= 2;
    } else if (state == 0) {
        *out = 0.0;
        return 0;
    }
    if (*z == 'e' || *z == 'E')
        z = atof_exponent(z, &d, &state);
    if (s == 0) {
        *out = 0.0;
        state |= 4;
    } else {
        *out = idb_sql_fp10_to_double(s, d);
    }
    if (neg)
        *out = -*out;
    while (idb_sql_isspace(z[0]))
        z++;
    if (z[0] == 0)
        return state;
    return (int)(0xfffffff0u | (unsigned)state);
}

/* Compare the 19 digits at z with "9223372036854775808" (negative, 0, positive). */
static int compare_2pow63(const char *z)
{
    static const char pow63[] = "922337203685477580";
    int c = 0;

    for (int i = 0; c == 0 && i < 18; i++)
        c = (z[i] - pow63[i]) * 10;
    if (c == 0)
        c = z[18] - '8';
    return c;
}

int idb_sql_atoi64(const char *z, int length, int64_t *out)
{
    const char *end = z + length, *start;
    uint64_t u = 0;
    int neg = 0, i, rc = 0;
    unsigned c = 0;

    while (z < end && idb_sql_isspace((unsigned char)*z))
        z++;
    if (z < end) {
        if (*z == '-') {
            neg = 1;
            z++;
        } else if (*z == '+') {
            z++;
        }
    }
    start = z;
    while (z < end && z[0] == '0')
        z++;
    for (i = 0; &z[i] < end && (c = (unsigned)(unsigned char)z[i] - '0') <= 9; i++)
        u = u * 10 + c;
    if (u > (uint64_t)IDB_SQL_I64_MAX)
        *out = neg ? IDB_SQL_I64_MIN : IDB_SQL_I64_MAX;
    else
        *out = neg ? -(int64_t)u : (int64_t)u;
    if (i == 0 && start == z) {
        rc = -1;
    } else if (&z[i] < end) {
        for (int j = i; &z[j] < end; j++) {
            if (!idb_sql_isspace((unsigned char)z[j])) {
                rc = 1;
                break;
            }
        }
    }
    if (i < 19)
        return rc;
    int cmp = i > 19 ? 1 : compare_2pow63(z);
    if (cmp < 0)
        return rc;
    *out = neg ? IDB_SQL_I64_MIN : IDB_SQL_I64_MAX;
    if (cmp > 0)
        return 2;
    return neg ? rc : 3;
}

int idb_sql_dec_or_hex_to_i64(const char *z, int64_t *out)
{
    if (z[0] == '0' && (z[1] == 'x' || z[1] == 'X')) {
        uint64_t u = 0;
        int i, k;

        for (i = 2; z[i] == '0'; i++) {
        }
        for (k = i; idb_sql_isxdigit((unsigned char)z[k]); k++)
            u = u * 16 + (uint64_t)idb_sql_hex_to_int(z[k]);
        memcpy(out, &u, 8);
        if (k - i > 16)
            return 2;
        if (z[k] != 0)
            return 1;
        return 0;
    }
    int n = (int)(0x3fffffff & strspn(z, "+- \n\t0123456789"));
    if (z[n])
        n++;
    return idb_sql_atoi64(z, n, out);
}

int idb_sql_get_int32(const char *z, int *out)
{
    int64_t v = 0;
    int i, c, neg = 0;

    if (z[0] == '-') {
        neg = 1;
        z++;
    } else if (z[0] == '+') {
        z++;
    } else if (z[0] == '0' && (z[1] == 'x' || z[1] == 'X') && idb_sql_isxdigit((unsigned char)z[2])) {
        uint32_t u = 0;

        z += 2;
        while (z[0] == '0')
            z++;
        for (i = 0; i < 8 && idb_sql_isxdigit((unsigned char)z[i]); i++)
            u = u * 16 + (uint32_t)idb_sql_hex_to_int(z[i]);
        if ((u & 0x80000000u) == 0 && !idb_sql_isxdigit((unsigned char)z[i])) {
            memcpy(out, &u, 4);
            return 1;
        }
        return 0;
    }
    if (!idb_sql_isdigit((unsigned char)z[0]))
        return 0;
    while (z[0] == '0')
        z++;
    for (i = 0; i < 11 && (c = z[i] - '0') >= 0 && c <= 9; i++)
        v = v * 10 + c;
    if (i > 10 || v - neg > 2147483647)
        return 0;
    *out = (int)(neg ? -v : v);
    return 1;
}

int idb_sql_i64_to_text(int64_t v, char *out)
{
    char tmp[24];
    int i = (int)sizeof tmp - 1;
    uint64_t x;

    if (v == 0) {
        out[0] = '0';
        out[1] = 0;
        return 1;
    }
    x = v > 0 ? (uint64_t)v : v == IDB_SQL_I64_MIN ? U64_BIT(63) : (uint64_t)-v;
    tmp[i] = 0;
    while (x) {
        tmp[--i] = (char)('0' + x % 10);
        x /= 10;
    }
    if (v < 0)
        tmp[--i] = '-';
    memcpy(out, tmp + i, sizeof tmp - (size_t)i);
    return (int)sizeof tmp - 1 - i;
}

/* The round == 17 shortcut: fewer digits when they read back to r exactly. */
static int fp_decode_round17(const char *z, int n, int idp, int ex, double r, int round)
{
    int jj, kk;
    uint64_t v2;

    if (z[15] == '9' && z[14] == '9') {
        for (jj = 14; jj > 0 && z[jj - 1] == '9'; jj--) {
        }
        if (jj == 0) {
            v2 = 1;
        } else {
            v2 = (uint64_t)(z[0] - '0');
            for (kk = 1; kk < jj; kk++)
                v2 = v2 * 10 + (uint64_t)(z[kk] - '0');
            v2++;
        }
        if (r == idb_sql_fp10_to_double(v2, ex + n - jj))
            return jj + 1;
    } else if (idp >= n || (z[15] == '0' && z[14] == '0' && z[13] == '0')) {
        for (jj = 13; z[jj - 1] == '0'; jj--) {
        }
        v2 = (uint64_t)(z[0] - '0');
        for (kk = 1; kk < jj; kk++)
            v2 = v2 * 10 + (uint64_t)(z[kk] - '0');
        if (r == idb_sql_fp10_to_double(v2, ex + n - jj))
            return jj + 1;
    }
    return round;
}

void idb_sql_fp_decode(idb_sql_fpdecode *p, double r, int round, int mxround)
{
    uint64_t v;
    int e, ex = 0, i, n;
    char *z;

    p->special = 0;
    if (r < 0.0) {
        p->sign = '-';
        r = -r;
    } else if (r == 0.0) {
        p->sign = '+';
        p->n = 1;
        p->idp = 1;
        p->buf[0] = '0';
        p->z = p->buf;
        return;
    } else {
        p->sign = '+';
    }
    memcpy(&v, &r, 8);
    e = (int)((v >> 52) & 0x7ff);
    if (e == 0x7ff) {
        p->special = (char)(1 + (v != 0x7ff0000000000000u));
        p->n = 0;
        p->idp = 0;
        p->z = p->buf;
        return;
    }
    v &= 0x000fffffffffffffu;
    if (e == 0) {
        int nn = clz64(v);
        v <<= nn;
        e = -1074 - nn;
    } else {
        v = (v << 11) | U64_BIT(63);
        e -= 1086;
    }
    fp2_to_10(v, e, (round <= 0 || round >= 18) ? 18 : round + 1, &v, &ex);

    i = 20;
    p->buf[20] = 0;
    while (v) {
        p->buf[--i] = (char)('0' + v % 10);
        v /= 10;
    }
    n = 20 - i;
    p->idp = n + ex;
    if (round <= 0) {
        round = p->idp - round;
        if (round == 0 && p->buf[i] >= '5') {
            round = 1;
            p->buf[--i] = '0';
            n++;
            p->idp++;
        }
    }
    z = &p->buf[i];
    if (round > 0 && (round < n || n > mxround)) {
        if (round > mxround)
            round = mxround;
        if (round == 17)
            round = fp_decode_round17(z, n, p->idp, ex, r, round);
        n = round;
        if (z[round] >= '5') {
            int j = round - 1;
            for (;;) {
                z[j]++;
                if (z[j] <= '9')
                    break;
                z[j] = '0';
                if (j == 0) {
                    z--;
                    z[0] = '1';
                    n++;
                    p->idp++;
                    break;
                }
                j--;
            }
        }
    }
    while (z[n - 1] == '0')
        n--;
    p->n = n;
    p->z = z;
}

int idb_sql_add_i64(int64_t *a, int64_t b)
{
    return __builtin_add_overflow(*a, b, a);
}

int idb_sql_sub_i64(int64_t *a, int64_t b)
{
    return __builtin_sub_overflow(*a, b, a);
}

int idb_sql_mul_i64(int64_t *a, int64_t b)
{
    return __builtin_mul_overflow(*a, b, a);
}

int64_t idb_sql_real_to_i64(double r)
{
    if (r < -9223372036854774784.0)
        return IDB_SQL_I64_MIN;
    if (r > 9223372036854774784.0)
        return IDB_SQL_I64_MAX;
    return (int64_t)r;
}

int idb_sql_real_same_as_int(double r1, int64_t i)
{
    double r2 = (double)i;

    return r1 == 0.0 ||
           (memcmp(&r1, &r2, sizeof r1) == 0 && i >= -2251799813685248LL && i < 2251799813685248LL);
}

int idb_sql_is_overflow(double r)
{
    uint64_t y;

    memcpy(&y, &r, sizeof y);
    return ((y >> 52) & 0x7ff) == 0x7ff;
}

int idb_sql_is_nan(double r)
{
    uint64_t y;

    memcpy(&y, &r, sizeof y);
    return ((y >> 52) & 0x7ff) == 0x7ff && (y & 0x000fffffffffffffu) != 0;
}
