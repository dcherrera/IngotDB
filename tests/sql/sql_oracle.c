/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file sql_oracle.c
 * @brief The parser's oracle tool: SQLite 3.54.0 (fetched by tests/sql/fetch_oracle.sh, test-only)
 *        and IngotDB's parser side by side. Writes golden verdict files, diffs a corpus, and runs
 *        a seeded differential fuzz over token-level mutations of the corpus.
 *
 * @status Test tool (make sql-oracle); never linked into the library.
 * @issues None
 * @todo None
 *
 *   sql_oracle golden FIXTURE CORPUS.sql          > golden/CORPUS.expect
 *   sql_oracle diff   FIXTURE CORPUS.sql ...      mismatches between SQLite and IngotDB
 *   sql_oracle fuzz   FIXTURE SEED N CORPUS.sql ... N mutated statements, mismatches listed
 *   sql_oracle catalogue FIXTURE CATALOGUE.tsv    every store template parses and round-trips
 *
 * Verdicts. SQLite's sqlite3_prepare_v2 runs name resolution too, so its message is sorted:
 * "error" = a message SQLite's parser (or a parser action) raises, which IngotDB's parser must
 * match byte for byte with the same error offset; "semantic" = any other message (no such table,
 * ...), meaning the statement parsed and IngotDB must accept it; "ok" = prepared, IngotDB must
 * accept it and stop at the same tail. A corpus line ending in "-- semantic" forces "semantic";
 * one ending in "-- parser" counts its message as a parser message ("no such window" and "N columns
 * assigned M values" come from the parser in some forms and from name resolution in others).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"

#include "sql/parse.h"

static const char *const parser_messages[] = {
    "near \"", "incomplete input", "unrecognized token: ", "unknown table option: ",
    " clause should come after ", "too many terms in compound SELECT",
    "Expression tree is too large", "too many arguments on function ",
    "variable number must be between ", "too many SQL variables",
    "unsupported frame specification", "cannot override ",
    "DISTINCT is not supported for window functions", "a JOIN clause is required before ",
    "unknown join type: ", "too many FROM clause terms", "too many columns in set list",
    "duplicate WITH table name: ", "IN(...) element has ",
    "syntax error after column name ", "the INDEXED BY clause is not allowed",
    "the NOT INDEXED clause is not allowed", "cannot use RETURNING in a trigger",
    "parser stack overflow",
};

static int is_parser_message(const char *m)
{
    for (size_t i = 0; i < sizeof parser_messages / sizeof parser_messages[0]; i++)
        if (strstr(m, parser_messages[i]))
            return 1;
    return 0;
}

typedef struct {
    char kind;                 /* 'o' ok, 's' semantic, 'e' error */
    long tail;
    int offset;
    char msg[1 << 16];
} verdict;

static void oracle_verdict(sqlite3 *db, const char *sql, int force, verdict *v)
{
    sqlite3_stmt *st = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, &tail);

    memset(v, 0, sizeof *v);
    if (rc == SQLITE_OK) {
        v->kind = 'o';
        v->tail = tail ? (long)(tail - sql) : (long)strlen(sql);
    } else {
        snprintf(v->msg, sizeof v->msg, "%s", sqlite3_errmsg(db));
        v->offset = sqlite3_error_offset(db);
        v->kind = force == 1 ? 's' : force == 2 || is_parser_message(v->msg) ? 'e' : 's';
    }
    sqlite3_finalize(st);
}

static void ingot_verdict(const char *sql, verdict *v)
{
    idb_sql_parsed ps;
    idb_sql_error err;

    memset(v, 0, sizeof *v);
    if (idb_sql_parse(sql, -1, NULL, &ps, &err) == IDB_SQL_OK) {
        v->kind = 'o';
        v->tail = (long)ps.tail;
    } else {
        v->kind = 'e';
        v->offset = err.offset;
        snprintf(v->msg, sizeof v->msg, "%s", err.msg);
    }
    idb_sql_parsed_free(&ps);  /* err.msg lives in ps: copied above first */
}

/* 0 = agree; 1 = mismatch; 2 = SQLite reported a schema error while IngotDB found a syntax
 * error (SQLite stops at its first action error, which can hide a later syntax error). */
static int compare(const verdict *o, const verdict *g)
{
    if (o->kind == 'o')
        return g->kind == 'o' && g->tail == o->tail ? 0 : 1;
    if (o->kind == 's')
        return g->kind == 'o' ? 0 : 2;
    return g->kind == 'e' && strcmp(o->msg, g->msg) == 0 && o->offset == g->offset ? 0 : 1;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    if (buf)
        buf[n] = '\0';
    fclose(f);
    return buf;
}

static sqlite3 *open_fixture(const char *path)
{
    sqlite3 *db = NULL;
    char *sql = read_file(path);
    char *err = NULL;

    if (!sql || sqlite3_open(":memory:", &db) != SQLITE_OK ||
        sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "fixture %s: %s\n", path, err ? err : "cannot read");
        exit(2);
    }
    free(sql);
    return db;
}

/* Corpus lines: one statement per line; blank lines and lines starting with "--" skipped. */
typedef struct {
    char **sql;
    int *semantic;
    int n, cap;
} corpus;

static void corpus_load(corpus *c, const char *path)
{
    char *text = read_file(path);
    if (!text) {
        fprintf(stderr, "cannot read %s\n", path);
        exit(2);
    }
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (line[0] == '\0' || (line[0] == '-' && line[1] == '-'))
            continue;
        if (c->n == c->cap) {
            c->cap = c->cap ? c->cap * 2 : 256;
            c->sql = realloc(c->sql, (size_t)c->cap * sizeof *c->sql);
            c->semantic = realloc(c->semantic, (size_t)c->cap * sizeof *c->semantic);
            if (!c->sql || !c->semantic)
                exit(2);
        }
        char *mark = strstr(line, " -- semantic");
        char *mark2 = strstr(line, " -- parser");
        c->semantic[c->n] = mark ? 1 : mark2 ? 2 : 0;
        if (mark)
            *mark = '\0';
        if (mark2)
            *mark2 = '\0';
        size_t len = strlen(line);
        c->sql[c->n] = malloc(len + 1);
        if (!c->sql[c->n])
            exit(2);
        memcpy(c->sql[c->n], line, len + 1);
        c->n++;
    }
    free(text);
}

static void print_verdict(const verdict *v)
{
    if (v->kind == 'o')
        printf("ok tail=%ld", v->tail);
    else if (v->kind == 's')
        printf("semantic msg=%s", v->msg);
    else
        printf("error offset=%d msg=%s", v->offset, v->msg);
}

static int cmd_golden(sqlite3 *db, const corpus *c)
{
    for (int i = 0; i < c->n; i++) {
        verdict v;
        oracle_verdict(db, c->sql[i], c->semantic[i], &v);
        print_verdict(&v);
        printf("\t%s\n", c->sql[i]);
    }
    return 0;
}

static int report(const char *sql, const verdict *o, const verdict *g, int how)
{
    printf("%s: %s\n  sqlite:  ", how == 2 ? "masked" : "MISMATCH", sql);
    print_verdict(o);
    printf("\n  ingotdb: ");
    print_verdict(g);
    printf("\n");
    return how == 1;
}

static int cmd_diff(sqlite3 *db, const corpus *c)
{
    int bad = 0, masked = 0;
    for (int i = 0; i < c->n; i++) {
        verdict o, g;
        oracle_verdict(db, c->sql[i], c->semantic[i], &o);
        ingot_verdict(c->sql[i], &g);
        int how = compare(&o, &g);
        if (how) {
            bad += report(c->sql[i], &o, &g, how);
            masked += how == 2;
        }
    }
    printf("diff: %d cases, %d mismatches, %d masked\n", c->n, bad, masked);
    return bad != 0;
}

/* ---- differential fuzz ---- */

static uint64_t rng_next(uint64_t *s)
{
    uint64_t z = (*s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

#include "sql/tok.h"

static const char *const extra_vocab[] = {
    "(", ")", ",", ";", ".", "*", "+", "-", "=", "==", "<", ">", "<=", "<>", "!=", "||", "->",
    "->>", "&", "|", "~", "<<", "%", "/", "?", "?1", "?0", ":x", "@y", "$z", "#1", "1", "0x1F",
    "1.5", "1e5", "1_000", "1__0", "'s'", "x'00'", "x'0'", "\"dq\"", "[br]", "`bt`", "a", "b",
    "t", "t1", "x", "count", "max", "w", "rowid", "true", "!", "'open", "/*c*/", "-- c",
};

#define MAX_TOKENS 512

static int tokenize_words(const char *sql, const char **start, int *len)
{
    int n = 0;
    const unsigned char *z = (const unsigned char *)sql;
    while (*z && n < MAX_TOKENS) {
        int t;
        size_t k = idb_sql_get_token(z, &t);
        if (k == 0)
            break;
        if (t != TK_SPACE) {
            start[n] = (const char *)z;
            len[n] = (int)k;
            n++;
        }
        z += k;
    }
    return n;
}

static const char *vocab_word(uint64_t *rng, int *len)
{
    int nk = idb_sql_keyword_count();
    int nx = (int)(sizeof extra_vocab / sizeof extra_vocab[0]);
    int i = (int)(rng_next(rng) % (uint64_t)(nk + nx));
    const char *w = i < nk ? idb_sql_keyword_name(i) : extra_vocab[i - nk];
    *len = (int)strlen(w);
    return w;
}

/* One mutant of sql into out (cap bytes): 1-3 token edits, words joined by single spaces. */
static void mutate(const char *sql, uint64_t *rng, char *out, size_t cap)
{
    const char *st[MAX_TOKENS + 8];
    int ln[MAX_TOKENS + 8];
    int n = tokenize_words(sql, st, ln);
    int edits = 1 + (int)(rng_next(rng) % 3);

    for (int e = 0; e < edits && n > 0; e++) {
        int i = (int)(rng_next(rng) % (uint64_t)n);
        switch (rng_next(rng) % 6) {
        case 0: /* delete */
            memmove(st + i, st + i + 1, sizeof *st * (size_t)(n - i - 1));
            memmove(ln + i, ln + i + 1, sizeof *ln * (size_t)(n - i - 1));
            n--;
            break;
        case 1: /* duplicate */
            if (n < MAX_TOKENS) {
                memmove(st + i + 1, st + i, sizeof *st * (size_t)(n - i));
                memmove(ln + i + 1, ln + i, sizeof *ln * (size_t)(n - i));
                n++;
            }
            break;
        case 2: /* swap with next */
            if (i + 1 < n) {
                const char *ts = st[i]; int tl = ln[i];
                st[i] = st[i + 1]; ln[i] = ln[i + 1];
                st[i + 1] = ts; ln[i + 1] = tl;
            }
            break;
        case 3: /* replace */
            st[i] = vocab_word(rng, &ln[i]);
            break;
        case 4: /* insert */
            if (n < MAX_TOKENS) {
                memmove(st + i + 1, st + i, sizeof *st * (size_t)(n - i));
                memmove(ln + i + 1, ln + i, sizeof *ln * (size_t)(n - i));
                st[i] = vocab_word(rng, &ln[i]);
                n++;
            }
            break;
        default: /* truncate */
            n = i + 1;
            break;
        }
    }
    size_t o = 0;
    for (int i = 0; i < n && o + (size_t)ln[i] + 2 < cap; i++) {
        if (i)
            out[o++] = ' ';
        memcpy(out + o, st[i], (size_t)ln[i]);
        o += (size_t)ln[i];
    }
    out[o] = '\0';
}

static char *render_tree(const idb_sql_stmt *s, int print)
{
    size_t n = print ? idb_sql_print(s, NULL, 0) : idb_sql_dump(s, NULL, 0, NULL, 0);
    char *buf = malloc(n + 1);
    if (!buf)
        exit(2);
    if (print)
        idb_sql_print(s, buf, n + 1);
    else
        idb_sql_dump(s, NULL, 0, buf, n + 1);
    return buf;
}

/* ---- value check: a SELECT and its reprint must give the same rows ---- */

static int progress_stop(void *arg)
{
    (void)arg;
    return 1;  /* the handler runs every 100000 VM steps: one call is enough to stop runaway CTEs */
}

/* Rows of sql as text (type tag + value per column), at most 64 rows; NULL if it cannot run. */
static char *run_rows(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st = NULL;
    size_t cap = 4096, n = 0;
    char *out;
    int rows = 0, rc;

    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK || !st)
        return NULL;
    if (!sqlite3_stmt_readonly(st)) {
        sqlite3_finalize(st);
        return NULL;
    }
    out = malloc(cap);
    if (!out)
        exit(2);
    out[0] = '\0';
    while (rows < 64 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            const unsigned char *v = sqlite3_column_text(st, i);
            int len = sqlite3_column_bytes(st, i);
            if (n + (size_t)len + 16 > cap) {
                cap = (n + (size_t)len + 16) * 2;
                out = realloc(out, cap);
                if (!out)
                    exit(2);
            }
            n += (size_t)snprintf(out + n, cap - n, "%d:", sqlite3_column_type(st, i));
            if (v)
                memcpy(out + n, v, (size_t)len);
            n += (size_t)len;
            out[n++] = '|';
            out[n] = '\0';
        }
        rows++;
    }
    if (rows < 64 && rc != SQLITE_DONE) {
        free(out);
        out = NULL;  /* a runtime error (or the progress stop): nothing to compare */
    }
    sqlite3_finalize(st);
    return out;
}

/* 1 if sql (accepted by both) is a read-only query whose reprint gives other rows. */
static int value_check_fails(sqlite3 *db, const char *sql)
{
    idb_sql_parsed a;
    idb_sql_error ea;
    int bad = 0;

    if (strstr(sql, "random") || strstr(sql, "RANDOM") || strstr(sql, "changes") ||
        strstr(sql, "CURRENT_") || strstr(sql, "current_"))
        return 0;
    if (idb_sql_parse(sql, -1, NULL, &a, &ea) == IDB_SQL_OK && a.stmt &&
        a.stmt->kind == IDB_SQL_STMT_SELECT && !a.stmt->explain) {
        char *printed = render_tree(a.stmt, 1);
        char *r1 = run_rows(db, sql);
        char *r2 = r1 ? run_rows(db, printed) : NULL;
        if (r1 && (!r2 || strcmp(r1, r2) != 0)) {
            bad = 1;
            printf("VALUES DIFFER: %s\n  printed: %s\n  rows: %.200s\n  rows: %.200s\n", sql,
                   printed, r1, r2 ? r2 : "(error)");
        }
        free(r1);
        free(r2);
        free(printed);
    }
    idb_sql_parsed_free(&a);
    return bad;
}

/* ---- random expressions (precedence against SQLite's LALR tables) ---- */

static void gen_expr(uint64_t *rng, char *out, size_t cap, size_t *n, int depth)
{
    static const char *const atoms[] = {"1", "2", "0", "-1", "3.5", "NULL", "'a'", "'ab'", "x'01'",
                                        "a", "b", "c", "TRUE", "'%a%'", "'1'", "7"};
    static const char *const bin[] = {"OR", "AND", "=", "==", "<>", "!=", "IS", "IS NOT",
                                      "IS DISTINCT FROM", "IS NOT DISTINCT FROM", "<", "<=", ">",
                                      ">=", "&", "|", "<<", ">>", "+", "-", "*", "/", "%", "||",
                                      "LIKE", "NOT LIKE", "GLOB", "NOT GLOB", "->>"};
    static const char *const pre[] = {"NOT ", "-", "+", "~"};
    static const char *const post[] = {" ISNULL", " NOTNULL", " NOT NULL", " IS NULL",
                                       " COLLATE nocase", " IN (1, 'a')", " NOT IN (2)",
                                       " BETWEEN 1 AND 2", " NOT BETWEEN 0 AND 'b'"};
#define EMIT(s) do { size_t l_ = strlen(s); if (*n + l_ + 1 < cap) { memcpy(out + *n, s, l_); *n += l_; out[*n] = 0; } } while (0)
    uint64_t r = rng_next(rng);
    if (depth > 4 || r % 4 == 0) {
        EMIT(atoms[rng_next(rng) % (sizeof atoms / sizeof atoms[0])]);
    } else if (r % 4 == 1) {
        EMIT(pre[rng_next(rng) % (sizeof pre / sizeof pre[0])]);
        gen_expr(rng, out, cap, n, depth + 1);
    } else if (r % 4 == 2 && rng_next(rng) % 3 == 0) {
        EMIT("(");
        gen_expr(rng, out, cap, n, depth + 1);
        EMIT(")");
        EMIT(post[rng_next(rng) % (sizeof post / sizeof post[0])]);
    } else {
        gen_expr(rng, out, cap, n, depth + 1);
        EMIT(" ");
        EMIT(bin[rng_next(rng) % (sizeof bin / sizeof bin[0])]);
        EMIT(" ");
        if (rng_next(rng) % 5 == 0) {
            EMIT(post[rng_next(rng) % (sizeof post / sizeof post[0])] + 1);
            EMIT(" ");
        }
        gen_expr(rng, out, cap, n, depth + 1);
        if (rng_next(rng) % 6 == 0)
            EMIT(post[rng_next(rng) % (sizeof post / sizeof post[0])]);
    }
#undef EMIT
}

/* print(parse(sql)) must parse to the same tree; 0 = same. */
static int round_trip_fails(const char *sql)
{
    idb_sql_parsed a, b;
    idb_sql_error ea, eb;
    int bad = 1;

    if (idb_sql_parse(sql, -1, NULL, &a, &ea) == IDB_SQL_OK && a.stmt) {
        char *printed = render_tree(a.stmt, 1);
        char *d1 = render_tree(a.stmt, 0);
        if (idb_sql_parse(printed, -1, NULL, &b, &eb) == IDB_SQL_OK && b.stmt) {
            char *d2 = render_tree(b.stmt, 0);
            bad = strcmp(d1, d2) != 0;
            free(d2);
        }
        if (bad)
            printf("ROUND TRIP: %s\n  printed: %s\n", sql, printed);
        idb_sql_parsed_free(&b);
        free(printed);
        free(d1);
    } else {
        bad = 0;  /* nothing to print (empty statement) */
    }
    idb_sql_parsed_free(&a);
    return bad;
}

static int cmd_fuzz(sqlite3 *db, const corpus *c, uint64_t seed, long iterations)
{
    long round_bad = 0, value_bad = 0;
    static char buf[1 << 16];
    uint64_t rng = seed;
    long bad = 0, masked = 0, ok = 0, errors = 0;

    if (c->n == 0)
        return 2;
    sqlite3_progress_handler(db, 100000, progress_stop, NULL);
    for (long it = 0; it < iterations; it++) {
        const char *base = c->sql[rng_next(&rng) % (uint64_t)c->n];
        verdict o, g;
        if (it % 2 == 1) {  /* every other case: a random expression in a SELECT */
            size_t n = 0;
            memcpy(buf, "SELECT ", 7);
            n = 7;
            gen_expr(&rng, buf, sizeof buf - 16, &n, 0);
            memcpy(buf + n, " FROM t", 8);
        } else {
            mutate(base, &rng, buf, sizeof buf);
        }
        oracle_verdict(db, buf, 0, &o);
        ingot_verdict(buf, &g);
        int how = compare(&o, &g);
        ok += o.kind != 'e';
        errors += o.kind == 'e';
        if ((how == 1 && bad < 60) || (how == 2 && getenv("SQL_ORACLE_MASKED") && masked < 60))
            report(buf, &o, &g, how);
        bad += how == 1;
        masked += how == 2;
        if (g.kind == 'o' && round_bad < 20)
            round_bad += round_trip_fails(buf);
        if (o.kind == 'o' && g.kind == 'o' && value_bad < 20)
            value_bad += value_check_fails(db, buf);
    }
    printf("fuzz: seed=%llu iterations=%ld sqlite-ok=%ld sqlite-errors=%ld mismatches=%ld "
           "masked=%ld round-trip-failures=%ld value-failures=%ld\n", (unsigned long long)seed,
           iterations, ok, errors, bad, masked, round_bad, value_bad);
    return bad != 0 || round_bad != 0 || value_bad != 0;
}

/* ---- catalogue: every store template parses, as SQLite parses it, and round-trips ---- */

/* A printf-built template ("UPDATE %s SET ...", "PRAGMA user_version=%d") with its holes filled:
 * %s / %q -> x, %Q -> NULL, integer conversions -> 1. Returns 0 if there was no hole. */
static int fill_holes(const char *sql, char *out, size_t cap)
{
    size_t n = 0;
    int holes = 0;

    for (const char *p = sql; *p && n + 8 < cap; p++) {
        if (*p != '%' || !p[1] || strchr("-0123456789.lhzjsqQdiu", p[1]) == NULL) {
            out[n++] = *p;
            continue;
        }
        const char *q = p + 1;
        while (*q && strchr("-0123456789.lhzj", *q))
            q++;
        const char *fill = *q == 's' || *q == 'q' ? "x" : *q == 'Q' ? "NULL"
                         : *q && strchr("diu", *q) ? "1" : NULL;
        if (!fill) {
            out[n++] = *p;
            continue;
        }
        memcpy(out + n, fill, strlen(fill));
        n += strlen(fill);
        holes++;
        p = q;
    }
    out[n] = '\0';
    return holes;
}

/* One template (possibly several statements, as an exec string): each statement's verdict must
 * agree with SQLite's and each must print and re-parse to the same tree. A template SQLite calls
 * a syntax error even with its printf holes filled is a fragment (a string the code concatenates
 * onto, a test's non-SQL input): IngotDB must give SQLite's exact error. Returns 0 parsed,
 * 1 fragment, -1 failure. */
static int catalogue_one(sqlite3 *db, const char *store, const char *sql, int *filled)
{
    static char holes[1 << 16];
    const char *z = sql;
    int bad = 0, fragment = 0;

    while (*z) {
        verdict o, g;
        oracle_verdict(db, z, 0, &o);
        if (o.kind == 'e' && z == sql && fill_holes(sql, holes, sizeof holes)) {
            verdict f;
            oracle_verdict(db, holes, 0, &f);
            if (f.kind != 'e') {
                (*filled)++;
                z = sql = holes;
                continue;
            }
        }
        ingot_verdict(z, &g);
        if (compare(&o, &g) != 0) {
            printf("MISMATCH [%s]\n", store);
            report(z, &o, &g, 1);
            return -1;
        }
        if (o.kind == 'e') {
            fragment = 1;
            break;
        }
        if (round_trip_fails(z))
            bad = 1;
        if (o.kind != 'o')
            break;  /* semantic: SQLite gives no tail; the statement parsed, the rest is not checked */
        if (o.tail == 0 || z[o.tail] == '\0')
            break;
        z += o.tail;
    }
    return bad ? -1 : fragment;
}

/* The catalogue TSV (store, counts, sites, features, template): the template is the last column,
 * one per line, verbatim. The file is read from outside this repo; nothing of it is copied in. */
static int cmd_catalogue(sqlite3 *db, const char *path)
{
    char *text = read_file(path);
    int n = 0, bad = 0, fragments = 0, filled = 0;

    if (!text) {
        fprintf(stderr, "cannot read %s\n", path);
        return 2;
    }
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t'), *sql = strrchr(line, '\t');
        if (!tab || !sql || strncmp(line, "store\t", 6) == 0)
            continue;
        *tab = '\0';
        n++;
        int r = catalogue_one(db, line, sql + 1, &filled);
        bad += r < 0;
        fragments += r > 0;
    }
    free(text);
    printf("catalogue: %d templates: %d parse and round-trip (%d with printf holes filled), "
           "%d fragments with SQLite's exact error, %d failing\n", n, n - bad - fragments, filled,
           fragments, bad);
    return n == 0 || bad != 0;
}

int main(int argc, char **argv)
{
    corpus c = {0};

    if (argc < 4) {
        fprintf(stderr, "usage: sql_oracle golden|diff FIXTURE CORPUS... | fuzz FIXTURE SEED N CORPUS...\n"
                        "       sql_oracle catalogue FIXTURE CATALOGUE.tsv\n");
        return 2;
    }
    sqlite3 *db = open_fixture(argv[2]);
    if (strcmp(argv[1], "catalogue") == 0) {
        int rc = cmd_catalogue(db, argv[3]);
        sqlite3_close(db);
        return rc;
    }
    int first = strcmp(argv[1], "fuzz") == 0 ? 5 : 3;
    for (int i = first; i < argc; i++)
        corpus_load(&c, argv[i]);
    int rc;
    if (strcmp(argv[1], "golden") == 0)
        rc = cmd_golden(db, &c);
    else if (strcmp(argv[1], "diff") == 0)
        rc = cmd_diff(db, &c);
    else
        rc = cmd_fuzz(db, &c, strtoull(argv[3], NULL, 10), atol(argv[4]));
    sqlite3_close(db);
    return rc;
}
