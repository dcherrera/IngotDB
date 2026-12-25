#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# redproof.sh: the harness must fail on purpose (spec §26.5.1). Replays the public corpora with
# the oracle as a and each perturbation as b, and expects every one caught (red), except
# pert-reorder, which must be reported order-dependent and NOT fail. Then the clock pin: the
# clock corpus reproduces its recorded 'now' rows only while the pin is on.
#
#   sh tests/diff/redproof.sh <idb_difftest> <work_dir> [run_prefix]
# Prints one line per check; exits 1 if any check is not met.
set -u
BIN=$1
WORK=$2
RUN=${3:-}
CORPUS=tests/diff/corpus
fail=0

check() { # name expect args...
    name=$1 expect=$2
    shift 2
    out=$($RUN "$BIN" --work "$WORK/$name" --max-report 1 --expect "$expect" "$@" 2>&1)
    rc=$?
    last=$(printf '%s\n' "$out" | tail -1)
    first=$(printf '%s\n' "$out" | grep -E ': (mismatch|order-dependent|fidelity): ' | head -1)
    if [ $rc -eq 0 ]; then
        printf 'redproof: %s: expect %s: ok: %s\n' "$name" "$expect" "${first:-$last}"
    else
        printf 'redproof: %s: expect %s: NOT MET: %s\n' "$name" "$expect" "$last" >&2
        printf '%s\n' "$out" >&2
        fail=1
    fi
}

for p in pert-like pert-lower pert-coalesce pert-droplast pert-swap pert-null-empty \
         pert-changes pert-extcode pert-realbit; do
    check "$p" red -a sqlite -b "$p" "$CORPUS"/*.sqlrec
done
check pert-reorder orderdep -a sqlite -b pert-reorder "$CORPUS"/*.sqlrec
check dump-caught red --dump txn -a sqlite -b pert-lower "$CORPUS"/dumponly.sqlrec
check dump-off green --dump none -a sqlite -b pert-lower "$CORPUS"/dumponly.sqlrec
check clock-pinned green --strict-fidelity "$CORPUS"/clock.sqlrec
check seed-and-new-file green --strict-fidelity "$CORPUS"/twoconn.sqlrec
check clock-unpinned red --strict-fidelity --no-clock-pin "$CORPUS"/clock.sqlrec

if [ $fail -ne 0 ]; then
    echo "redproof: FAILED" >&2
    exit 1
fi
echo "redproof: every perturbation caught"
