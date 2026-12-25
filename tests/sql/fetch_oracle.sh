#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# fetch_oracle.sh: the pinned SQLite 3.54.0 amalgamation into build/oracle/ for the parser's golden
# generator (tests/sql/sql_golden_gen.c). Test-only: never committed, never linked into the library.
# The sha256 pin is checked before anything is unpacked. Prints the unpacked directory.
#   sh tests/sql/fetch_oracle.sh [build_dir]
set -eu
B=${1:-build}
VER=3540000
URL=https://sqlite.org/2026/sqlite-amalgamation-$VER.zip
SHA=68e913b0fe8ec6b4e5f391c594a28872884e80d6cd042a1e50c957be46b5aa4d
D="$B/oracle"
Z="$D/sqlite-amalgamation-$VER.zip"
mkdir -p "$D"
[ -f "$Z" ] || curl -sSfL -o "$Z" "$URL"
if command -v sha256sum >/dev/null 2>&1; then GOT=$(sha256sum "$Z" | cut -d' ' -f1)
else GOT=$(shasum -a 256 "$Z" | cut -d' ' -f1); fi
if [ "$GOT" != "$SHA" ]; then
    echo "fetch_oracle: sha256 mismatch: $GOT" >&2
    rm -f "$Z"
    exit 1
fi
[ -f "$D/sqlite-amalgamation-$VER/sqlite3.c" ] || unzip -oq "$Z" -d "$D"
echo "$D/sqlite-amalgamation-$VER"
