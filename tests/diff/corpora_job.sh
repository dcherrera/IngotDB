#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# A scheduled store-corpus replay (docs/difftest.md): run from a copy of the tree (an argus
# schedule workset) with the private corpora beside it in CORPORA/<store>/*.sqlrec; build
# idb_difftest with the box's compiler, replay every store on the ingotdb backend, planner-off,
# and with every temporary forced to spill (IDB_DIFF_SPILL=1). Leaves corpora.log (everything)
# and corpora-summary.txt (one total line per store and run, the backends' counts) for --collect.
# The corpora are never committed here.
#
#   sh tests/diff/corpora_job.sh CORPORA [CC]        CC defaults to gcc

set -u
CORPORA=${1:?usage: corpora_job.sh CORPORA [CC]}
CC=${2:-gcc}
log=corpora.log
sum=corpora-summary.txt
: >"$sum"
{
	echo "corpora_job: $(uname -srm), $(nproc 2>/dev/null || sysctl -n hw.ncpu) cpus, $CC: $($CC --version | head -1)"
	echo "corpora_job: tree $(cat TREE 2>/dev/null || echo unknown)"
	start=$(date +%s)
	make -j2 CC="$CC" "build/$(basename "$CC")/idb_difftest"
} >"$log" 2>&1 || { echo "corpora_job: exit 2 (build)" | tee -a "$log"; exit 2; }
bin=build/$(basename "$CC")/idb_difftest
bad=0
for store in "$CORPORA"/*/; do
	store=$(basename "$store")
	for run in ingotdb planoff spill; do
		be=ingotdb spill=""
		[ "$run" = planoff ] && be=ingotdb-planoff
		[ "$run" = spill ] && spill=1
		rm -rf "build/corpora-work/$store-$run"
		t0=$(date +%s)
		IDB_DIFF_SPILL=$spill "$bin" -a sqlite -b "$be" --work "build/corpora-work/$store-$run" --expect any \
			"$CORPORA/$store"/*.sqlrec >"build/corpora-$store-$run.out" 2>"build/corpora-$store-$run.err"
		rc=$?
		[ $rc -eq 0 ] || bad=1
		{
			echo "== $store $run: rc $rc, $(( $(date +%s) - t0 )) s"
			cat "build/corpora-$store-$run.out" "build/corpora-$store-$run.err"
		} >>"$log"
		echo "$store $run rc=$rc $(tail -1 "build/corpora-$store-$run.out")" >>"$sum"
		awk -v s="$store $run" '/engine executions/ { e += $2; u += $6 }
			/statements spilled/ { sp += $(NF-2) }
			END { printf "%s: %d engine executions, %d shadowed unsupported, %d statements spilled\n", s, e, u, sp }' \
			"build/corpora-$store-$run.err" >>"$sum"
		find "build/corpora-work/$store-$run" -path '*/tmp/*' -print | head -3 | sed "s|^|$store $run leftover spill: |" >>"$sum"
		rm -rf "build/corpora-work/$store-$run"
	done
done
echo "corpora_job: exit $bad after $(( $(date +%s) - start )) s" | tee -a "$log" >>"$sum"
tail -1 "$sum"
[ $bad -eq 0 ]
