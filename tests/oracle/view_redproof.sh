#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2027 David (Corey) Herrera
#
# view_redproof.sh: prove the Phase 15 view tests can fail. Each line breaks one rule of views,
# GROUP BY, compounds or the push-down refusal with sed, rebuilds, and requires the view oracle
# (seeds 1..SEEDS) or a make test binary to FAIL; then restores the file and requires it to pass.
# Objects, the library and the test binary are deleted around every build (make 3.81 skips
# same-second edits). Needs the oracle amalgamation. From the repository root: make view-redproof.
set -u
CFG=${CFG:-build/cc}
SEEDS=${SEEDS:-3}
ROUNDS=${ROUNDS:-40}
O=oracle/test_sql_view_oracle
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

# the stored object (view.c, table.c, idb_schema.c)
one src/sql/view.c 's/^    hn = strlen(head);$/    hn = strlen(head); to = from;/' $O
one src/sql/view.c 's/    if (nvar > 0)/    if (nvar < 0)/' $O
one src/sql/view.c 's/        if (cv->if_not_exists) {/        if (0) {/' $O
one src/sql/view.c 's/find_view(t, name) ? "view" : "table", name)/find_view(t, name) ? "table" : "table", name)/' $O
one src/sql/view.c 's/"there is already an index named %s", name);/"index %s already exists", name);/' $O
one src/sql/table.c 's/best_o->type == IDB_SOBJ_VIEW ? "view" : "trigger"/"trigger"/' $O
one src/idb_schema.c 's/(o->type != IDB_SOBJ_TRIGGER \&\& o->type != IDB_SOBJ_VIEW) ||/o->type != IDB_SOBJ_TRIGGER ||/' $O
# reads (codegen_view.c, codegen_from.c, codegen.c)
one src/sql/codegen_from.c 's/^        sc->with = NULL;$/        ;/' $O
one src/sql/codegen_from.c 's/^        sc->outer = NULL;$/        ;/' $O
one src/sql/codegen_from.c 's/^        if (view)$/        if (0)/' $O
one src/sql/codegen.c 's/|| g->in_view) \/\* a view/|| 0) \/* a view/' $O
one src/sql/codegen_view.c 's/        if (g->busy\[k\] == stored) {/        if (0) {/' $O
# writes, indexes, triggers, ALTER, table_info on a view
one src/sql/codegen_view.c 's/^    idb_cg_view_src(g, \&it, NULL, \&s);/    (void)s;/' $O
one src/sql/codegen_alter.c 's/        if (v \&\& !view)/        if (0)/' $O
one src/sql/codegen_alter.c 's/    if (idb_sql_view_name(g->txn, a->table.z))/    if (0)/' $O
one src/sql/codegen.c 's/        if (main_db \&\& idb_sql_view_name(g->txn, ci->table.z))/        if (0)/' $O
one src/sql/trigger.c 's/    if (view \&\& ct->time != IDB_SQL_TRIG_INSTEAD_OF)/    if (0)/' $O
one src/sql/codegen.c 's/          idb_sql_view_name(t, s->u.create_trigger.table.z)))/          !idb_sql_view_name(t, s->u.create_trigger.table.z)))/' $O
one src/sql/vdbe_schema.c 's/    if (idb_sql_view_name(vm->txn, name))/    if (0)/' $O
# GROUP BY, outer aggregates, compounds, the push-down refusal
one src/sql/codegen_select.c '/resolveOrderGroupBy runs with NC_AllowAgg/,/idb_cg_bind/ s/idb_cg_bind(g, e, 1, \&x)/idb_cg_bind(g, e, 0, \&x)/' $O
one src/sql/codegen_select.c 's/        if (a \&\& !top)/        if (a \&\& top)/' $O
one src/sql/codegen.c 's/    if (allow_agg \&\& g->sc->outer \&\& outer_agg(g, \*out))/    if (allow_agg \&\& !g->sc \&\& outer_agg(g, \*out))/' $O
one src/sql/codegen_compound.c 's/    if (idb_cg_compound_names(g, s))/    if (0)/' $O
one src/sql/codegen_from.c 's/(b->res\[j\]->aff != first->res\[j\]->aff || reads_mixed(g, b->res\[j\])))/(reads_mixed(g, b->res[j])))/' $O
one src/sql/codegen_from.c 's/            return e->index < g->mixmap\[i\].n/            return 0 \&\& e->index < g->mixmap[i].n/' $O
one src/sql/codegen_from.c 's/    if (!p.outer \&\& mixed_compare(\&sc->src\[i\], e))/    if (!p.outer \&\& mixed_compare(\&sc->src[i], e) \&\& 0)/' $O
# the CLI imports a view (tools via the library)
one src/sql/codegen.c 's/                idb_cg_create_view(\&g, parsed);/                idb_cg_error(\&g, IDB_SQL_ERROR, -1, "unsupported: CREATE VIEW");/' test_cli_schema

[ $bad -eq 0 ] && echo "view-redproof: every break caught" || echo "view-redproof: FAILED"
exit $bad
