/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file diff_replay.c
 * @brief Replays a corpus event by event on backends a and b and compares them (spec §26.2-§26.3).
 *
 * @status Active
 * @issues None
 * @todo None
 *
 * Results are compared a against b, never against the recording: the recorded values only feed
 * the fidelity count (how often a, normally the oracle, reproduced what the recorded program
 * saw). Each backend gets its own copy of every database file, under <work>/<corpus>/<a|b>/.
 */
#include "diff_replay.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "diff_backend.h"
#include "diff_compare.h"
#include "diff_corpus.h"
#include "diff_util.h"

typedef struct {
    int open; /* replay connections on this file now */
} rfile;

typedef struct {
    diff_conn *c[2];
    rfile *file;
    int dirty; /* a write finished since the last dump */
} rconn;

typedef struct {
    diff_stmt *s[2];
    rconn *conn;
    char *sql;
    char *site;     /* the prepare call's file:line in the recorded program */
    int active;     /* an execution is under way (stepped since the last reset) */
    int done;       /* that execution reached its end */
    diff_rows rows[2];
} rstmt;

typedef struct {
    const diff_opts *o;
    diff_stats *st;
    FILE *rep;
    const char *path;
    diff_corpus cp;
    diff_env env;
    diff_backend *be[2];
    char dir[2][1024];
    diff_map conns, stmts, seeds, files, orderdep;
    rconn **closed; /* closed connections (their statements may outlive them, as close_v2 allows) */
    size_t nclosed, capclosed;
    long printed;
} replay;

static void say(replay *rp, const char *kind, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void say(replay *rp, const char *kind, const char *fmt, ...)
{
    if (rp->printed++ >= rp->o->max_report)
        return;
    va_list ap;
    fprintf(rp->rep, "%s:%d: %s: ", rp->path, rp->cp.lineno, kind);
    va_start(ap, fmt);
    vfprintf(rp->rep, fmt, ap);
    va_end(ap);
    fputc('\n', rp->rep);
}

#define MISMATCH(rp, ...) ((rp)->st->mismatches++, say((rp), "mismatch", __VA_ARGS__))
#define DRIFT(rp, ...) ((rp)->st->drift++, (rp)->o->fidelity_strict ? \
    ((rp)->st->mismatches++, say((rp), "fidelity", __VA_ARGS__)) : (void)0)

static int is_error(int rc) { return rc != DRC_OK && rc != DRC_ROW && rc != DRC_DONE; }

/* Same result code on both sides; for an error also the same extended code, and the same
 * message for a constraint error (or every error with errmsg_all). */
static void cmp_rc(replay *rp, const char *what, int ra, int rb, rconn *c)
{
    if (ra != rb) {
        MISMATCH(rp, "%s rc %d vs %d", what, ra, rb);
        return;
    }
    if (!is_error(ra) || !c || !c->c[0] || !c->c[1])
        return;
    int ea = rp->be[0]->errcode(c->c[0]), eb = rp->be[1]->errcode(c->c[1]);
    if (ea != eb)
        MISMATCH(rp, "%s extended code %d vs %d", what, ea, eb);
    if ((ra & 0xff) == DRC_CONSTRAINT || rp->o->errmsg_all) {
        const char *ma = rp->be[0]->errmsg(c->c[0]), *mb = rp->be[1]->errmsg(c->c[1]);
        if (strcmp(ma ? ma : "", mb ? mb : ""))
            MISMATCH(rp, "%s error text \"%s\" vs \"%s\"", what, ma, mb);
    }
}

static void fid_rc(replay *rp, int field, int ra, const char *what)
{
    if (diff_corpus_has(&rp->cp, field) && diff_corpus_int(&rp->cp, field, -1) != ra)
        DRIFT(rp, "%s rc %d, recorded %lld", what, ra, (long long)diff_corpus_int(&rp->cp, field, -1));
}

static void mkdirs(const char *path)
{
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            mkdir(p, 0755);
            *s = '/';
        }
    }
    mkdir(p, 0755);
}

/* The backend's path for a corpus file id; a first use removes what an earlier run left. */
static void file_path(replay *rp, int side, const char *file, char *out, size_t cap)
{
    if (strcmp(file, ":memory:") == 0 || strcmp(file, "temp") == 0) {
        snprintf(out, cap, "%s", strcmp(file, "temp") == 0 ? "" : ":memory:");
        return;
    }
    snprintf(out, cap, "%s/%s.db", rp->dir[side], file);
}

static void clean_file(const char *p)
{
    static const char *const sfx[] = {"", "-wal", "-shm", "-journal"};
    char q[1100];
    for (size_t i = 0; i < 4; i++) {
        snprintf(q, sizeof q, "%s%s", p, sfx[i]);
        if (unlink(q) != 0 && errno != ENOENT)
            fprintf(stderr, "idb_difftest: cannot remove %s\n", q);
    }
}

static void dump_cmp(replay *rp, rconn *c)
{
    char *da = NULL, *db = NULL;
    size_t la = 0, lb = 0;

    if (!c->c[0] || !c->c[1])
        return;
    rp->st->dumps++;
    rp->be[0]->dump(c->c[0], &da, &la);
    rp->be[1]->dump(c->c[1], &db, &lb);
    if (la != lb || (la && memcmp(da, db, la) != 0)) {
        size_t i = 0, line = 0;
        while (i < la && i < lb && da[i] == db[i])
            i++;
        size_t s = i;
        while (s > 0 && da[s - 1] != '\n')
            s--;
        for (size_t k = 0; k < s; k++)
            line += da[k] == '\n';
        const char *ea = memchr(da + s, '\n', la - s), *eb = memchr(db + s, '\n', lb - s);
        int na = (int)((ea ? ea : da + la) - (da + s)), nb = (int)((eb ? eb : db + lb) - (db + s));
        MISMATCH(rp, "dump differs at line %zu: a=\"%.*s\" b=\"%.*s\"", line + 1, na > 200 ? 200 : na,
                 da + s, nb > 200 ? 200 : nb, db + s);
    }
    c->dirty = 0;
    free(da);
    free(db);
}

/* After a statement or exec finished: changes()/last_insert_rowid() for a write, and a dump
 * when the connection is back in autocommit after writing. */
static void after_finish(replay *rp, rconn *c, int write)
{
    if (!c || !c->c[0] || !c->c[1])
        return;
    if (write) {
        c->dirty = 1;
        int64_t ca = rp->be[0]->changes(c->c[0]), cb = rp->be[1]->changes(c->c[1]);
        if (ca != cb)
            MISMATCH(rp, "changes() %lld vs %lld", (long long)ca, (long long)cb);
        int64_t la = rp->be[0]->last_rowid(c->c[0]), lb = rp->be[1]->last_rowid(c->c[1]);
        if (la != lb)
            MISMATCH(rp, "last_insert_rowid() %lld vs %lld", (long long)la, (long long)lb);
    }
    int aa = rp->be[0]->autocommit(c->c[0]), ab = rp->be[1]->autocommit(c->c[1]);
    if (aa != ab)
        MISMATCH(rp, "autocommit %d vs %d", aa, ab);
    else if (aa && c->dirty && rp->o->dump == DIFF_DUMP_TXN)
        dump_cmp(rp, c);
}

static void finish_exec(replay *rp, rstmt *s)
{
    const char *names[256];
    dbuf why = {0};

    if (!s->active)
        return;
    s->active = 0;
    rp->st->executions++;
    if (!s->s[0] || !s->s[1])
        goto out;
    int ncol = rp->be[0]->col_count(s->s[0]);
    for (int i = 0; i < ncol && i < 256; i++)
        names[i] = rp->be[0]->col_name(s->s[0], i);
    diff_cmp_opts o = {.sql = s->sql ? s->sql : "", .colnames = names, .complete = s->done,
                       .max_ulps = diff_sql_mentions(s->sql, "bm25(") ? 4 : 0,
                       .types_only = diff_sql_mentions(s->sql, "random")};
    int v = diff_rows_compare(&s->rows[0], &s->rows[1], &o, &why);
    if (v == DIFF_MISMATCH) {
        MISMATCH(rp, "%s [%s]", why.p, s->sql);
    } else if (v == DIFF_ORDERDEP) {
        rp->st->orderdep++;
        if (!diff_map_get(&rp->orderdep, s->sql)) {
            diff_map_put(&rp->orderdep, s->sql, rp);
            say(rp, "order-dependent", "%s [%s]", why.p, s->sql);
            if (rp->o->orderdep_log)
                fprintf(rp->o->orderdep_log, "%s\t%s\t%s\n", rp->path, s->site, s->sql);
        }
    }
out:
    dbuf_free(&why);
    diff_rows_free(&s->rows[0]);
    diff_rows_free(&s->rows[1]);
}

static rconn *conn_of(replay *rp, int field)
{
    size_t n;
    char *id = diff_corpus_field(&rp->cp, field, &n);
    rconn *c = id ? diff_map_get(&rp->conns, id) : NULL;
    if (!c)
        MISMATCH(rp, "unknown connection %s", id ? id : "?");
    return c;
}

static rstmt *stmt_of(replay *rp, int field)
{
    size_t n;
    char *id = diff_corpus_field(&rp->cp, field, &n);
    rstmt *s = id ? diff_map_get(&rp->stmts, id) : NULL;
    if (!s)
        MISMATCH(rp, "unknown statement %s", id ? id : "?");
    return s;
}

/* ---- events ---------------------------------------------------------------------------- */

static void replay_meta(replay *rp)
{
    size_t n;
    if (strcmp(rp->cp.f[0], "sqlrec") == 0) {
        if (diff_corpus_int(&rp->cp, 1, 0) != 1)
            fprintf(stderr, "%s: corpus format %s, this runner reads 1\n", rp->path,
                    rp->cp.nf > 1 ? rp->cp.f[1] : "?");
        return;
    }
    char *k = diff_corpus_field(&rp->cp, 1, &n);
    char *v = diff_corpus_field(&rp->cp, 2, &n);
    if (!k || !v)
        return;
    if (strcmp(k, "now") == 0)
        rp->env.now_ms = strtoll(v, NULL, 10);
    else if (strcmp(k, "platform") == 0)
        rp->env.platform_darwin = strcmp(v, "darwin") == 0;
}

/* Run a seed (the content a database already had when the recording first opened it). */
static void apply_seed(replay *rp, const char *file, const char *sql)
{
    for (int i = 0; i < 2; i++) {
        char p[1100];
        diff_conn *c = NULL;
        file_path(rp, i, file, p, sizeof p);
        if (rp->be[i]->open(rp->be[i], p, 6, &c) == DRC_OK && rp->be[i]->exec(c, sql) != DRC_OK)
            MISMATCH(rp, "seed of %s fails on %s: %s", file, rp->be[i]->name, rp->be[i]->errmsg(c));
        if (c)
            rp->be[i]->close(c, 0);
    }
}

static void ev_open(replay *rp)
{
    size_t n;
    char *id = diff_corpus_field(&rp->cp, 1, &n);
    char *file = diff_corpus_field(&rp->cp, 2, &n);
    int flags = (int)diff_corpus_int(&rp->cp, 3, 6) & (0x7 | 0x8000 | 0x10000);
    rconn *c = calloc(1, sizeof *c);
    int rc[2] = {0, 0};

    if (!id || !file || !c) {
        MISMATCH(rp, "malformed open");
        free(c);
        return;
    }
    rfile *f = diff_map_get(&rp->files, file);
    int first = !f;
    if (!f) {
        f = calloc(1, sizeof *f);
        if (!f)
            exit(2);
        diff_map_put(&rp->files, file, f);
    }
    char *seed = diff_map_get(&rp->seeds, file);
    size_t nn;
    const char *mark = diff_corpus_field(&rp->cp, 5, &nn);
    int fresh = mark && strcmp(mark, "new") == 0; /* the recording found the file absent or empty */
    if (f->open == 0 && (first || seed || fresh)) {
        /* a first use, a seed, or a file the recording found gone: the file starts from nothing
         * (then the seed's content) */
        for (int i = 0; i < 2; i++) {
            char p[1100];
            file_path(rp, i, file, p, sizeof p);
            if (p[0] && strcmp(p, ":memory:") != 0)
                clean_file(p);
        }
        if (seed)
            apply_seed(rp, file, seed);
        free(seed);
        diff_map_put(&rp->seeds, file, NULL);
    }
    f->open++;
    c->file = f;
    for (int i = 0; i < 2; i++) {
        char p[1100];
        file_path(rp, i, file, p, sizeof p);
        rc[i] = rp->be[i]->open(rp->be[i], p, flags, &c->c[i]);
    }
    cmp_rc(rp, "open", rc[0], rc[1], NULL);
    fid_rc(rp, 4, rc[0], "open");
    diff_map_put(&rp->conns, id, c);
}

static void close_conn(replay *rp, rconn *c, int v2, int *rc)
{
    if (rp->o->dump != DIFF_DUMP_NONE && (c->dirty || rp->o->dump == DIFF_DUMP_END))
        dump_cmp(rp, c);
    for (int i = 0; i < 2; i++) {
        rc[i] = c->c[i] ? rp->be[i]->close(c->c[i], v2) : 0;
        if (rc[i] == DRC_OK)
            c->c[i] = NULL;
    }
    if (c->file && !c->c[0] && !c->c[1]) {
        c->file->open--;
        c->file = NULL;
    }
}

static void ev_close(replay *rp)
{
    size_t n;
    rconn *c = conn_of(rp, 1);
    int rc[2];

    if (!c)
        return;
    size_t vn;
    const char *v = diff_corpus_field(&rp->cp, 3, &vn);
    close_conn(rp, c, v && strcmp(v, "v2") == 0, rc);
    cmp_rc(rp, "close", rc[0], rc[1], c);
    fid_rc(rp, 2, rc[0], "close");
    if (c->c[0] || c->c[1])
        return; /* a close that failed (BUSY) leaves the connection open, as in SQLite */
    diff_map_put(&rp->conns, diff_corpus_field(&rp->cp, 1, &n), NULL);
    if (rp->nclosed == rp->capclosed) {
        rp->capclosed = rp->capclosed ? rp->capclosed * 2 : 64;
        rp->closed = realloc(rp->closed, rp->capclosed * sizeof *rp->closed);
        if (!rp->closed)
            exit(2);
    }
    rp->closed[rp->nclosed++] = c;
}

static void ev_prep(replay *rp)
{
    size_t n, sn;
    rconn *c = conn_of(rp, 1);
    char *id = diff_corpus_field(&rp->cp, 2, &n);
    char *sql = diff_corpus_field(&rp->cp, 5, &sn);
    int rc[2] = {0, 0};
    size_t used[2] = {0, 0};

    if (!c || !id || !sql) {
        MISMATCH(rp, "malformed prep");
        return;
    }
    rstmt *s = calloc(1, sizeof *s);
    if (!s)
        exit(2);
    s->conn = c;
    s->sql = strdup(sql);
    {
        size_t ln;
        char *site = diff_corpus_field(&rp->cp, 3, &ln);
        s->site = strdup(site ? site : "-");
    }
    for (int i = 0; i < 2; i++)
        rc[i] = c->c[i] ? rp->be[i]->prepare(c->c[i], sql, sn, &s->s[i], &used[i]) : DRC_MISUSE;
    cmp_rc(rp, "prepare", rc[0], rc[1], c);
    if (used[0] != used[1])
        MISMATCH(rp, "prepare consumed %zu vs %zu bytes", used[0], used[1]);
    if (!s->s[0] != !s->s[1])
        MISMATCH(rp, "prepare made a statement on one side only [%s]", sql);
    fid_rc(rp, 4, rc[0], "prepare");
    diff_map_put(&rp->stmts, id, s);
}

static void ev_bind(replay *rp)
{
    size_t n;
    rstmt *s = stmt_of(rp, 1);
    char *f = diff_corpus_field(&rp->cp, 3, &n);
    char *owned = NULL;
    diff_value v;
    int idx = (int)diff_corpus_int(&rp->cp, 2, 0), rc[2] = {0, 0};

    if (!s)
        return;
    if (!f || diff_value_parse(f, n, &v, &owned) != 0) {
        MISMATCH(rp, "malformed bind value");
        return;
    }
    finish_exec(rp, s);
    for (int i = 0; i < 2; i++)
        rc[i] = s->s[i] ? rp->be[i]->bind(s->s[i], idx, &v) : DRC_MISUSE;
    cmp_rc(rp, "bind", rc[0], rc[1], s->conn);
    fid_rc(rp, 4, rc[0], "bind");
    free(owned);
}

static void ev_pidx(replay *rp)
{
    size_t n;
    rstmt *s = stmt_of(rp, 1);
    char *name = diff_corpus_field(&rp->cp, 2, &n);
    int r[2] = {0, 0};

    if (!s || !name)
        return;
    for (int i = 0; i < 2; i++)
        r[i] = s->s[i] ? rp->be[i]->bind_index(s->s[i], name) : -1;
    if (r[0] != r[1])
        MISMATCH(rp, "bind_parameter_index(%s) %d vs %d", name, r[0], r[1]);
    fid_rc(rp, 3, r[0], "bind_parameter_index");
}

/* The recorded row (fields 3..) against a's current row, for the fidelity count. */
static void fid_row(replay *rp, rstmt *s)
{
    int ncol = rp->cp.nf - 3;

    if (ncol <= 0 || !s->s[0])
        return;
    if (ncol != rp->be[0]->col_count(s->s[0])) {
        DRIFT(rp, "row has %d columns, recorded %d", rp->be[0]->col_count(s->s[0]), ncol);
        return;
    }
    for (int c = 0; c < ncol; c++) {
        size_t n;
        char *f = diff_corpus_field(&rp->cp, 3 + c, &n), *owned = NULL;
        diff_value rec, got;
        if (!f || diff_value_parse(f, n, &rec, &owned) != 0) {
            DRIFT(rp, "malformed recorded value in column %d", c + 1);
            return;
        }
        rp->be[0]->col(s->s[0], c, &got);
        int same = diff_value_eq(&rec, &got, 0);
        free(owned);
        if (!same) {
            DRIFT(rp, "column %d differs from the recording [%s]", c + 1, s->sql);
            return;
        }
    }
}

static void ev_step(replay *rp)
{
    rstmt *s = stmt_of(rp, 1);
    int rc[2] = {DRC_MISUSE, DRC_MISUSE};

    if (!s)
        return;
    if (!s->active || s->done) {
        finish_exec(rp, s);
        s->active = 1;
        s->done = 0;
    }
    for (int i = 0; i < 2; i++) {
        if (!s->s[i])
            continue;
        rc[i] = rp->be[i]->step(s->s[i]);
        if (rc[i] == DRC_ROW)
            diff_rows_add(&s->rows[i], rp->be[i], s->s[i]);
    }
    cmp_rc(rp, "step", rc[0], rc[1], s->conn);
    fid_rc(rp, 2, rc[0], "step");
    if (rc[0] == DRC_ROW)
        fid_row(rp, s);
    if (rc[0] != DRC_ROW || rc[1] != DRC_ROW) {
        s->done = 1;
        int write = s->s[0] && !rp->be[0]->readonly(s->s[0]);
        finish_exec(rp, s);
        after_finish(rp, s->conn, write && rc[0] == DRC_DONE);
    }
}

static void ev_simple(replay *rp, const char *what)
{
    size_t n;
    char *id = diff_corpus_field(&rp->cp, 1, &n);
    rstmt *s = stmt_of(rp, 1);
    int rc[2] = {0, 0};

    if (!s)
        return;
    int fin = strcmp(what, "final") == 0;
    if (fin || strcmp(what, "reset") == 0)
        finish_exec(rp, s);
    for (int i = 0; i < 2; i++) {
        if (!s->s[i])
            continue;
        if (fin)
            rc[i] = rp->be[i]->finalize(s->s[i]);
        else if (strcmp(what, "reset") == 0)
            rc[i] = rp->be[i]->reset(s->s[i]);
        else
            rc[i] = rp->be[i]->clear(s->s[i]);
    }
    cmp_rc(rp, what, rc[0], rc[1], s->conn);
    fid_rc(rp, 2, rc[0], what);
    if (fin) {
        free(s->sql);
        free(s->site);
        free(s);
        diff_map_put(&rp->stmts, id, NULL);
    }
}

static void ev_exec(replay *rp)
{
    size_t n;
    rconn *c = conn_of(rp, 1);
    char *sql = diff_corpus_field(&rp->cp, 4, &n);
    int rc[2] = {0, 0};

    if (!c || !sql)
        return;
    for (int i = 0; i < 2; i++)
        rc[i] = c->c[i] ? rp->be[i]->exec(c->c[i], sql) : DRC_MISUSE;
    cmp_rc(rp, "exec", rc[0], rc[1], c);
    fid_rc(rp, 3, rc[0], "exec");
    after_finish(rp, c, 1);
}

/* run <conn> <sql>: every statement of sql prepared, stepped to its end and finalized. */
static void ev_run(replay *rp)
{
    size_t n;
    rconn *c = conn_of(rp, 1);
    char *sql = diff_corpus_field(&rp->cp, 2, &n);

    if (!c || !sql || !c->c[0] || !c->c[1])
        return;
    for (size_t at = 0; at < n;) {
        rstmt s = {.conn = c, .sql = sql + at};
        size_t used[2] = {0, 0};
        int rc[2];
        for (int i = 0; i < 2; i++)
            rc[i] = rp->be[i]->prepare(c->c[i], sql + at, n - at, &s.s[i], &used[i]);
        cmp_rc(rp, "prepare", rc[0], rc[1], c);
        if (used[0] != used[1] || used[0] == 0 || !s.s[0] != !s.s[1]) {
            if (used[0] != used[1] || !s.s[0] != !s.s[1])
                MISMATCH(rp, "run: statements split differently");
            for (int i = 0; i < 2; i++)
                if (s.s[i])
                    rp->be[i]->finalize(s.s[i]);
            return;
        }
        if (s.s[0]) {
            s.active = 1;
            for (long k = 0; k < 1000000; k++) {
                for (int i = 0; i < 2; i++) {
                    rc[i] = rp->be[i]->step(s.s[i]);
                    if (rc[i] == DRC_ROW)
                        diff_rows_add(&s.rows[i], rp->be[i], s.s[i]);
                }
                if (rc[0] != DRC_ROW || rc[1] != DRC_ROW)
                    break;
            }
            cmp_rc(rp, "step", rc[0], rc[1], c);
            char save = sql[at + used[0]];
            sql[at + used[0]] = '\0';
            s.done = 1;
            int write = !rp->be[0]->readonly(s.s[0]);
            finish_exec(rp, &s);
            sql[at + used[0]] = save;
            after_finish(rp, c, write && rc[0] == DRC_DONE);
            for (int i = 0; i < 2; i++)
                rp->be[i]->finalize(s.s[i]);
        }
        at += used[0];
    }
}

static void ev_conn_value(replay *rp, int lastid)
{
    rconn *c = conn_of(rp, 1);
    if (!c || !c->c[0] || !c->c[1])
        return;
    int64_t a = lastid ? rp->be[0]->last_rowid(c->c[0]) : rp->be[0]->changes(c->c[0]);
    int64_t b = lastid ? rp->be[1]->last_rowid(c->c[1]) : rp->be[1]->changes(c->c[1]);
    const char *what = lastid ? "last_insert_rowid()" : "changes()";
    if (a != b)
        MISMATCH(rp, "%s %lld vs %lld", what, (long long)a, (long long)b);
    if (diff_corpus_has(&rp->cp, 2) && diff_corpus_int(&rp->cp, 2, -1) != a)
        DRIFT(rp, "%s %lld, recorded %lld", what, (long long)a, (long long)diff_corpus_int(&rp->cp, 2, -1));
}

static void ev_err(replay *rp)
{
    size_t n;
    rconn *c = conn_of(rp, 1);
    char *msg = diff_corpus_field(&rp->cp, 3, &n);
    if (!c || !c->c[0])
        return;
    int e = rp->be[0]->errcode(c->c[0]);
    if (diff_corpus_has(&rp->cp, 2) && diff_corpus_int(&rp->cp, 2, -1) != e)
        DRIFT(rp, "extended code %d, recorded %lld", e, (long long)diff_corpus_int(&rp->cp, 2, -1));
    const char *m = rp->be[0]->errmsg(c->c[0]);
    if (msg && strcmp(msg, m ? m : "") != 0)
        DRIFT(rp, "error text \"%s\", recorded \"%s\"", m, msg);
}

static void ev_seed(replay *rp)
{
    size_t n;
    char *file = diff_corpus_field(&rp->cp, 1, &n);
    char *sql = diff_corpus_field(&rp->cp, 2, &n);
    if (!file || !sql)
        return;
    rfile *f = diff_map_get(&rp->files, file);
    if (f && f->open > 0)
        return; /* a connection of this replay holds the file: the seed is what it already has */
    free(diff_map_get(&rp->seeds, file));
    diff_map_put(&rp->seeds, file, strdup(sql));
}

static void replay_event(replay *rp)
{
    const char *k = rp->cp.f[0];

    if (strcmp(k, "open") == 0) ev_open(rp);
    else if (strcmp(k, "close") == 0) ev_close(rp);
    else if (strcmp(k, "prep") == 0) ev_prep(rp);
    else if (strcmp(k, "bind") == 0) ev_bind(rp);
    else if (strcmp(k, "pidx") == 0) ev_pidx(rp);
    else if (strcmp(k, "step") == 0) ev_step(rp);
    else if (strcmp(k, "reset") == 0 || strcmp(k, "clear") == 0 || strcmp(k, "final") == 0)
        ev_simple(rp, k);
    else if (strcmp(k, "exec") == 0) ev_exec(rp);
    else if (strcmp(k, "run") == 0) ev_run(rp);
    else if (strcmp(k, "changes") == 0) ev_conn_value(rp, 0);
    else if (strcmp(k, "lastid") == 0) ev_conn_value(rp, 1);
    else if (strcmp(k, "err") == 0) ev_err(rp);
    else if (strcmp(k, "seed") == 0) ev_seed(rp);
    else if (strcmp(k, "note") != 0)
        MISMATCH(rp, "unknown event %s", k);
}

/* End of corpus: finish open statements, then dump and close every connection. */
static void replay_end(replay *rp)
{
    for (size_t i = 0; i < rp->stmts.cap; i++) {
        rstmt *s = rp->stmts.val[i];
        if (!rp->stmts.key[i] || !s)
            continue;
        finish_exec(rp, s);
        for (int k = 0; k < 2; k++)
            if (s->s[k])
                rp->be[k]->finalize(s->s[k]);
        free(s->sql);
        free(s->site);
        free(s);
        rp->stmts.val[i] = NULL;
    }
    for (size_t i = 0; i < rp->conns.cap; i++) {
        rconn *c = rp->conns.val[i];
        int rc[2];
        if (!rp->conns.key[i] || !c)
            continue;
        close_conn(rp, c, 1, rc);
        free(c);
        rp->conns.val[i] = NULL;
    }
}

static int start_backends(replay *rp)
{
    const char *base = strrchr(rp->path, '/');
    base = base ? base + 1 : rp->path;
    if (rp->o->pin_clock == 0)
        rp->env.now_ms = 0;
    for (int i = 0; i < 2; i++) {
        snprintf(rp->dir[i], sizeof rp->dir[i], "%s/%s/%s", rp->o->work, base, i ? "b" : "a");
        mkdirs(rp->dir[i]);
        rp->env.work = rp->dir[i]; /* where a backend may keep its own files */
        rp->be[i] = diff_backend_new(i ? rp->o->b : rp->o->a, &rp->env);
        if (!rp->be[i])
            return -1;
    }
    return 0;
}

int diff_replay_file(const char *path, const diff_opts *o, diff_stats *st, FILE *report)
{
    replay rp = {.o = o, .st = st, .rep = report, .path = path};
    int rc = 0;

    memset(st, 0, sizeof *st);
    if (diff_corpus_open(&rp.cp, path) != 0) {
        fprintf(stderr, "idb_difftest: cannot read %s\n", path);
        return -1;
    }
    while (diff_corpus_next(&rp.cp)) {
        if (strcmp(rp.cp.f[0], "meta") == 0 || strcmp(rp.cp.f[0], "sqlrec") == 0) {
            replay_meta(&rp);
            continue;
        }
        if (!rp.be[0] && start_backends(&rp) != 0) {
            rc = -1;
            break;
        }
        st->events++;
        replay_event(&rp);
    }
    if (rp.be[0] && rp.be[1])
        replay_end(&rp);
    for (int i = 0; i < 2; i++)
        if (rp.be[i])
            rp.be[i]->destroy(rp.be[i]);
    for (size_t i = 0; i < rp.nclosed; i++)
        free(rp.closed[i]);
    free(rp.closed);
    diff_map_free(&rp.conns);
    diff_map_free(&rp.stmts);
    for (size_t i = 0; i < rp.seeds.cap; i++)
        if (rp.seeds.key[i])
            free(rp.seeds.val[i]);
    diff_map_free(&rp.seeds);
    for (size_t i = 0; i < rp.files.cap; i++)
        if (rp.files.key[i])
            free(rp.files.val[i]);
    diff_map_free(&rp.files);
    diff_map_free(&rp.orderdep);
    diff_corpus_close(&rp.cp);
    return rc;
}
