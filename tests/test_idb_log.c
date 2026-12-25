/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_log.c
 * @brief Tests the log format: header checks, and the recovery scan of a log of random
 *        transactions cut at every byte (exactly the whole transactions before the cut come
 *        back, with their frames, seq, clock and store id), stale tails, a flipped bit, and
 *        the hash-valid frames that must be IDB_ECORRUPT.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include "test_harness.h"

#include <stdint.h>
#include <stdlib.h>

#include "idb_hash.h"
#include "idb_log.h"
#include "ingotdb.h"
#include "test_rng.h"

#define NTXN 24
#define MAXF 5

static const uint8_t STORE_ID[IDB_STORE_ID_LEN] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

typedef struct {
    int nframes;
    uint16_t type[MAXF];
    uint8_t payload[MAXF][64];
    size_t len[MAXF];
    uint64_t wall;
    size_t end; /* offset just past the commit frame */
} ref_txn;

static ref_txn REF[NTXN];
static const uint64_t WALL0 = 1700000000000000;

/* A log of NTXN random transactions (seq 1..NTXN). */
static void build_log(idb_buf *b)
{
    test_rng r = {7};
    uint8_t hdr[IDB_LOG_HDR_SIZE];
    idb_log_header h = {.first_seq = 1};

    memcpy(h.store_id, STORE_ID, sizeof STORE_ID);
    idb_log_header_encode(hdr, &h);
    idb_buf_put(b, hdr, sizeof hdr);
    for (int t = 0; t < NTXN; t++) {
        ref_txn *x = &REF[t];

        x->nframes = 1 + (int)rng_below(&r, MAXF);
        for (int f = 0; f < x->nframes; f++) {
            size_t off;

            x->type[f] = (uint16_t)(IDB_FR_PUT + rng_below(&r, 6)); /* put .. next_id */
            x->len[f] = rng_below(&r, 4) ? rng_below(&r, 64) : 0;
            for (size_t i = 0; i < x->len[f]; i++)
                x->payload[f][i] = (uint8_t)rng_next(&r);
            off = idb_log_frame_begin(b, x->type[f], (uint64_t)t + 1);
            idb_buf_put(b, x->payload[f], x->len[f]);
            idb_log_frame_end(b, off);
        }
        x->wall = WALL0 + (uint64_t)t;
        idb_log_commit(b, (uint64_t)t + 1, x->wall, STORE_ID, (uint32_t)x->nframes);
        x->end = b->len;
    }
}

typedef struct {
    int got;
    int bad;
} seen;

static int check_txn(void *arg, const idb_log_txn *txn)
{
    seen *s = arg;
    const ref_txn *x = &REF[s->got];

    if (txn->seq != (uint64_t)s->got + 1 || txn->wall_us != x->wall ||
        memcmp(txn->store_id, STORE_ID, sizeof STORE_ID) != 0 || txn->nframes != x->nframes)
        s->bad++;
    for (int f = 0; f < txn->nframes && f < x->nframes; f++) {
        const idb_frame *fr = &txn->frames[f];

        if (fr->type != x->type[f] || fr->seq != txn->seq || fr->len != x->len[f] ||
            (fr->len && memcmp(fr->payload, x->payload[f], fr->len) != 0))
            s->bad++;
    }
    s->got++;
    return 0;
}

static void every_cut(const idb_buf *b)
{
    int wrong = 0;

    for (size_t n = 0; n <= b->len; n++) {
        idb_log_scan_result res;
        idb_log_header h;
        seen s = {0, 0};
        int whole = 0, rc;
        size_t end = IDB_LOG_HDR_SIZE;

        if (n < IDB_LOG_HDR_SIZE) {
            wrong += idb_log_header_decode(b->p, n, &h) != IDB_ECORRUPT;
            continue;
        }
        while (whole < NTXN && REF[whole].end <= n)
            end = REF[whole++].end;
        rc = idb_log_scan(b->p, n, 1, check_txn, &s, &res);
        if (rc != 0 || s.got != whole || s.bad || res.ntxn != (uint64_t)whole ||
            res.valid_end != end || res.next_seq != (uint64_t)whole + 1 || res.torn != (end < n)) {
            if (wrong++ < 5)
                fprintf(stderr, "cut %zu: rc %d got %d want %d end %llu want %zu\n", n, rc, s.got,
                        whole, (unsigned long long)res.valid_end, end);
        }
    }
    CHECK_EQ_INT(wrong, 0);
    printf("log: %d transactions, %zu bytes, every cut checked\n", NTXN, b->len);
}

/* Re-hash the frame at off after editing it (so it is hash-valid but wrong). */
static void rehash(idb_buf *b, size_t off)
{
    size_t size = IDB_FRAME_HDR_SIZE + idb_load_u32le(b->p + off);

    idb_store_u64le(b->p + off + size, idb_xxh64(b->p + off, size, 0));
}

static int scan_rc(const idb_buf *b, idb_log_scan_result *res)
{
    seen s = {0, 0};

    return idb_log_scan(b->p, b->len, 1, check_txn, &s, res);
}

static void tails_and_corruption(const idb_buf *log)
{
    idb_buf b = {0};
    idb_log_scan_result res;
    size_t off;

    /* stale bytes after the last commit: frames of a seq already used end the log */
    idb_buf_put(&b, log->p, log->len);
    off = idb_log_frame_begin(&b, IDB_FR_PUT, NTXN);
    idb_buf_put(&b, "stale", 5);
    idb_log_frame_end(&b, off);
    CHECK_EQ_INT(scan_rc(&b, &res), 0);
    CHECK(res.ntxn == NTXN && res.torn && res.valid_end == log->len);
    /* an uncommitted next transaction is not a transaction */
    b.len = log->len;
    off = idb_log_frame_begin(&b, IDB_FR_PUT, NTXN + 1);
    idb_log_frame_end(&b, off);
    CHECK_EQ_INT(scan_rc(&b, &res), 0);
    CHECK(res.ntxn == NTXN && res.torn);
    /* a seq gap is corruption */
    b.len = log->len;
    off = idb_log_frame_begin(&b, IDB_FR_PUT, NTXN + 2);
    idb_log_frame_end(&b, off);
    CHECK_EQ_INT(scan_rc(&b, &res), IDB_ECORRUPT);
    /* a commit with the wrong frame count is corruption */
    b.len = log->len;
    off = idb_log_frame_begin(&b, IDB_FR_PUT, NTXN + 1);
    idb_log_frame_end(&b, off);
    idb_log_commit(&b, NTXN + 1, 1, STORE_ID, 2);
    CHECK_EQ_INT(scan_rc(&b, &res), IDB_ECORRUPT);
    /* an unknown frame type or non-zero flags, hash-valid, are corruption */
    b.len = 0;
    idb_buf_put(&b, log->p, log->len);
    idb_store_u16le(b.p + IDB_LOG_HDR_SIZE + 4, 99);
    rehash(&b, IDB_LOG_HDR_SIZE);
    CHECK_EQ_INT(scan_rc(&b, &res), IDB_ECORRUPT);
    memcpy(b.p, log->p, log->len);
    idb_store_u16le(b.p + IDB_LOG_HDR_SIZE + 6, 1);
    rehash(&b, IDB_LOG_HDR_SIZE);
    CHECK_EQ_INT(scan_rc(&b, &res), IDB_ECORRUPT);
    /* one flipped payload bit in transaction 10: the log ends before it */
    memcpy(b.p, log->p, log->len);
    b.p[REF[9].end + IDB_FRAME_HDR_SIZE] ^= 0x10;
    CHECK_EQ_INT(scan_rc(&b, &res), 0);
    CHECK(res.ntxn == 10 && res.valid_end == REF[9].end && res.torn);
    idb_buf_free(&b);
}

static void header(void)
{
    uint8_t hdr[IDB_LOG_HDR_SIZE];
    idb_log_header h = {.first_seq = 5}, out;
    int refused = 0;

    memcpy(h.store_id, STORE_ID, sizeof STORE_ID);
    idb_log_header_encode(hdr, &h);
    CHECK_EQ_INT(idb_log_header_decode(hdr, sizeof hdr, &out), 0);
    CHECK(out.first_seq == 5 && memcmp(out.store_id, STORE_ID, sizeof STORE_ID) == 0);
    for (size_t bit = 0; bit < 8 * sizeof hdr; bit++) {
        hdr[bit / 8] ^= (uint8_t)(1u << (bit % 8));
        refused += idb_log_header_decode(hdr, sizeof hdr, &out) == IDB_ECORRUPT;
        hdr[bit / 8] ^= (uint8_t)(1u << (bit % 8));
    }
    CHECK_EQ_INT(refused, 8 * IDB_LOG_HDR_SIZE);
}

IDB_TEST_MAIN("test_idb_log")
{
    idb_buf log = {0};

    build_log(&log);
    every_cut(&log);
    tails_and_corruption(&log);
    header();
    idb_buf_free(&log);
    return 0;
}
