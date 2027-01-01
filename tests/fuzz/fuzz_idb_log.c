/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_idb_log.c
 * @brief libFuzzer target for the log parsers (spec §14.2 suite 4): the header decoder, then
 *        the frame scanner over the whole input as a log file. Each frame's xxh64 is put right
 *        first (walking the frames by their length fields), so the fuzzer reaches the frame and
 *        commit rules behind the hash. Invariants: the scan's valid end is a frame boundary
 *        inside the input, transactions come in seq order, every frame lies inside the input.
 *
 * @status Active (make fuzz-idb, make fuzz-idb-driver).
 * @issues None
 * @todo None
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "idb_buf.h"
#include "idb_hash.h"
#include "idb_log.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct {
    const uint8_t *lo, *hi;
    uint64_t last_seq;
    uint64_t sum;
} scan_arg;

static int on_txn(void *arg, const idb_log_txn *t)
{
    scan_arg *a = arg;

    if (t->seq <= a->last_seq)
        abort(); /* out of order */
    a->last_seq = t->seq;
    for (int i = 0; i < t->nframes; i++) {
        const idb_frame *f = &t->frames[i];

        if (f->len && (f->payload < a->lo || f->payload + f->len > a->hi))
            abort(); /* a frame outside the buffer */
        for (size_t j = 0; j < f->len; j++)
            a->sum += f->payload[j];
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t *p = malloc(size ? size : 1);
    idb_log_header h;
    idb_log_scan_result res;
    scan_arg a = {0};
    size_t off = IDB_LOG_HDR_SIZE;

    if (!p)
        abort();
    memcpy(p, data, size);
    (void)idb_log_header_decode(p, size, &h);
    while (off + IDB_FRAME_HDR_SIZE + IDB_FRAME_TAIL_SIZE <= size) {
        size_t len = idb_load_u32le(p + off), n = IDB_FRAME_HDR_SIZE + len + IDB_FRAME_TAIL_SIZE;
        uint64_t x;

        if (len > size || off + n > size)
            break;
        x = idb_xxh64(p + off, n - IDB_FRAME_TAIL_SIZE, 0);
        for (int i = 0; i < 8; i++)
            p[off + n - IDB_FRAME_TAIL_SIZE + (size_t)i] = (uint8_t)(x >> (8 * i));
        off += n;
    }
    a.lo = p;
    a.hi = p + size;
    memset(&res, 0, sizeof res);
    if (size >= IDB_LOG_HDR_SIZE && idb_log_scan(p, size, 1, on_txn, &a, &res) == 0 &&
        (res.valid_end < IDB_LOG_HDR_SIZE || res.valid_end > size))
        abort(); /* the valid end outside the log */
    memset(&res, 0, sizeof res);
    a.last_seq = 0;
    if (idb_log_scan_tail(p, size, 1, on_txn, &a, &res) == 0 && res.valid_end > size)
        abort();
    free(p);
    return 0;
}
