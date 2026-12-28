#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# import-sqlite --schema then verify-against-sqlite --schema on every SQLite database the public
# corpora leave behind (replayed by idb_difftest on the oracle). Each must import and verify,
# except a database with a virtual table, which must be refused as not imported yet.
#   import_corpora.sh <idb_difftest> <ingotdb-sqlite> <work dir> [launcher] corpus...
set -eu
diff=$1 cli=$2 work=$3 run=$4
shift 4
rm -rf "$work"
mkdir -p "$work"
$run "$diff" --work "$work/replay" --expect green "$@" > "$work/replay.txt"
ok=0 refused=0 bad=0
for db in "$work"/replay/*/a/*.db; do
    store="$work/$(echo "$db" | tr / _ | sed 's/\.db$//').idb"
    if $run "$cli" import-sqlite --schema "$db" "$store" > "$work/out.txt" 2>&1; then
        if $run "$cli" verify-against-sqlite --schema "$db" "$store" > "$work/out.txt" 2>&1; then
            ok=$((ok + 1))
        else
            echo "import_corpora: $db: verify failed:" >&2
            cat "$work/out.txt" >&2
            bad=$((bad + 1))
        fi
    elif grep -q 'virtual tables are not imported yet' "$work/out.txt"; then
        refused=$((refused + 1))
    else
        echo "import_corpora: $db: import failed:" >&2
        cat "$work/out.txt" >&2
        bad=$((bad + 1))
    fi
done
echo "import_corpora: $ok databases imported and verified, $refused refused (virtual tables), $bad failed"
[ "$bad" = 0 ] && [ "$ok" -gt 0 ]
