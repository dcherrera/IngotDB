#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# Compile a store's SQLite sources unchanged against idb_sqlite_compat.h (spec v2 §23.8).
#   compile_store.sh <checkout> <rev> <work dir> <libingotdb.a> "<cc> <cflags>" <file>...
# The files (and the checkout's include/) come from git at <rev>, so nothing of the store is kept
# in this repository; each is checked byte for byte against <rev>, must include <sqlite3.h>, and
# compiles with tests/compat/shim first on the include path. The objects must then reference no
# sqlite3_* symbol, and every idb_sql_* symbol they need must be defined in libingotdb.
set -eu
co=$1 rev=$2 work=$3 lib=$4 cc=$5
shift 5
rm -rf "$work"
mkdir -p "$work/src" "$work/obj"
git -C "$co" archive "$rev" include "$@" | tar -x -C "$work/src"
n=0
for f in "$@"; do
    want=$(git -C "$co" rev-parse "$rev:$f")
    got=$(git hash-object "$work/src/$f")
    [ "$want" = "$got" ] || { echo "compile-store: $f differs from $rev" >&2; exit 1; }
    grep -q '#include <sqlite3.h>' "$work/src/$f" || {
        echo "compile-store: $f does not include <sqlite3.h>" >&2; exit 1; }
    o="$work/obj/$(echo "$f" | tr / _ | sed 's/\.c$/.o/')"
    $cc -Itests/compat/shim -Iinclude -I"$work/src/include" -c -o "$o" "$work/src/$f"
    n=$((n + 1))
done
if nm -u "$work"/obj/*.o | grep -E '(^| )_?sqlite3_' >&2; then
    echo "compile-store: sqlite3_* symbols left in the objects" >&2
    exit 1
fi
nm -u "$work"/obj/*.o | grep -oE '_?idb_sql_[a-z0-9_]+' | sed 's/^_//' | sort -u > "$work/needed.txt"
nm "$lib" 2>/dev/null | grep -E ' T _?idb_sql_' | grep -oE 'idb_sql_[a-z0-9_]+' | sort -u > "$work/have.txt"
missing=$(comm -23 "$work/needed.txt" "$work/have.txt")
[ -z "$missing" ] || { echo "compile-store: not in libingotdb: $missing" >&2; exit 1; }
echo "compile-store: $n files compiled unchanged; $(wc -l < "$work/needed.txt" | tr -d ' ') idb_sql_* calls, all in libingotdb"
