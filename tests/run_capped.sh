#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# Run a test that spawns processes under a per-user process limit (spec §14.1): the processes
# running now + 200, so even a runaway spawn loop stops at the cap.
#
#   tests/run_capped.sh [launcher...] build/<config>/tests/test_idb_multiproc [args]

set -u
n=$(ps -A 2>/dev/null | wc -l)
[ "$n" -gt 1 ] || n=$(ls -d /proc/[0-9]* 2>/dev/null | wc -l)
[ "$n" -gt 1 ] || { echo "run_capped: cannot count processes" >&2; exit 2; }
cap=$((n + 200))
hard=$(ulimit -H -u)
if [ "$hard" != unlimited ] && [ "$cap" -gt "$hard" ]; then
	cap=$hard
fi
ulimit -u "$cap" || { echo "run_capped: ulimit -u $cap failed" >&2; exit 2; }
exec "$@"
