#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# fetch_sqlite.sh: the SQLite test oracle (the 3.54.0 amalgamation, public domain) into
# <build>/oracle/sqlite-amalgamation-3540000/. Test-only: never committed, never linked into
# libingotdb. The sha256 pin is checked before anything is unpacked; a mismatch deletes the
# download and fails.
#
#   sh tests/oracle/fetch_sqlite.sh [build_dir]     (default build; prints the unpacked dir)
set -eu
B=${1:-build}
VER=3540000
URL=https://sqlite.org/2026/sqlite-amalgamation-$VER.zip
SHA=68e913b0fe8ec6b4e5f391c594a28872884e80d6cd042a1e50c957be46b5aa4d
D="$B/oracle"
Z="$D/sqlite-amalgamation-$VER.zip"

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

mkdir -p "$D"
if [ ! -f "$D/sqlite-amalgamation-$VER/sqlite3.c" ]; then
    [ -f "$Z" ] || curl -sSfL --retry 3 -o "$Z.part" "$URL"
    [ -f "$Z" ] || mv "$Z.part" "$Z"
    GOT=$(sha256 "$Z")
    if [ "$GOT" != "$SHA" ]; then
        echo "fetch_sqlite: sha256 mismatch for $Z: $GOT (want $SHA)" >&2
        rm -f "$Z"
        exit 1
    fi
    unzip -oq "$Z" -d "$D"
fi
echo "$D/sqlite-amalgamation-$VER"
