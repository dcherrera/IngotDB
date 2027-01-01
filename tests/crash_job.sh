#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# The scheduled make crash (spec §14.2, gate G-H): run from a copy of the tree (an argus
# schedule workset), build with the box's compiler, run make crash under a process limit, and
# leave crash.log (everything) and crash-summary.txt (the suites' last lines) for --collect.
#
#   sh tests/crash_job.sh [CC]        CC defaults to gcc

set -u
CC=${1:-gcc}
log=crash.log
{
	echo "crash_job: $(uname -srm), $(nproc 2>/dev/null || sysctl -n hw.ncpu) cpus, $CC: $($CC --version | head -1)"
	echo "crash_job: tree $(cat TREE 2>/dev/null || echo unknown)"
	start=$(date +%s)
	make -j2 CC="$CC" all && make CC="$CC" crash
	rc=$?
	echo "crash_job: exit $rc after $(( $(date +%s) - start )) s"
} >"$log" 2>&1
grep -E "^(kill|powerloss|corrupt|fuzz_driver|make crash|crash_job):|checks, [0-9]+ failed" "$log" >crash-summary.txt
tail -1 "$log"
grep -q "crash_job: exit 0 " "$log"
