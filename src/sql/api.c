/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file api.c
 * @brief Implementation of idb_sql.h's connections, statements, bindings, results, errors and
 *        trace over stmt.h (spec v2 §23.7-§23.8). exec, complete, memory, printf and the library
 *        calls are in api_util.c.
 *
 * @status Complete for Phase 18.
 * @issues None
 * @todo None
 *
 * SQLite rules kept (each checked against the 3.54.0 oracle by tests/compat/compat_calls.c):
 * - Error state: every call that SQLite lets change db->errCode changes ecode the same way: a
 *   prepare, a bind (OK or its error), a step (ROW 100, DONE 101 or the error), a reset or
 *   finalize of a statement that ran (the run's result), a column read with no row or out of
 *   range (RANGE), close while busy (BUSY), exec.
 * - Run state: READY after prepare and reset; a step makes it RUN, DONE or an error HALT; a bind
 *   is MISUSE unless READY; a step on a HALT statement resets it first (auto-reset).
 * - Codes are primary (code & 0xff) unless extended result codes are on.
 * - trace_v2: STMT at a run's first step, ROW before each row is returned, PROFILE when a step
 *   ends the run or a reset / finalize cuts it short, CLOSE at close (before the busy check).
 */
#include "sql/api_int.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "idb_internal.h"
#include "sql/value.h"

/* ---- locking and errors ---- */

void idb_sql_api_lock(idb_sql *db)
{
    if (db->has_mutex)
        pthread_mutex_lock(&db->mu);
}

void idb_sql_api_unlock(idb_sql *db)
{
    if (db->has_mutex)
        pthread_mutex_unlock(&db->mu);
}

void idb_sql_api_error(idb_sql *db, int code, const char *msg)
{
    db->ecode = code;
    if (msg)
        snprintf(db->emsg, sizeof db->emsg, "%s", msg);
    else
        db->emsg[0] = 0;
}

int idb_sql_api_mask(const idb_sql *db, int code)
{
    return db->extended ? code : code & 0xff;
}

/* The internal connection's last error as a full code and message. */
static int conn_error(idb_sql *db, int rc)
{
    int full = idb_sql_conn_errcode(db->c);

    if (!full || (full & 0xff) != rc)
        full = rc;
    idb_sql_api_error(db, full, idb_sql_conn_errmsg(db->c));
    return full;
}

static char *copy_n(const char *z, size_t n)
{
    char *d = malloc(n + 1);

    if (d) {
        memcpy(d, z, n);
        d[n] = 0;
    }
    return d;
}

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ---- connections ---- */

/* "x.db" -> "x.idb"; "x.idb" as is; anything else + ".idb". */
static char *store_dir(const char *name)
{
    size_t n = strlen(name);
    char *d;

    if (n >= 4 && strcmp(name + n - 4, ".idb") == 0)
        return copy_n(name, n);
    if (n >= 3 && strcmp(name + n - 3, ".db") == 0)
        n -= 3;
    d = malloc(n + 5);
    if (d) {
        memcpy(d, name, n);
        memcpy(d + n, ".idb", 5);
    }
    return d;
}

static char *absolute(const char *name)
{
    char cwd[4096];
    size_t a, b;
    char *d;

    if (name[0] == '/' || !getcwd(cwd, sizeof cwd))
        return copy_n(name, strlen(name));
    a = strlen(cwd);
    b = strlen(name);
    d = malloc(a + b + 2);
    if (d) {
        memcpy(d, cwd, a);
        d[a] = '/';
        memcpy(d + a + 1, name, b + 1);
    }
    return d;
}

static int open_fail(idb_sql *db, int code, const char *msg)
{
    idb_sql_api_error(db, code, msg);
    return code;
}

int idb_sql_open_v2(const char *filename, idb_sql **out, int flags, const char *vfs)
{
    idb_opts o = {0};
    char err[256] = "";
    idb_sql *db;
    char *dir;
    int rc;

    if (!out)
        return IDB_SQL_MISUSE;
    *out = NULL;
    db = calloc(1, sizeof *db);
    if (!db)
        return IDB_SQL_NOMEM;
    db->flags = flags;
    db->extended = (flags & IDB_SQL_OPEN_EXRESCODE) != 0;
    if (!(flags & IDB_SQL_OPEN_NOMUTEX)) {
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        db->has_mutex = pthread_mutex_init(&db->mu, &a) == 0;
        pthread_mutexattr_destroy(&a);
    }
    *out = db;
    if (((1 << (flags & 7)) & 0x46) == 0) /* READONLY, READWRITE or READWRITE|CREATE */
        return open_fail(db, IDB_SQL_MISUSE, NULL);
    if (vfs) {
        snprintf(err, sizeof err, "no such vfs: %s", vfs);
        return open_fail(db, IDB_SQL_ERROR, err);
    }
    if (!filename || !filename[0] || strcmp(filename, ":memory:") == 0 ||
        (flags & IDB_SQL_OPEN_MEMORY))
        return open_fail(db, IDB_SQL_CANTOPEN, "unsupported: in-memory and temporary databases");
    if ((flags & IDB_SQL_OPEN_URI) && strncmp(filename, "file:", 5) == 0)
        return open_fail(db, IDB_SQL_CANTOPEN, "unsupported: URI filenames");
    db->filename = absolute(filename);
    dir = store_dir(filename);
    if (!db->filename || !dir) {
        free(dir);
        return open_fail(db, IDB_SQL_NOMEM, NULL);
    }
    o.flags = ((flags & IDB_SQL_OPEN_READONLY) ? IDB_OPEN_READONLY : 0) |
              ((flags & IDB_SQL_OPEN_CREATE) ? IDB_OPEN_CREATE : 0);
    o.lock_timeout_ms = -1; /* SQLite's default busy timeout: none */
    rc = idb_open(dir, &o, &db->store, err, sizeof err);
    free(dir);
    if (rc) {
        db->store = NULL;
        if (rc == IDB_ENOMEM)
            return open_fail(db, IDB_SQL_NOMEM, NULL);
        if (rc == IDB_ECORRUPT)
            return open_fail(db, IDB_SQL_CORRUPT, NULL);
        return open_fail(db, IDB_SQL_CANTOPEN, NULL);
    }
    if (idb_sql_conn_open(db->store, &db->c) != IDB_SQL_OK)
        return open_fail(db, IDB_SQL_NOMEM, NULL);
    idb_sql_api_error(db, IDB_SQL_OK, NULL);
    return IDB_SQL_OK;
}

int idb_sql_open(const char *filename, idb_sql **db)
{
    return idb_sql_open_v2(filename, db, IDB_SQL_OPEN_READWRITE | IDB_SQL_OPEN_CREATE, NULL);
}

int idb_sql_close(idb_sql *db)
{
    if (!db)
        return IDB_SQL_OK;
    idb_sql_api_lock(db);
    if ((db->tmask & IDB_SQL_TRACE_CLOSE) && db->tcb)
        db->tcb(IDB_SQL_TRACE_CLOSE, db->tctx, db, NULL);
    if (db->nstmt) {
        idb_sql_api_error(db, IDB_SQL_BUSY,
                          "unable to close due to unfinalized statements or unfinished backups");
        idb_sql_api_unlock(db);
        return IDB_SQL_BUSY;
    }
    idb_sql_api_unlock(db);
    idb_sql_conn_close(db->c);
    idb_close(db->store);
    if (db->has_mutex)
        pthread_mutex_destroy(&db->mu);
    free(db->filename);
    free(db);
    return IDB_SQL_OK;
}

int idb_sql_busy_timeout(idb_sql *db, int ms)
{
    if (!db)
        return IDB_SQL_MISUSE;
    idb_sql_api_lock(db);
    if (db->store)
        db->store->lock_timeout_ms = ms > 0 ? ms : -1;
    idb_sql_api_unlock(db);
    return IDB_SQL_OK;
}

int idb_sql_extended_result_codes(idb_sql *db, int onoff)
{
    if (!db)
        return IDB_SQL_MISUSE;
    idb_sql_api_lock(db);
    db->extended = onoff != 0;
    idb_sql_api_unlock(db);
    return IDB_SQL_OK;
}

const char *idb_sql_db_filename(idb_sql *db, const char *dbname)
{
    if (!db || (dbname && strcmp(dbname, "main") != 0))
        return NULL;
    return db->filename;
}

int idb_sql_get_autocommit(idb_sql *db)
{
    int r;

    if (!db || !db->c)
        return 1;
    idb_sql_api_lock(db);
    r = idb_sql_conn_autocommit(db->c);
    idb_sql_api_unlock(db);
    return r;
}

int idb_sql_trace_v2(idb_sql *db, unsigned mask, int (*cb)(unsigned, void *, void *, void *),
                     void *ctx)
{
    if (!db)
        return IDB_SQL_MISUSE;
    idb_sql_api_lock(db);
    if (!mask || !cb) {
        mask = 0;
        cb = NULL;
    }
    db->tmask = mask;
    db->tcb = cb;
    db->tctx = ctx;
    idb_sql_api_unlock(db);
    return IDB_SQL_OK;
}

/* ---- errors ---- */

const char *idb_sql_errmsg(idb_sql *db)
{
    const char *m;

    if (!db)
        return idb_sql_errstr(IDB_SQL_NOMEM);
    idb_sql_api_lock(db);
    m = db->emsg[0] ? db->emsg : idb_sql_errstr(db->ecode);
    idb_sql_api_unlock(db);
    return m;
}

int idb_sql_errcode(idb_sql *db)
{
    return db ? idb_sql_api_mask(db, db->ecode) : IDB_SQL_NOMEM;
}

int idb_sql_extended_errcode(idb_sql *db)
{
    return db ? db->ecode : IDB_SQL_NOMEM;
}

/* ---- statements ---- */

static void release_dels(idb_sql_statement *s);

int idb_sql_prepare_v2(idb_sql *db, const char *sql, int nbyte, idb_sql_statement **out,
                       const char **tail)
{
    idb_sql_prep *p = NULL;
    idb_sql_statement *s;
    size_t used = 0, len;
    int rc;

    if (!out)
        return IDB_SQL_MISUSE;
    *out = NULL;
    if (!db || !db->c || !sql)
        return IDB_SQL_MISUSE;
    idb_sql_api_lock(db);
    len = nbyte < 0 ? strlen(sql) : strnlen(sql, (size_t)nbyte);
    rc = idb_sql_prepare(db->c, sql, (long long)len, &p, &used);
    if (tail)
        *tail = sql + used;
    if (rc) {
        rc = idb_sql_api_mask(db, conn_error(db, rc));
        idb_sql_api_unlock(db);
        return rc;
    }
    if (!p) {
        idb_sql_api_error(db, IDB_SQL_OK, NULL);
        idb_sql_api_unlock(db);
        return IDB_SQL_OK;
    }
    s = calloc(1, sizeof *s);
    if (!s || !(s->sql = copy_n(sql, used))) {
        free(s);
        idb_sql_prep_finalize(p);
        idb_sql_api_error(db, IDB_SQL_NOMEM, NULL);
        idb_sql_api_unlock(db);
        return IDB_SQL_NOMEM;
    }
    s->db = db;
    s->p = p;
    db->nstmt++;
    idb_sql_api_error(db, IDB_SQL_OK, NULL);
    *out = s;
    idb_sql_api_unlock(db);
    return IDB_SQL_OK;
}

static void profile(idb_sql_statement *s)
{
    idb_sql *db = s->db;

    if (s->t0 && (db->tmask & IDB_SQL_TRACE_PROFILE) && db->tcb) {
        idb_sql_int64 ns = now_ns() - s->t0;
        db->tcb(IDB_SQL_TRACE_PROFILE, db->tctx, s, &ns);
    }
    s->t0 = 0;
}

/* End a run (reset, finalize, auto-reset): the run's result becomes the connection's error
 * state. A statement that never ran leaves the state alone. Returns the run's full code. */
static int end_run(idb_sql_statement *s)
{
    int rc = s->rc;

    if (s->state == API_READY)
        return IDB_SQL_OK;
    profile(s);
    idb_sql_api_error(s->db, rc, rc ? s->emsg : NULL);
    free(s->emsg);
    s->emsg = NULL;
    s->rc = 0;
    s->state = API_READY;
    return rc;
}

int idb_sql_step(idb_sql_statement *s)
{
    idb_sql *db;
    int rc;

    if (!s)
        return IDB_SQL_MISUSE;
    db = s->db;
    idb_sql_api_lock(db);
    if (s->state == API_HALT) {
        end_run(s);
        idb_sql_prep_reset(s->p);
    }
    if (s->state == API_READY) {
        s->t0 = (db->tmask & IDB_SQL_TRACE_PROFILE) ? now_ns() : 0;
        if ((db->tmask & IDB_SQL_TRACE_STMT) && db->tcb)
            db->tcb(IDB_SQL_TRACE_STMT, db->tctx, s, s->sql);
    }
    s->state = API_RUN;
    if (s->nas_text)
        memset(s->as_text, 0, (size_t)s->nas_text);
    rc = idb_sql_prep_step(s->p);
    if (rc == IDB_SQL_ROW) {
        if ((db->tmask & IDB_SQL_TRACE_ROW) && db->tcb)
            db->tcb(IDB_SQL_TRACE_ROW, db->tctx, s, NULL);
        idb_sql_api_error(db, IDB_SQL_ROW, NULL);
        idb_sql_api_unlock(db);
        return IDB_SQL_ROW;
    }
    s->state = API_HALT;
    if (rc == IDB_SQL_DONE) {
        s->rc = 0;
        idb_sql_api_error(db, IDB_SQL_DONE, NULL);
    } else {
        rc = conn_error(db, rc);
        s->rc = rc;
        free(s->emsg);
        s->emsg = copy_n(db->emsg, strlen(db->emsg));
    }
    profile(s);
    idb_sql_api_unlock(db);
    return idb_sql_api_mask(db, rc);
}

int idb_sql_reset(idb_sql_statement *s)
{
    int rc;

    if (!s)
        return IDB_SQL_OK;
    idb_sql_api_lock(s->db);
    rc = end_run(s);
    idb_sql_prep_reset(s->p);
    idb_sql_api_unlock(s->db);
    return idb_sql_api_mask(s->db, rc);
}

int idb_sql_clear_bindings(idb_sql_statement *s)
{
    if (!s)
        return IDB_SQL_MISUSE;
    idb_sql_api_lock(s->db);
    idb_sql_prep_clear_bindings(s->p);
    release_dels(s);
    idb_sql_api_unlock(s->db);
    return IDB_SQL_OK;
}

int idb_sql_finalize(idb_sql_statement *s)
{
    idb_sql *db;
    int rc;

    if (!s)
        return IDB_SQL_OK;
    db = s->db;
    idb_sql_api_lock(db);
    rc = end_run(s);
    release_dels(s);
    free(s->dels);
    free(s->as_text);
    idb_sql_prep_finalize(s->p);
    free(s->sql);
    free(s);
    db->nstmt--;
    idb_sql_api_unlock(db);
    return idb_sql_api_mask(db, rc);
}

const char *idb_sql_sql(idb_sql_statement *s)
{
    return s ? s->sql : NULL;
}

int idb_sql_stmt_readonly(idb_sql_statement *s)
{
    return s ? idb_sql_readonly(s->p) : 1;
}

idb_sql *idb_sql_db_handle(idb_sql_statement *s)
{
    return s ? s->db : NULL;
}

size_t idb_sql_explain(idb_sql_statement *s, char *buf, size_t cap)
{
    size_t n;

    if (!s) {
        if (cap)
            buf[0] = 0;
        return 0;
    }
    idb_sql_api_lock(s->db);
    n = idb_sql_prep_explain(s->p, buf, cap);
    idb_sql_api_unlock(s->db);
    return n;
}

/* ---- bindings ---- */

/* The destructor SQLite would call when parameter i's value is released (rebind, clear_bindings,
 * finalize): the bytes were copied at bind time, so the call only has to happen when SQLite's
 * would. */
static void release_del(idb_sql_statement *s, int i)
{
    struct api_del *d;

    if (!s->dels || i < 1 || i > idb_sql_bind_count(s->p))
        return;
    d = &s->dels[i - 1];
    if (d->del) {
        void (*del)(void *) = d->del;
        d->del = NULL;
        del(d->p);
    }
}

static void release_dels(idb_sql_statement *s)
{
    for (int i = 1; s->dels && i <= idb_sql_bind_count(s->p); i++)
        release_del(s, i);
}

/* Bind v to parameter i; del (a destructor for z, or STATIC / TRANSIENT) is kept for later on
 * success and called now on failure, as SQLite does. */
static int bind_value(idb_sql_statement *s, int i, const idb_sql_value *v, const void *z,
                      void (*del)(void *))
{
    int custom = z && del != IDB_SQL_STATIC && del != IDB_SQL_TRANSIENT;
    idb_sql *db;
    int rc;

    if (!s) {
        if (custom)
            del((void *)(uintptr_t)z);
        return IDB_SQL_MISUSE;
    }
    db = s->db;
    idb_sql_api_lock(db);
    if (s->state != API_READY) {
        rc = IDB_SQL_MISUSE;
    } else {
        rc = idb_sql_bind(s->p, i, v);
        if (rc == IDB_SQL_OK)
            release_del(s, i);
        if (rc == IDB_SQL_OK && custom && !s->dels)
            s->dels = calloc((size_t)idb_sql_bind_count(s->p), sizeof *s->dels);
        if (rc == IDB_SQL_OK && custom && s->dels) {
            s->dels[i - 1].del = del;
            s->dels[i - 1].p = (void *)(uintptr_t)z;
            custom = 0;
        }
    }
    idb_sql_api_error(db, rc, NULL);
    idb_sql_api_unlock(db);
    if (custom)
        del((void *)(uintptr_t)z);
    return rc;
}

static int bind_bytes(idb_sql_statement *s, int i, int type, const void *z, int n, void (*del)(void *))
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    if (z)
        idb_sql_value_set_static(&v, type, z, n);
    return bind_value(s, i, &v, z, del);
}

int idb_sql_bind_text(idb_sql_statement *s, int i, const char *z, int n, void (*del)(void *))
{
    if (z && n < 0) {
        size_t len = strlen(z);
        n = len > IDB_SQL_MAX_LENGTH ? IDB_SQL_MAX_LENGTH + 1 : (int)len;
    }
    return bind_bytes(s, i, IDB_SQL_TEXT, z, n, del);
}

int idb_sql_bind_blob(idb_sql_statement *s, int i, const void *z, int n, void (*del)(void *))
{
    if (n < 0) /* SQLite (API_ARMOR): MISUSE, the destructor not called, no error state */
        return IDB_SQL_MISUSE;
    return bind_bytes(s, i, IDB_SQL_BLOB, z, n, del);
}

int idb_sql_bind_int64(idb_sql_statement *s, int i, idb_sql_int64 x)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    idb_sql_value_set_int(&v, x);
    return bind_value(s, i, &v, NULL, NULL);
}

int idb_sql_bind_int(idb_sql_statement *s, int i, int x)
{
    return idb_sql_bind_int64(s, i, x);
}

int idb_sql_bind_double(idb_sql_statement *s, int i, double x)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    idb_sql_value_set_real(&v, x);
    return bind_value(s, i, &v, NULL, NULL);
}

int idb_sql_bind_null(idb_sql_statement *s, int i)
{
    idb_sql_value v;

    idb_sql_value_init(&v);
    return bind_value(s, i, &v, NULL, NULL);
}

int idb_sql_bind_parameter_count(idb_sql_statement *s)
{
    return s ? idb_sql_bind_count(s->p) : 0;
}

int idb_sql_bind_parameter_index(idb_sql_statement *s, const char *name)
{
    return s && name ? idb_sql_bind_index(s->p, name) : 0;
}

/* ---- results ---- */

int idb_sql_column_count(idb_sql_statement *s)
{
    return s ? idb_sql_prep_column_count(s->p) : 0;
}

const char *idb_sql_column_name(idb_sql_statement *s, int i)
{
    return s ? idb_sql_prep_column_name(s->p, i) : NULL;
}

/* SQLite's column_text on a BLOB marks the value MEM_Str, so column_type says TEXT until the
 * next row; the engine's value is left alone (the VM may still read its registers). */
static void mark_text(idb_sql_statement *s, int i)
{
    if (i >= s->nas_text) {
        unsigned char *a = realloc(s->as_text, (size_t)i + 1);
        if (!a)
            return;
        memset(a + s->nas_text, 0, (size_t)(i + 1 - s->nas_text));
        s->as_text = a;
        s->nas_text = i + 1;
    }
    s->as_text[i] = 1;
}

/* Column i of the current row, or NULL with RANGE as the error state (SQLite's columnMem). The
 * caller holds the lock. */
static idb_sql_value *col(idb_sql_statement *s, int i)
{
    idb_sql_value *v = idb_sql_column_value(s->p, i);

    if (!v)
        idb_sql_api_error(s->db, IDB_SQL_RANGE, NULL);
    return v;
}

int idb_sql_column_type(idb_sql_statement *s, int i)
{
    idb_sql_value *v;
    int t;

    if (!s)
        return IDB_SQL_NULL;
    idb_sql_api_lock(s->db);
    v = col(s, i);
    t = v ? v->type : IDB_SQL_NULL;
    if (t == IDB_SQL_BLOB && i < s->nas_text && s->as_text[i])
        t = IDB_SQL_TEXT;
    idb_sql_api_unlock(s->db);
    return t;
}

const unsigned char *idb_sql_column_text(idb_sql_statement *s, int i)
{
    const char *z = NULL;
    idb_sql_value *v;
    int rc = 0;

    if (!s)
        return NULL;
    idb_sql_api_lock(s->db);
    v = col(s, i);
    if (v && v->type != IDB_SQL_NULL) {
        z = idb_sql_value_text(v, &rc);
        if (!z && rc)
            idb_sql_api_error(s->db, IDB_SQL_NOMEM, NULL);
        else if (v->type == IDB_SQL_BLOB)
            mark_text(s, i);
    }
    idb_sql_api_unlock(s->db);
    return (const unsigned char *)z;
}

const void *idb_sql_column_blob(idb_sql_statement *s, int i)
{
    const char *z = NULL;
    idb_sql_value *v;
    int rc = 0;

    if (!s)
        return NULL;
    idb_sql_api_lock(s->db);
    v = col(s, i);
    if (v && (v->type == IDB_SQL_TEXT || v->type == IDB_SQL_BLOB)) {
        if (v->zero && idb_sql_value_expand(v))
            idb_sql_api_error(s->db, IDB_SQL_NOMEM, NULL);
        else if (v->n)
            z = v->z;
    } else if (v && v->type != IDB_SQL_NULL) {
        z = idb_sql_value_text(v, &rc);
        if (!z && rc)
            idb_sql_api_error(s->db, IDB_SQL_NOMEM, NULL);
    }
    idb_sql_api_unlock(s->db);
    return z;
}

int idb_sql_column_bytes(idb_sql_statement *s, int i)
{
    idb_sql_value *v;
    int n;

    if (!s)
        return 0;
    idb_sql_api_lock(s->db);
    v = col(s, i);
    n = v ? idb_sql_value_bytes(v) : 0;
    idb_sql_api_unlock(s->db);
    return n;
}

idb_sql_int64 idb_sql_column_int64(idb_sql_statement *s, int i)
{
    idb_sql_value *v;
    idb_sql_int64 x;

    if (!s)
        return 0;
    idb_sql_api_lock(s->db);
    v = col(s, i);
    x = v ? idb_sql_value_int64(v) : 0;
    idb_sql_api_unlock(s->db);
    return x;
}

int idb_sql_column_int(idb_sql_statement *s, int i)
{
    return (int)idb_sql_column_int64(s, i);
}

double idb_sql_column_double(idb_sql_statement *s, int i)
{
    idb_sql_value *v;
    double x;

    if (!s)
        return 0.0;
    idb_sql_api_lock(s->db);
    v = col(s, i);
    x = v ? idb_sql_value_double(v) : 0.0;
    idb_sql_api_unlock(s->db);
    return x;
}

/* ---- connection results ---- */

idb_sql_int64 idb_sql_changes64(idb_sql *db)
{
    return db && db->c ? idb_sql_conn_changes(db->c) : 0;
}

int idb_sql_changes(idb_sql *db)
{
    return (int)idb_sql_changes64(db);
}

idb_sql_int64 idb_sql_total_changes64(idb_sql *db)
{
    return db && db->c ? idb_sql_conn_total_changes(db->c) : 0;
}

int idb_sql_total_changes(idb_sql *db)
{
    return (int)idb_sql_total_changes64(db);
}

idb_sql_int64 idb_sql_last_insert_rowid(idb_sql *db)
{
    return db && db->c ? idb_sql_conn_last_insert_rowid(db->c) : 0;
}
