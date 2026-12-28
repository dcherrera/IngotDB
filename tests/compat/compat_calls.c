/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file compat_calls.c
 * @brief The SQLite call sites the stores make (spec v2 §21.5), written against sqlite3.h names
 *        and built twice: against the SQLite 3.54.0 oracle (-DCOMPAT_ORACLE) and against
 *        idb_sqlite_compat.h + libingotdb. Each build prints a transcript of every call's result
 *        and the connection's error state after it; tests/compat/run_compat.sh requires the two
 *        transcripts to be identical (spec v2 §23.8, §26.3).
 *
 * @status Complete for Phase 18: open / open_v2 flags, exec (callback, abort, errmsg), prepare
 *         (tails, empty text, errors), every bind and column call, conversions, pointer
 *         lifetimes, reset / rebind / auto-reset, changes / rowid, constraint codes (primary and
 *         extended), READONLY, two connections and BUSY, close while busy, trace_v2, mprintf,
 *         complete, errstr, a FULLMUTEX connection shared by threads.
 * @issues None
 * @todo None
 *
 * Usage: compat_calls <work dir>. Only SQL the engine runs is used (single-table statements,
 * CREATE TABLE / INDEX, SAVEPOINT for transactions). Lines that differ by design (libversion) are
 * not printed.
 */
#ifdef COMPAT_ORACLE
#include "sqlite3.h"
#else
#include "idb_sqlite_compat.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "compat_util.h"

static char work[1024];

static const char *path(const char *name)
{
    static char p[4][1100];
    static int k;
    k = (k + 1) % 4;
    snprintf(p[k], sizeof p[k], "%s/%s", work, name);
    return p[k];
}

/* ---- open, close, exec ---- */

static int collect(void *arg, int n, char **vals, char **cols)
{
    int *rows = arg;
    printf("  cb row %d:", ++*rows);
    for (int i = 0; i < n; i++)
        printf(" %s=%s", cols[i], vals[i] ? vals[i] : "NULL");
    printf("\n");
    return 0;
}

static int stop_at_2(void *arg, int n, char **vals, char **cols)
{
    (void)vals;
    (void)cols;
    printf("  cb n=%d\n", n);
    return ++*(int *)arg >= 2;
}

static void t_open_exec(void)
{
    sqlite3 *db = NULL;
    char *err = NULL;
    const char *fn;
    int rows = 0, rc;

    printf("== open / exec\n");
    rc = sqlite3_open_v2(path("a.db"), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                         SQLITE_OPEN_FULLMUTEX, NULL);
    st(db, "open_v2 rw|create|fullmutex", rc);
    fn = sqlite3_db_filename(db, "main");
    printf("db_filename main ends a.db: %d; other: %s\n",
           fn && strlen(fn) >= 5 && strcmp(fn + strlen(fn) - 5, "/a.db") == 0,
           sqlite3_db_filename(db, "nosuch") ? "set" : "NULL");
    st(db, "busy_timeout", sqlite3_busy_timeout(db, 5000));
    rc = sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, "
                          "score REAL, data BLOB, n INTEGER);\n  CREATE INDEX t_n ON t(n);  ",
                      NULL, NULL, &err);
    st(db, "exec create", rc);
    printf("  errmsg %s\n", err ? err : "NULL");
    rc = sqlite3_exec(db, "INSERT INTO t(name, score, n) VALUES ('a', 1.5, 1), ('b', NULL, 2);"
                          "INSERT INTO t(name, data, n) VALUES ('c', x'00ff', 3)", NULL, NULL, NULL);
    st(db, "exec insert", rc);
    rc = sqlite3_exec(db, "SELECT id, name, score, data, n FROM t ORDER BY id", collect, &rows, &err);
    st(db, "exec select cb", rc);
    rows = 0;
    rc = sqlite3_exec(db, "SELECT name FROM t ORDER BY id; SELECT 1", stop_at_2, &rows, &err);
    st(db, "exec cb abort", rc);
    printf("  errmsg %s\n", err ? err : "NULL");
    sqlite3_free(err);
    err = NULL;
    rc = sqlite3_exec(db, "SELECT nosuchcol FROM t", NULL, NULL, &err);
    st(db, "exec error", rc);
    printf("  errmsg %s\n", err ? err : "NULL");
    sqlite3_free(err);
    err = NULL;
    rc = sqlite3_exec(db, "INSERT INTO t(name) VALUES ('a')", NULL, NULL, &err);
    st(db, "exec unique", rc);
    printf("  errmsg %s\n", err ? err : "NULL");
    sqlite3_free(err);
    st(db, "exec empty", sqlite3_exec(db, "  ;; -- c\n", NULL, NULL, NULL));
    st(NULL, "close", sqlite3_close(db));

    db = (sqlite3 *)1;
    rc = sqlite3_open_v2(path("a.db"), &db, 0, NULL);
    printf("open_v2 flags 0 db=%s\n", db ? "set" : "NULL");
    st(db, "open_v2 flags 0", rc);
    sqlite3_close(db);
    rc = sqlite3_open_v2(path("missing.db"), &db, SQLITE_OPEN_READONLY, NULL);
    st(db, "open_v2 readonly missing", rc);
    sqlite3_close(db);
    rc = sqlite3_open_v2(path("missing.db"), &db, SQLITE_OPEN_READWRITE, NULL);
    st(db, "open_v2 readwrite missing", rc);
    sqlite3_close(db);
    rc = sqlite3_open(path("b.db"), &db);
    st(db, "open default", rc);
    st(NULL, "close", sqlite3_close(db));
    st(NULL, "close NULL", sqlite3_close(NULL));
}

/* ---- prepare ---- */

static void t_prepare(sqlite3 *db)
{
    const char *sql = "SELECT 1;  SELECT 2 ; /* c */ ", *tail = NULL;
    sqlite3_stmt *s = NULL;
    int rc;

    printf("== prepare\n");
    rc = sqlite3_prepare_v2(db, sql, -1, &s, &tail);
    st(db, "prepare first", rc);
    printf("  tail +%d sql [%s] count %d name0 %s ro %d\n", (int)(tail - sql), sqlite3_sql(s),
           sqlite3_column_count(s), sqlite3_column_name(s, 0), sqlite3_stmt_readonly(s));
    printf("  db_handle same %d\n", sqlite3_db_handle(s) == db);
    sqlite3_finalize(s);
    sql = tail;
    rc = sqlite3_prepare_v2(db, sql, -1, &s, &tail);
    st(db, "prepare second", rc);
    printf("  tail +%d sql [%s]\n", (int)(tail - sql), sqlite3_sql(s));
    sqlite3_finalize(s);
    sql = tail;
    rc = sqlite3_prepare_v2(db, sql, -1, &s, &tail);
    st(db, "prepare rest", rc);
    printf("  stmt %s tail +%d\n", s ? "set" : "NULL", (int)(tail - sql));
    sql = "SELECT 7; SELECT 8";
    rc = sqlite3_prepare_v2(db, sql, 8, &s, &tail);
    st(db, "prepare nbyte 8", rc);
    printf("  tail +%d sql [%s]\n", (int)(tail - sql), s ? sqlite3_sql(s) : "-");
    step_all(db, s, "  ");
    sqlite3_finalize(s);
    rc = sqlite3_prepare_v2(db, "SELEC 1", -1, &s, NULL);
    st(db, "prepare syntax error", rc);
    printf("  stmt %s\n", s ? "set" : "NULL");
    rc = sqlite3_prepare_v2(db, "SELECT * FROM nosuch", -1, &s, NULL);
    st(db, "prepare no table", rc);
    rc = sqlite3_prepare_v2(db, "INSERT INTO t(name) VALUES (?)", -1, &s, NULL);
    st(db, "prepare insert", rc);
    printf("  ro %d count %d\n", sqlite3_stmt_readonly(s), sqlite3_column_count(s));
    sqlite3_finalize(s);
}

/* ---- bind ---- */

static int ndel;
static void counting_del(void *p)
{
    ndel++;
    free(p);
}

static void t_bind(sqlite3 *db)
{
    sqlite3_stmt *s = NULL;
    char *heap;
    int rc;

    printf("== bind\n");
    rc = sqlite3_prepare_v2(db, "SELECT :a, @b, $c, ?4, ?, typeof(?6)", -1, &s, NULL);
    st(db, "prepare", rc);
    printf("  count %d idx :a %d @b %d $c %d ?4 %d a %d :zz %d\n", sqlite3_bind_parameter_count(s),
           sqlite3_bind_parameter_index(s, ":a"), sqlite3_bind_parameter_index(s, "@b"),
           sqlite3_bind_parameter_index(s, "$c"), sqlite3_bind_parameter_index(s, "?4"),
           sqlite3_bind_parameter_index(s, "a"), sqlite3_bind_parameter_index(s, ":zz"));
    st(db, "bind_text static n-1", sqlite3_bind_text(s, 1, "hello", -1, SQLITE_STATIC));
    st(db, "bind_text transient n3", sqlite3_bind_text(s, 2, "world", 3, SQLITE_TRANSIENT));
    heap = malloc(8);
    memcpy(heap, "x\0y", 4);
    st(db, "bind_text del nul-inside", sqlite3_bind_text(s, 3, heap, 3, counting_del));
    st(db, "bind_int64", sqlite3_bind_int64(s, 4, -9223372036854775807LL - 1));
    st(db, "bind_double", sqlite3_bind_double(s, 5, 0.1));
    st(db, "bind_blob empty", sqlite3_bind_blob(s, 6, "", 0, SQLITE_STATIC));
    st(db, "bind range 0", sqlite3_bind_int(s, 0, 1));
    st(db, "bind range 7", sqlite3_bind_int(s, 7, 1));
    heap = malloc(4);
    st(db, "bind range del", sqlite3_bind_text(s, 9, heap, -1 + 1, counting_del));
    heap = malloc(4);
    st(db, "bind_blob n-1", sqlite3_bind_blob(s, 6, heap, -1, counting_del));
    printf("  destructor calls %d\n", ndel);
    if (ndel == 1)
        free(heap); /* SQLite does not call it for a negative length */
    step_all(db, s, "  ");
    st(db, "reset", sqlite3_reset(s));
    step_one(db, s, "  first ");
    st(db, "bind after step", sqlite3_bind_int(s, 1, 5));
    step_all(db, s, "  rest ");
    st(db, "bind after done", sqlite3_bind_int(s, 1, 5));
    st(db, "reset", sqlite3_reset(s));
    st(db, "bind after reset", sqlite3_bind_int(s, 1, 5));
    st(db, "bind_null", sqlite3_bind_null(s, 2));
    st(db, "bind_text NULL", sqlite3_bind_text(s, 3, NULL, 4, SQLITE_STATIC));
    st(db, "bind_double nan", sqlite3_bind_double(s, 5, 0.0 / zero()));
    st(db, "bind_blob", sqlite3_bind_blob(s, 6, "\x01\x02", 2, SQLITE_TRANSIENT));
    step_all(db, s, "  ");
    st(db, "clear_bindings", sqlite3_clear_bindings(s));
    step_all(db, s, "  cleared ");
    st(db, "finalize", sqlite3_finalize(s));
    st(db, "finalize NULL", sqlite3_finalize(NULL));
    st(db, "reset NULL", sqlite3_reset(NULL));
}

/* ---- columns ---- */

static void t_columns(sqlite3 *db)
{
    sqlite3_stmt *s = NULL;
    const unsigned char *t1, *t2;
    const void *b;
    int rc;

    printf("== columns\n");
    rc = sqlite3_prepare_v2(db, "SELECT 42, -0.5, 'txt', x'0001', NULL, '', x'', '12abc', "
                                "' 3.5e2 ', 9223372036854775807, 1e300, 'x' || char(0) || 'y' "
                                "AS z, 2.0, -9223372036854775808",
                            -1, &s, NULL);
    st(db, "prepare", rc);
    for (int i = 0; i < sqlite3_column_count(s); i++)
        printf("  name %d [%s]\n", i, sqlite3_column_name(s, i));
    printf("  name 99 %s\n", sqlite3_column_name(s, 99) ? "set" : "NULL");
    rc = sqlite3_step(s);
    st(db, "step", rc);
    for (int i = 0; i < sqlite3_column_count(s); i++)
        conversions(s, i);
    for (int i = 0; i < sqlite3_column_count(s); i++)
        conversions_text_first(s, i);
    printf("  type 99 %d\n", sqlite3_column_type(s, 99));
    st(db, "after column 99", SQLITE_OK);

    /* Pointer lifetimes: the text stays put across bytes / type; an INTEGER's text is its blob. */
    t1 = sqlite3_column_text(s, 2);
    (void)sqlite3_column_bytes(s, 2);
    (void)sqlite3_column_type(s, 2);
    t2 = sqlite3_column_text(s, 2);
    printf("  text ptr stable %d [%s]\n", t1 == t2, (const char *)t1);
    t1 = sqlite3_column_text(s, 0);
    b = sqlite3_column_blob(s, 0);
    printf("  int text==blob %d\n", (const void *)t1 == b);
    rc = sqlite3_step(s);
    st(db, "step done", rc);
    printf("  after done: type %d text %s int %d bytes %d\n", sqlite3_column_type(s, 0),
           sqlite3_column_text(s, 0) ? "set" : "NULL", sqlite3_column_int(s, 0),
           sqlite3_column_bytes(s, 0));
    st(db, "after done reads", SQLITE_OK);
    st(db, "finalize", sqlite3_finalize(s));

    rc = sqlite3_prepare_v2(db, "SELECT  1 + 1   , count(*)\n  , n /* c */ ,\t\r\nn*2\n FROM t", -1, &s, NULL);
    st(db, "prepare spaced", rc);
    for (int i = 0; i < sqlite3_column_count(s); i++)
        printf("  name %d [%s]\n", i, sqlite3_column_name(s, i));
    sqlite3_finalize(s);
    rc = sqlite3_prepare_v2(db, "SELECT id, name, score, data, n FROM t WHERE n >= ? ORDER BY n",
                            -1, &s, NULL);
    st(db, "prepare select", rc);
    sqlite3_bind_int(s, 1, 2);
    step_all(db, s, "  ");
    st(db, "finalize", sqlite3_finalize(s));
}

/* ---- reset / rebind / changes / rowid / constraints ---- */

static void t_writes(sqlite3 *db)
{
    sqlite3_stmt *ins = NULL, *up = NULL;
    int rc;

    printf("== writes\n");
    rc = sqlite3_prepare_v2(db, "INSERT INTO t(name, n) VALUES (?1, ?2)", -1, &ins, NULL);
    st(db, "prepare insert", rc);
    for (int i = 0; i < 3; i++) {
        char name[16];
        snprintf(name, sizeof name, "w%d", i);
        sqlite3_bind_text(ins, 1, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(ins, 2, 10 + i);
        rc = sqlite3_step(ins);
        st(db, "step insert", rc);
        printf("  changes %d total %d rowid %lld\n", sqlite3_changes(db), sqlite3_total_changes(db),
               (long long)sqlite3_last_insert_rowid(db));
        st(db, "reset", sqlite3_reset(ins));
    }
    sqlite3_bind_text(ins, 1, "w0", -1, SQLITE_STATIC);
    rc = sqlite3_step(ins);
    st(db, "step dup", rc);
    printf("  changes %d rowid %lld\n", sqlite3_changes(db), (long long)sqlite3_last_insert_rowid(db));
    rc = sqlite3_step(ins);
    st(db, "step dup again (auto-reset)", rc);
    st(db, "reset after error", sqlite3_reset(ins));
    st(db, "reset again", sqlite3_reset(ins));
    sqlite3_bind_null(ins, 1);
    st(db, "step not null", sqlite3_step(ins));
    st(db, "finalize after error", sqlite3_finalize(ins));

    rc = sqlite3_prepare_v2(db, "UPDATE t SET score = n * 2 WHERE n >= ?", -1, &up, NULL);
    st(db, "prepare update", rc);
    sqlite3_bind_int(up, 1, 2);
    st(db, "step update", sqlite3_step(up));
    printf("  changes %d total %d\n", sqlite3_changes(db), sqlite3_total_changes(db));
    st(db, "finalize", sqlite3_finalize(up));
    st(db, "exec select", sqlite3_exec(db, "SELECT count(*) FROM t", NULL, NULL, NULL));
    printf("  changes after select %d\n", sqlite3_changes(db));
    st(db, "exec delete", sqlite3_exec(db, "DELETE FROM t WHERE n >= 11", NULL, NULL, NULL));
    printf("  changes %d total %lld\n", sqlite3_changes(db), (long long)sqlite3_total_changes64(db));
    st(db, "exec pk dup", sqlite3_exec(db, "INSERT INTO t(id, name) VALUES (1, 'zz')", NULL, NULL,
                                       NULL));
    printf("  changes %lld rowid %lld\n", (long long)sqlite3_changes64(db),
           (long long)sqlite3_last_insert_rowid(db));

    st(db, "extended_result_codes on", sqlite3_extended_result_codes(db, 1));
    rc = sqlite3_prepare_v2(db, "INSERT INTO t(name) VALUES ('a')", -1, &ins, NULL);
    st(db, "step unique (extended)", sqlite3_step(ins));
    st(db, "reset (extended)", sqlite3_reset(ins));
    st(db, "finalize (extended)", sqlite3_finalize(ins));
    st(db, "exec notnull (extended)",
       sqlite3_exec(db, "INSERT INTO t(name) VALUES (NULL)", NULL, NULL, NULL));
    st(db, "extended_result_codes off", sqlite3_extended_result_codes(db, 0));
    (void)rc;
}

/* ---- transactions, two connections, BUSY, READONLY, close ---- */

static void t_two_conns(void)
{
    sqlite3 *c1 = NULL, *c2 = NULL, *ro = NULL;
    sqlite3_stmt *s = NULL;
    int rc;

    printf("== two connections\n");
    sqlite3_open_v2(path("a.db"), &c1, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
    sqlite3_open_v2(path("a.db"), &c2, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
    printf("  autocommit %d\n", sqlite3_get_autocommit(c1));
    st(c1, "c1 savepoint", sqlite3_exec(c1, "SAVEPOINT x", NULL, NULL, NULL));
    printf("  autocommit %d\n", sqlite3_get_autocommit(c1));
    st(c1, "c1 insert", sqlite3_exec(c1, "INSERT INTO t(name, n) VALUES ('c1', 50)", NULL, NULL, NULL));
    st(c2, "c2 insert busy", sqlite3_exec(c2, "INSERT INTO t(name, n) VALUES ('c2', 51)", NULL, NULL,
                                          NULL));
    sqlite3_busy_timeout(c2, 50);
    rc = sqlite3_prepare_v2(c2, "INSERT INTO t(name, n) VALUES ('c2', 51)", -1, &s, NULL);
    st(c2, "c2 prepare while locked", rc);
    st(c2, "c2 step busy (timeout 50)", sqlite3_step(s));
    st(c2, "c2 reset busy", sqlite3_reset(s));
    print_query(c2, "SELECT count(*) FROM t WHERE n >= 50", "  c2 sees ");
    st(c1, "c1 release", sqlite3_exec(c1, "RELEASE x", NULL, NULL, NULL));
    st(c2, "c2 step after release", sqlite3_step(s));
    st(c2, "c2 finalize", sqlite3_finalize(s));
    print_query(c1, "SELECT name FROM t WHERE n >= 50 ORDER BY n", "  c1 sees ");
    st(c1, "c1 savepoint rollback", sqlite3_exec(c1, "SAVEPOINT y; INSERT INTO t(name, n) "
                                                     "VALUES ('gone', 60); ROLLBACK TO y; RELEASE y",
                                                 NULL, NULL, NULL));
    print_query(c2, "SELECT count(*) FROM t WHERE n = 60", "  c2 sees ");

    rc = sqlite3_open_v2(path("a.db"), &ro, SQLITE_OPEN_READONLY, NULL);
    st(ro, "open readonly", rc);
    print_query(ro, "SELECT count(*) FROM t", "  ro sees ");
    st(ro, "ro insert", sqlite3_exec(ro, "INSERT INTO t(name) VALUES ('ro')", NULL, NULL, NULL));
    st(NULL, "close ro", sqlite3_close(ro));

    rc = sqlite3_prepare_v2(c1, "SELECT 1", -1, &s, NULL);
    st(c1, "close with live stmt", sqlite3_close(c1));
    sqlite3_finalize(s);
    st(NULL, "close c1", sqlite3_close(c1));
    st(NULL, "close c2", sqlite3_close(c2));
}

/* ---- trace_v2 ---- */

static int ntrace[16];
static int on_trace(unsigned t, void *ctx, void *p, void *x)
{
    (void)ctx;
    (void)p;
    ntrace[t & 15]++;
    if (t == SQLITE_TRACE_STMT)
        printf("  trace stmt [%s]\n", (const char *)x);
    else
        printf("  trace %s\n", t == SQLITE_TRACE_ROW ? "row" : t == SQLITE_TRACE_PROFILE ? "profile" : "close");
    return 0;
}

static void t_trace(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *s = NULL;

    printf("== trace_v2\n");
    sqlite3_open_v2(path("a.db"), &db, SQLITE_OPEN_READWRITE, NULL);
    /* Read the schema first: SQLite's own schema load would otherwise fire ROW events. */
    sqlite3_exec(db, "SELECT count(*) FROM t", NULL, NULL, NULL);
    st(db, "trace_v2", sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE |
                                                SQLITE_TRACE_ROW | SQLITE_TRACE_CLOSE,
                                        on_trace, NULL));
    sqlite3_exec(db, "SELECT count(*) FROM t; SELECT 2", NULL, NULL, NULL);
    sqlite3_prepare_v2(db, "SELECT n FROM t WHERE n < 3 ORDER BY n", -1, &s, NULL);
    step_one(db, s, "  ");
    sqlite3_reset(s);
    step_all(db, s, "  ");
    step_one(db, s, "  again ");
    sqlite3_finalize(s);
    printf("  stmt %d profile %d row %d close %d\n", ntrace[1], ntrace[2], ntrace[4], ntrace[8]);
    sqlite3_close(db);
    printf("  close %d\n", ntrace[8]);
}

/* ---- threads on one FULLMUTEX connection ---- */

#define NTHREADS 4
#define NROWS 200

static void *worker(void *arg)
{
    sqlite3 *db = *(sqlite3 **)arg;
    sqlite3_stmt *s = NULL;
    static pthread_mutex_t idmu = PTHREAD_MUTEX_INITIALIZER;
    static int next_id;
    int me, bad = 0;

    pthread_mutex_lock(&idmu);
    me = next_id++;
    pthread_mutex_unlock(&idmu);
    if (sqlite3_prepare_v2(db, "INSERT INTO th(k, v) VALUES (?, ?)", -1, &s, NULL) != SQLITE_OK)
        return (void *)1;
    for (int i = 0; i < NROWS; i++) {
        sqlite3_bind_int(s, 1, me * NROWS + i);
        sqlite3_bind_int(s, 2, i);
        if (sqlite3_step(s) != SQLITE_DONE)
            bad++;
        sqlite3_reset(s);
    }
    sqlite3_finalize(s);
    return bad ? (void *)1 : NULL;
}

static void t_threads(void)
{
    pthread_t th[NTHREADS];
    sqlite3 *db = NULL;
    int bad = 0;

    printf("== threads\n");
    sqlite3_open_v2(path("th.db"), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                    SQLITE_OPEN_FULLMUTEX, NULL);
    sqlite3_busy_timeout(db, 5000);
    sqlite3_exec(db, "CREATE TABLE th(k INTEGER PRIMARY KEY, v INTEGER)", NULL, NULL, NULL);
    for (int i = 0; i < NTHREADS; i++)
        pthread_create(&th[i], NULL, worker, &db);
    for (int i = 0; i < NTHREADS; i++) {
        void *r = NULL;
        pthread_join(th[i], &r);
        bad += r != NULL;
    }
    printf("  failed threads %d\n", bad);
    print_query(db, "SELECT count(*), sum(v), min(k), max(k) FROM th", "  ");
    sqlite3_close(db);
}

/* ---- text calls ---- */

static void t_text(void)
{
    static const char *const sqls[] = {
        "SELECT 1", "SELECT 1;", "SELECT 'a;b'", "SELECT 'a;b';", "-- x;\n", "SELECT 1; -- c",
        "/* ; */ SELECT 2;", "/* open", "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END",
        "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END;", "EXPLAIN SELECT 1;",
        "CREATE TEMP TRIGGER y BEGIN x; END;", "SELECT [a;b];", ";", "   ", "SELECT \"x;\" ;",
    };
    char *z;
    void *p;

    printf("== text\n");
    for (size_t i = 0; i < sizeof sqls / sizeof sqls[0]; i++)
        printf("  complete [%s] %d\n", sqls[i], sqlite3_complete(sqls[i]));
    z = sqlite3_mprintf("%s|%q|%Q|%Q|%w|%d|%lld|%5.2f|%-4s|%c|%%|%x|%.3s|%s", "plain", "it's",
                        "o'k", (char *)NULL, "a\"b", -7, 1234567890123LL, 3.14159, "ab", 'Z',
                        255, "truncate", (char *)NULL);
    printf("  mprintf [%s]\n", z);
    sqlite3_free(z);
    z = sqlite3_mprintf("SELECT count(*) FROM \"%w\" WHERE x = %Q", "we\"ird", "v'1");
    printf("  mprintf [%s]\n", z);
    sqlite3_free(z);
    z = sqlite3_mprintf("%z+%s", sqlite3_mprintf("%d", 12), "x");
    printf("  mprintf %%z [%s]\n", z);
    sqlite3_free(z);
    z = sqlite3_mprintf("%.20g %e %g %!.3f %,d", 0.1, 1e-300, 1e100, 2.5, 1234567);
    printf("  mprintf floats [%s]\n", z);
    sqlite3_free(z);
    p = sqlite3_malloc64(64);
    printf("  malloc64 %s\n", p ? "set" : "NULL");
    sqlite3_free(p);
    sqlite3_free(NULL);
    printf("  compileoption THREADSAFE=1 %d SQLITE_THREADSAFE %d nosuch %d threadsafe %d\n",
           sqlite3_compileoption_used("THREADSAFE=1"), sqlite3_compileoption_used("SQLITE_THREADSAFE"),
           sqlite3_compileoption_used("NOSUCH_OPTION"), sqlite3_threadsafe());
    printf("  libversion set %d\n", sqlite3_libversion() != NULL && sqlite3_libversion()[0] != 0);
    for (int rc = 0; rc <= 28; rc++)
        printf("  errstr %d %s\n", rc, sqlite3_errstr(rc));
    printf("  errstr 100 %s / 101 %s / 2067 %s / 516 %s / 999 %s\n", sqlite3_errstr(100),
           sqlite3_errstr(101), sqlite3_errstr(2067), sqlite3_errstr(516), sqlite3_errstr(999));
}

int main(int argc, char **argv)
{
    sqlite3 *db = NULL;

    if (argc != 2) {
        fprintf(stderr, "usage: compat_calls <work dir>\n");
        return 2;
    }
    snprintf(work, sizeof work, "%s", argv[1]);
    mkdir(work, 0755);
    setvbuf(stdout, NULL, _IOLBF, 0);
    t_open_exec();
    sqlite3_open_v2(path("a.db"), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
    t_prepare(db);
    t_bind(db);
    t_columns(db);
    t_writes(db);
    sqlite3_close(db);
    t_two_conns();
    t_trace();
    t_threads();
    t_text();
    printf("== end\n");
    return 0;
}
