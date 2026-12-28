#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# Red proof for the public SQL API and the SQL commands of the ingotdb tool: each mutant breaks one
# rule and must make compattest, test_sql_api, test_cli_sql or make cli-sqlite-test fail. The file
# is restored (and its object removed, so make cannot skip the rebuild) after each one.
#   CC=cc sh tests/compat/redproof.sh
set -u
CC=${CC:-cc}
cfg=build/$(basename "$CC")
fail=0 n=0
mutant() { # file perl-substitution what
    f=$1 sub=$2 what=$3
    n=$((n + 1))
    cp "$f" "$f.orig"
    perl -0pi -e "$sub" "$f"
    if cmp -s "$f" "$f.orig"; then
        echo "redproof: pattern not found: $what" >&2
        fail=1
    else
        rm -f "$cfg/${f%.c}.o"
        if make -s CC="$CC" compattest >/dev/null 2>&1 &&
           make -s CC="$CC" "$cfg/tests/test_sql_api" >/dev/null 2>&1 &&
           "$cfg/tests/test_sql_api" >/dev/null 2>&1 &&
           make -s CC="$CC" "$cfg/tests/test_cli_sql" >/dev/null 2>&1 &&
           "$cfg/tests/test_cli_sql" >/dev/null 2>&1 &&
           make -s CC="$CC" cli-sqlite-test >/dev/null 2>&1; then
            echo "redproof: NOT caught: $what" >&2
            fail=1
        else
            echo "redproof: caught: $what"
        fi
    fi
    mv "$f.orig" "$f"
    touch "$f"
    rm -f "$cfg/${f%.c}.o"
}
A=src/sql/api.c U=src/sql/api_util.c
mutant $A 's/return db->extended \? code : code & 0xff;/return code;/' "codes always extended"
mutant $A 's/if \(s->state != API_READY\) \{\n        rc = IDB_SQL_MISUSE;/if (0) {\n        rc = IDB_SQL_MISUSE;/' "bind on a busy statement allowed"
mutant $A 's/        else if \(v->n\)\n            z = v->z;/        else\n            z = v->z;/' "zero-length blob pointer not NULL"
mutant $A 's/            mark_text\(s, i\);/            (void)0;/' "column_text leaves a BLOB typed BLOB"
mutant $A 's/if \(\(db->tmask & IDB_SQL_TRACE_STMT\) && db->tcb\)/if (0)/' "no TRACE_STMT"
mutant $A 's/idb_sql_api_error\(s->db, rc, rc \? s->emsg : NULL\);/(void)0;/' "reset does not transfer the run error"
mutant $A 's/if \(s->state == API_HALT\) \{/if (0) {/' "no auto-reset bookkeeping"
mutant $A 's/db->store->lock_timeout_ms = ms > 0 \? ms : -1;/db->store->lock_timeout_ms = -1;/' "busy_timeout ignored"
mutant $A 's/        n -= 3;\n/\n/' "x.db not mapped to x.idb"
mutant $A 's/        return IDB_SQL_MISUSE;\n    return bind_bytes\(s, i, IDB_SQL_BLOB/        return IDB_SQL_RANGE;\n    return bind_bytes(s, i, IDB_SQL_BLOB/' "bind_blob with a negative length not MISUSE"
mutant $A 's/            custom = 0;\n/\n/' "destructor called at bind time"
mutant $U 's/                idb_sql_api_error\(db, IDB_SQL_ABORT, NULL\);\n                return IDB_SQL_ABORT;/                return IDB_SQL_OK;/' "exec callback abort ignored"
mutant $U 's/            if \(\*z == 0\) \/\* an unterminated comment is pending: incomplete \(3.54.0\) \*\/\n                return 0;/            if (*z == 0)\n                return state == 1;/' "complete with a trailing -- comment"
mutant src/sql/func_printf.c 's/            buf\[0\] = \(char\)\(ch & 0xff\);/            buf[0] = (char)(ch + 1);/' "mprintf %c"
mutant src/sql/func_printf.c 's/(static int64_t arg_integer.*?)if \(is_signed\)/$1if (0)/s' "mprintf signed conversions read unsigned"
mutant src/sql/codegen_select.c 's/            while \(len && \(z\[len - 1\] == '"'"' '"'"'/            while (0 && (z[len - 1] == '"'"' '"'"'/' "result column names keep trailing spaces"
mutant src/idb_check.c 's/sql = \(a->tab->flags & IDB_TABLE_SQL\) != 0;/sql = 0;/' "check --deep builds SQL index keys the v1 way"
T=tools/ingotdb_sqlite_sql.c S=tools/ingotdb_sql.c
mutant $T 's/    if \(!v \|\| v->type != ty\)\n        return 0;/    return 1;/' "verify: every value matches"
mutant $T 's/        if \(want != have && \(want \|\| id\)\) \{/        if (0) {/' "verify: counters not compared"
mutant $T 's/        if \(id && seq > have\)/        if (0)/' "import: AUTOINCREMENT counters not copied"
mutant $T 's/    for \(size_t k = 0; k < sizeof kinds \/ sizeof kinds\[0\]; k\+\+\) \{\n        if \(run_creates/    for (size_t k = 0; k < 0; k++) {\n        if (run_creates/' "import: no trial of the schema"
mutant $T 's/        if \(find\(&a, b.name\[k\]\) < 0\) \{/        if (0) {/' "verify: objects only in the store not reported"
mutant $S 's/write \? IDB_SQL_OPEN_READWRITE \| IDB_SQL_OPEN_CREATE : IDB_SQL_OPEN_READONLY/IDB_SQL_OPEN_READWRITE | IDB_SQL_OPEN_CREATE/' "sql: writes without --write"
mutant $S 's/        if \(idb_sql_complete\(buf.z\)\) \{/        if (1) {/' "sql prompt: a statement runs before its ;"
echo "redproof: $n mutants, $([ $fail = 0 ] && echo 'all caught' || echo 'FAILED')"
make -s CC="$CC" compattest >/dev/null 2>&1 || { echo "redproof: tree not restored" >&2; exit 1; }
exit $fail
