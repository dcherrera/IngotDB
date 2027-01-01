#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# Gate G-H's red proof (spec §14.2 suite 6): each of the spec's ten safety-step mutants, as the
# make redproof mutants that break that step, must make a test fail. Runs tests/idb_redproof.sh
# on them and prints one markdown table row per spec mutant (for results/crash_gate.md). Exit 0
# only when every one is caught and none is stale.
#
#   tests/idb_mutants.sh              every gate mutant
#   CC=gcc-15 tests/idb_mutants.sh    any compiler make accepts

set -u
cd "$(git rev-parse --show-toplevel)" || exit 2

# spec mutant | redproof mutants (space separated)
GATE='skip the log fsync|log_no_sync log_no_sync_powerloss
skip the dir fsync after a manifest rename|manifest_no_dir_fsync current_no_dir_fsync manifest_no_dir_fsync_powerloss current_no_dir_fsync_powerloss
rename the manifest before the segment fsync|shard_no_fsync_powerloss seal_no_seg_dir_sync seal_no_seg_dir_sync_powerloss
install before writing the dictionary|compact_dict_not_written dict_no_fsync_powerloss
skip the frame hash check|log_no_hash_check log_no_hash_check_corrupt
skip the torn-tail truncate|log_no_torn_truncate log_no_torn_truncate_txn log_no_torn_truncate_refresh
take no LOCK in the write txn|no_lock_in_write_txn no_lock_in_write_txn_lock
read a stale manifest in catch-up|stale_manifest
drop tombstones too early in compaction|compact_tombs_too_early compact_tombs_too_early_diff
reuse a next_id after a crash|next_id_not_logged next_id_not_logged_kill seal_reuses_next_id'

names=$(printf '%s\n' "$GATE" | cut -d'|' -f2 | tr '\n' ' ')
out=build/redproof/gate.log
mkdir -p build/redproof
tests/idb_redproof.sh $names >"$out" 2>&1
cat "$out" >&2

fail=0
echo "| Spec mutant (§14.2 suite 6) | Mutants | Result |"
echo "|---|---|---|"
printf '%s\n' "$GATE" | while IFS='|' read -r what list; do
	cells="" bad=0
	for n in $list; do
		line=$(grep -E "^(CAUGHT|MISSED|STALE|BROKEN) +$n:" "$out" | head -1)
		case $line in
		CAUGHT*) t=$(printf '%s' "$line" | sed 's/^CAUGHT *[^:]*: \([^ ]*\) failed.*/\1/')
			cells="$cells \`$n\` ($t)" ;;
		*) cells="$cells \`$n\` (**${line%% *}**)"; bad=1 ;;
		esac
	done
	[ "$bad" = 0 ] && r="caught" || r="**NOT caught**"
	echo "| $what |$cells | $r |"
done
grep -q -E "^(MISSED|STALE|BROKEN) " "$out" && fail=1
tail -1 "$out" >&2
exit $fail
