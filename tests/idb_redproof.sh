#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# Red proof for the test suites: each mutant breaks one line of the library in a copy of the
# tree (build/redproof/<name>/), rebuilds there, and runs the test that must catch it. The
# script fails if any mutant's test passes, or if a mutant's pattern no longer matches the
# source or the mutant does not build (either way it proves nothing).
#
#   tests/idb_redproof.sh              every mutant
#   tests/idb_redproof.sh NAME...      only these
#   CC=gcc-15 tests/idb_redproof.sh    any compiler make accepts
#
# Patterns are plain sed s/// expressions on one line (BSD and GNU sed both run them).

set -u
cd "$(git rev-parse --show-toplevel)" || exit 2

CC=${CC:-cc}
ROOT=build/redproof
only="$*"
caught=0
missed=0
stale=0

# m NAME FILE TEST SED_EXPR [SED_EXPR...]
m() {
	name=$1 file=$2 test=$3
	shift 3
	if [ -n "$only" ] && ! printf ' %s ' "$only" | grep -q " $name "; then
		return
	fi
	dir=$ROOT/$name
	rm -rf "$dir"
	mkdir -p "$dir"
	cp -R include src tests Makefile "$dir"/
	ln -s ../../../third_party "$dir/third_party"
	args=""
	for e in "$@"; do
		args="$args -e $(printf '%s' "$e" | sed "s/'/'\\\\''/g; s/^/'/; s/\$/'/")"
	done
	eval "sed $args \"\$file\"" > "$dir/$file.new"
	if cmp -s "$file" "$dir/$file.new"; then
		echo "STALE   $name: pattern no longer matches $file"
		stale=$((stale + 1))
		return
	fi
	mv "$dir/$file.new" "$dir/$file"
	if ! make -C "$dir" -s CC="$CC" "build/$(basename "$CC")/tests/$test" >"$dir/build.log" 2>&1; then
		echo "BROKEN  $name: the mutant does not build, so it proves nothing (see $dir/build.log)"
		stale=$((stale + 1))
		return
	fi
	mkdir -p "$dir/build/test-tmp"
	launch=""
	case $test in *multiproc) launch=tests/run_capped.sh ;; esac
	if (cd "$dir" && $launch "build/$(basename "$CC")/tests/$test" >test.log 2>&1); then
		echo "MISSED  $name: $test passed with the mutant"
		missed=$((missed + 1))
	else
		echo "CAUGHT  $name: $test failed ($(tail -1 "$dir/test.log"))"
		caught=$((caught + 1))
	fi
}

# keys
m key_int_sign src/idb_key.c test_idb_key \
	's/put_be64(b, (uint64_t)v->i ^ SIGN64);/put_be64(b, (uint64_t)v->i);/'
m key_no_escape src/idb_key.c test_idb_key \
	's/^        if (p\[i\] != 0x00)$/        if (1)/'
m key_real_negative src/idb_key.c test_idb_key \
	's/return (u & SIGN64) ? ~u : u ^ SIGN64;/return u ^ SIGN64;/'
# rows and schema
m row_no_default src/idb_row.c test_idb_row \
	's/row\[c\] = t->cols\[c\].dflt;/row[c] = (idb_val){0};/'
m row_no_default_diff src/idb_row.c test_idb_diff \
	's/row\[c\] = t->cols\[c\].dflt;/row[c] = (idb_val){0};/'
# log
m log_no_hash_check src/idb_log.c test_idb_log \
	's/idb_xxh64(buf + off, \*size - IDB_FRAME_TAIL_SIZE, 0))/idb_load_u64le(buf + off + *size - IDB_FRAME_TAIL_SIZE))/'
m log_no_frame_count src/idb_log.c test_idb_log \
	's/if (idb_load_u32le(f->payload + 24) != (uint32_t)p->n)/if (0)/'
m log_keeps_uncommitted src/idb_log.c test_idb_recover \
	's/rc = pending_add(&pend, &f);/rc = pending_add(\&pend, \&f); res->valid_end = off;/'
m log_no_torn_truncate src/idb_refresh.c test_idb_recover \
	's/if (torn \&\& writer) {/if (0 \&\& writer) {/'
m log_no_torn_truncate_txn src/idb_refresh.c test_idb_txn \
	's/if (torn \&\& writer) {/if (0 \&\& writer) {/'
m log_no_torn_truncate_refresh src/idb_refresh.c test_idb_refresh \
	's/if (torn \&\& writer) {/if (0 \&\& writer) {/'
m log_no_sync src/idb_txn.c test_idb_txn \
	's/        return io->fdatasync(io->ctx, log_fd);/        return 0;/'
m commit_no_clock src/idb_txn.c test_idb_txn \
	's/idb_log_commit(&b, seq, idb_wall_us(),/idb_log_commit(\&b, seq, 0,/'
# transactions
m next_id_not_logged src/idb_txn.c test_idb_txn \
	's/for (int i = 0; i < t->counters.n; i++) {/for (int i = 0; i < 0; i++) {/'
m no_read_your_writes src/idb_txn.c test_idb_diff \
	's/const idb_mem_rec \*ov = overlay_rec(t, key, klen), \*base = NULL/const idb_mem_rec *ov = NULL, *base = NULL/'
m no_snapshot src/idb_txn.c test_idb_diff \
	's/rc = gather(t, &it, key, klen, t->snap, &base, 0);/rc = gather(t, \&it, key, klen, UINT64_MAX, \&base, 0);/' \
	's/idb_mem_seek(t->db->mem, &it, key, klen, t->snap);/idb_mem_seek(t->db->mem, \&it, key, klen, UINT64_MAX);/'
m no_snapshot_txn src/idb_txn.c test_idb_txn \
	's/rc = gather(t, &it, key, klen, t->snap, &base, 0);/rc = gather(t, \&it, key, klen, UINT64_MAX, \&base, 0);/' \
	's/idb_mem_seek(t->db->mem, &it, key, klen, t->snap);/idb_mem_seek(t->db->mem, \&it, key, klen, UINT64_MAX);/'
m no_snapshot_threads src/idb_txn.c test_idb_threads \
	's/rc = gather(t, &it, key, klen, t->snap, &base, 0);/rc = gather(t, \&it, key, klen, UINT64_MAX, \&base, 0);/' \
	's/idb_mem_seek(t->db->mem, &it, key, klen, t->snap);/idb_mem_seek(t->db->mem, \&it, key, klen, UINT64_MAX);/'
m append_order src/idb_txn.c test_idb_diff \
	's/recs\[i\] = t->apps\[t->napps - 1 - i\]->val;/recs[i] = t->apps[i]->val;/' \
	's/lens\[i\] = t->apps\[t->napps - 1 - i\]->vlen;/lens[i] = t->apps[i]->vlen;/'
m put_new_no_check src/idb_txn.c test_idb_diff \
	's/    if (must_new) {/    if (must_new \&\& 0) {/'
m tombstone_ignored src/idb_txn.c test_idb_diff \
	's/        \*base = r->kind == IDB_VK_PUT ? r : NULL;/        if (r->kind == IDB_VK_TOMB) continue; *base = r;/'
m write_temps_pile_up src/idb_txn.c test_idb_txn \
	's/idb_arena_reset(&t->work);/;/'
m auto_key_no_bump src/idb_txn.c test_idb_txn \
	's/key->i <= counter_now(t, tab))/1)/'

# locking (spec §12)
m no_lock_in_write_txn src/idb_txn.c test_idb_multiproc \
	's/rc = idb_lock_take(db->io, db->lock_fd\[IDB_LOCK_WRITE\], deadline);/rc = (int)(0 * deadline);/'
m no_lock_in_write_txn_lock src/idb_txn.c test_idb_lock \
	's/rc = idb_lock_take(db->io, db->lock_fd\[IDB_LOCK_WRITE\], deadline);/rc = (int)(0 * deadline);/'
m lock_never_released src/idb_txn.c test_idb_lock \
	's/idb_lock_release(db->io, db->lock_fd\[IDB_LOCK_WRITE\]);/;/'
m lock_no_wait src/idb_lock.c test_idb_lock \
	's/        if (left <= 0)/        if (1)/'
m no_remote_check src/idb_db.c test_idb_lock \
	's/rc = idb_lock_check_local(io, db->dir);/rc = 0;/'
# manifest (spec §7.3, §11)
m manifest_no_hash src/idb_manifest.c test_idb_manifest \
	's/if (idb_load_u64le(p + n - 8) != idb_xxh64(p, n - 8, 0))/if (0)/'
m manifest_no_rules src/idb_manifest.c test_idb_manifest \
	's/        rc = check_rules(m);/        rc = 0 * check_rules(m);/'
m manifest_no_dir_fsync src/idb_manifest.c test_idb_manifest \
	's/rc = io->sync_dir(io->ctx, dir); \/\* MANIFEST/rc = 0; \/* MANIFEST/'
m current_no_dir_fsync src/idb_manifest.c test_idb_manifest \
	's/        rc = io->sync_dir(io->ctx, dir);$/        rc = 0;/'
m manifest_no_file_fsync src/idb_manifest.c test_idb_manifest \
	's/rc = full ? io->full_fsync(io->ctx, fd) : io->fsync(io->ctx, fd);/rc = 0 * full;/'
m manifests_never_deleted src/idb_manifest.c test_idb_manifest \
	's/            io->unlink(io->ctx, path); \/\* no sync/            (void)path; \/* no sync/'
m current_loose_parse src/idb_manifest.c test_idb_manifest \
	's/    if (g < 1 || strlen(want) != n - 1 || memcmp(want, text, n - 1) != 0)/    if (g < 1)/'
# refresh and catch-up (spec §9.2, §8.1 step 2)
m no_catch_up src/idb_txn.c test_idb_multiproc \
	's/        rc = idb_refresh(db, 1);/        rc = 0;/'
m no_catch_up_lock src/idb_txn.c test_idb_lock \
	's/        rc = idb_refresh(db, 1);/        rc = 0;/'
m reader_no_refresh src/idb_txn.c test_idb_refresh \
	's/        rc = idb_refresh(db, 0);/        rc = 0;/'
m stale_manifest src/idb_refresh.c test_idb_refresh \
	's/    if (current_moved(db, \&rc))/    if (db->cur_fd < 0 \&\& current_moved(db, \&rc))/'
m reader_cuts_tail src/idb_refresh.c test_idb_refresh \
	's/if (torn \&\& writer) {/if (torn + 0 * writer) {/'
m frozen_torn_accepted src/idb_refresh.c test_idb_refresh \
	's/            if (torn)$/            if (0)/'
m log_gap_accepted src/idb_refresh.c test_idb_refresh \
	's/            if (s->first_seq != db->last_seq + 1)/            if (0)/'
m log_dropped_accepted src/idb_refresh.c test_idb_refresh \
	's/        if (l->number != db->logs\[i\].number || l->first_seq != db->logs\[i\].first_seq ||/        if ((0 \&\& l->number) ||/'
m gen_back_accepted src/idb_refresh.c test_idb_refresh \
	's/    else if (m.gen < db->man.gen)/    else if (0)/'
m freeze_no_old_sync src/idb_refresh.c test_idb_refresh \
	's/        rc = sync_file(db, db->log_fd); /        rc = 0; /'
m freeze_no_log_dir_sync src/idb_refresh.c test_idb_refresh \
	's/        rc = io->sync_dir(io->ctx, path);/        rc = 0;/'
m never_freeze src/idb_refresh.c test_idb_refresh \
	's/    else if (db->log_end >= db->log_limit) {/    else if (0) {/'

echo "redproof: $caught caught, $missed missed, $stale stale or broken"
[ "$missed" -eq 0 ] && [ "$stale" -eq 0 ]
