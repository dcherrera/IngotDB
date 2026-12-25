/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_dict.h
 * @brief Table dictionaries (spec D-M6): raw-content IngotTS dictionaries built from a table's
 *        newest sealed rows, stored as dict/<sha256 hex>.dict, named by the manifest while any
 *        segment uses them.
 *
 * @status Complete
 * @issues None
 * @todo None
 *
 * Content: version records of one table (segment record encoding, idb_seg.h), the newest by
 * seq first, whole records only, up to IDB_DICT_BYTES. A dictionary is written once
 * (dict/<sha>.tmp, fsync, rename, fsync dict/, spec §11) before any segment names it, and the
 * file's sha256 is checked whenever it is loaded.
 */
#ifndef IDB_DICT_H
#define IDB_DICT_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "idb_buf.h"
#include "idb_ingotts.h"
#include "idb_io.h"

#define IDB_DICT_BYTES (1u << 20)          /* dictionary size (D-M6) */
#define IDB_DICT_MIN_TABLE (8u << 20)      /* a table gets one from this many sealed row bytes */
#define IDB_DICT_GAIN_PCT 5                /* a new one replaces the old only if >= 5% smaller */

typedef struct idb_dict {
    uint8_t sha[32];
    size_t bytes;
    idb_its_dict *its;   /* decode-only or encode (level 2) */
    atomic_int refs;
} idb_dict;

/** "<dir>/dict/<64 hex>.dict". @return 0 or IDB_EARG */
int idb_dict_path(char *out, size_t cap, const char *dir, const uint8_t sha[32]);

/** A dictionary over content[0..n) (copied). max_level as idb_its_dict_new. refs = 1. */
int idb_dict_new(const void *content, size_t n, int max_level, idb_dict **out);
void idb_dict_ref(idb_dict *d);
void idb_dict_unref(idb_dict *d);

/** Load dict/<sha>.dict: its size must be bytes and its sha256 sha. refs = 1.
 *  @return 0, IDB_ECORRUPT (missing, wrong size or hash), IDB_EIO or IDB_ENOMEM */
int idb_dict_load(const struct idb_io *io, const char *dir, const uint8_t sha[32], size_t bytes,
                  int max_level, idb_dict **out);

/** Write content as dict/<sha>.dict (tmp + fsync + rename + fsync dict/; spec §11). An existing
 *  file with that name is left as is (same name = same bytes). @return 0 or IDB_E* */
int idb_dict_write(const struct idb_io *io, const char *dir, const void *content, size_t n,
                   uint8_t sha[32]);

/** One table's dictionary sample: the newest records (key ‖ value) by seq, whole records only,
 *  at most limit bytes (a min-heap by seq: a newer record pushes the oldest out). */
typedef struct {
    uint64_t seq;
    uint8_t *p;
    size_t n;
} idb_dsamp_item;

typedef struct {
    uint64_t table;
    uint64_t bytes;          /* every record of the table seen (key + value bytes) */
    size_t limit, held;
    idb_dsamp_item *h;
    size_t nh, cap;
} idb_dict_sample;

int idb_dict_sample_add(idb_dict_sample *s, uint64_t seq, const uint8_t *key, size_t klen,
                        const uint8_t *val, size_t vlen);
/** The sample as dictionary content, oldest record first (the newest end nearest the data). */
int idb_dict_sample_content(const idb_dict_sample *s, idb_buf *out);
void idb_dict_sample_free(idb_dict_sample *s);

/** Bytes that sample[0..n) encodes to at level 1 in 64 KiB blocks with dict (NULL = none);
 *  the 5% replacement test. 0 on failure. */
uint64_t idb_dict_trial(const void *sample, size_t n, const idb_dict *dict);

#endif /* IDB_DICT_H */
