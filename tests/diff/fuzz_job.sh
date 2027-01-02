#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2027 David (Corey) Herrera
#
# The scheduled make difffuzz (spec v2 §26.6, gate G-Q): run from a copy of the tree (an argus
# schedule workset), build idb_sqlfuzz with the box's compiler, fuzz each schema for SECONDS, and
# leave fuzz-TAG.log (everything), fuzz-TAG.txt (one line per schema) and fuzz-out-TAG/ (every
# finding, as written and minimized) for --collect, TAG the first schema's name (jobs on one box
# share the workset's directory). A store's schema is a file idb_sqlfuzz --write-schema
# made from its private corpora: CREATE statements only, never a row of them. The data is
# synthetic: the fuzzer's own.
#
#   sh tests/diff/fuzz_job.sh CC SECONDS SEED SCHEMA.sql...

set -u
CC=${1:?usage: fuzz_job.sh CC SECONDS SEED SCHEMA.sql...}
SECONDS_EACH=${2:?seconds}
SEED=${3:?seed}
shift 3
# its own build directory: jobs on one box share the workset's copy of the tree
B=build/fuzzjob-$$
TAG=$(basename "$1" .sql)
log=fuzz-$TAG.log
sum=fuzz-$TAG.txt
: >"$sum"
{
	echo "fuzz_job: $(uname -srm), $(nproc 2>/dev/null || sysctl -n hw.ncpu) cpus, $CC: $($CC --version | head -1)"
	echo "fuzz_job: tree $(cat TREE 2>/dev/null || echo unknown), seed $SEED, $SECONDS_EACH s per schema"
	make -j2 CC="$CC" B="$B" "$B/idb_sqlfuzz"
} >"$log" 2>&1 || { echo "fuzz_job: exit 2 (build)" | tee -a "$log"; exit 2; }
bin=$B/idb_sqlfuzz
start=$(date +%s)
bad=0
for s in "$@"; do
	"$bin" --schema "$s" --seed "$SEED" --seconds "$SECONDS_EACH" --work build/fuzz-work-$$ --out fuzz-out-$TAG >>"$log" 2>&1
	rc=$?
	[ $rc -eq 0 ] || bad=1
	echo "$(basename "$s") rc=$rc $(grep "^idb_sqlfuzz $(basename "$s"):.*cases in" "$log" | tail -1)" >>"$sum"
done
rm -rf build/fuzz-work-$$ "$B"
echo "fuzz_job: exit $bad after $(( $(date +%s) - start )) s" | tee -a "$log" >>"$sum"
tail -1 "$sum"
[ $bad -eq 0 ]
