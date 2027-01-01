/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_idb_seg.c
 * @brief libFuzzer target for a segment's directory and row-block parsers (spec §14.2 suite 4),
 *        on decoded bytes (IngotTS's frame checksums, which guard them on disk, are not in the
 *        way). Input: u8 shard blocks ‖ u16 directory length ‖ directory ‖ row block. The
 *        directory's trailing xxh64 is put right first. If the directory parses, the row block
 *        is checked as each of its blocks.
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
#include "idb_seg.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const uint8_t nosha[32];
    idb_seg s;
    uint8_t *dir;
    size_t dlen;
    uint32_t shard_blocks;

    if (size < 3)
        return 0;
    shard_blocks = data[0];
    dlen = idb_load_u16le(data + 1);
    if (dlen > size - 3)
        dlen = size - 3;
    dir = malloc(dlen ? dlen : 1);
    if (!dir)
        abort();
    memcpy(dir, data + 3, dlen);
    if (dlen >= 8) {
        uint64_t h = idb_xxh64(dir, dlen - 8, 0);

        for (int i = 0; i < 8; i++)
            dir[dlen - 8 + (size_t)i] = (uint8_t)(h >> (8 * i));
    }
    memset(&s, 0, sizeof s);
    if (idb_seg_parse_dir(&s, dir, dlen, shard_blocks, 0, nosha) == 0) {
        const uint8_t *rb = data + 3 + dlen;
        size_t rlen = size - 3 - dlen;

        if (s.nblocks == 0 || s.nblocks + 1 != shard_blocks || !s.dir || !s.key_hi || !s.bloom)
            abort(); /* accepted a directory it did not fill in */
        for (uint32_t b = 0; b < s.nblocks; b++)
            (void)idb_seg_check_block(&s, b, rb, rlen);
    }
    for (uint32_t b = 0; s.dir && b < s.nblocks; b++)
        free(s.dir[b].key);
    free(s.dir);
    free(s.key_hi);
    free(s.bloom);
    free(dir);
    return 0;
}
