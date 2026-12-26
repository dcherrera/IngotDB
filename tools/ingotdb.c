/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb.c
 * @brief The ingotdb command-line tool (docs/cli.md).
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "ingotdb_cli.h"

int main(int argc, char **argv)
{
    return idb_cli_run(argc, argv, stdout, stderr);
}
