#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# fetch_unicode.sh: the Unicode 6.1.0 files the unicode61 tables are generated from (the version
# SQLite 3.54.0's tables come from: its ext/fts3/unicode/ copies are byte-identical to these).
# Never committed; each file's sha256 is checked before it is used.
# Usage: sh tools/fetch_unicode.sh [build_dir]    prints the directory holding the two files
set -eu
B=${1:-build}
D="$B/unicode/6.1.0"
URL=https://www.unicode.org/Public/6.1.0/ucd
mkdir -p "$D"
fetch() {
    [ -f "$D/$1" ] || curl -sSfL -o "$D/$1.part" "$URL/$1"
    [ -f "$D/$1" ] || mv "$D/$1.part" "$D/$1"
    GOT=$( (shasum -a 256 "$D/$1" 2>/dev/null || sha256sum "$D/$1") | cut -d' ' -f1)
    if [ "$GOT" != "$2" ]; then
        echo "fetch_unicode: $1 sha256 mismatch: $GOT" >&2
        rm -f "$D/$1"
        exit 1
    fi
}
fetch UnicodeData.txt 3066262585a3c4f407b16db787e6d3a6e033b90f27405b6c76d1babefffca6ad
fetch CaseFolding.txt 4c0bece13821a24f469bb8d16ea33fc7da6436b7ebe64c78635673dbfaa88edc
echo "$D"
