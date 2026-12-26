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
# TEST is a tests/ binary, or a path under build/<cc>/ (oracle/test_sql_table_oracle: needs the
# oracle fetched once, make oracle).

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
	bin=build/$(basename "$CC")/tests/$test
	case $test in */*) bin=build/$(basename "$CC")/$test ;; esac
	if ! make -C "$dir" -s CC="$CC" ORACLE_DIR="$PWD/build/oracle/sqlite-amalgamation-3540000" \
		"$bin" >"$dir/build.log" 2>&1; then
		echo "BROKEN  $name: the mutant does not build, so it proves nothing (see $dir/build.log)"
		stale=$((stale + 1))
		return
	fi
	mkdir -p "$dir/build/test-tmp"
	launch=""
	case $test in *multiproc) launch=tests/run_capped.sh ;; esac
	if (cd "$dir" && $launch "$bin" >test.log 2>&1); then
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
	's/                  : idb_lock_take_writer(db->io, db->lock_fd\[IDB_LOCK_WRITE\],/                  : 0 * idb_lock_take_writer(db->io, -1,/'
m no_lock_in_write_txn_lock src/idb_txn.c test_idb_lock \
	's/                  : idb_lock_take_writer(db->io, db->lock_fd\[IDB_LOCK_WRITE\],/                  : 0 * idb_lock_take_writer(db->io, -1,/'
m lock_never_released src/idb_txn.c test_idb_lock \
	's/idb_lock_release(db->io, db->lock_fd\[IDB_LOCK_WRITE\]);/;/'
m lock_no_wait src/idb_lock.c test_idb_lock \
	's/        if (deadline_ns < 0 || deadline_ns - now <= 0)/        if (1)/'
# maintenance holds (spec §12): the store's own installs never make a writer IDB_EBUSY
m writer_ignores_maint src/idb_lock.c test_idb_lock \
	's/        if (held) { \/\* upkeep/        if (0 \&\& held) { \/* upkeep/'
m writer_ignores_maint_multiproc src/idb_lock.c test_idb_multiproc \
	's/        if (held) { \/\* upkeep/        if (0 \&\& held) { \/* upkeep/'
m slot_ignores_upkeep src/idb_db.c test_idb_lock \
	's/        int upkeep = !prio \&\& /        int upkeep = 0 \&\& !prio \&\& /'
m slot_ignores_upkeep_diff src/idb_db.c test_idb_diff \
	's/        int upkeep = !prio \&\& /        int upkeep = 0 \&\& !prio \&\& /'
m install_without_maint src/idb_lock.c test_idb_lock \
	's/        int rc = io->flock(io->ctx, maint_fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);/        int rc = 0 * maint_fd;/'
m install_without_maint_multiproc src/idb_lock.c test_idb_multiproc \
	's/        int rc = io->flock(io->ctx, maint_fd, IDB_IO_LOCK_EX | IDB_IO_LOCK_NB);/        int rc = 0 * maint_fd;/'
m install_sits_on_maint src/idb_lock.c test_idb_lock \
	's/            io->flock(io->ctx, maint_fd, IDB_IO_LOCK_UN); \/\* a writer/            (void)0; \/* a writer/'
m install_no_grace src/idb_txn.c test_idb_lock \
	's/idb_lock_deadline(prio ? IDB_MAINT_GRACE_MS : db->lock_timeout_ms)/idb_lock_deadline(db->lock_timeout_ms)/'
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
	's/    if (m.gen < db->man.gen || /    if ((0 \&\& m.gen < db->man.gen) || /'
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
# undo log, savepoints, atomic calls, overlay cap (spec v2 §23.6)
m undo_skips_overlay src/idb_undo.c test_idb_undo \
	's/            idb_mem_undo(t->overlay, \&e->mem);/            (void)0;/'
m undo_skips_overlay_diff src/idb_undo.c test_idb_diff \
	's/            idb_mem_undo(t->overlay, \&e->mem);/            (void)0;/'
m undo_counter_value src/idb_undo.c test_idb_undo \
	's/                idb_counter_set(\&t->counters, e->table_id, e->last); \/\* present: cannot fail \*\//                (void)0;/'
m undo_counter_entry_diff src/idb_undo.c test_idb_diff \
	's/                counter_remove(\&t->counters, e->table_id);/                counter_remove(\&t->counters, 0);/'
m undo_skips_schema src/idb_undo.c test_idb_undo \
	's/            t->schema = e->schema ? e->schema : t->snap_schema;/            (void)0;/'
m mem_undo_no_unlink src/idb_mem.c test_idb_undo \
	's/            prev\[lvl\]->next\[lvl\] = x->next\[lvl\]; \/\* x keeps its links: cursors on it move on \*\//            (void)0;/'
m call_not_atomic src/idb_undo.c test_idb_undo \
	's/^    if (rc < 0)$/    if (0)/'
m no_overlay_cap src/idb_undo.c test_idb_undo \
	's/    if (idb_mem_bytes(t->overlay) + klen + vlen + 256 > idb_overlay_cap)/    if (0)/'
m savepoint_rollback_closes src/idb_undo.c test_idb_undo \
	's/    t->undo.nmarks = sp; \/\* sp stays open; the ones inside it are gone \*\//    t->undo.nmarks = sp - 1;/'
m savepoint_rollback_closes_diff src/idb_undo.c test_idb_diff \
	's/    t->undo.nmarks = sp; \/\* sp stays open; the ones inside it are gone \*\//    t->undo.nmarks = sp - 1;/'
m savepoint_release_keeps src/idb_undo.c test_idb_undo \
	's/^    t->undo.nmarks = sp - 1;$/    t->undo.nmarks = sp;/'
m commit_after_full_rollback src/idb_txn.c test_idb_undo \
	's/    if (t->mode == IDB_WRITE \&\& (idb_mem_count(t->overlay) || /    if (t->mode == IDB_WRITE \&\& (1 || /'
# mixed-type keys and SQL tables (spec v2 §23.5, §22.6)
m keyenc_no_tie src/sql/keyenc.c test_sql_keyenc \
	's/    idb_buf_put_u8(b, (uint8_t)tie);/    idb_buf_put_u8(b, 0);/'
m keyenc_no_tie_oracle src/sql/keyenc.c oracle/test_sql_table_oracle \
	's/    idb_buf_put_u8(b, (uint8_t)tie);/    idb_buf_put_u8(b, 0);/'
m keyenc_int_nearest src/sql/keyenc.c test_sql_keyenc \
	's/        x = nextafter(x, -INFINITY);/        x = nextafter(x, INFINITY);/'
m keyenc_negative_zero src/sql/keyenc.c test_sql_keyenc \
	's/        d = 0.0; \/\* -0.0 \*\//        (void)0;/'
m sql_index_v1_keys src/idb_index.c test_sql_table \
	's/            rc = sql ? idb_sql_key_put(b, \&v) : idb_key_put_val(b, \&v);/            rc = idb_key_put_val(b, \&v);/'
m sql_index_nulls_conflict src/idb_index.c test_sql_table \
	's/        \*has_null |= v.type == IDB_NULL || /        *has_null |= 0 \&\& /'
m rowid_ignores_counter src/sql/table.c test_sql_table \
	's/^        if (ctr \&\& \*ctr > top)$/        if (0)/'
m rowid_off_by_one src/sql/table.c test_sql_table \
	's/    \*rowid = rc == 1 || (tab->flags \& IDB_KEY_AUTO) ? top + 1 : 1;/    *rowid = rc == 1 || (tab->flags \& IDB_KEY_AUTO) ? top + 2 : 1;/'
m rowid_off_by_one_oracle src/sql/table.c oracle/test_sql_table_oracle \
	's/    \*rowid = rc == 1 || (tab->flags \& IDB_KEY_AUTO) ? top + 1 : 1;/    *rowid = rc == 1 || (tab->flags \& IDB_KEY_AUTO) ? top + 2 : 1;/'
m autoindex_no_dedup src/sql/table.c test_sql_table \
	's/            return 0; \/\* the same columns as an earlier one \*\//            ;/'
m autoindex_no_dedup_oracle src/sql/table.c oracle/test_sql_table_oracle \
	's/            return 0; \/\* the same columns as an earlier one \*\//            ;/'
m ipk_desc_quirk_lost src/sql/table.c test_sql_table \
	's/        if (pk \&\& is_integer(ct, col) \&\& sort != IDB_SQL_SORT_DESC) {/        if (pk \&\& is_integer(ct, col) \&\& sort != -1) {/'
m stored_text_keeps_schema src/sql/table.c test_sql_table \
	's/    if (i + 2 < ntok \&\& type\[i + 1\] == TK_DOT)/    if (0)/'
m schema_sql_not_saved src/idb_schema.c test_sql_table \
	's/        if (t->flags \& IDB_TABLE_SQL) { \/\* the CREATE texts ("" = none) \*\//        if (0) {/'
m undo_skips_overlay_oracle src/idb_undo.c oracle/test_sql_table_oracle \
	's/            idb_mem_undo(t->overlay, \&e->mem);/            (void)0;/'

# blob extents (spec §7.6)
m blob_no_hash_check src/idb_blob.c test_idb_blob \
	's/    if (rc == 0 \&\& idb_xxh64(dst, e->len, 0) != e->xxh64)/    if (0 \&\& rc == 0 \&\& idb_xxh64(dst, e->len, 0) != e->xxh64)/'
m blob_no_unshuffle src/idb_blob.c test_idb_blob \
	's/        idb_unshuffle(dst, frame, n, xf);/        memcpy(dst, frame, n);/'
m blob_commit_unsealed src/idb_txn.c test_idb_blob \
	's/    if (rc == 0 \&\& t->blobw) {/    if (0) {/'
m blob_never_external src/idb_extent.c test_idb_blob \
	's/        if ((v->type != IDB_TEXT \&\& v->type != IDB_BLOB) || v->len <= limit)/        if (limit || (v->type != IDB_TEXT \&\& v->type != IDB_BLOB) || v->len <= limit)/'
m blob_seal_no_fold src/idb_seal.c test_idb_blob \
	's/        if (own_shard(sb, s->number))/        if (0)/'
m blob_seal_no_live src/idb_seal.c test_idb_blob \
	's/        if (own_shard(sb, e->shard) || e->shard == (IDB_FILE_SEALBLOB | sb->number))/        if (0)/'
m blob_view_no_carry src/idb_extent.c test_idb_blob \
	's/        if (IDB_FILE_TAG(n) == 0 \&\& n >= m->next_seq)/        if (0 \&\& IDB_FILE_TAG(n) == 0 \&\& n >= m->next_seq)/'
m blob_apply_no_open src/idb_db.c test_idb_blob \
	's/    int rc = idb_apply_open_blobs(db, txn);/    int rc = 0;/'
m blob_get_ref_not_value src/idb_txn.c test_idb_blob \
	's/        rc = idb_blob_load_row(\&bs, full, ncols, \&t->scratch);/        rc = 0 * (bs.db != NULL);/'
m blob_rollback_keeps_shard src/idb_txn.c test_idb_blob \
	's/    idb_blob_writer_abort(t->blobw);/    idb_its_abandon(NULL);/'
m blob_text_bit_lost src/idb_extent.c test_idb_blob \
	's/        e.text = v->type == IDB_TEXT;/        e.text = 0 * (v->type == IDB_TEXT);/'
m blob_diff_no_extents src/idb_extent.c test_idb_diff \
	's/    if (!(v->type \& IDB_VAL_EXTENT))/    if (1)/'
# compaction (spec §10)
m compact_tombs_too_early src/idb_compact.c test_idb_compact \
	's/        if (meets || want_rewrite || (force \&\& v->nl0 == 0))/        if ((meets \&\& 0) || want_rewrite || (force \&\& v->nl0 == 0))/'
m compact_tombs_too_early_diff src/idb_compact.c test_idb_diff \
	's/        if (meets || want_rewrite || (force \&\& v->nl0 == 0))/        if ((meets \&\& 0) || want_rewrite || (force \&\& v->nl0 == 0))/'
m compact_keeps_oldest src/idb_compact.c test_idb_diff \
	's/    const idb_mem_rec \*k = \&recs\[0\];/    const idb_mem_rec *k = \&recs[n - 1];/'
m compact_no_input_check src/idb_compact.c test_idb_compact \
	's/        rc = named ? 0 : 1;/        rc = 0;/'
m compact_no_newer_ref_check src/idb_compact.c test_idb_compact \
	's/        rc = newer_refs(x);/        rc = 0 \&\& newer_refs(x);/'
m compact_dict_not_written src/idb_compact.c test_idb_compact \
	's/        rc = idb_dict_write(db->io, db->dir, content.p, content.len, sha);/        rc = 0 \&\& idb_dict_write(db->io, db->dir, content.p, content.len, sha);/'
m compact_dict_always_new src/idb_compact.c test_idb_compact \
	's/                            with_new \* 100 > with_old \* (100 - IDB_DICT_GAIN_PCT))) {/                            0)) {/'
m compact_no_dead_bytes src/idb_compact.c test_idb_compact \
	's/        if (!idb_xset_has(\&kept, \&dead.v\[i\]))/        if (0)/'
m compact_no_dead_bytes_multiproc src/idb_compact.c test_idb_multiproc \
	's/        if (!idb_xset_has(\&kept, \&dead.v\[i\]))/        if (0)/'
m view_level1_first src/idb_view.c test_idb_diff \
	's/        while (j > 0 \&\& (s\[j - 1\]->level > x->level ||/        while (j > 0 \&\& (s[j - 1]->level < x->level ||/'
m read_skips_last_key src/idb_read.c test_idb_diff \
	's/        idb_key_cmp(key, klen, s->key_hi, s->nkey_hi) > 0 ||/        idb_key_cmp(key, klen, s->key_hi, s->nkey_hi) >= 0 ||/'
m refresh_no_retry src/idb_refresh.c test_idb_compact \
	's/        if (rc != IDB_ECORRUPT || tries == IDB_REFRESH_RETRIES ||/        if (rc != IDB_ECORRUPT || tries >= 0 ||/'
m cleanup_deletes_pending src/idb_cleanup.c test_idb_compact \
	's/    return n < m->next_seq \&\& !blob_named(m, n);/    return !blob_named(m, n);/'
m cleanup_deletes_sealing src/idb_cleanup.c test_idb_compact \
	's/ n < l0 \&\& !seg_named(m, n);/ n <= l0 \&\& !seg_named(m, n);/'
m check_no_live src/idb_check.c test_idb_compact \
	's/        rc = check_live(db, \&w, \&r);/        rc = 0 \&\& check_live(db, \&w, \&r);/'
m snapshot_no_active_log src/idb_snapshot.c test_idb_compact \
	's/? cp(c, rel, logs\[i\].frozen ? UINT64_MAX : logs\[i\].end)/? (logs[i].frozen ? cp(c, rel, UINT64_MAX) : 0)/'
# shard file I/O through idb_io (IngotTS its_io)
m its_io_create_bypass src/idb_ingotts.c test_idb_its_io \
	's/dict ? dict->d : NULL, block_target, \&w->io.its,/dict ? dict->d : NULL, block_target, NULL,/'
m its_io_open_bypass src/idb_ingotts.c test_idb_its_io \
	's/rc = its_shard_open_io(path, ds, n, \&r->io.its, \&r->s, NULL, 0);/rc = its_shard_open_io(path, ds, n, NULL, \&r->s, NULL, 0);/'
m its_io_no_full src/idb_ingotts.c test_idb_its_io \
	's/return x->full ? x->io->full_fsync(x->io->ctx, fd) : x->io->fsync(x->io->ctx, fd);/return x->io->fsync(x->io->ctx, fd);/'
m its_io_mode_0644 src/idb_ingotts.c test_idb_its_io \
	's/return x->io->open(x->io->ctx, path, f, 0600);/return x->io->open(x->io->ctx, path, f, (uint32_t)mode);/'
m its_io_dir_as_file src/idb_ingotts.c test_idb_its_io \
	's/f = S_ISDIR(st.mode) ? IDB_IO_DIR : IDB_IO_RDONLY;/f = IDB_IO_RDONLY;/'
m seal_shard_posix src/idb_seal.c test_idb_its_io \
	's/^                        .io = io,$/                        .io = NULL,/'
m seal_shard_no_full src/idb_seal.c test_idb_its_io \
	's/^                        .full_sync = db->sync == IDB_SYNC_FULL};$/                        .full_sync = 0};/'
m blob_shard_no_full src/idb_extent.c test_idb_its_io \
	's/db->sync == IDB_SYNC_FULL, w)/0, w)/'
m compact_shard_posix src/idb_compact.c test_idb_its_io \
	's/^                       .io = x->db->io,$/                       .io = NULL,/'
m compact_shard_no_full src/idb_compact.c test_idb_its_io \
	's/^                       .full_sync = x->db->sync == IDB_SYNC_FULL};$/                       .full_sync = 0};/'

echo "redproof: $caught caught, $missed missed, $stale stale or broken"
[ "$missed" -eq 0 ] && [ "$stale" -eq 0 ]
