#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# fts_sql_redproof.sh: prove test_fts_sql_oracle can fail (Phase 19b, the SQL side). Each line
# breaks one rule of fts5 tables in SQL with sed, rebuilds, and requires the oracle run (seeds 1..ROUNDS) to
# FAIL; then restores the file and requires it to pass. Objects, the library and the test binary
# are deleted around every build (make 3.81 skips same-second edits). Needs the oracle
# amalgamation (the oracle fetch rule). From the repository root: make fts-sql-redproof.
set -u
CFG=${CFG:-build/cc}
ROUNDS=${ROUNDS:-60}
T=$CFG/oracle/test_fts_sql_oracle
bad=0

run() {
    "$T" --seed 1 --rounds "$ROUNDS" >/dev/null 2>&1
}

one() {
    f=$1; expr=$2
    cp "$f" "$f.redproof"
    sed "$expr" "$f.redproof" > "$f"
    if cmp -s "$f" "$f.redproof"; then
        echo "redproof: '$expr' did not change $f"; mv "$f.redproof" "$f"; bad=1; return
    fi
    rm -rf "$CFG/src/fts" "$CFG/src/sql" "$CFG/libingotdb.a" "$T" "$T.o"
    make "$T" >/dev/null 2>&1
    if [ -x "$T" ]; then run; broken=$?; else broken=0; fi
    mv "$f.redproof" "$f"
    touch "$f"
    rm -rf "$CFG/src/fts" "$CFG/src/sql" "$CFG/libingotdb.a" "$T" "$T.o"
    make "$T" >/dev/null 2>&1
    run; fixed=$?
    # a break must build and fail the test (a break that does not build proves nothing)
    if [ $broken -eq 0 ] || [ $fixed -ne 0 ]; then bad=1; s=FAIL; else s=ok; fi
    echo "redproof $s: broken=$broken restored=$fixed ($f: $expr)"
}

# CREATE VIRTUAL TABLE and the content (vtab_fts.c)
one src/sql/vtab_fts.c 's/    text = idb_sql_stored_text(p.sql, p.stmt->text, TK_TABLE, "CREATE VIRTUAL TABLE ");/    text = idb_sql_stored_text(p.sql, p.stmt->text, TK_TABLE, "CREATE TABLE ");/'
one src/sql/vtab_fts.c 's/        s->map\[c\] = j < 0 || j == ti.ipk ? 0 : j + 1;/        s->map[c] = j < 0 || j == ti.ipk ? 0 : j + 2 - (c == 0);/'
one src/sql/vtab_fts.c 's/        rc = idb_fts_delete_all(f);$/        rc = 0;/'
one src/sql/vtab_fts.c 's/    if (cfg->external \&\& arg == 0)$/    if (cfg->external \&\& arg >= 0)/'
# the plan and INSERT (codegen_fts.c)
one src/sql/codegen_fts.c 's/            idb_cg_op(g, IDB_OP_MustBeInt, base, 0, 0);/            idb_cg_op(g, IDB_OP_Noop, base, 0, 0);/'
one src/sql/codegen_fts.c 's/    int replace = ins->replace_into || ins->conflict == IDB_SQL_CONFLICT_REPLACE;/    int replace = ins->replace_into;/'
one src/sql/codegen_fts.c 's/    if (ins->has_columns) {$/    if (ins->has_columns \&\& 0) {/'
# the cursor and the writes (vdbe_fts.c, vdbe.c)
one src/sql/vdbe_fts.c 's/        last = rowid_limit(le, INT64_MAX);/        last = rowid_limit(le, INT64_MAX) - 1;/'
one src/sql/vdbe_fts.c 's/    if (!s || col != cfg_of(vm, c)->ncol + 1 || s->plan != PLAN_MATCH)/    if (!s || col != cfg_of(vm, c)->ncol + 1)/'
one src/sql/vdbe_fts.c 's/        idb_fts_table_name(cfg->name, cfg->external ? "%doc" : "%content", name, sizeof name);/        idb_fts_table_name(cfg->name, "%content", name, sizeof name);/'
one src/sql/vdbe_fts.c 's/            rc = idb_vm_error(vm, IDB_VM_CONSTRAINT, IDB_VM_CONSTRAINT, "constraint failed");/            rc = idb_vm_error(vm, IDB_VM_CONSTRAINT, IDB_VM_CONSTRAINT, "UNIQUE constraint failed");/'
one src/sql/vdbe_fts.c 's/        vm->env->last_insert_rowid = 0;/        ;/'
one src/sql/vdbe_fts.c 's/        return idb_vm_error(vm, IDB_VM_CORRUPT, CORRUPT_VTAB, "fts5: missing row %lld from content table .main.\..%s.",/        return idb_vm_error(vm, IDB_VM_CORRUPT, CORRUPT_VTAB, "fts5: missing row %lld from %s",/'
one src/sql/vdbe.c 's/                vm->env->last_insert_rowid = 10;/                vm->env->last_insert_rowid = 0;/'
one src/sql/vdbe_fts.c 's/        first = rowid_limit(ge, INT64_MIN);/        first = rowid_limit(ge, INT64_MIN) + 1;/'

[ $bad -eq 0 ] && echo "fts-sql-redproof: every break failed the test" || echo "fts-sql-redproof: FAILED"
exit $bad
