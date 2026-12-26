/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_sql_vdbe.c
 * @brief The Phase 14b VM's expression code against SQLite's recorded results and against the
 *        12a tree evaluator, without SQLite: every tests/sql/expr golden case and the recorded
 *        fuzz digest run through a real SQL table and compiled code (expr_vm.c); more fuzz seeds
 *        must give the evaluator's results statement for statement.
 *
 * @status Active
 * @issues None
 * @todo None
 */
#include <dirent.h>

#include "test_harness.h"

#include "sql/expr_run.h"

#define EXPR_DIR "tests/sql/expr"

static char *slurp(const char *path)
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

/* Golden cases the 12a evaluator refuses but the VM runs (Phase 15 subqueries): SQLite's answer. */
static const char *const vm_answers[][2] = {
    {"SELECT (SELECT 1)", "ok[i:1]"},
    {"SELECT EXISTS (SELECT 1)", "ok[i:1]"},
    {"SELECT 1 IN (SELECT 1)", "ok[i:1]"},
};

static const char *vm_want(const char *sql, const char *want)
{
    for (size_t i = 0; i < sizeof vm_answers / sizeof vm_answers[0]; i++) {
        if (strcmp(vm_answers[i][0], sql) == 0)
            return vm_answers[i][1];
    }
    return want;
}

static int check_golden(const char *path, er_vm *vm, const er_table *t)
{
    char *text = slurp(path);
    er_buf out = {0};
    int cases = 0, shown = 0;

    CHECK(text != NULL);
    if (!text)
        return 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab = 0;
        er_vm_env(vm, t);
        er_run_vm(vm, tab + 1, NULL, 0, &out);
        cases++;
        const char *want = vm_want(tab + 1, line);
        if (strcmp(out.z, want) != 0) {
            CHECK(0);
            if (shown++ < 10)
                fprintf(stderr, "%s: %s\n  want %s\n  got  %s\n", path, tab + 1, want, out.z);
        }
    }
    er_buf_free(&out);
    free(text);
    return cases;
}

/* The fuzz stream through the VM. vs_tree: compare each statement with the evaluator instead
 * of hashing. Returns the digest (or the number of differences when vs_tree). */
static uint64_t fuzz_run(const char *dir, uint64_t seed, long n, int vs_tree)
{
    er_rng r = {seed};
    er_fuzz f;
    er_buf out = {0}, ref = {0};
    uint64_t h = 0xcbf29ce484222325u, bad = 0;
    er_vm *vm = er_vm_new(dir);
    er_table_sink sink = er_vm_sink(vm);

    CHECK(vm != NULL);
    if (!vm)
        return 0;
    er_fuzz_init(&f);
    for (long i = 0; i < n; i++) {
        er_fuzz_next(&f, &r, i, &sink);
        er_vm_env(vm, &f.t);
        er_run_vm(vm, f.sql.z, f.params, f.nparams, &out);
        if (vs_tree) {
            er_run_ingot(f.sql.z, &f.t, f.params, f.nparams, &ref);
            if (strcmp(out.z, ref.z) != 0 && bad++ < 5)
                fprintf(stderr, "seed %llu #%ld: %s\n  tree %s\n  vm   %s\n", (unsigned long long)seed, i,
                        f.sql.z, ref.z, out.z);
        }
        h = er_fnv(h, f.sql.z, f.sql.n);
        h = er_fnv(h, out.z, out.n);
    }
    er_buf_free(&out);
    er_buf_free(&ref);
    er_fuzz_free(&f);
    er_vm_free(vm);
    return vs_tree ? bad : h;
}

static void check_digests(const char *dir)
{
    char *text = slurp(EXPR_DIR "/digests.txt");
    char kind[16];
    unsigned long long seed, want;
    long n;
    int checked = 0;

    CHECK(text != NULL);
    for (char *line = text ? strtok(text, "\n") : NULL; line; line = strtok(NULL, "\n")) {
        if (line[0] == '#' || sscanf(line, "%15s %llu %ld %llx", kind, &seed, &n, &want) != 4 ||
            strcmp(kind, "fuzz") != 0)
            continue;
        uint64_t got = fuzz_run(dir, seed, n, 0);
        checked++;
        if (got != want) {
            CHECK(0);
            fprintf(stderr, "vm digest fuzz %llu %ld: want %016llx got %016llx\n", seed, n, want,
                    (unsigned long long)got);
        }
    }
    CHECK(checked > 0);
    free(text);
}

IDB_TEST_MAIN("test_sql_vdbe")
{
    const char *dir = idb_test_dir("test_sql_vdbe");
    er_table t;
    char err[512];
    char *fixture = slurp(EXPR_DIR "/fixture.sql");
    er_vm *vm = er_vm_new(dir);
    int cases = 0;
    long nseeds = (long)idb_test_arg_u64("--seeds", 4);

    er_pin_time();
    CHECK(vm != NULL);
    er_table_init(&t);
    CHECK(fixture != NULL);
    if (fixture && (er_table_load(&t, fixture, err, sizeof err) != 0 || er_vm_load(vm, fixture, err, sizeof err) != 0)) {
        CHECK(0);
        fprintf(stderr, "fixture: %s\n", err);
    }
    free(fixture);
    DIR *d = opendir(EXPR_DIR "/golden");
    CHECK(d != NULL);
    for (struct dirent *e; d && vm && (e = readdir(d)) != NULL;) {
        size_t n = strlen(e->d_name);
        char path[512];
        if (n < 8 || strcmp(e->d_name + n - 7, ".expect") != 0)
            continue;
        snprintf(path, sizeof path, "%s/golden/%s", EXPR_DIR, e->d_name);
        cases += check_golden(path, vm, &t);
    }
    if (d)
        closedir(d);
    CHECK(cases > 0);
    er_vm_free(vm);
    er_table_free(&t);
    check_digests(dir);
    for (long s = 0; s < nseeds; s++)
        CHECK_EQ_INT(fuzz_run(dir, 1000 + (uint64_t)s, 5000, 1), 0);
    printf("test_sql_vdbe: %d golden cases, digest, %ld seeds vs the evaluator\n", cases, nseeds);
    return 0;
}
