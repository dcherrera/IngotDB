/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_lock.h
 * @brief The store's four lock files (LOCK, SEAL, COMPACT, MAINT), exclusive flocks on them with
 *        a timeout, and the local-file-system check that refuses network stores (spec §12).
 *
 * @status Complete. LOCK is taken per write transaction; SEAL and COMPACT are ready for the
 *         sealer (Phase 4) and compactor (Phase 5), which take them with a non-blocking try.
 * @issues None
 * @todo None
 *
 * A flock belongs to an open file description, so two handles in one process conflict exactly
 * as two processes do, and the kernel drops the lock when its holder dies (no stale locks).
 * flock has no timed wait: idb_lock_take polls with a non-blocking try and a short, growing
 * sleep (50 us doubling to 1 ms) until the deadline. Waits are not FIFO (spec §12, fairness).
 *
 * MAINT marks a maintenance hold of LOCK (a seal or compaction install, the open's catch-up):
 * the holder takes MAINT, then LOCK, and lets go of LOCK first. A writer that finds LOCK taken
 * probes MAINT with a shared try: held means the store's own upkeep has LOCK for a moment, so
 * the writer waits for it (up to IDB_MAINT_GRACE_MS) whatever its lock_timeout_ms; free means
 * another writer has LOCK, and lock_timeout_ms decides (spec §12, maintenance holds).
 */
#ifndef IDB_LOCK_H
#define IDB_LOCK_H

#include <stdint.h>

#include "idb_io.h"

enum {
    IDB_LOCK_WRITE = 0,
    IDB_LOCK_SEAL = 1,
    IDB_LOCK_COMPACT = 2,
    IDB_LOCK_MAINT = 3,
    IDB_LOCK_COUNT = 4
};

/** The longest a writer waits for a maintenance hold of LOCK before IDB_EBUSY. */
#define IDB_MAINT_GRACE_MS 5000

/** File name of a lock ("LOCK", "SEAL", "COMPACT", "MAINT"). */
const char *idb_lock_name(int which);

/** Open (creating, 0600) the lock file which of the store in dir. @return fd >= 0, or IDB_E* */
int idb_lock_open(const struct idb_io *io, const char *dir, int which);

/** A deadline timeout_ms from now: 0 = the 5,000 ms default, < 0 = no wait (try once). */
int64_t idb_lock_deadline(int timeout_ms);
/** Monotonic clock in nanoseconds (the clock deadlines use). */
int64_t idb_mono_ns(void);

/**
 * Take an exclusive flock on fd, retrying until deadline_ns (idb_mono_ns time; < 0 = try once).
 * @return 0, IDB_EBUSY (not taken in time), or the I/O error
 */
int idb_lock_take(const struct idb_io *io, int fd, int64_t deadline_ns);

/**
 * A write transaction's LOCK: as idb_lock_take, but a LOCK held under MAINT (maint_fd; < 0 =
 * none) is waited for up to IDB_MAINT_GRACE_MS, past deadline_ns too.
 * @return 0, IDB_EBUSY (another writer holds it past the deadline), or the I/O error
 */
int idb_lock_take_writer(const struct idb_io *io, int lock_fd, int maint_fd, int64_t deadline_ns);

/** A maintenance hold: MAINT, then LOCK, until deadline_ns (< 0 = try once). @return as above */
int idb_lock_take_maint(const struct idb_io *io, int lock_fd, int maint_fd, int64_t deadline_ns);

/** Release a maintenance hold: LOCK first, then MAINT. */
void idb_lock_release_maint(const struct idb_io *io, int lock_fd, int maint_fd);

/** Release the flock on fd (the fd stays open). */
void idb_lock_release(const struct idb_io *io, int fd);

/** 0 when dir is on a local file system, IDB_EREMOTEFS on a network one, or the I/O error. */
int idb_lock_check_local(const struct idb_io *io, const char *dir);

#endif /* IDB_LOCK_H */
