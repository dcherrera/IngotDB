/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb_nosqlite.c
 * @brief The SQLite commands in the build without SQLite: they say how to get them.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "ingotdb_cli.h"

static int no_sqlite(char **argv, FILE *err)
{
    fprintf(err, "ingotdb: %s needs the build that links SQLite (make cli-sqlite)\n", argv[1]);
    return 2;
}

int idb_cli_import_sqlite(int argc, char **argv, FILE *out, FILE *err)
{
    (void)argc;
    (void)out;
    return no_sqlite(argv, err);
}

int idb_cli_verify_sqlite(int argc, char **argv, FILE *out, FILE *err)
{
    (void)argc;
    (void)out;
    return no_sqlite(argv, err);
}
