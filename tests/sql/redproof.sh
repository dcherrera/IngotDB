#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# redproof.sh: prove the SQL front end's tests can fail. Each line below breaks one thing in the
# source with sed, rebuilds, and requires the named test to FAIL; then restores the file and
# requires it to pass. Object files, libraries and the test binary are deleted around every build
# (make 3.81 skips same-second edits). Run from the repository root: make sql-redproof.
set -u
CFG=${CFG:-build/cc}
bad=0

one() {
    f=$1; expr=$2; test=$3
    cp "$f" "$f.redproof"
    sed "$expr" "$f.redproof" > "$f"
    if cmp -s "$f" "$f.redproof"; then
        echo "redproof: '$expr' did not change $f"; mv "$f.redproof" "$f"; bad=1; return
    fi
    rm -rf "$CFG/src/sql" "$CFG/libingotdb.a" "$CFG/tests/$test" "$CFG/tests/$test.o"
    make "$CFG/tests/$test" >/dev/null 2>&1
    "$CFG/tests/$test" >/dev/null 2>&1; broken=$?
    mv "$f.redproof" "$f"
    rm -rf "$CFG/src/sql" "$CFG/libingotdb.a" "$CFG/tests/$test" "$CFG/tests/$test.o"
    make "$CFG/tests/$test" >/dev/null 2>&1
    "$CFG/tests/$test" >/dev/null 2>&1; fixed=$?
    if [ $broken -eq 0 ] || [ $fixed -ne 0 ]; then bad=1; s=FAIL; else s=ok; fi
    echo "redproof $s: $test broken=$broken restored=$fixed ($f: $expr)"
}

one src/sql/keyword.c 's/{"GLOB", TK_LIKE_KW}/{"GLOB", TK_ID}/' test_sql_tok
one src/sql/keyword.c 's/case TK_KEY: case TK_OF:/case TK_OF:/' test_sql_tok
one src/sql/tok.c 's/\*type = TK_QNUMBER;/*type = TK_INTEGER;/' test_sql_tok
one src/sql/parse_core.c 's/p->prev.off + 1 : n;/p->prev.off : n;/' test_sql_parse
one src/sql/parse_core.c 's/#define PARSE_BASE_CELLS 3/#define PARSE_BASE_CELLS 4/' test_sql_parse
one src/sql/parse_core.c 's/longjmp(p->jmp, 1);  \/\* SQLite stops/(void)0;  \/* SQLite stops/' test_sql_parse
one src/sql/features.c 's/set(u, IDB_SQL_FEAT_FROM_NATURAL);/;/' test_sql_features
one src/sql/features.c 's/table\[f\].phase > built_phase/table[f].phase >= built_phase/' test_sql_features
one src/sql/parse_core.c 's/"incomplete input"/"incomplete"/' test_sql_golden
one src/sql/ast_print.c 's/sb_puts(b, " ISNULL");/sb_puts(b, " NOTNULL");/' test_sql_golden
one src/sql/parse_expr.c 's/(negated ? IDB_SQL_OP_ISNOT : IDB_SQL_OP_IS)/(negated ? IDB_SQL_OP_IS : IDB_SQL_OP_ISNOT)/' test_sql_golden
one src/sql/parse_ddl.c 's/if (CUR(p).type != TK_COMMA) {/if (1) {/' test_sql_golden
one src/sql/ast_print.c "s/(\*w >= '0' \&\& \*w <= '9') ||$/(*w >= '0' \&\& *w <= '9') || 0 ||/; s/^            \*w == '\$')$/            0)/" test_sql_golden
one src/sql/ast_dump.c 's/attr_str(d, "gen_type", k->gen_type);/attr_int(d, "always", k->gen_always); attr_str(d, "gen_type", k->gen_type);/' test_sql_golden
exit $bad
