#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# cons_redproof.sh: prove Phase 16's tests can fail. Each line breaks one rule of constraints,
# UPSERT, foreign keys or triggers with sed, rebuilds, and requires the test (the constraints
# oracle on seeds 1..SEEDS, or a make test binary) to FAIL; then restores the file and requires
# it to pass. Objects, the library and the test binary are deleted around every build (make 3.81
# skips same-second edits: the edited file's object is deleted, not only rebuilt). Needs the oracle amalgamation. From the repository root:
# make cons-redproof.
set -u
CFG=${CFG:-build/cc}
SEEDS=${SEEDS:-3}
ROUNDS=${ROUNDS:-60}
O=oracle/test_sql_cons_oracle
bad=0

run() {
    if [ "$1" = "$O" ]; then
        s=1
        while [ $s -le "$SEEDS" ]; do
            "$CFG/$O" --seed $s --rounds "$ROUNDS" >/dev/null 2>&1 || return 1
            s=$((s + 1))
        done
        return 0
    fi
    mkdir -p build/test-tmp
    "$CFG/tests/$1" >/dev/null 2>&1
}

bin() {
    case $1 in */*) echo "$CFG/$1" ;; *) echo "$CFG/tests/$1" ;; esac
}

one() {
    f=$1; expr=$2; test=$3
    b=$(bin "$test")
    cp "$f" "$f.redproof"
    sed "$expr" "$f.redproof" > "$f"
    if cmp -s "$f" "$f.redproof"; then
        echo "redproof: '$expr' did not change $f"; mv "$f.redproof" "$f"; bad=1; return
    fi
    rm -f "$CFG/${f%.c}.o" "$CFG/libingotdb.a" "$b" "$b.o"
    make -j2 "$b" >/dev/null 2>&1
    built=1
    if [ -x "$b" ]; then run "$test"; broken=$?; else built=0; broken=0; fi
    mv "$f.redproof" "$f"
    touch "$f"
    rm -f "$CFG/${f%.c}.o" "$CFG/libingotdb.a" "$b" "$b.o"
    make -j2 "$b" >/dev/null 2>&1
    run "$test"; fixed=$?
    # a break must build and fail the test (a break that does not build proves nothing)
    if [ $built -eq 0 ]; then bad=1; s=BROKEN; elif [ $broken -eq 0 ] || [ $fixed -ne 0 ]; then bad=1; s=FAIL; else s=ok; fi
    echo "redproof $s: $test broken=$broken restored=$fixed ($f: $expr)"
}

# constraints and conflict resolution (codegen_cons.c)
one src/sql/codegen_cons.c 's/"NOT NULL constraint failed: %s.%s", ti->name, ti->cols\[j\].name/"NOT NULL constraint failed: %s", ti->cols[j].name/' $O
one src/sql/codegen_cons.c 's/^        if (onerror == IDB_SQL_CONFLICT_IGNORE) {$/        if (0) {/' $O
one src/sql/codegen_cons.c 's/    for (int x = ti->nidx - 1; x >= 0; x--) {/    for (int x = 0; x < ti->nidx; x++) {/' $O
one src/sql/codegen_cons.c 's/    if (up \&\& c->oe != IDB_CG_UPSERT_UPDATE) {$/    if (0) {/' test_sql_trigger
one src/sql/codegen_cons.c 's/            ipk_last = 1, delay = 0;/            ipk_last = 0, delay = 0;/' $O
# UPSERT (codegen_upsert.c)
one src/sql/codegen_upsert.c 's/            idb_cg_op(g, IDB_OP_RealAffinity, c->base + 1 + j, 0, 0);/            ;/' test_sql_trigger
# foreign keys (stmt.c, codegen_fk.c, vdbe_fk.c)
one src/sql/stmt.c 's/if (rc == IDB_VM_DONE \&\& s->vm.fk != 0)/if (rc == IDB_VM_DONE \&\& s->vm.fk > 0)/' test_sql_trigger
one src/sql/codegen_fk.c 's/    } else if (action == IDB_SQL_FK_CASCADE \&\& !which) {/    } else if (0) {/' $O
one src/sql/codegen_fk.c 's/                puts_(\&b, " = NULL");/                puts_(\&b, " = 0");/' $O
# triggers (codegen_trig.c, vdbe.c, vdbe_frame.c)
one src/sql/codegen_trig.c 's/    for (int i = s->nobjs - 1; i >= 0; i--) { \/\* newest first \*\//    for (int i = 0; i < s->nobjs; i++) {/' $O
one src/sql/codegen_trig.c 's/    if (!t->nof || !changes)$/    if (1)/' $O
one src/sql/codegen_trig.c 's/^    if (ct->when) {$/    if (0) {/' $O
one src/sql/codegen_trig.c 's/        idb_cg_op(g, IDB_OP_ResetCount, 0, 0, 0);/        ;/' test_sql_trigger
one src/sql/vdbe.c 's/                idb_vframe_pop(vm, 1); \/\* the statement.s row is skipped \*\//                idb_vframe_pop(vm, 0);/' $O
one src/sql/vdbe_frame.c 's/    vm->env->changes = f->changes;/    ;/' $O
# FAIL and ROLLBACK (stmt.c), AUTOINCREMENT (vdbe_cursor.c)
one src/sql/stmt.c 's/        idb_vm_autoinc_end(\&s->vm, 0);/        idb_vm_autoinc_end(\&s->vm, 1);/' $O
one src/sql/stmt.c 's/        if (action == IDB_SQL_CONFLICT_ROLLBACK)$/        if (action == -1)/' test_sql_trigger
# the stored text and the schema record (trigger.c, idb_schema.c)
one src/sql/trigger.c 's/"CREATE TRIGGER "/"CREATE  TRIGGER "/' $O
one src/idb_schema.c 's/s->nobjs ? SCHEMA_FORMAT_OBJS : SCHEMA_FORMAT/SCHEMA_FORMAT_OBJS/' test_sql_trigger
one src/idb_schema.c 's/o->type != IDB_SOBJ_TRIGGER ||/0 ||/' test_sql_trigger
one src/sql/codegen_ddl.c 's/"subqueries prohibited in CHECK constraints"/"subqueries prohibited"/' test_sql_trigger

[ $bad -eq 0 ] && echo "cons-redproof: every break failed the test" || echo "cons-redproof: FAILED"
exit $bad
