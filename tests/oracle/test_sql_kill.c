/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file test_sql_kill.c
 * @brief Spec §14.2 suite 2 with a SQL workload (gate G-Q, spec v2 §26.6): kill -9 mid-statement,
 *        mid-trigger and mid-text-index update. The parent runs one child at a time on one store;
 *        the child runs seeded SQL transactions through the engine (multi-row INSERTs whose
 *        triggers write a log, UPDATEs and DELETEs (of the newest AUTOINCREMENT rows too), conflicts
 *        that roll back one statement, documents kept in an fts5 index by triggers, a junk
 *        transaction that rolls back), writing
 *        "A n" after the COMMIT of transaction n returns; the parent SIGKILLs it and checks.
 *
 * @status Active (make difftest: 150 kills; make crash: 3,000).
 * @issues None
 * @todo None
 *
 * Kills alternate as in test_idb_kill: after a random 0-50 ms (inside a statement, a trigger or
 * an index update, or between them), or at a targeted I/O point (test_kill_io.h: a torn log frame,
 * a segment or manifest install, mid compaction; not the blob fsync: SQL rows are stored inline). Logs freeze every 8 KiB and seal in the
 * background; the child compacts every 5 transactions.
 *
 * After every kill: idb_check (deep) passes; the store's last transaction L (table m) is the
 * child's last ack or one more (committed, ack lost), never less than the last L; every table,
 * and a set of MATCH queries on the text index, equals SQLite 3.54.0 after the same L
 * transactions (the model: the same statements on an in-memory SQLite database); the index
 * passes 'integrity-check'; and the next child goes on from L. The last child runs 100
 * transactions to the end without a kill.
 *
 *   test_sql_kill [--iterations N] [--seed N]      (run it under tests/run_capped.sh)
 */
#include "test_harness.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>

#include <sqlite3.h>

#include "idb_internal.h"
#include "sql/stmt.h"
#include "sql/vdbe.h"
#include "test_kill_io.h"
#include "test_spawn.h"

#define CHILD_LOG_LIMIT (8u << 10)
#define COMPACT_EVERY 5
#define TARGET_TIMEOUT_MS 10000
#define FINISH_TXNS 100
#define MAX_STMTS 16

typedef struct {
    char *p;
    size_t n, cap;
} dbuf_t;

static const char *const SCHEMA[] = {
    "CREATE TABLE m(k INTEGER PRIMARY KEY, n INTEGER NOT NULL)",
    "INSERT INTO m VALUES (1, 0)",
    "CREATE TABLE t(id INTEGER PRIMARY KEY, n INTEGER, v TEXT UNIQUE, w BLOB)",
    "CREATE TABLE log(id INTEGER PRIMARY KEY AUTOINCREMENT, n INTEGER, what TEXT)",
    "CREATE TABLE doc(id INTEGER PRIMARY KEY, body TEXT)",
    "CREATE VIRTUAL TABLE doc_fts USING fts5(body, content='doc', content_rowid='id')",
    "CREATE TRIGGER t_ai AFTER INSERT ON t BEGIN INSERT INTO log(n, what) VALUES (new.n, 'ins ' || new.v); END",
    "CREATE TRIGGER t_ad AFTER DELETE ON t BEGIN INSERT INTO log(n, what) VALUES (old.n, 'del ' || old.v); END",
    "CREATE TRIGGER doc_ai AFTER INSERT ON doc BEGIN INSERT INTO doc_fts(rowid, body) VALUES (new.id, new.body); END",
    "CREATE TRIGGER doc_ad AFTER DELETE ON doc BEGIN INSERT INTO doc_fts(doc_fts, rowid, body) "
    "VALUES ('delete', old.id, old.body); END",
    "CREATE TRIGGER doc_au AFTER UPDATE ON doc BEGIN INSERT INTO doc_fts(doc_fts, rowid, body) "
    "VALUES ('delete', old.id, old.body); INSERT INTO doc_fts(rowid, body) VALUES (new.id, new.body); END",
};
#define NSCHEMA ((int)(sizeof SCHEMA / sizeof SCHEMA[0]))

static const char *const WORDS[] = {"alpha", "beta", "gamma", "caf\xc3\xa9", "uber", "k80", "ternary", "model",
                                    "delta", "x", "\xe4\xb8\xad\xe6\x96\x87", "note"};
static const char *const TERMS[] = {"alpha", "beta OR gamma", "cafe", "k80 NOT x", "\"ternary model\"", "del*",
                                    "note", "NEAR(alpha beta, 3)"};

/* ---- the workload: transaction n's statements are a function of (seed, n) ---- */

typedef struct {
    char *s[MAX_STMTS];
    int n;
} txn_sql;

static void add(txn_sql *x, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(txn_sql *x, const char *fmt, ...)
{
    va_list ap;
    char *p = NULL;

    va_start(ap, fmt);
    int k = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (k < 0 || x->n >= MAX_STMTS || !(p = malloc((size_t)k + 1)))
        exit(2);
    va_start(ap, fmt);
    vsnprintf(p, (size_t)k + 1, fmt, ap);
    va_end(ap);
    x->s[x->n++] = p;
}

static void txn_free(txn_sql *x)
{
    for (int i = 0; i < x->n; i++)
        free(x->s[i]);
    x->n = 0;
}

static void words(test_rng *r, char *out, size_t cap)
{
    size_t k = 0;
    int n = 1 + (int)rng_below(r, 7);

    out[0] = 0;
    for (int i = 0; i < n && k + 24 < cap; i++)
        k += (size_t)snprintf(out + k, cap - k, "%s%s", i ? " " : "", WORDS[rng_below(r, 12)]);
}

/* junk = 1: the statements of a transaction that rolls back before n. */
static void txn_make(uint64_t seed, uint64_t n, int junk, txn_sql *x)
{
    test_rng r = {seed ^ (n * 0x9e3779b97f4a7c15u) ^ (uint64_t)junk};
    char w[200];

    x->n = 0;
    add(x, "BEGIN IMMEDIATE");
    for (int i = 0, k = 1 + (int)rng_below(&r, 5); i < k; i++) {
        switch (rng_below(&r, 8)) {
        case 0: { /* several rows, each firing t_ai; a large value goes to a blob extent */
            int big = rng_below(&r, 6) == 0;
            add(x, "INSERT INTO t(n, v, w) VALUES (%" PRIu64 ", 'v%" PRIu64 "-%d', %s), (%" PRIu64
                   ", 'v%" PRIu64 "-%da', zeroblob(%d))",
                n, n, i, big ? "CAST(printf('%03000d', 7) AS BLOB)" : "NULL", n, n, i, (int)rng_below(&r, 40));
            break;
        }
        case 1: /* a conflict: this statement rolls back, the transaction goes on */
            add(x, "INSERT INTO t(n, v) VALUES (%" PRIu64 ", 'v%" PRIu64 "-dup'), (%" PRIu64 ", 'v%" PRIu64 "-dup')",
                n, n, n, n);
            break;
        case 2:
            add(x, "UPDATE t SET n = n + 1, w = zeroblob(%d) WHERE id %% 5 = %d", (int)rng_below(&r, 64),
                (int)rng_below(&r, 5));
            break;
        case 3: /* t_ad writes the log for every row */
            add(x, "DELETE FROM t WHERE n < %" PRId64 " AND id %% 3 = %d", (int64_t)n - 15, (int)rng_below(&r, 3));
            break;
        case 4:
            words(&r, w, sizeof w);
            add(x, "INSERT INTO doc(body) VALUES ('%s'), ('%s %s')", w, w, WORDS[rng_below(&r, 12)]);
            break;
        case 5:
            words(&r, w, sizeof w);
            add(x, "UPDATE doc SET body = '%s' WHERE id IN (SELECT id FROM doc ORDER BY id DESC LIMIT %d)", w,
                1 + (int)rng_below(&r, 3));
            break;
        case 6: /* the newest log rows go: AUTOINCREMENT must not give their ids again */
            add(x, "DELETE FROM log WHERE id > (SELECT max(id) FROM log) - %d", 1 + (int)rng_below(&r, 3));
            break;
        default:
            add(x, "DELETE FROM doc WHERE id %% 4 = %d AND id < (SELECT max(id) FROM doc) - 6", (int)rng_below(&r, 4));
        }
    }
    if (junk) {
        add(x, "ROLLBACK");
    } else {
        add(x, "UPDATE m SET n = %" PRIu64 " WHERE k = 1", n);
        add(x, "COMMIT");
    }
}

static int has_junk(uint64_t seed, uint64_t n)
{
    return (seed * 31 + n * 7) % 11 == 3;
}

/* Run a transaction on the engine: a constraint error ends only its statement. */
static int txn_run_engine(idb_sql_conn *c, uint64_t seed, uint64_t n, int junk)
{
    txn_sql x;
    int rc = 0;

    txn_make(seed, n, junk, &x);
    for (int i = 0; i < x.n && !rc; i++) {
        int r = idb_sql_conn_exec(c, x.s[i]);
        if (r != IDB_VM_OK && r != IDB_VM_CONSTRAINT)
            rc = r;
    }
    txn_free(&x);
    return rc;
}

static void txn_run_model(sqlite3 *db, uint64_t seed, uint64_t n, int junk)
{
    txn_sql x;

    txn_make(seed, n, junk, &x);
    for (int i = 0; i < x.n; i++)
        sqlite3_exec(db, x.s[i], NULL, NULL, NULL);
    txn_free(&x);
}

/* ---- the child ---- */

static void say(int fd, const char *tag, uint64_t v)
{
    char line[48];
    int len = snprintf(line, sizeof line, "%s %" PRIu64 "\n", tag, v);

    if (write(fd, line, (size_t)len) != len)
        _exit(3);
}

static int last_txn(idb_sql_conn *c, uint64_t *out)
{
    idb_sql_prep *st = NULL;
    int rc = idb_sql_prepare(c, "SELECT n FROM m WHERE k = 1", -1, &st, NULL);

    if (rc != IDB_VM_OK)
        return rc;
    rc = idb_sql_prep_step(st);
    if (rc == IDB_VM_ROW)
        *out = (uint64_t)idb_sql_column_value(st, 0)->i;
    idb_sql_prep_finalize(st);
    return rc == IDB_VM_ROW ? 0 : IDB_VM_ERROR;
}

/* argv: --idb-child <dir> <pipe fd> <seed> <point> <target> <cut seed> <txns: 0 = until killed> */
static int child_main(int argc, char **argv)
{
    idb_opts o = {.sync = IDB_SYNC_DATA};
    idb *db = NULL;
    idb_sql_conn *c = NULL;
    struct stat st;
    uint64_t seed, last = 0, txns, n;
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
    if (fd < 3 || fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || point < 0 || point >= KP_COUNT || target < 1 ||
        target > 100 || txns > 100000)
        return 2;
    o.io = kill_io_init(point, target, (uint64_t)strtoull(argv[7], NULL, 0), fd);
    idb_compact_default = 0;
    rc = idb_open(argv[2], &o, &db, NULL, 0);
    if (rc == 0) {
        db->log_limit = CHILD_LOG_LIMIT;
        db->ccfg.l0_trigger = 2;
        rc = idb_sql_conn_open(db, &c) ? IDB_EIO : last_txn(c, &last);
    }
    if (rc) {
        say(fd, "E", (uint64_t)(rc < 0 ? -rc : rc));
        return 4;
    }
    say(fd, "R", last);
    until = idb_mono_ns() + (int64_t)30 * 1000000000;
    for (n = last + 1; txns == 0 || n <= last + txns; n++) {
        if (getppid() != parent || (txns == 0 && idb_mono_ns() > until))
            break;
        rc = has_junk(seed, n) ? txn_run_engine(c, seed, n, 1) : 0;
        if (rc == 0)
            rc = txn_run_engine(c, seed, n, 0);
        if (rc) {
            say(fd, "E", (uint64_t)(rc < 0 ? -rc : rc));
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
    idb_sql_conn_close(c);
    idb_close(db);
    return 0;
}

/* ---- the parent ---- */

typedef struct {
    uint64_t acked, ready_at;
    int nacks, ready, stopped, err, status;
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
            cr->err = (int)v ? (int)v : -1;
        }
        line = nl + 1;
    }
    *len = (size_t)(buf + *len - line);
    memmove(buf, line, *len);
}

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

/* One child (the same shape as test_idb_kill's): killed after delay_ms, at the kill point, or
 * never (txns > 0). Only the pid it just spawned is signalled (test_spawn.h). */
static void run_child(const char *dir, uint64_t seed, int point, long target, uint64_t cut, int delay_ms,
                      uint64_t txns, child_run *cr)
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
    CHECK_EQ_INT(idb_test_wait_all(&kids, txns ? 120 : 10), 0);
    while (pump(p[0], 1000, buf, &len, sizeof buf, cr))
        ;
    close(p[0]);
    cr->status = kids.status[slot];
}

/* A query's rows, canonical (class and value), on each side. */
static void rows_sq(sqlite3 *db, const char *sql, dbuf_t *out);
static void rows_en(idb_sql_conn *c, const char *sql, dbuf_t *out);

static const char *const DUMPS[] = {"SELECT rowid, * FROM m ORDER BY rowid", "SELECT rowid, * FROM t ORDER BY rowid",
                                    "SELECT rowid, * FROM log ORDER BY rowid", "SELECT rowid, * FROM doc ORDER BY rowid",
                                    "SELECT max(id) FROM log"};

/* The store equals the model, table by table and query by query; 0 or -1 (the first difference
 * printed). */
static int compare_store(const char *dir, sqlite3 *model)
{
    idb_opts o = {0};
    idb *db = NULL;
    idb_sql_conn *c = NULL;
    dbuf_t a = {0}, b = {0};
    char q[200];
    int bad = 0;

    if (idb_open(dir, &o, &db, NULL, 0) || idb_sql_conn_open(db, &c)) {
        fprintf(stderr, "sql kill: cannot open the store\n");
        idb_close(db);
        return -1;
    }
    for (int i = 0; i < (int)(sizeof DUMPS / sizeof DUMPS[0]) + (int)(sizeof TERMS / sizeof TERMS[0]) && !bad; i++) {
        const char *sql = DUMPS[0];
        if (i < (int)(sizeof DUMPS / sizeof DUMPS[0])) {
            sql = DUMPS[i];
        } else {
            snprintf(q, sizeof q, "SELECT rowid FROM doc_fts WHERE doc_fts MATCH '%s' ORDER BY rowid",
                     TERMS[i - (int)(sizeof DUMPS / sizeof DUMPS[0])]);
            sql = q;
        }
        a.n = b.n = 0;
        rows_sq(model, sql, &a);
        rows_en(c, sql, &b);
        if (a.n != b.n || memcmp(a.p, b.p, a.n) != 0) {
            fprintf(stderr, "sql kill: the store differs from the model: %s\n  model %.300s\n  store %.300s\n", sql,
                    a.p ? a.p : "", b.p ? b.p : "");
            bad = 1;
        }
    }
    if (!bad) {
        int rc = idb_sql_conn_exec(c, "INSERT INTO doc_fts(doc_fts) VALUES ('integrity-check')");
        if (rc != IDB_VM_OK) {
            fprintf(stderr, "sql kill: integrity-check: %s\n", idb_sql_conn_errmsg(c));
            bad = 1;
        }
    }
    free(a.p);
    free(b.p);
    idb_sql_conn_close(c);
    idb_close(db);
    return bad ? -1 : 0;
}

static int store_last(const char *dir, uint64_t *out)
{
    idb_opts o = {.flags = IDB_OPEN_READONLY};
    idb *db = NULL;
    idb_sql_conn *c = NULL;
    int rc = idb_open(dir, &o, &db, NULL, 0);

    if (rc == 0)
        rc = idb_sql_conn_open(db, &c) ? IDB_EIO : last_txn(c, out);
    idb_sql_conn_close(c);
    idb_close(db);
    return rc;
}

static int setup(const char *dir, sqlite3 **model)
{
    idb_opts o = {.flags = IDB_OPEN_CREATE};
    idb *db = NULL;
    idb_sql_conn *c = NULL;
    int rc = idb_open(dir, &o, &db, NULL, 0);

    if (rc == 0 && idb_sql_conn_open(db, &c))
        rc = IDB_EIO;
    if (sqlite3_open(":memory:", model) != SQLITE_OK)
        rc = IDB_EIO;
    for (int i = 0; i < NSCHEMA && rc == 0; i++) {
        rc = idb_sql_conn_exec(c, SCHEMA[i]);
        if (rc == 0 && sqlite3_exec(*model, SCHEMA[i], NULL, NULL, NULL) != SQLITE_OK)
            rc = IDB_EIO;
    }
    idb_sql_conn_close(c);
    idb_close(db);
    return rc;
}

IDB_TEST_MAIN_CHILD("test_sql_kill", child_main)
{
    const char *base = idb_test_dir("test_sql_kill");
    unsigned long long iters = idb_test_arg_u64("--iterations", 150);
    uint64_t seed = (uint64_t)idb_test_arg_u64("--seed", 20270102);
    long fired[KP_COUNT] = {0}, tried[KP_COUNT] = {0}, acks = 0;
    uint64_t at = 0, l = 0; /* the model is at transaction at */
    test_rng rng = {seed};
    sqlite3 *model = NULL;
    char dir[600];
    int failed = 0;
    child_run cr;

    if (iters < 1 || iters > 1000000)
        return 1;
    printf("sql kill: %llu iterations, seed %" PRIu64 "\n", iters, seed);
    snprintf(dir, sizeof dir, "%s/store.idb", base);
    CHECK_EQ_INT(setup(dir, &model), 0);
    for (unsigned long long i = 0; i <= iters && !failed; i++) {
        static const int POINTS[] = {KP_FRAME, KP_SEG_INSTALL, KP_MAN_RENAME, KP_COMPACT}; /* SQL rows are inline: no blob */
        int last = i == iters, point = !last && i % 2 ? POINTS[i / 2 % 4] : KP_NONE;
        long target = 1 + (long)rng_below(&rng, 12);
        int delay = (int)rng_below(&rng, 51);
        uint64_t floor_ = at;

        run_child(dir, seed, point, target, rng_next(&rng), delay, last ? FINISH_TXNS : 0, &cr);
        tried[point]++;
        fired[point] += cr.stopped;
        acks += cr.nacks;
        int killed = cr.status != -1 && WIFSIGNALED(cr.status) && WTERMSIG(cr.status) == SIGKILL;
        int ended = cr.status != -1 && WIFEXITED(cr.status) && WEXITSTATUS(cr.status) == 0;
        if (cr.err || !(killed || ended) || (cr.ready && cr.ready_at != at) || (last && cr.nacks != FINISH_TXNS)) {
            fprintf(stderr, "sql kill: child failed: error %d, status 0x%x, opened at %" PRIu64 " (model %" PRIu64 ")\n",
                    cr.err, cr.status, cr.ready_at, at);
            failed = 1;
        }
        char report[8192];
        if (!failed && idb_check(dir, IDB_CHECK_DEEP, report, sizeof report) != 0) {
            fprintf(stderr, "sql kill: idb_check:\n%s", report);
            failed = 1;
        }
        if (!failed && store_last(dir, &l) != 0) {
            fprintf(stderr, "sql kill: cannot read the last transaction\n");
            failed = 1;
        }
        uint64_t want = cr.acked > floor_ ? cr.acked : floor_;
        if (!failed && (l < want || l > want + 1)) {
            fprintf(stderr, "sql kill: the store is at transaction %" PRIu64 ", acked %" PRIu64 "\n", l, want);
            failed = 1;
        }
        for (; !failed && at < l; at++) { /* the model catches up with what committed */
            if (has_junk(seed, at + 1))
                txn_run_model(model, seed, at + 1, 1);
            txn_run_model(model, seed, at + 1, 0);
        }
        failed = failed || compare_store(dir, model) != 0;
        if (failed)
            fprintf(stderr, "sql kill: FAILED at iteration %llu (point %s, target %ld, delay %d ms), seed %" PRIu64 "\n",
                    i, KP_NAMES[point], target, delay, seed);
    }
    CHECK(!failed);
    for (int p = 1; p < KP_COUNT && !failed && iters >= 24; p++)
        CHECK(p == KP_BLOB_LOG || fired[p] > 0); /* every targeted point was reached */
    printf("sql kill: %" PRIu64 " transactions, %ld acks; points reached (of tried):", at, acks);
    for (int p = 1; p < KP_COUNT; p++)
        printf(" %s %ld/%ld", KP_NAMES[p], fired[p], tried[p]);
    printf("\n");
    sqlite3_close(model);
    return 0;
}

/* ---- canonical rows ---- */

static void put(dbuf_t *b, const char *z, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        char *p = realloc(b->p, b->cap);
        if (!p)
            exit(2);
        b->p = p;
    }
    memcpy(b->p + b->n, z, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void put_value(dbuf_t *b, int type, int64_t i, double r, const unsigned char *z, int n)
{
    char num[48];
    static const char hx[] = "0123456789abcdef";

    if (type == SQLITE_INTEGER) {
        put(b, num, (size_t)snprintf(num, sizeof num, "i%" PRId64 ",", i));
    } else if (type == SQLITE_FLOAT) {
        uint64_t u;
        memcpy(&u, &r, 8);
        put(b, num, (size_t)snprintf(num, sizeof num, "r%016" PRIx64 ",", u));
    } else if (type == SQLITE_TEXT || type == SQLITE_BLOB) {
        put(b, type == SQLITE_TEXT ? "t" : "b", 1);
        for (int k = 0; k < n; k++) {
            char two[2] = {hx[z[k] >> 4], hx[z[k] & 15]};
            put(b, two, 2);
        }
        put(b, ",", 1);
    } else {
        put(b, "n,", 2);
    }
}

static void rows_sq(sqlite3 *db, const char *sql, dbuf_t *out)
{
    sqlite3_stmt *st = NULL;

    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        put(out, "E", 1);
        return;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        for (int c = 0; c < sqlite3_column_count(st); c++) {
            int t = sqlite3_column_type(st, c);
            const unsigned char *z = t == SQLITE_BLOB ? sqlite3_column_blob(st, c) : sqlite3_column_text(st, c);
            put_value(out, t, sqlite3_column_int64(st, c), sqlite3_column_double(st, c), z, sqlite3_column_bytes(st, c));
        }
        put(out, "\n", 1);
    }
    sqlite3_finalize(st);
}

static void rows_en(idb_sql_conn *c, const char *sql, dbuf_t *out)
{
    idb_sql_prep *st = NULL;

    if (idb_sql_prepare(c, sql, -1, &st, NULL) != IDB_VM_OK) {
        put(out, "E", 1);
        return;
    }
    while (idb_sql_prep_step(st) == IDB_VM_ROW) {
        for (int k = 0; k < idb_sql_prep_column_count(st); k++) {
            idb_sql_value *v = idb_sql_column_value(st, k);
            if (idb_sql_value_expand(v)) /* a zeroblob as its bytes */
                exit(2);
            put_value(out, v->type, v->i, v->r, (const unsigned char *)v->z, (int)v->n);
        }
        put(out, "\n", 1);
    }
    idb_sql_prep_finalize(st);
}
