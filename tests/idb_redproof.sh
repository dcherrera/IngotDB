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
	's/    uint64_t seq = t->snap + 1, off, now = idb_wall_us();/    uint64_t seq = t->snap + 1, off, now = 0;/'
# transactions
m next_id_not_logged src/idb_txn.c test_idb_txn \
	's/for (int i = 0; i < t->counters.n; i++) {/for (int i = 0; i < 0; i++) {/'
m no_read_your_writes src/idb_read.c test_idb_diff \
	's/    const idb_mem_rec \*ov = overlay_rec(t, key, klen);/    const idb_mem_rec *ov = 0 ? overlay_rec(t, key, klen) : NULL;/'
m no_snapshot src/idb_read.c test_idb_diff \
	's/rc = push_mem(v->mem, key, klen, t->snap, r, a);/rc = push_mem(v->mem, key, klen, UINT64_MAX, r, a);/' \
	's/rc = push_seg(v->segs\[i\], key, klen, t->snap, r, a);/rc = push_seg(v->segs[i], key, klen, UINT64_MAX, r, a);/'
m no_snapshot_txn src/idb_read.c test_idb_txn \
	's/rc = push_mem(v->mem, key, klen, t->snap, r, a);/rc = push_mem(v->mem, key, klen, UINT64_MAX, r, a);/' \
	's/rc = push_seg(v->segs\[i\], key, klen, t->snap, r, a);/rc = push_seg(v->segs[i], key, klen, UINT64_MAX, r, a);/'
m no_snapshot_threads src/idb_read.c test_idb_threads \
	's/rc = push_mem(v->mem, key, klen, t->snap, r, a);/rc = push_mem(v->mem, key, klen, UINT64_MAX, r, a);/' \
	's/rc = push_seg(v->segs\[i\], key, klen, t->snap, r, a);/rc = push_seg(v->segs[i], key, klen, UINT64_MAX, r, a);/'
m append_order src/idb_read.c test_idb_diff \
	's/recs\[i\] = r->apps\[r->napps - 1 - i\];/recs[i] = r->apps[i];/' \
	's/lens\[i\] = r->alens\[r->napps - 1 - i\];/lens[i] = r->alens[i];/'
m put_new_no_check src/idb_txn.c test_idb_diff \
	's/        if (rc < 0 || (rc > 0 \&\& must_new))/        if (rc < 0)/'
m tombstone_ignored src/idb_read.c test_idb_diff \
	's/        r->state = 2;/        return 0;/'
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
	's/    return rows ? IDB_ECORRUPT : 0;/    return 0 * rows;/'
m gen_back_accepted src/idb_refresh.c test_idb_refresh \
	's/    else if (m.gen < db->man.gen || /    else if ((0 \&\& m.gen < db->man.gen) || /'
m freeze_no_old_sync src/idb_refresh.c test_idb_refresh \
	's/        rc = sync_file(db, db->log_fd); /        rc = 0; /'
m freeze_no_log_dir_sync src/idb_refresh.c test_idb_refresh \
	's/        rc = io->sync_dir(io->ctx, path);/        rc = 0;/'
m never_freeze src/idb_refresh.c test_idb_refresh \
	's/    else if (freeze_due(db, idb_wall_us())) {/    else if (0 \&\& freeze_due(db, idb_wall_us())) {/'

# segments, cache, read path, scans (Phase 4)
m seg_no_block_check src/idb_seg_read.c test_idb_seg \
	's/    const idb_seg_blockdir \*d = &s->dir\[blk\];/    const idb_seg_blockdir *d = \&s->dir[blk]; if (d) return 0;/'
m seg_no_file_hash src/idb_seg_read.c test_idb_seg \
	's/    rc = idb_xxh64(map, (size_t)st.size, 0) == e->xxh64 ? 0 : IDB_ECORRUPT;/    rc = 0;/'
m seg_seek_one_block src/idb_seg_read.c test_idb_seg \
	's/    while ((c->i = key ? idb_seg_block_seek(c->b, key, klen, seq) : 0) ==/    for (c->i = key ? idb_seg_block_seek(c->b, key, klen, seq) : 0; c->i ==/' \
	's/           idb_seg_block_nrec(c->b)) {/           idb_seg_block_nrec(c->b); c->i = 0) {/'
m bloom_false_negative src/idb_seg_read.c test_idb_seg \
	's/        uint32_t bit = idb_bloom_bit(h, k, s->bloom_bits);/        uint32_t bit = idb_bloom_bit(h + 1, k, s->bloom_bits);/'
m bloom_false_negative_diff src/idb_seg_read.c test_idb_diff \
	's/        uint32_t bit = idb_bloom_bit(h, k, s->bloom_bits);/        uint32_t bit = idb_bloom_bit(h + 1, k, s->bloom_bits);/'
m cache_evicts_pinned src/idb_cache.c test_idb_cache \
	's/        if (b->refs == 0) {/        if (1) {/'
m cache_evicts_newest src/idb_cache.c test_idb_cache \
	's/    idb_cblock \*b = c->tail;/    idb_cblock *b = c->head;/'
m read_skips_segments src/idb_read.c test_idb_diff \
	's/    for (int i = 0; rc == 0 \&\& i < v->nsegs; i++)/    for (int i = 0; rc == 0 \&\& i < 0 * v->nsegs; i++)/'
m scan_skips_segments src/idb_iter.c test_idb_iter \
	's/    for (int i = 0; i < v->nsegs; i++) {/    for (int i = 0; i < 0 * v->nsegs; i++) {/'
m scan_no_upper_bound src/idb_iter.c test_idb_iter \
	's/                        : it->hi.len \&\& idb_key_cmp(best.key, best.klen, it->hi.p,/                        : 0 \&\& idb_key_cmp(best.key, best.klen, it->hi.p,/'
m scan_no_upper_bound_diff src/idb_iter.c test_idb_diff \
	's/                        : it->hi.len \&\& idb_key_cmp(best.key, best.klen, it->hi.p,/                        : 0 \&\& idb_key_cmp(best.key, best.klen, it->hi.p,/'
# sealing (spec §9.3)
m seal_drops_appends src/idb_seal.c test_idb_seal \
	's/    if (res->napps == 0)/    if (1)/'
m seal_drops_appends_diff src/idb_seal.c test_idb_diff \
	's/    if (res->napps == 0)/    if (1)/'
m seal_no_schema_fold src/idb_seal.c test_idb_seal \
	's/    idb_schema_encode(f->schema, \&sb);/    idb_buf_put(\&sb, m->schema, m->nschema);/'
m seal_reuses_next_id src/idb_seal.c test_idb_seal \
	's/    for (int i = 0; i < f->ids.n; i++) { \/\* increasing table id, as the format requires \*\//    for (int i = 0; i < 0; i++) {/'
m seal_no_seg_dir_sync src/idb_seal.c test_idb_seal \
	's/        rc = io->sync_dir(io->ctx, segdir);/        rc = 0;/'
m seal_keeps_log src/idb_seal.c test_idb_seal \
	's/    if (installed \&\& idb_log_path(path, sizeof path, db->dir, number) == 0)/    if (0 \&\& installed \&\& idb_log_path(path, sizeof path, db->dir, number) == 0)/'
m view_keeps_sealed_versions src/idb_view.c test_idb_seal \
	's/        if (r->seq >= min_seq)/        if (r->seq >= 0 * min_seq)/'
m never_freeze_by_age src/idb_refresh.c test_idb_seal \
	's/    return db->log_age_us \&\& s->first_us/    return 0 \&\& db->log_age_us \&\& s->first_us/'
# indexes (spec §5)
m index_no_unique src/idb_index.c test_idb_index \
	's/        if (rc == 0 \&\& new_row \&\& ix->unique \&\& !has_null) {/        if (0) {/'
m index_no_unique_diff src/idb_index.c test_idb_diff \
	's/        if (rc == 0 \&\& new_row \&\& ix->unique \&\& !has_null) {/        if (0) {/'
m index_build_no_unique src/idb_index.c test_idb_index \
	's/        if (rc == 0 \&\& ix->unique \&\& !has_null) {/        if (0) {/'
m index_old_entry_kept src/idb_index.c test_idb_index \
	's/        if (oldk\[x\].len)/        if (0 \&\& oldk[x].len)/'
m index_build_nothing src/idb_index.c test_idb_index \
	's/    while ((rc = idb_iter_next(it, row, tab->ncols)) == 1) {/    while ((rc = idb_iter_next(it, row, tab->ncols)) == 2) {/'
m index_append_not_reindexed src/idb_txn.c test_idb_index \
	's/                return 1;/                return 0;/'

echo "redproof: $caught caught, $missed missed, $stale stale or broken"
[ "$missed" -eq 0 ] && [ "$stale" -eq 0 ]
