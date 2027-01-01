/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_idb_manifest.c
 * @brief libFuzzer target for the manifest decoder (spec §14.2 suite 4): the input is a
 *        manifest whose trailing xxh64 is put right first, so the fuzzer reaches the checks
 *        behind the hash. Invariants: a manifest that decodes keeps the log rules (checked here
 *        again, independently: at least one log, only the last active, numbers rising), and
 *        re-encodes to bytes that decode again and re-encode to the same bytes.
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
#include "idb_manifest.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* The log list's rules, as docs/format.md states them. */
static int logs_ok(const idb_manifest *m)
{
    if (m->nlogs < 1 || m->logs[0].first_seq != m->next_seq)
        return 0;
    for (int i = 0; i < m->nlogs; i++) {
        if (m->logs[i].state != (i == m->nlogs - 1 ? IDB_LOG_ACTIVE : IDB_LOG_FROZEN))
            return 0;
        if (i && m->logs[i].number <= m->logs[i - 1].number)
            return 0;
    }
    return 1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t *p = malloc(size ? size : 1);
    idb_manifest m, m2;
    idb_buf b = {0}, b2 = {0};

    if (!p)
        abort();
    memcpy(p, data, size);
    if (size >= 8) {
        uint64_t h = idb_xxh64(p, size - 8, 0);

        for (int i = 0; i < 8; i++)
            p[size - 8 + (size_t)i] = (uint8_t)(h >> (8 * i));
    }
    memset(&m, 0, sizeof m);
    memset(&m2, 0, sizeof m2);
    if (idb_manifest_decode(p, size, &m) == 0) {
        if (!logs_ok(&m))
            abort(); /* decoded a manifest that breaks the log rules */
        idb_manifest_encode(&m, &b);
        if (!b.failed && idb_manifest_decode(b.p, b.len, &m2) != 0)
            abort(); /* what it accepted, encoded again, is refused */
        idb_manifest_encode(&m2, &b2);
        if (!b.failed && !b2.failed && (b2.len != b.len || memcmp(b2.p, b.p, b.len) != 0))
            abort(); /* not stable */
    }
    idb_buf_free(&b);
    idb_buf_free(&b2);
    idb_manifest_clear(&m);
    idb_manifest_clear(&m2);
    free(p);
    return 0;
}
