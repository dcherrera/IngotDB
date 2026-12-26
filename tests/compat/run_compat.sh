#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# Run compat_calls built against the SQLite oracle and against idb_sqlite_compat.h, each in a
# fresh work directory, and require identical transcripts (tests/compat/compat_calls.c).
#   run_compat.sh <oracle bin> <ingotdb bin> <work dir> [launcher]
set -eu
ora=$1 idb=$2 work=$3 run=${4:-}
rm -rf "$work"
mkdir -p "$work/oracle" "$work/ingotdb"
$run "$ora" "$work/oracle" > "$work/oracle.txt"
$run "$idb" "$work/ingotdb" > "$work/ingotdb.txt"
if ! diff -u "$work/oracle.txt" "$work/ingotdb.txt" > "$work/diff.txt"; then
    head -80 "$work/diff.txt"
    echo "compattest: transcripts differ ($(grep -c '^[-+][^-+]' "$work/diff.txt") lines; $work/diff.txt)" >&2
    exit 1
fi
echo "compattest: $(wc -l < "$work/oracle.txt" | tr -d ' ') transcript lines identical (SQLite 3.54.0 vs IngotDB)"
