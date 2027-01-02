/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2027 David (Corey) Herrera */
/**
 * @file fz_main.c
 * @brief `idb_sqlfuzz`, the SQL grammar fuzzer (spec v2 §26.4; docs/testing.md).
 *
 * @status Test tool.
 * @issues None
 * @todo None
 *
 *   idb_sqlfuzz (--schema FILE.sql | --corpora NAME CORPUS... [--write-schema OUT.sql])
 *               [--seed N] [--cases N] [--seconds S] [--stmts N] [--work DIR] [--out DIR]
 *               [--attempts N]
 *   idb_sqlfuzz --schema FILE.sql --prepare TEMPLATES.txt
 *   idb_sqlfuzz --replay CASE.sql...
 *   idb_sqlfuzz --minimize CASE.sql OUT.sql [--work DIR] [--attempts N]
 *
 * Fuzzing: case k of seed s is generated from (s, k) alone, so `--seed s --cases k+1` replays
 * it. A case runs the schema, random data, then --stmts random statements; each plain SELECT
 * also runs through TLP and NoREC. The first difference ends the case: it is written to
 * OUT/<schema>-s<seed>-c<case>.sql and minimized to ...-min.sql. Schema statements the engine
 * refuses are left out (and listed). Exit 0 when no case differed, 1 otherwise, 2 on usage.
 *
 * Prepare: each template (one per line) prepares on both sides with the same outcome and message;
 * exit 0 or 1.
 *
 * Replay: every statement of each case file must match (the regression tests); exit 0 or 1.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fz.h"

static int usage(void)
{
    fprintf(stderr, "usage: idb_sqlfuzz (--schema FILE.sql | --corpora NAME CORPUS... [--write-schema OUT.sql])\n"
                    "                   [--seed N] [--cases N] [--seconds S] [--stmts N] [--work DIR] [--out DIR]\n"
                    "                   [--attempts N]\n"
                    "       idb_sqlfuzz --schema FILE.sql --prepare TEMPLATES.txt\n"
                    "       idb_sqlfuzz --replay CASE.sql...\n"
                    "       idb_sqlfuzz --minimize CASE.sql OUT.sql [--work DIR] [--attempts N]\n");
    return 2;
}

/* Refusal reasons, counted (the report lists them). */
typedef struct {
    char why[120];
    long n;
} reason;

static reason REASONS[64];
static int NREASONS;

static void count_reason(const char *why)
{
    for (int i = 0; i < NREASONS; i++) {
        if (strncmp(REASONS[i].why, why, sizeof REASONS[i].why - 1) == 0) {
            REASONS[i].n++;
            return;
        }
    }
    if (NREASONS < 64) {
        snprintf(REASONS[NREASONS].why, sizeof REASONS[NREASONS].why, "%s", why);
        REASONS[NREASONS++].n = 1;
    }
}

/* Keep the schema statements both sides run; report the rest. */
static int filter_schema(const fz_schema *in, fz_schema *out, const char *work)
{
    fz_case kept = {0};
    dbuf why = {0};
    int dropped = 0;

    for (int i = 0; i < in->nddl; i++) {
        fz_stats st = {0};
        fz_run *r = fz_run_open(work, &st);
        int ok = 1;
        for (int j = 0; j < kept.n && ok; j++)
            ok = fz_run_stmt(r, kept.sql[j], &why) == FZ_SAME;
        int v = ok ? fz_run_stmt(r, in->ddl[i], &why) : FZ_DIFF;
        if (v == FZ_SAME && fz_run_last_ok(r)) {
            fz_case_add(&kept, in->ddl[i]);
        } else {
            dropped++;
            printf("idb_sqlfuzz %s: schema statement left out (%s): %.160s\n", in->name,
                   v == FZ_SAME ? "fails on SQLite once others are out" : why.p ? why.p : "", in->ddl[i]);
        }
        fz_run_close(r);
    }
    int rc = fz_schema_from_ddl(out, in->name, kept.sql, kept.n);
    printf("idb_sqlfuzz %s: %d schema statements, %d left out, %d tables/views\n", in->name, in->nddl, dropped,
           out->nt);
    fz_case_free(&kept);
    dbuf_free(&why);
    return rc;
}

/* Prepare every template of file (one per line) on both sides against the schema: the catalogue's
 * templates, those the corpora never ran included. A template with a printf hole (%) is skipped. */
static int prepare_templates(const fz_schema *s, const char *file, const char *work)
{
    FILE *f = fopen(file, "r");
    char line[65536];
    fz_stats st = {0};
    dbuf why = {0};
    long same = 0, diff = 0, refused = 0, holes = 0;

    if (!f) {
        perror(file);
        return 2;
    }
    fz_run *r = fz_run_open(work, &st);
    for (int i = 0; i < s->nddl; i++)
        fz_run_stmt(r, s->ddl[i], &why);
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = 0;
        if (!n)
            continue;
        if (strchr(line, '%')) {
            holes++;
            continue;
        }
        int v = fz_run_prepare(r, line, &why);
        if (v == FZ_SAME) {
            same++;
        } else if (v == FZ_REFUSED) {
            refused++;
            count_reason(why.p);
        } else {
            diff++;
            printf("prepare differs: %s\n  %.300s\n", why.p, line);
        }
    }
    fclose(f);
    fz_run_close(r);
    dbuf_free(&why);
    printf("idb_sqlfuzz %s --prepare %s: %ld templates: %ld same, %ld refused, %ld differ, %ld with printf holes "
           "skipped: %s\n", s->name, file, same + diff + refused + holes, same, refused, diff, holes, diff ? "FAILED" : "ok");
    for (int i = 0; i < NREASONS; i++)
        printf("  refused %ld: %s\n", REASONS[i].n, REASONS[i].why);
    return diff ? 1 : 0;
}

static void save_finding(const char *out, const char *schema, uint64_t seed, long k, fz_case *c, const char *why,
                         const char *work, int attempts)
{
    char path[1400], head[1200];

    snprintf(head, sizeof head, "-- idb_sqlfuzz case: schema %s, seed %llu, case %ld\n-- %s\n", schema,
             (unsigned long long)seed, k, why);
    snprintf(path, sizeof path, "%s/%s-s%llu-c%ld.sql", out, schema, (unsigned long long)seed, k);
    fz_case_write(c, path, head);
    printf("idb_sqlfuzz: difference in case %ld: %s\n  written to %s\n", k, why, path);
    fz_minimize(work, c, attempts);
    snprintf(path, sizeof path, "%s/%s-s%llu-c%ld-min.sql", out, schema, (unsigned long long)seed, k);
    fz_case_write(c, path, head);
    printf("  minimized to %d statements: %s\n    %.300s\n", c->n, path, c->n ? c->sql[c->n - 1] : "");
}

static int replay(char **files, int n, const char *work)
{
    int bad = 0;

    for (int i = 0; i < n; i++) {
        fz_case c = {0};
        fz_stats st = {0};
        dbuf why = {0};
        if (fz_case_read(&c, files[i]) != 0)
            return 2;
        int at = fz_run_case(work, &c, &st, &why);
        if (at != -1) {
            printf("%s: statement %d: %s\n  %.300s\n", files[i], at + 1, why.p ? why.p : "",
                   at >= 0 ? c.sql[at] : "(refused)");
            bad = 1;
        }
        fz_case_free(&c);
        dbuf_free(&why);
    }
    printf("idb_sqlfuzz --replay: %d cases: %s\n", n, bad ? "FAILED" : "ok");
    return bad;
}

int main(int argc, char **argv)
{
    const char *prepare_file = NULL;
    const char *schema_file = NULL, *corpora_name = NULL, *write_schema = NULL, *work = "build/sqlfuzz/work",
               *out = "build/sqlfuzz/out";
    char **corpora = NULL;
    int ncorpora = 0, stmts = 40, attempts = 3000;
    long cases = -1, seconds = -1;
    uint64_t seed = 1;

    setvbuf(stdout, NULL, _IOLBF, 0); /* a crash keeps what was printed */
    if (argc >= 2 && strcmp(argv[1], "--replay") == 0)
        return argc > 2 ? replay(argv + 2, argc - 2, work) : usage();
    if (argc >= 4 && strcmp(argv[1], "--minimize") == 0) {
        for (int i = 4; i + 1 < argc; i += 2) {
            if (strcmp(argv[i], "--work") == 0)
                work = argv[i + 1];
            else if (strcmp(argv[i], "--attempts") == 0)
                attempts = atoi(argv[i + 1]);
            else
                return usage();
        }
        fz_case c = {0};
        if (fz_case_read(&c, argv[2]) != 0)
            return 2;
        fz_minimize(work, &c, attempts);
        int rc = fz_case_write(&c, argv[3], "-- idb_sqlfuzz: minimized\n");
        printf("idb_sqlfuzz --minimize: %d statements in %s\n", c.n, argv[3]);
        fz_case_free(&c);
        return rc ? 2 : 0;
    }
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (strcmp(a, "--schema") == 0 && more) schema_file = argv[++i];
        else if (strcmp(a, "--corpora") == 0 && more) {
            corpora_name = argv[++i];
            corpora = argv + i + 1;
            while (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) {
                i++;
                ncorpora++;
            }
        } else if (strcmp(a, "--write-schema") == 0 && more) write_schema = argv[++i];
        else if (strcmp(a, "--prepare") == 0 && more) prepare_file = argv[++i];
        else if (strcmp(a, "--seed") == 0 && more) seed = strtoull(argv[++i], NULL, 10);
        else if (strcmp(a, "--cases") == 0 && more) cases = atol(argv[++i]);
        else if (strcmp(a, "--seconds") == 0 && more) seconds = atol(argv[++i]);
        else if (strcmp(a, "--stmts") == 0 && more) stmts = atoi(argv[++i]);
        else if (strcmp(a, "--work") == 0 && more) work = argv[++i];
        else if (strcmp(a, "--out") == 0 && more) out = argv[++i];
        else if (strcmp(a, "--attempts") == 0 && more) attempts = atoi(argv[++i]);
        else return usage();
    }
    if (!!schema_file == !!corpora_name || (corpora_name && !ncorpora))
        return usage();
    if (cases < 0 && seconds < 0)
        cases = 100;

    fz_schema raw, s;
    if ((schema_file ? fz_schema_load_sql(&raw, schema_file) : fz_schema_load_corpora(&raw, corpora_name, corpora,
                                                                                      ncorpora)) != 0)
        return 2;
    if (write_schema) { /* a store's schema for a scheduled run: nothing else leaves the corpora */
        int rc = fz_schema_write(&raw, write_schema);
        printf("idb_sqlfuzz %s: %d schema statements written to %s\n", raw.name, raw.nddl, write_schema);
        fz_schema_free(&raw);
        return rc ? 2 : 0;
    }
    if (fz_mkdirs(work) != 0 || fz_mkdirs(out) != 0) {
        fprintf(stderr, "idb_sqlfuzz: cannot make %s or %s\n", work, out);
        return 2;
    }
    if (filter_schema(&raw, &s, work) != 0)
        return 2;
    if (prepare_file) {
        int rc = prepare_templates(&s, prepare_file, work);
        fz_schema_free(&s);
        fz_schema_free(&raw);
        return rc;
    }

    fz_stats st = {0};
    time_t start = time(NULL);
    long k = 0, found = 0;
    dbuf sql = {0}, why = {0}, pred = {0}, repro = {0};
    fz_parts parts = {0};
    for (; (cases < 0 || k < cases) && (seconds < 0 || time(NULL) - start < seconds); k++) {
        fz_gen *g = fz_gen_new(&s, seed * 1000003u + (uint64_t)k);
        fz_case c = {0};
        fz_run *r = fz_run_open(work, &st);
        int diff = 0, stop = 0;
        for (int i = 0; i < s.nddl; i++)
            fz_case_add(&c, s.ddl[i]);
        fz_gen_data(g, &c);
        for (int i = 0; i < c.n && !diff && !stop; i++) {
            int v = fz_run_stmt(r, c.sql[i], &why);
            if (v == FZ_DIFF) {
                fz_case_truncate(&c, i + 1); /* keep the statements up to it */
                diff = 1;
            } else if (v == FZ_REFUSED) {
                count_reason(why.p);
                stop = !fz_is_query(c.sql[i]);
            }
        }
        for (int i = 0; i < stmts && !diff && !stop; i++) {
            fz_gen_stmt(g, &sql, &parts);
            fz_case_add(&c, sql.p);
            int v = fz_run_stmt(r, sql.p, &why);
            if (v == FZ_PLAN && !fz_is_query(sql.p))
                break; /* a write SQLite and the engine end differently by design: the sides part here */
            if (v == FZ_REFUSED) {
                count_reason(why.p);
                stop = !fz_is_query(sql.p);
                continue;
            }
            if (v == FZ_DIFF) {
                diff = 1;
                break;
            }
            if (v == FZ_SAME && parts.plain) {
                fz_gen_pred(g, &parts, &pred);
                int w = fz_run_tlp(r, &parts, pred.p, &repro, &why);
                if (w == FZ_SAME && parts.from.n)
                    w = fz_run_norec(r, &parts, pred.p, &repro, &why);
                if (w == FZ_DIFF) {
                    fz_case_add(&c, repro.p);
                    diff = 1;
                }
            }
        }
        fz_run_close(r);
        if (diff) {
            found++;
            char w[600];
            snprintf(w, sizeof w, "%s", why.p ? why.p : "");
            save_finding(out, s.name, seed, k, &c, w, work, attempts);
        }
        fz_case_free(&c);
        fz_gen_free(g);
    }
    printf("idb_sqlfuzz %s: seed %llu, %ld cases in %lds, %ld statements (%ld reads, %ld writes, %ld errors), "
           "%ld planner-off, %ld TLP, %ld NoREC, %ld ties, %ld plan-dependent, %ld refused, %ld oracle-also, %ld differences: %s\n",
           s.name, (unsigned long long)seed, k, (long)(time(NULL) - start), st.stmts, st.selects, st.writes,
           st.errors, st.planoff, st.tlp, st.norec, st.ties, st.plandep, st.refused, st.tlp_oracle, found, found ? "FAILED" : "ok");
    for (int i = 0; i < NREASONS; i++)
        printf("  refused %ld: %s\n", REASONS[i].n, REASONS[i].why);
    fz_parts_free(&parts);
    dbuf_free(&sql);
    dbuf_free(&why);
    dbuf_free(&pred);
    dbuf_free(&repro);
    fz_schema_free(&s);
    fz_schema_free(&raw);
    return found ? 1 : 0;
}
