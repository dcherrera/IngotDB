/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_idb_kill.c
 * @brief Spec §14.2 suite 2, kill -9: the parent runs one child at a time on one store. The
 *        child runs the seeded workload of test_kill_work.h from wherever the store is, writing
 *        "A n" to a pipe after each idb_commit of transaction n returns (IDB_SYNC_DATA); the
 *        parent SIGKILLs it, then checks the store it left.
 *
 * @status Active (make test: 1,000 kills; make crash runs 10,000).
 * @issues None
 * @todo None
 *
 * Iterations alternate: an even one kills after a random 0-50 ms; an odd one names a targeted
 * kill point (test_kill_io.h: mid-frame log write, blob fsync -> log write, segment fsync ->
 * install, manifest rename -> dir fsync, mid compaction) and kills when the child reports it
 * reached it. Logs freeze every 8 KiB and seal in the child's background thread; the child
 * compacts every 6 commits (level-0 trigger 2, small dictionaries), so kills land in all of it.
 *
 * After every kill: idb_check (deep) passes on the store as it was left; a read-only open finds
 * the last transaction number L with L = base or base + 1 (committed, ack lost), where base is
 * the higher of the child's last ack and the L it opened at (the previous child's L);
 * every row of the store equals the model after exactly L transactions (so every acked commit is
 * there with exactly its writes, and no part of a later one is visible); the ids table has one
 * row per committed idb_next_id, in transaction order (an id reused after a crash replaces a
 * row); and the next child opens at L and goes on. The last child runs 200 transactions to the
 * end without a kill.
 *
 *   test_idb_kill                       1,000 iterations (make test)
 *   test_idb_kill --iterations 10000    make crash
 *   test_idb_kill --seed N              replay a seed (the failing iteration is printed)
 * Run it under a process limit: tests/run_capped.sh test_idb_kill. Only the parent signals, only
 * the child it just spawned (test_spawn.h); the child checks it is a child first.
 */
#include "test_harness.h"

#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>

#include "idb_internal.h"
#include "test_kill_io.h"
#include "test_kill_check.h"
#include "test_kill_work.h"
#include "test_spawn.h"

#define CHILD_LOG_LIMIT (8u << 10)
#define COMPACT_EVERY 6
#define TARGET_TIMEOUT_MS 10000
#define FINISH_TXNS 200

/* ---- the child ---- */

static void say(int fd, const char *tag, uint64_t n)
{
    char line[48];
    int len = snprintf(line, sizeof line, "%s %" PRIu64 "\n", tag, n);

    if (write(fd, line, (size_t)len) != len)
        _exit(3);
}

/* argv: --idb-child <dir> <pipe fd> <seed> <point> <target> <cut seed> <txns: 0 = until killed> */
static int child_main(int argc, char **argv)
{
    idb_opts o = {.sync = IDB_SYNC_DATA};
    idb *db = NULL;
    struct stat st;
    uint64_t seed, last, txns, n;
    int fd, point, rc;
    long target;
    pid_t parent = getppid();
    int64_t until;

    if (argc != 9)
        return 2;
    fd = atoi(argv[3]);
    seed = (uint64_t)strtoull(argv[4], NULL, 0);
    point = atoi(argv[5]);
    target = atol(argv[6]);
    txns = (uint64_t)strtoull(argv[8], NULL, 0);
    if (fd < 3 || fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || point < 0 ||
        point >= KP_COUNT || target < 1 || target > 100 || txns > 100000)
        return 2;
    o.io = kill_io_init(point, target, (uint64_t)strtoull(argv[7], NULL, 0), fd);
    idb_compact_default = 0; /* this child compacts itself, so kio_in_compact marks it */
    rc = idb_open(argv[2], &o, &db, NULL, 0);
    if (rc) {
        say(fd, "E", (uint64_t)-rc);
        return 4;
    }
    db->log_limit = CHILD_LOG_LIMIT;
    db->ccfg.l0_trigger = 2;
    db->ccfg.dict_min = 32u << 10;
    db->ccfg.dict_bytes = 4u << 10;
    rc = kw_last_txn(db, &last);
    if (rc) {
        say(fd, "E", (uint64_t)-rc);
        return 4;
    }
    say(fd, "R", last);
    until = idb_mono_ns() + (int64_t)30 * 1000000000; /* the parent kills long before this */
    for (n = last + 1; txns == 0 || n <= last + txns; n++) {
        if (getppid() != parent || (txns == 0 && idb_mono_ns() > until))
            break;
        rc = kw_has_junk(seed, n) ? kw_txn_do(db, seed, n, 1) : 0;
        if (rc == 0)
            rc = kw_txn_do(db, seed, n, 0);
        if (rc) {
            say(fd, "E", (uint64_t)-rc);
            return 5;
        }
        say(fd, "A", n);
        if (n % COMPACT_EVERY == 0) {
            kio_in_compact = 1;
            rc = idb_compact_step(db, 0);
            kio_in_compact = 0;
            if (rc < 0 && rc != IDB_EBUSY) {
                say(fd, "E", (uint64_t)-rc);
                return 6;
            }
        }
    }
    idb_close(db);
    return 0;
}

/* ---- the parent ---- */

/* What one child said and how it ended. */
typedef struct {
    uint64_t acked;    /* highest "A n" */
    int nacks;
    int ready;         /* "R L" seen */
    uint64_t ready_at; /* its L */
    int stopped;       /* "K": reached the kill point */
    int err;           /* "E": the child's error code (0 = none) */
    int status;        /* waitpid status */
} child_run;

static void parse(char *buf, size_t *len, child_run *cr)
{
    char *line = buf, *nl;

    while ((nl = memchr(line, '\n', (size_t)(buf + *len - line)))) {
        unsigned long long v = 0;

        *nl = '\0';
        if (line[0] == 'A' && sscanf(line, "A %llu", &v) == 1) {
            cr->acked = v > cr->acked ? v : cr->acked;
            cr->nacks++;
        } else if (line[0] == 'R' && sscanf(line, "R %llu", &v) == 1) {
            cr->ready = 1;
            cr->ready_at = v;
        } else if (line[0] == 'K') {
            cr->stopped = 1;
        } else if (line[0] == 'E' && sscanf(line, "E %llu", &v) == 1) {
            cr->err = -(int)v;
        }
        line = nl + 1;
    }
    *len = (size_t)(buf + *len - line);
    memmove(buf, line, *len);
}

/* Read what is there (wait up to ms; < 0 = until EOF). @return 0 = EOF, 1 = open */
static int pump(int fd, int ms, char *buf, size_t *len, size_t cap, child_run *cr)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    ssize_t n;

    if (poll(&p, 1, ms) <= 0)
        return 1;
    n = read(fd, buf + *len, cap - *len - 1);
    if (n <= 0)
        return 0;
    *len += (size_t)n;
    parse(buf, len, cr);
    return 1;
}

/* Spawn one child; kill it after delay_ms, or when it reports the kill point (point != NONE),
 * or never (txns > 0: it runs to the end). */
static void run_child(const char *dir, uint64_t seed, int point, long target, uint64_t cut,
                      int delay_ms, uint64_t txns, child_run *cr)
{
    idb_test_children kids = {{0}, {0}, 0};
    char fds[16], seeds[24], points[8], targets[16], cuts[24], txs[24], buf[4096];
    const char *args[8] = {dir, fds, seeds, points, targets, cuts, txs, NULL};
    size_t len = 0;
    int p[2], slot, open = 1;
    int64_t until;

    memset(cr, 0, sizeof *cr);
    cr->status = -1;
    if (pipe(p) != 0) {
        CHECK(0);
        return;
    }
    CHECK_EQ_INT(fcntl(p[0], F_SETFD, FD_CLOEXEC), 0);
    snprintf(fds, sizeof fds, "%d", p[1]);
    snprintf(seeds, sizeof seeds, "%" PRIu64, seed);
    snprintf(points, sizeof points, "%d", point);
    snprintf(targets, sizeof targets, "%ld", target);
    snprintf(cuts, sizeof cuts, "%" PRIu64, cut);
    snprintf(txs, sizeof txs, "%" PRIu64, txns);
    slot = idb_test_spawn(&kids, idb_test_argv[0], args);
    close(p[1]);
    CHECK_EQ_INT(slot, 0);
    if (slot != 0) {
        close(p[0]);
        return;
    }
    until = idb_mono_ns() + (int64_t)(txns ? 120000 : point ? TARGET_TIMEOUT_MS : delay_ms) * 1000000;
    while (open && !cr->stopped && !cr->err) {
        int64_t left = (until - idb_mono_ns()) / 1000000;

        if (left <= 0)
            break;
        open = pump(p[0], (int)left, buf, &len, sizeof buf, cr);
    }
    if (!txns)
        idb_test_kill_child(&kids, slot);
    CHECK_EQ_INT(idb_test_wait_all(&kids, txns ? 60 : 10), 0);
    while (pump(p[0], 1000, buf, &len, sizeof buf, cr)) /* the child is gone: EOF comes */
        ;
    close(p[0]);
    cr->status = kids.status[slot];
}

IDB_TEST_MAIN_CHILD("test_idb_kill", child_main)
{
    const char *base = idb_test_dir("test_idb_kill");
    unsigned long long iters = idb_test_arg_u64("--iterations", 1000);
    uint64_t seed = (uint64_t)idb_test_arg_u64("--seed", 20270101);
    long fired[KP_COUNT] = {0}, tried[KP_COUNT] = {0}, acks = 0, ended = 0;
    uint64_t acked;
    kw_model m;
    test_rng rng = {seed};
    char dir[600];
    int failed = 0;
    child_run cr;

    if (iters < 1 || iters > 1000000)
        return 1;
    kw_model_init(&m);
    printf("kill: %llu iterations, seed %" PRIu64 "\n", iters, seed);
    snprintf(dir, sizeof dir, "%s/store.idb", base);
    CHECK_EQ_INT(kw_setup(dir), 0);
    for (unsigned long long i = 0; i < iters && !failed; i++) {
        int point = i % 2 ? 1 + (int)(i / 2 % (KP_COUNT - 1)) : KP_NONE;
        long target = 1 + (long)rng_below(&rng, 12);
        int delay = (int)rng_below(&rng, 51);
        uint64_t cut = rng_next(&rng);
        int killed;

        run_child(dir, seed, point, target, cut, delay, 0, &cr);
        tried[point]++;
        fired[point] += cr.stopped;
        acks += cr.nacks;
        killed = cr.status != -1 && WIFSIGNALED(cr.status) && WTERMSIG(cr.status) == SIGKILL;
        ended += cr.status != -1 && WIFEXITED(cr.status) && WEXITSTATUS(cr.status) == 0;
        if (cr.err || !(killed || (WIFEXITED(cr.status) && WEXITSTATUS(cr.status) == 0)) ||
            (cr.ready && cr.ready_at != m.n)) {
            fprintf(stderr, "kill: child failed: error %s, status 0x%x, opened at txn %" PRIu64
                    " (model %" PRIu64 ")\n", idb_error_name(cr.err), cr.status, cr.ready_at, m.n);
            failed = 1;
        }
        acked = cr.acked > m.n ? cr.acked : m.n; /* where the store must be, or one more */
        failed = failed || kw_check_store(dir) != 0 || kw_verify(dir, &m, seed, acked) != 0;
        if (failed)
            fprintf(stderr, "kill: FAILED at iteration %llu (point %s, target %ld, delay %d ms), "
                    "seed %" PRIu64 "\n", i, KP_NAMES[point], target, delay, seed);
    }
    CHECK(!failed);
    if (!failed) { /* a further workload continues cleanly, to the end */
        run_child(dir, seed, KP_NONE, 1, 0, 0, FINISH_TXNS, &cr);
        CHECK(cr.status != -1 && WIFEXITED(cr.status) && WEXITSTATUS(cr.status) == 0);
        CHECK_EQ_INT(cr.err, 0);
        CHECK_EQ_INT(cr.nacks, FINISH_TXNS);
        acked = cr.acked;
        CHECK_EQ_INT(kw_check_store(dir), 0);
        CHECK_EQ_INT(kw_verify(dir, &m, seed, acked), 0);
        CHECK_EQ_INT(m.n, acked);
    }
    for (int p = 1; p < KP_COUNT && !failed && iters >= 2 * (KP_COUNT - 1) * 3; p++)
        CHECK(fired[p] > 0); /* every targeted point was reached */
    printf("kill: %" PRIu64 " transactions, %ld acks, %ld children ended on their own; points "
           "reached (of tried):", m.n, acks, ended);
    for (int p = 1; p < KP_COUNT; p++)
        printf(" %s %ld/%ld", KP_NAMES[p], fired[p], tried[p]);
    printf("\n");
    kw_model_free(&m);
    return 0;
}
