/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_log.c
 * @brief Implementation of the log header, frame building and the recovery scan.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_log.h"

#include <stdlib.h>
#include <string.h>

#include "idb_hash.h"
#include "ingotdb.h"

static const char LOG_MAGIC[8] = {'I', 'D', 'B', 'L', 'O', 'G', '0', '1'};

void idb_log_header_encode(uint8_t out[IDB_LOG_HDR_SIZE], const idb_log_header *h)
{
    memcpy(out, LOG_MAGIC, 8);
    idb_store_u32le(out + 8, IDB_LOG_VERSION);
    idb_store_u32le(out + 12, 0);
    idb_store_u64le(out + 16, h->first_seq);
    memcpy(out + 24, h->store_id, IDB_STORE_ID_LEN);
    idb_store_u64le(out + 40, idb_xxh64(out, 40, 0));
}

int idb_log_header_decode(const uint8_t *p, size_t n, idb_log_header *h)
{
    if (n < IDB_LOG_HDR_SIZE || memcmp(p, LOG_MAGIC, 8) != 0)
        return IDB_ECORRUPT;
    if (idb_load_u64le(p + 40) != idb_xxh64(p, 40, 0))
        return IDB_ECORRUPT;
    if (idb_load_u32le(p + 8) != IDB_LOG_VERSION || idb_load_u32le(p + 12) != 0)
        return IDB_ECORRUPT;
    h->first_seq = idb_load_u64le(p + 16);
    memcpy(h->store_id, p + 24, IDB_STORE_ID_LEN);
    return h->first_seq >= 1 ? 0 : IDB_ECORRUPT;
}

size_t idb_log_frame_begin(idb_buf *b, uint16_t type, uint64_t seq)
{
    size_t off = b->len;

    idb_buf_put_u32le(b, 0); /* length, filled in by idb_log_frame_end */
    idb_buf_put_u16le(b, type);
    idb_buf_put_u16le(b, 0);
    idb_buf_put_u64le(b, seq);
    return off;
}

void idb_log_frame_end(idb_buf *b, size_t off)
{
    size_t payload;

    if (b->failed)
        return;
    payload = b->len - off - IDB_FRAME_HDR_SIZE;
    idb_store_u32le(b->p + off, (uint32_t)payload);
    idb_buf_put_u64le(b, idb_xxh64(b->p + off, b->len - off, 0));
}

void idb_log_commit(idb_buf *b, uint64_t seq, uint64_t wall_us,
                    const uint8_t store_id[IDB_STORE_ID_LEN], uint32_t nframes)
{
    size_t off = idb_log_frame_begin(b, IDB_FR_COMMIT, seq);

    idb_buf_put_u64le(b, wall_us);
    idb_buf_put(b, store_id, IDB_STORE_ID_LEN);
    idb_buf_put_u32le(b, nframes);
    idb_log_frame_end(b, off);
}

/* The transaction being collected during a scan. */
typedef struct {
    idb_frame *frames;
    int n;
    int cap;
} pending_txn;

static int pending_add(pending_txn *t, const idb_frame *f)
{
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 16;
        idb_frame *fr = realloc(t->frames, (size_t)cap * sizeof(*fr));

        if (!fr)
            return IDB_ENOMEM;
        t->frames = fr;
        t->cap = cap;
    }
    t->frames[t->n++] = *f;
    return 0;
}

/* Parse the frame at buf[off..n). @return 1 a frame (in *f, *size), 0 the tail ends here,
 * IDB_ECORRUPT a well-hashed but invalid frame */
static int next_frame(const uint8_t *buf, size_t n, size_t off, uint64_t expect, idb_frame *f,
                      size_t *size, uint16_t *flags)
{
    uint32_t len;

    if (n - off < IDB_FRAME_HDR_SIZE + IDB_FRAME_TAIL_SIZE)
        return 0;
    len = idb_load_u32le(buf + off);
    if (len > IDB_FRAME_MAX_PAYLOAD ||
        len > n - off - IDB_FRAME_HDR_SIZE - IDB_FRAME_TAIL_SIZE)
        return 0;
    *size = IDB_FRAME_HDR_SIZE + (size_t)len + IDB_FRAME_TAIL_SIZE;
    if (idb_load_u64le(buf + off + *size - IDB_FRAME_TAIL_SIZE) !=
        idb_xxh64(buf + off, *size - IDB_FRAME_TAIL_SIZE, 0))
        return 0;
    f->type = idb_load_u16le(buf + off + 4);
    *flags = idb_load_u16le(buf + off + 6);
    f->seq = idb_load_u64le(buf + off + 8);
    f->payload = buf + off + IDB_FRAME_HDR_SIZE;
    f->len = len;
    if (f->seq < expect)
        return 0; /* stale bytes of a transaction that never committed */
    if (*flags != 0 || f->seq > expect || f->type < IDB_FR_PUT || f->type > IDB_FR_COMMIT)
        return IDB_ECORRUPT;
    return 1;
}

static int deliver_commit(const idb_frame *f, pending_txn *p, idb_log_txn_cb cb, void *arg)
{
    idb_log_txn txn;

    if (f->len != IDB_COMMIT_PAYLOAD || p->n == 0)
        return IDB_ECORRUPT;
    if (idb_load_u32le(f->payload + 24) != (uint32_t)p->n)
        return IDB_ECORRUPT;
    txn.seq = f->seq;
    txn.wall_us = idb_load_u64le(f->payload);
    memcpy(txn.store_id, f->payload + 8, IDB_STORE_ID_LEN);
    txn.frames = p->frames;
    txn.nframes = p->n;
    return cb ? cb(arg, &txn) : 0;
}

/* Scan frames from buf[start..n); offsets in res are from buf. */
static int scan_from(const uint8_t *buf, size_t n, size_t start, uint64_t first_seq,
                     idb_log_txn_cb cb, void *arg, idb_log_scan_result *res)
{
    pending_txn pend = {0};
    size_t off = start;
    int rc = 0;

    memset(res, 0, sizeof(*res));
    res->valid_end = start;
    res->next_seq = first_seq;
    for (;;) {
        idb_frame f;
        size_t size = 0;
        uint16_t flags = 0;
        int got = next_frame(buf, n, off, res->next_seq, &f, &size, &flags);

        if (got <= 0) {
            rc = got;
            break;
        }
        off += size;
        if (f.type != IDB_FR_COMMIT) {
            rc = pending_add(&pend, &f);
            if (rc)
                break;
            continue;
        }
        rc = deliver_commit(&f, &pend, cb, arg);
        if (rc)
            break;
        pend.n = 0;
        res->ntxn++;
        res->next_seq++;
        res->valid_end = off;
    }
    free(pend.frames);
    res->torn = res->valid_end < n;
    return rc;
}

int idb_log_scan(const uint8_t *buf, size_t n, uint64_t first_seq, idb_log_txn_cb cb, void *arg,
                 idb_log_scan_result *res)
{
    if (n < IDB_LOG_HDR_SIZE) {
        memset(res, 0, sizeof(*res));
        res->valid_end = IDB_LOG_HDR_SIZE;
        res->next_seq = first_seq;
        return IDB_ECORRUPT;
    }
    return scan_from(buf, n, IDB_LOG_HDR_SIZE, first_seq, cb, arg, res);
}

int idb_log_scan_tail(const uint8_t *buf, size_t n, uint64_t next_seq, idb_log_txn_cb cb,
                      void *arg, idb_log_scan_result *res)
{
    return scan_from(buf, n, 0, next_seq, cb, arg, res);
}
