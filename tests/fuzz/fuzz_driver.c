/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file fuzz_driver.c
 * @brief A main() for libFuzzer targets on boxes without clang's libFuzzer (gcc + ASan/UBSan):
 *        seeded mutation of seed files (byte edits, dictionary splices, cross-overs, truncation),
 *        each mutant run through LLVMFuzzerTestOneInput, for N seconds. Not coverage-guided; the
 *        coverage-guided runs use libFuzzer itself (make fuzz-sql).
 *
 * @status Active (make fuzz-sql-driver).
 * @issues None
 * @todo None
 *
 *   fuzz_driver SEED SECONDS DICT SEED_FILE...   prints the executions; a finding aborts (the
 *   sanitizers report it; an input over 10 s is saved to ./timeout-input first).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define FUZZ_MAX_INPUT 4096
#define INPUT_TIMEOUT_S 10

/* the input being run, for the watchdog (libFuzzer's -timeout): written out, then abort */
static const char *volatile current;
static volatile size_t current_len;

static void on_timeout(int sig)
{
    (void)sig;
    FILE *f = fopen("timeout-input", "wb");
    if (f) {
        fwrite((const void *)current, 1, current_len, f);
        fclose(f);
    }
    static const char msg[] = "fuzz_driver: input ran over the timeout, saved to timeout-input\n";
    if (write(2, msg, sizeof msg - 1) < 0) {
    }
    abort();
}

static void run_one(const char *p, size_t n)
{
    current = p;
    current_len = n;
    alarm(INPUT_TIMEOUT_S);
    LLVMFuzzerTestOneInput((const uint8_t *)p, n);
    alarm(0);
}

static uint64_t rng_state;

static uint64_t rnd(void)
{
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

typedef struct {
    char **v;
    size_t *len;
    int n;
} strings;

static void push(strings *s, const char *p, size_t n)
{
    s->v = realloc(s->v, sizeof *s->v * (size_t)(s->n + 1));
    s->len = realloc(s->len, sizeof *s->len * (size_t)(s->n + 1));
    if (!s->v || !s->len)
        exit(2);
    s->v[s->n] = malloc(n + 1);
    if (!s->v[s->n])
        exit(2);
    memcpy(s->v[s->n], p, n);
    s->v[s->n][n] = '\0';
    s->len[s->n++] = n;
}

static char *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    char *buf = malloc(1 << 20);
    *n = 0;
    if (!f || !buf) {
        if (f)
            fclose(f);
        free(buf);
        return NULL;
    }
    *n = fread(buf, 1, (1 << 20) - 1, f);
    buf[*n] = '\0';
    fclose(f);
    return buf;
}

/* libFuzzer dictionary lines: "token" */
static void load_dict(strings *d, const char *path)
{
    size_t n;
    char *text = read_file(path, &n);
    if (!text)
        return;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *a = strchr(line, '"'), *b = strrchr(line, '"');
        if (line[0] != '#' && a && b > a)
            push(d, a + 1, (size_t)(b - a - 1));
    }
    free(text);
}

static size_t mutate(char *buf, size_t n, const strings *seeds, const strings *dict)
{
    int edits = 1 + (int)(rnd() % 4);
    for (int e = 0; e < edits; e++) {
        size_t at = n ? rnd() % (n + 1) : 0;
        switch (rnd() % 6) {
        case 0: /* flip a byte */
            if (n)
                buf[at % n] = (char)rnd();
            break;
        case 1: /* delete a run */
            if (n) {
                size_t k = 1 + rnd() % 8, s = at % n;
                if (s + k > n)
                    k = n - s;
                memmove(buf + s, buf + s + k, n - s - k);
                n -= k;
            }
            break;
        case 2: /* insert a dictionary word */
        case 3:
            if (dict->n) {
                int w = (int)(rnd() % (uint64_t)dict->n);
                size_t k = dict->len[w];
                if (n + k + 1 < FUZZ_MAX_INPUT) {
                    memmove(buf + at + k + 1, buf + at, n - at);
                    memcpy(buf + at, dict->v[w], k);
                    buf[at + k] = ' ';
                    n += k + 1;
                }
            }
            break;
        case 4: { /* splice: our head + another seed's tail */
            int s = (int)(rnd() % (uint64_t)seeds->n);
            size_t from = seeds->len[s] ? rnd() % seeds->len[s] : 0;
            size_t k = seeds->len[s] - from;
            if (at + k >= FUZZ_MAX_INPUT)
                k = FUZZ_MAX_INPUT - at - 1;
            memcpy(buf + at, seeds->v[s] + from, k);
            n = at + k;
            break;
        }
        default: /* truncate */
            n = at;
            break;
        }
    }
    return n;
}

int main(int argc, char **argv)
{
    strings seeds = {0}, dict = {0};
    static char buf[FUZZ_MAX_INPUT + 64];

    if (argc < 5) {
        fprintf(stderr, "usage: fuzz_driver SEED SECONDS DICT SEED_FILE...\n");
        return 2;
    }
    uint64_t seed = strtoull(argv[1], NULL, 10);
    long seconds = atol(argv[2]);
    load_dict(&dict, argv[3]);
    for (int i = 4; i < argc; i++) {
        size_t n;
        char *t = read_file(argv[i], &n);
        if (t)
            push(&seeds, t, n < FUZZ_MAX_INPUT ? n : FUZZ_MAX_INPUT - 1);
        free(t);
    }
    if (!seeds.n)
        return 2;
    signal(SIGALRM, on_timeout);
    for (int i = 0; i < seeds.n; i++)
        run_one(seeds.v[i], seeds.len[i]);
    time_t end = time(NULL) + seconds;
    unsigned long long runs = 0;
    for (uint64_t round = 0; time(NULL) < end; round++) {
        rng_state = seed * 0x100000001b3ULL + round;  /* each input replays from (seed, round) */
        for (int k = 0; k < 1000; k++) {
            int s = (int)(rnd() % (uint64_t)seeds.n);
            size_t n = seeds.len[s];
            memcpy(buf, seeds.v[s], n);
            n = mutate(buf, n, &seeds, &dict);
            run_one(buf, n);
            runs++;
        }
    }
    printf("fuzz_driver: seed=%llu seconds=%ld runs=%llu seeds=%d dict=%d: no crash, no leak\n",
           (unsigned long long)seed, seconds, runs, seeds.n, dict.n);
    for (int i = 0; i < seeds.n; i++)
        free(seeds.v[i]);
    for (int i = 0; i < dict.n; i++)
        free(dict.v[i]);
    free(seeds.v);
    free(seeds.len);
    free(dict.v);
    free(dict.len);
    return 0;
}
