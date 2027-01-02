#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2027 David (Corey) Herrera
#
# ddl_redproof.sh: prove Phase 17's tests can fail. Each line breaks one rule of DROP, ADD COLUMN,
# sqlite_schema / table_info, transactions or pragmas with sed, rebuilds, and requires the test
# (the DDL oracle on seeds 1..SEEDS, or a make test binary) to FAIL; then restores the file and
# requires it to pass. Objects, the library and the test binary are deleted around every build
# (make 3.81 skips same-second edits). Needs the oracle amalgamation. From the repository root:
# make ddl-redproof.
set -u
CFG=${CFG:-build/cc}
SEEDS=${SEEDS:-3}
ROUNDS=${ROUNDS:-40}
O=oracle/test_sql_ddl_oracle
S=test_sql_schema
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
    ( ulimit -u $(( $(ps -A | wc -l) + 200 )); "$CFG/tests/$1" >/dev/null 2>&1 )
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
    if [ $built -eq 0 ]; then bad=1; s=BROKEN; elif [ $broken -eq 0 ] || [ $fixed -ne 0 ]; then bad=1; s=FAIL; else s=ok; fi
    echo "redproof $s: $test broken=$broken restored=$fixed ($f: $expr)"
}

# storage: a dropped table's frames, counters, sealed and compacted keys; user_version in the record
one src/idb_txn.c 's/ idb_schema_dropped(t->new_schema, id))$/ idb_schema_dropped(t->new_schema, id) \&\& 0)/' $S
one src/idb_txn.c 's/            continue; \/\* its table was dropped \*\//            ;/' $S
one src/idb_seal.c 's/            continue; \/\* a dropped table.s counter \*\//            ;/' $S
one src/idb_compact.c 's/    int gone = x->schema \&\& idb_schema_dropped(x->schema, key_id(k)); \/\* DROP TABLE \/ INDEX \*\//    int gone = 0;/' $S
one src/idb_schema.c 's/    d->user_version = s->user_version;/    ;/' $S
one src/idb_schema.c 's/    idb_buf_put_u32le(b, s->user_version ? SCHEMA_FORMAT_UVER : s->nobjs/    idb_buf_put_u32le(b, s->nobjs/' $S
# DROP (table_ddl.c, codegen_alter.c)
one src/sql/table_ddl.c 's/        if (ieq(s->objs\[i\].tbl, name) \&\& /        if (0 \&\& /' $O
one src/sql/table_ddl.c 's/            if (idb_schema_table(s, shadow) \&\& (rc = idb_schema_drop_table(s, shadow)) != 0)/            if (0)/' $S
one src/sql/codegen_alter.c 's/        return idb_cg_error(g, IDB_SQL_ERROR, -1, "use DROP TABLE to delete table %s", ti.name);/        ;/' $O
one src/sql/codegen_alter.c 's/    } else if (!found->sql) {/    } else if (0) {/' $O
one src/sql/stmt.c 's/    if (s->prog.destroys) {/    if (0) {/' $S
# ADD COLUMN (table_ddl.c, codegen_alter.c, vdbe_schema.c)
one src/sql/table_ddl.c 's/                return comma;/                comma = 0;/' $O
one src/sql/codegen_alter.c 's/        idb_cg_op(g, IDB_OP_Rewind, cur, empty, 0);/        ;/' $O
one src/sql/codegen_alter.c 's/        return e->op == IDB_SQL_OP_NEG \&\& idb_cg_value_expr(e->left);/        return 0;/' $O
one src/sql/codegen_alter.c 's/    f = n.check;/    f = 0;/' $O
one src/sql/codegen_alter.c 's/        return idb_cg_error(g, IDB_SQL_ERROR, -1, "Cannot add a PRIMARY KEY column");/        ;/' $O
one src/sql/codegen_cons.c 's/    if (ti->cols\[j\].dflt_name) { \/\* DEFAULT word: the string .word. \*\//    if (0) {/' $O
one src/sql/codegen.c 's/        if ((!ci->schema.z || idb_sql_ieq(ci->schema.z, "main")) \&\& !idb_sql_table_name(g->txn, ci->table.z))/        if (0)/' $O
# sqlite_schema, table_info (codegen_from.c, vdbe_schema.c)
one src/sql/codegen_from.c 's/            } else if (idb_cg_system_src(g, it, alias, \&s) != 0) {/            } else if (0) {/' $O
one src/sql/vdbe_schema.c 's/                return k + 1;/                return 1;/' $O
# transactions (stmt_txn.c, stmt.c)
one src/sql/stmt_txn.c 's/    if (w->snap != c->txn->snap) {/    if (0) {/' $O
one src/sql/stmt_txn.c 's/    c->db->lock_timeout_ms = -1; \/\* no busy wait (the connection owns its handle) \*\//    ;/' $S
one src/sql/stmt_txn.c 's/    if (mode == IDB_SQL_TXN_IMMEDIATE || mode == IDB_SQL_TXN_EXCLUSIVE) { \/\* EXCLUSIVE = IMMEDIATE in WAL \*\//    if (0) {/' $O
one src/sql/stmt_txn.c 's/    if (others_running(c, s, 0))/    if (others_running(c, s, 0) \&\& 0)/' $O
one src/sql/stmt_txn.c 's/            o->aborted = 1;/            ;/' $S
one src/sql/stmt.c 's/            c->deferred = 1;/            c->deferred = 0;/' $O
one src/sql/stmt.c 's/    if (i == 0 \&\& c->txn_by_sp) \/\* the RELEASE/    if (0) \/\* the RELEASE/' $O
one src/sql/stmt.c 's/    if (!s->compiled) { \/\* its last re-prepare failed: compile first, it says which transaction it needs \*\//    if (0) {/' $S
one src/sql/stmt.c 's/                if (s->prog.counts_changes) \/\* OP_Transaction failed: the statement changed 0 rows \*\//                if (0)/' $O
# pragmas (codegen_pragma.c, stmt_txn.c, vdbe_schema.c)
one src/sql/stmt_txn.c 's/            c->db->sync = sync_of(c->sync_level);/            c->db->sync = sync_of(3);/' $S
one src/sql/stmt_txn.c 's/    return level <= 2 ? IDB_SYNC_NONE/    return level <= 3 ? IDB_SYNC_NONE/' $S
one src/sql/stmt_txn.c 's/            c->db->lock_timeout_ms = set->i > 0 ? (int)set->i : -1;/            ;/' $O
one src/sql/vdbe_schema.c 's/        r = idb_sql_set_user_version(vm->txn, (int32_t)set->i);/        r = 0;/' $O
one src/sql/codegen_pragma.c 's/        text_reg(g, r, "wal");/        text_reg(g, r, "delete");/' $O
one src/sql/codegen_pragma.c 's/    } else if (z\[0\] == .0. \&\& (z\[1\] == .x. || z\[1\] == .X.) \&\& is_xdigit((unsigned char)z\[2\])) {/    } else if (0) {/' $O
one src/sql/codegen_pragma.c 's/            return idb_cg_error(g, IDB_SQL_ERROR, -1, "Safety level may not be changed inside a transaction");/            ;/' $O

[ $bad -eq 0 ] && echo "ddl redproof: every break failed its test" || echo "ddl redproof: FAILED"
exit $bad
