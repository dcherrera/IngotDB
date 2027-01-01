#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# The scheduled 30-minute parser fuzz (spec §23.1.1, Phase 11 Test): run from a copy of the tree
# (an argus schedule workset), build fuzz_driver + the parser target with the box's gcc (ASan +
# UBSan + LSan), fuzz for FUZZ_SECONDS, and leave fuzz.log and fuzz-summary.txt for --collect.
#
#   sh tests/fuzz/parse_fuzz_job.sh [SEED] [SECONDS] [CC]     defaults: 1, 1800, gcc

set -u
SEED=${1:-1}
SECONDS_RUN=${2:-1800}
CC=${3:-gcc}
log=fuzz.log
{
	echo "parse_fuzz_job: $(uname -srm), $(nproc 2>/dev/null || sysctl -n hw.ncpu) cpus, $CC: $($CC --version | head -1)"
	echo "parse_fuzz_job: tree $(cat TREE 2>/dev/null || echo unknown), seed $SEED, $SECONDS_RUN s"
	start=$(date +%s)
	make CC="$CC" build/fuzz/seeds/.done >/dev/null
	timer=""
	[ -x /usr/bin/time ] && /usr/bin/time -v true >/dev/null 2>&1 && timer="/usr/bin/time -v"
	$timer make CC="$CC" fuzz-sql-driver FUZZ_SEED="$SEED" FUZZ_SECONDS="$SECONDS_RUN"
	rc=$?
	echo "parse_fuzz_job: exit $rc after $(( $(date +%s) - start )) s"
} >"$log" 2>&1
grep -E "^(parse_fuzz_job|fuzz_driver):|ERROR|runtime error|SUMMARY|Maximum resident" "$log" >fuzz-summary.txt
tail -1 "$log"
grep -q "parse_fuzz_job: exit 0 " "$log"
