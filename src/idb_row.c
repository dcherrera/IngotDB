/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_row.c
 * @brief Implementation of row value encode/decode with table versions and defaults, the write
 *        type check, and append records.
 *
 * @status Complete (inline values and blob extent refs)
 * @issues None
 * @todo None
 */
#include "idb_row.h"

#include <stdlib.h>

#include "idb_blob.h"
#include <string.h>

void idb_row_put_val(idb_buf *b, const idb_val *v)
{
    if (v->type & IDB_VAL_EXTENT) { /* an extent ref, kept as it is */
        idb_buf_put_u8(b, IDB_RTAG_EXTENT);
        idb_buf_put_str(b, v->p, v->len);
        return;
    }
    switch (v->type) {
    case IDB_INT:
        idb_buf_put_u8(b, IDB_RTAG_INT);
        idb_buf_put_uvarint(b, idb_zigzag_enc(v->i));
        break;
    case IDB_REAL: {
        uint64_t u;

        memcpy(&u, &v->r, sizeof u);
        idb_buf_put_u8(b, IDB_RTAG_REAL);
        idb_buf_put_u64le(b, u);
        break;
    }
    case IDB_TEXT:
    case IDB_BLOB:
        idb_buf_put_u8(b, v->type == IDB_TEXT ? IDB_RTAG_TEXT : IDB_RTAG_BLOB);
        idb_buf_put_str(b, v->p, v->len);
        break;
    default:
        idb_buf_put_u8(b, IDB_RTAG_NULL);
        break;
    }
}

int idb_row_get_val(idb_rd *r, idb_val *v)
{
    uint8_t tag = idb_rd_u8(r);
    uint64_t u;

    memset(v, 0, sizeof(*v));
    switch (tag) {
    case IDB_RTAG_NULL:
        v->type = IDB_NULL;
        break;
    case IDB_RTAG_INT:
        v->type = IDB_INT;
        v->i = idb_zigzag_dec(idb_rd_uvarint(r));
        break;
    case IDB_RTAG_REAL:
        v->type = IDB_REAL;
        u = idb_rd_u64le(r);
        memcpy(&v->r, &u, sizeof u);
        break;
    case IDB_RTAG_TEXT:
    case IDB_RTAG_BLOB:
        v->type = tag == IDB_RTAG_TEXT ? IDB_TEXT : IDB_BLOB;
        v->p = idb_rd_str(r, &v->len);
        if (v->p && v->len == 0)
            v->p = "";
        break;
    default:
        return IDB_ECORRUPT;
    }
    return r->bad ? IDB_ECORRUPT : 0;
}

int idb_row_check_col(const idb_stable *t, int c, const idb_val *v)
{
    if (v->type == IDB_NULL)
        return t->cols[c].flags & IDB_COL_NOT_NULL ? IDB_ETYPE : 0;
    if (t->cols[c].type ? v->type != t->cols[c].type : v->type < IDB_INT || v->type > IDB_BLOB)
        return IDB_ETYPE; /* type 0 (IDB_TABLE_SQL): any storage class */
    if ((v->type == IDB_TEXT || v->type == IDB_BLOB) && v->len && !v->p)
        return IDB_EARG;
    return 0;
}

int idb_row_check(const idb_stable *t, const idb_val *row, int n)
{
    if (n < 0 || n > t->ncols || !row)
        return IDB_EARG;
    for (int c = 0; c < n; c++) {
        int rc = idb_row_check_col(t, c, &row[c]);

        if (rc)
            return rc;
    }
    return 0;
}

void idb_row_encode(idb_buf *b, const idb_stable *t, const idb_val *row)
{
    idb_buf_put_uvarint(b, t->version);
    for (int c = t->nkey; c < t->ncols; c++)
        idb_row_put_val(b, &row[c]);
}

int idb_row_decode(const idb_stable *t, const uint8_t *v, size_t n, idb_val *row)
{
    idb_rd r = idb_rd_init(v, n);
    uint64_t version = idb_rd_uvarint(&r);
    int present;

    if (r.bad || version == 0 || version > t->version)
        return IDB_ECORRUPT;
    present = idb_stable_ncols_at(t, (uint32_t)version);
    for (int c = t->nkey; c < t->ncols; c++) {
        if (c >= present) {
            row[c] = t->cols[c].dflt;
            continue;
        }
        if (r.p < r.end && *r.p == IDB_RTAG_EXTENT) {
            if (idb_row_get_extent(&r, &row[c]) != 0 ||
                (t->cols[c].type && (row[c].type & ~IDB_VAL_EXTENT) != t->cols[c].type))
                return IDB_ECORRUPT; /* a dynamic (SQL) column takes the ref's own type */
            continue;
        }
        if (idb_row_get_val(&r, &row[c]) != 0)
            return IDB_ECORRUPT;
        if (row[c].type != IDB_NULL && t->cols[c].type && row[c].type != t->cols[c].type)
            return IDB_ECORRUPT;
    }
    return idb_rd_left(&r) == 0 ? 0 : IDB_ECORRUPT;
}

void idb_append_encode(idb_buf *b, const idb_append_piece *pieces, int n)
{
    idb_buf_put_uvarint(b, (uint64_t)n);
    for (int i = 0; i < n; i++) {
        idb_buf_put_uvarint(b, (uint64_t)pieces[i].col);
        idb_buf_put_str(b, pieces[i].p, pieces[i].len);
    }
}

/* Walk one append record; add each piece's length to grow[col] (pass 1) or copy its bytes to
 * dst[col] (pass 2, dst != NULL). */
static int walk_record(const idb_stable *t, const uint8_t *rec, size_t len, size_t *grow,
                       uint8_t **dst)
{
    idb_rd r = idb_rd_init(rec, len);
    uint64_t n = idb_rd_uvarint(&r);

    if (r.bad || n == 0)
        return IDB_ECORRUPT;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t col = idb_rd_uvarint(&r);
        size_t plen;
        const uint8_t *p = idb_rd_str(&r, &plen);

        if (r.bad || col < (uint64_t)t->nkey || col >= (uint64_t)t->ncols)
            return IDB_ECORRUPT;
        if (t->cols[col].type != IDB_TEXT && t->cols[col].type != IDB_BLOB)
            return IDB_ECORRUPT;
        if (!dst) {
            if (plen > SIZE_MAX / 2 - grow[col])
                return IDB_ENOMEM;
            grow[col] += plen;
        } else if (plen) {
            memcpy(dst[col], p, plen);
            dst[col] += plen;
        }
    }
    return idb_rd_left(&r) == 0 ? 0 : IDB_ECORRUPT;
}

int idb_row_apply_appends(const idb_stable *t, idb_val *row, const uint8_t *const *recs,
                          const size_t *lens, int nrec, idb_arena *a)
{
    size_t *grow = calloc((size_t)t->ncols, sizeof(*grow));
    uint8_t **dst = calloc((size_t)t->ncols, sizeof(*dst));
    int rc = IDB_ENOMEM;

    if (!grow || !dst)
        goto cleanup;
    for (int i = 0; i < nrec; i++) {
        rc = walk_record(t, recs[i], lens[i], grow, NULL);
        if (rc)
            goto cleanup;
    }
    for (int c = t->nkey; c < t->ncols; c++) {
        size_t base = row[c].type == IDB_NULL ? 0 : row[c].len;
        uint8_t *p;

        if (!grow[c])
            continue;
        if (row[c].type & IDB_VAL_EXTENT) {
            rc = IDB_EARG; /* the caller loads an extent before appending to it */
            goto cleanup;
        }
        p = idb_arena_alloc(a, base + grow[c]);
        if (!p) {
            rc = IDB_ENOMEM;
            goto cleanup;
        }
        if (base)
            memcpy(p, row[c].p, base);
        row[c].type = t->cols[c].type;
        row[c].p = p;
        row[c].len = base + grow[c];
        dst[c] = p + base;
    }
    for (int i = 0; i < nrec; i++)
        walk_record(t, recs[i], lens[i], grow, dst); /* validated in pass 1 */
    rc = 0;
cleanup:
    free(grow);
    free(dst);
    return rc;
}

int idb_row_get_extent(idb_rd *r, idb_val *v)
{
    idb_extent e;
    size_t n;
    const uint8_t *p;

    memset(v, 0, sizeof(*v));
    if (idb_rd_u8(r) != IDB_RTAG_EXTENT)
        return IDB_ECORRUPT;
    p = idb_rd_str(r, &n);
    if (r->bad || idb_extent_decode(p, n, &e) != 0)
        return IDB_ECORRUPT;
    v->type = IDB_VAL_EXTENT | (e.text ? IDB_TEXT : IDB_BLOB);
    v->p = p;
    v->len = n;
    return 0;
}
