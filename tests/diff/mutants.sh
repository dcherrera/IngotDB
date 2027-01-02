#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2027 David (Corey) Herrera
#
# Gate G-Q's engine mutants (spec v2 §26.5.2): each breaks one rule of the SQL engine in a copy of
# the tree (build/mutants/<name>/, the built objects copied along so only the broken file
# rebuilds), and the fast suite must then fail: the grammar fuzzer's regressions and smoke run,
# the public corpora on the engine, the statement oracles, the text-index oracles, the expression
# and JSON differentials (in that order; the first that fails names the catch). A pattern that no
# longer matches its file, or a mutant that does not build, fails the script: it proves nothing.
#
#   tests/diff/mutants.sh              every mutant
#   tests/diff/mutants.sh NAME...      only these
#   CC=gcc-15 tests/diff/mutants.sh    another compiler (its build/<cc>/ must be built: make difftest)
#
# Prints one line per mutant and a table for results/diff_gate_<store>.md; exit 0 only when every
# mutant is caught. Needs the oracle amalgamation (make oracle) and a built tree.

set -u
cd "$(git rev-parse --show-toplevel)" || exit 2

CC=${CC:-cc}
CFG=$(basename "$CC")
ROOT=build/mutants
ORACLE="$PWD/build/oracle/sqlite-amalgamation-3540000"
only="$*"
caught=0
missed=0
stale=0
table=""

if [ ! -d "build/$CFG" ] || [ ! -f "$ORACLE/sqlite3.c" ]; then
	echo "mutants: build the tree first (make difftest CC=$CC)"
	exit 2
fi

# The fast suite, in order; prints the step that failed (none: every step passed).
suite() {
	for step in sqlfuzz-regress sqlfuzz-smoke difftest fts-sql-oracle fts-query-oracle fts-oracle expr-diff json-diff; do
		if ! timeout 900 make -C "$1" -s CC="$CC" ORACLE_DIR="$ORACLE" "$step" >"$1/suite-$step.log" 2>&1; then
			echo "$step"
			return
		fi
	done
	echo none
}

# m NAME FILE SED_EXPR [SED_EXPR...]
m() {
	name=$1 file=$2
	shift 2
	if [ -n "$only" ] && ! printf ' %s ' "$only" | grep -q " $name "; then
		return
	fi
	dir=$ROOT/$name
	rm -rf "$dir"
	mkdir -p "$dir/build"
	cp -Rp include src tests tools Makefile "$dir"/
	cp -Rp "build/$CFG" "$dir/build/"
	ln -s ../../../third_party "$dir/third_party"
	args=""
	for e in "$@"; do
		args="$args -e $(printf '%s' "$e" | sed "s/'/'\\\\''/g; s/^/'/; s/\$/'/")"
	done
	eval "sed $args \"\$file\"" >"$dir/$file.new"
	if cmp -s "$file" "$dir/$file.new"; then
		echo "STALE   $name: pattern no longer matches $file"
		stale=$((stale + 1))
		table="$table| $name | stale |\n"
		return
	fi
	mv "$dir/$file.new" "$dir/$file"
	# make 3.81 skips a same-second edit: the broken file's object goes, the library with it
	obj="build/$CFG/${file%.c}.o"
	rm -f "$dir/$obj" "$dir/build/$CFG/libingotdb.a"
	if ! timeout 1800 make -C "$dir" -s -j2 CC="$CC" ORACLE_DIR="$ORACLE" "build/$CFG/idb_sqlfuzz" \
		"build/$CFG/idb_difftest" >"$dir/build.log" 2>&1; then
		echo "BROKEN  $name: the mutant does not build, so it proves nothing (see $dir/build.log)"
		stale=$((stale + 1))
		table="$table| $name | does not build |\n"
		return
	fi
	by=$(suite "$dir")
	if [ "$by" = none ]; then
		echo "MISSED  $name ($file): every step passed"
		missed=$((missed + 1))
		table="$table| $name | MISSED |\n"
	else
		echo "caught  $name ($file) by $by"
		caught=$((caught + 1))
		table="$table| $name | $by |\n"
		rm -rf "$dir" # kept only when it proves something is wrong
	fi
}

# spec v2 §26.5.2, in its order
m like_case_sensitive src/sql/func_text.c \
	"s/(pattern_info){'%', '_', 0, 1};/(pattern_info){'%', '_', 0, 0};/"
# sorters and indexes order by the key encoding (memcmp): NULL's tag after BLOB's
m nulls_sort_last src/sql/keyenc.h \
	's/enum { IDB_SQL_KEY_NULL = 0x05,/enum { IDB_SQL_KEY_NULL = 0x45,/'
m int_division_real src/sql/value_ops.c \
	's/        if (b == -1 \&\& a == IDB_SQL_I64_MIN) {/        if (1) {/'
m affinity_skipped_on_compare src/sql/vdbe.c \
	's/    int t = idb_sql_compare_op(sub\[o->op - IDB_OP_Eq\], \&vm->mem\[o->p1\], \&vm->mem\[o->p2\], o->aff,/    int t = idb_sql_compare_op(sub[o->op - IDB_OP_Eq], \&vm->mem[o->p1], \&vm->mem[o->p2], IDB_SQL_AFF_NONE,/'
m limit_off_by_one src/sql/vdbe.c \
	's/            if (m\[o->p1\].i > 0 \&\& --m\[o->p1\].i == 0)/            if (m[o->p1].i >= 0 \&\& --m[o->p1].i == -1)/'
m offset_ignored src/sql/codegen_select.c \
	's/        idb_cg_expr(g, off, rL + 1);/        idb_cg_op(g, IDB_OP_Integer, 0, rL + 1, 0);/'
m left_join_as_inner src/sql/codegen_where.c \
	's/    return (s->join \& IDB_SQL_JOIN_LEFT) != 0;/    return (s->join \& IDB_SQL_JOIN_LEFT) != 0 \&\& 0;/'
m not_in_ignores_nulls src/sql/vdbe.c \
	's/            } else if (j == IDB_SQL_UNKNOWN) {/            } else if (0) {/'
m check_skipped src/sql/codegen_cons.c \
	's/        idb_cg_if_true(g, e, ok, 1);/        idb_cg_op(g, IDB_OP_Goto, 0, ok, 0);/'
m fk_cascade_skipped src/sql/codegen_fk.c \
	's/    } else if (action == IDB_SQL_FK_CASCADE \&\& !which) {/    } else if (0) {/'
m trigger_when_ignored src/sql/codegen_trig.c \
	's/^    if (ct->when) {$/    if (0) {/'
m excluded_reads_old_row src/sql/codegen_upsert.c \
	's/    s = idb_cg_add_src(g, IDB_CG_SRC_REG);/    s = idb_cg_add_src(g, IDB_CG_SRC_TABLE);/' \
	's/        s->reg = c->base;/        s->cur = c->cur, g->p->ncurs--;/'
m autoincrement_reuses src/sql/vdbe_cursor.c \
	's/        if (ok \&\& a->max > (p ? \*p : a->start))/        if (0 \&\& a->max > (p ? *p : a->start))/'
m stmt_rollback_keeps_rows src/sql/stmt.c \
	's/            idb_savepoint_rollback(s->txn, s->sp);/            ;/'
m bm25_k1_1_5 src/fts/fts_bm25.c \
	's/    const double k1 = 1.2;/    const double k1 = 1.5;/'
m tokenizer_keeps_diacritics src/fts/tok_unicode61.c \
	's/^        if (remove_diacritics)$/        if (0)/'
m fts_delete_removes_nothing src/sql/vdbe_fts.c \
	's/                rc = idb_fts_delete(s->f, base\[0\].i, tx);/                ;/'
# SQLite 3.54.0 renders a REAL with 17 significant digits (nFpDigit 17, spec v2 §22.8); the
# mutant is the old 15
m real_text_15_digits src/sql/value.c \
	's/^#define FP_DIGITS 17 /#define FP_DIGITS 15 /'

echo "mutants: $caught caught, $missed missed, $stale stale or broken"
printf '\n| Mutant | Caught by |\n|---|---|\n%b' "$table"
[ $missed -eq 0 ] && [ $stale -eq 0 ]
