/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file test_spawn.h
 * @brief Child processes for tests, under the hard rules of spec §14.1: a fixed cap
 *        (IDB_TEST_MAX_CHILDREN), a table of the pids this test spawned, signals only to a pid
 *        > 0 that is in the table, and a bounded wait that kills (from the table) what overruns.
 *
 * @status Used by test_idb_multiproc.
 * @issues None
 * @todo None
 *
 * A child is this same test binary, exec'd with argv[1] = "--idb-child" and IDB_TEST_CHILD =
 * the parent's pid; IDB_TEST_MAIN_CHILD (test_harness.h) checks both before anything else.
 * Only tests exec themselves; the library never does. Run spawning tests under a process limit
 * (tests/run_capped.sh).
 */
#ifndef IDB_TEST_SPAWN_H
#define IDB_TEST_SPAWN_H

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define IDB_TEST_MAX_CHILDREN 4

typedef struct {
    pid_t pid[IDB_TEST_MAX_CHILDREN]; /* 0 = free slot */
    int status[IDB_TEST_MAX_CHILDREN];
    int n;                            /* slots used (never more than the cap) */
} idb_test_children;

/* Spawn self (path self) as a child with args (NULL-terminated, at most 8) after --idb-child.
 * @return the slot index, or -1 (cap reached, bad path, fork failed) */
static inline int idb_test_spawn(idb_test_children *c, const char *self, const char *const *args)
{
    char *argv[11];
    char ppid[32];
    int na = 0;
    pid_t pid;

    if (c->n >= IDB_TEST_MAX_CHILDREN || !self || !strchr(self, '/'))
        return -1;
    argv[0] = (char *)self;
    argv[1] = (char *)"--idb-child";
    for (; args[na] && na < 8; na++)
        argv[2 + na] = (char *)args[na];
    if (args[na])
        return -1;
    argv[2 + na] = NULL;
    snprintf(ppid, sizeof ppid, "%ld", (long)getpid());
    fflush(NULL);
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        setenv("IDB_TEST_CHILD", ppid, 1);
        execv(self, argv);
        _exit(127); /* never fall through into the parent's code */
    }
    c->pid[c->n] = pid;
    c->status[c->n] = -1;
    return c->n++;
}

/* Signal a child, only if pid > 0 and it is one of ours (still running). */
static inline void idb_test_kill_child(idb_test_children *c, int slot)
{
    if (slot < 0 || slot >= c->n)
        return;
    if (c->pid[slot] > 0 && c->status[slot] == -1)
        kill(c->pid[slot], SIGKILL);
}

/* Wait for every child until timeout_s; then SIGKILL the ones still running and reap them.
 * @return the number of children that had to be killed */
static inline int idb_test_wait_all(idb_test_children *c, int timeout_s)
{
    time_t until = time(NULL) + timeout_s;
    int left = 0, killed = 0;

    for (int i = 0; i < c->n; i++)
        left += c->status[i] == -1;
    while (left > 0) {
        for (int i = 0; i < c->n; i++) {
            int st;
            pid_t r;

            if (c->status[i] != -1 || c->pid[i] <= 0)
                continue;
            r = waitpid(c->pid[i], &st, WNOHANG);
            if (r == c->pid[i] || (r < 0 && errno == ECHILD)) {
                c->status[i] = r == c->pid[i] ? st : 0x7f00;
                left--;
            }
        }
        if (left > 0 && time(NULL) >= until) {
            for (int i = 0; i < c->n; i++) {
                if (c->status[i] == -1) {
                    idb_test_kill_child(c, i);
                    killed++;
                }
            }
            for (int i = 0; i < c->n; i++) {
                int st = 0;

                if (c->status[i] == -1 && c->pid[i] > 0 && waitpid(c->pid[i], &st, 0) == c->pid[i])
                    c->status[i] = st;
                else if (c->status[i] == -1)
                    c->status[i] = 0x7f00;
            }
            break;
        }
        if (left > 0) {
            struct timespec ts = {0, 20000000L};

            nanosleep(&ts, NULL);
        }
    }
    return killed;
}

/* 1 when the child in slot exited normally with status 0. */
static inline int idb_test_child_ok(const idb_test_children *c, int slot)
{
    int st = c->status[slot];

    return st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

#endif /* IDB_TEST_SPAWN_H */
