/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb_cli.h
 * @brief The ingotdb command-line tool as a library call, so tests run every command in their
 *        own process (no child processes): check, dump, stats, compact, snapshot, sql,
 *        import-sqlite, verify-against-sqlite (docs/cli.md).
 *
 * @status Complete. import-sqlite and verify-against-sqlite exist only in the build that links
 *         SQLite (make cli-sqlite); the plain build says so and exits 2.
 * @issues None
 * @todo None
 */
#ifndef INGOTDB_CLI_H
#define INGOTDB_CLI_H

#include <stdio.h>

/** Run one command (argv[0] = the program name). Output to out, errors to err.
 *  @return the exit status: 0 ok, 1 the check/compare found a difference or failed, 2 usage */
int idb_cli_run(int argc, char **argv, FILE *out, FILE *err);

/** The SQLite commands (ingotdb_sqlite.c, or the stub without SQLite). */
int idb_cli_import_sqlite(int argc, char **argv, FILE *out, FILE *err);
int idb_cli_verify_sqlite(int argc, char **argv, FILE *out, FILE *err);

/** ingotdb sql (ingotdb_sql.c); its prompt reads idb_cli_set_input's file (NULL = stdin). */
int idb_cli_sql(int argc, char **argv, FILE *out, FILE *err);
void idb_cli_set_input(FILE *in);

/** import-sqlite --schema and verify-against-sqlite --schema (ingotdb_sqlite_sql.c). */
int idb_cli_import_schema(int argc, char **argv, FILE *out, FILE *err);
int idb_cli_verify_schema(int argc, char **argv, FILE *out, FILE *err);

/** One value as a dump field: \N for NULL, ints, reals (%.17g), text with \t \n \r \\ escaped,
 *  blobs as x'<hex>'. */
void idb_cli_put_field(FILE *out, int type, long long i, double r, const void *p, size_t len);

#endif /* INGOTDB_CLI_H */
