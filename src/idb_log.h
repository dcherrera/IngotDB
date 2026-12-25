/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_log.h
 * @brief The write-ahead log: file header, frames, transaction building, and the recovery scan
 *        that finds the valid prefix (whole committed transactions) of a log file.
 *
 * @status Complete: frames, commit frames (wall clock + writer store id), scan, torn-tail rules.
 * @issues None
 * @todo None
 *
 * Log file (docs/format.md, "Log"):
 *   header (48 bytes) = "IDBLOG01" | u32 version | u32 flags | u64 first_seq |
 *                       store_id[16] | u64 xxh64(previous 40 bytes)
 *   frame             = u32 payload_len | u16 type | u16 flags | u64 seq | payload |
 *                       u64 xxh64(header ‖ payload)                     (all little-endian)
 * A write transaction is its frames, all with the transaction's seq, then one commit frame:
 *   commit payload    = u64 wall_clock_us | store_id[16] (the writer's store) | u32 nframes
 * written with one write call. Recovery keeps whole transactions only (idb_log_scan).
 */
#ifndef IDB_LOG_H
#define IDB_LOG_H

#include <stddef.h>
#include <stdint.h>

#include "idb_buf.h"

enum {
    IDB_FR_PUT = 1,          /* uvarint keylen ‖ key ‖ row value */
    IDB_FR_DELETE = 2,       /* uvarint keylen ‖ key */
    IDB_FR_APPEND = 3,       /* uvarint keylen ‖ key ‖ append record */
    IDB_FR_RANGE_DELETE = 4, /* reserved (table drop) */
    IDB_FR_SCHEMA = 5,       /* the whole schema record after the change */
    IDB_FR_NEXT_ID = 6,      /* uvarint table_id ‖ u64 last id handed out */
    IDB_FR_COMMIT = 7
};

#define IDB_LOG_HDR_SIZE 48
#define IDB_FRAME_HDR_SIZE 16
#define IDB_FRAME_TAIL_SIZE 8
#define IDB_COMMIT_PAYLOAD 28
#define IDB_STORE_ID_LEN 16
#define IDB_LOG_VERSION 1u
/** Largest frame payload accepted (a bigger length field is treated as a torn tail). */
#define IDB_FRAME_MAX_PAYLOAD (1u << 30)

typedef struct {
    uint64_t first_seq; /* seq of the first transaction this log may hold */
    uint8_t store_id[IDB_STORE_ID_LEN];
} idb_log_header;

void idb_log_header_encode(uint8_t out[IDB_LOG_HDR_SIZE], const idb_log_header *h);
/** @return 0 or IDB_ECORRUPT (short, bad magic, version, flags or hash) */
int idb_log_header_decode(const uint8_t *p, size_t n, idb_log_header *h);

/** Start a frame in b: returns the frame's offset; then append the payload; then end it. */
size_t idb_log_frame_begin(idb_buf *b, uint16_t type, uint64_t seq);
/** Fill in the length and append the hash of the frame started at off. */
void idb_log_frame_end(idb_buf *b, size_t off);
void idb_log_commit(idb_buf *b, uint64_t seq, uint64_t wall_us,
                    const uint8_t store_id[IDB_STORE_ID_LEN], uint32_t nframes);

typedef struct {
    uint16_t type;
    uint64_t seq;
    const uint8_t *payload;
    size_t len;
} idb_frame;

typedef struct {
    uint64_t seq;
    uint64_t wall_us;
    uint8_t store_id[IDB_STORE_ID_LEN];
    const idb_frame *frames; /* the transaction's frames (no commit frame) */
    int nframes;
} idb_log_txn;

/** Called once per committed transaction, in seq order. Non-zero stops the scan with that code. */
typedef int (*idb_log_txn_cb)(void *arg, const idb_log_txn *txn);

typedef struct {
    uint64_t valid_end; /* offset just past the last whole transaction (>= IDB_LOG_HDR_SIZE) */
    uint64_t ntxn;      /* transactions delivered */
    uint64_t next_seq;  /* seq the next transaction gets */
    int torn;           /* bytes after valid_end exist (a torn or abandoned tail) */
} idb_log_scan_result;

/**
 * Scan the frames of a whole log file buf[0..n) (header included and already checked by the
 * caller) and deliver each committed transaction. Rules:
 * - the tail ends at the first frame that is short, longer than the file, or fails its hash, or
 *   whose seq is below the expected one (stale bytes from an abandoned transaction);
 * - frames after the last commit are not a transaction;
 * - a hash-valid frame with an unknown type, non-zero flags, or a seq above the expected one,
 *   and a commit whose frame count or payload is wrong, are IDB_ECORRUPT.
 * @param first_seq seq of the first transaction (from the header)
 * @return 0, IDB_ECORRUPT, IDB_ENOMEM, or the callback's non-zero code
 */
int idb_log_scan(const uint8_t *buf, size_t n, uint64_t first_seq, idb_log_txn_cb cb, void *arg,
                 idb_log_scan_result *res);

/**
 * The same rules over frames that continue a log: buf[0..n) holds the bytes from a transaction
 * boundary on (no header), next_seq is the seq the first transaction there must have. Offsets in
 * res are from buf. Refresh uses it to read only what a log gained since the last read.
 */
int idb_log_scan_tail(const uint8_t *buf, size_t n, uint64_t next_seq, idb_log_txn_cb cb,
                      void *arg, idb_log_scan_result *res);

#endif /* IDB_LOG_H */
