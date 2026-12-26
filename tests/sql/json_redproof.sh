#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# json_redproof.sh: prove test_sql_expr can fail on the JSON functions (Phase 13). Each line
# breaks one rule of the JSON layer with sed, rebuilds, and requires test_sql_expr to FAIL (its
# golden json.expect and the json / each stream digests); then restores the file and requires
# it to pass. Objects, the library and the test binary are deleted around every build (make
# 3.81 skips same-second edits). From the repository root: make json-redproof.
set -u
CFG=${CFG:-build/cc}
T=test_sql_expr
bad=0

one() {
    f=$1; expr=$2
    cp "$f" "$f.redproof"
    sed "$expr" "$f.redproof" > "$f"
    if cmp -s "$f" "$f.redproof"; then
        echo "redproof: '$expr' did not change $f"; mv "$f.redproof" "$f"; bad=1; return
    fi
    rm -rf "$CFG/src/sql" "$CFG/libingotdb.a" "$CFG/tests/$T" "$CFG/tests/$T.o"
    make "$CFG/tests/$T" >/dev/null 2>&1
    if [ -x "$CFG/tests/$T" ]; then "$CFG/tests/$T" >/dev/null 2>&1; broken=$?; else broken=0; fi
    mv "$f.redproof" "$f"
    touch "$f"
    rm -rf "$CFG/src/sql" "$CFG/libingotdb.a" "$CFG/tests/$T" "$CFG/tests/$T.o"
    make "$CFG/tests/$T" >/dev/null 2>&1
    "$CFG/tests/$T" >/dev/null 2>&1; fixed=$?
    # a break must build and fail the test (a break that does not build proves nothing)
    if [ $broken -eq 0 ] || [ $fixed -ne 0 ]; then bad=1; s=FAIL; else s=ok; fi
    echo "redproof $s: $T broken=$broken restored=$fixed ($f: $expr)"
}

# text -> JSONB (json_text.c)
one src/sql/json_text.c 's/                    op = IDB_JSONB_TEXTJ;/                    ;/'
one src/sql/json_text.c '/case 0x0b: case 0x0c: case .\/.: case 0xc2:/,/continue;/s/                p->nonstd = 1;/                ;/'
one src/sql/json_text.c 's/    if (++p->depth > IDB_JSON_MAX_DEPTH) {/    if (++p->depth > IDB_JSON_MAX_DEPTH + 1) {/'
one src/sql/json_text.c 's/(c == .0. \&\& !isdig((unsigned char)z\[j + 1\]))/(c == '"'0'"')/'
# JSONB bytes (json_blob.c)
one src/sql/json_blob.c 's/         idb_json_validity(p, 0, p->nblob, 1) == 0))/         1))/'
one src/sql/json_blob.c 's/            if (s->n + n + 7 > IDB_JSON_STR_STATIC)/            if (s->n + n + 9 > IDB_JSON_STR_STATIC)/'
one src/sql/json_blob.c 's/        if (x == IDB_JSONB_OBJECT \&\& (cnt \& 1) == 0) {/        if (0) {/'
# rendering and SQL values (json_render.c)
one src/sql/json_render.c 's/            } else if ((u >> 60) != 0) {/            } else if ((u >> 63) != 0) {/'
one src/sql/json_render.c 's/            idb_json_str_char(out, .0.);$/            ;/'
one src/sql/json_render.c 's/            \*out = ((v \& 0x3ff) << 10) + (lo \& 0x3ff) + 0x10000;/            *out = v;/'
one src/sql/json_render.c 's/        } else if (rc == 3 \&\& neg) {/        } else if (rc == 3 \&\& 0) {/'
one src/sql/json_render.c 's/        if (v->type == IDB_SQL_TEXT \&\& v->subtype != IDB_JSON_SUBTYPE)/        if (v->type == IDB_SQL_TEXT)/'
one src/sql/json_render.c 's/        idb_sql_value_set_subtype(c->result, IDB_JSON_SUBTYPE);/        ;/'
one src/sql/json_render.c 's/    if (s.n >= IDB_JSON_STR_STATIC) \/\* jsonStringTerminate.s check \*\//    if (s.n > IDB_JSON_STR_STATIC)/'
# paths, edits, merge patch (json_path.c)
one src/sql/json_path.c 's/        kk = idb_json_array_count(p, root);/        kk = idb_json_array_count(p, root) + 1;/'
one src/sql/json_path.c "s/    ins->blob = (uint8_t \*)\&empty\[tail\[0\] == '.'\];/    ins->blob = (uint8_t *)\&empty[1];/"
one src/sql/json_path.c 's/            if (x == 0) { \/\* null removes it \*\//            if (x == 99) {/'
one src/sql/json_path.c "s/        if (path\[i\] == .\\\\..)$/        if (0)/"
# the parse cache (json_cache.c)
one src/sql/json_cache.c 's/    if (!k || v->type != IDB_SQL_TEXT)/    if (1)/'
one src/sql/json_cache.c 's/    if (i < k->n - 1) { \/\* the entry becomes the most recent \*\//    if (0) {/'
# functions (func_json.c)
one src/sql/func_json.c "s/        if (path\[0\] == '-')/        if (0)/"
one src/sql/func_json.c 's/        if (f < 1 || f > 15) {/        if (f < 0 || f > 15) {/'
one src/sql/func_json.c 's/            if (edit == IDB_JEDIT_REPL || edit == IDB_JEDIT_SET)/            if (edit == IDB_JEDIT_SET)/'
one src/sql/func_json.c "s/                if (z\[i + 1\] == ',')/                if (0)/"
one src/sql/func_json.c 's/                if (mode == EXTRACT \&\& !c->rc \&\& (p->blob\[j\] \& 0x0f) >= IDB_JSONB_ARRAY)/                if (0)/'
# json_each / json_tree (json_each.c)
one src/sql/json_each.c 's/                if (x + idb_json_payload(\&cur->p, x, \&sz) == cur->i)/                if (x + idb_json_payload(\&cur->p, x, \&sz) == cur->i || 1)/'
one src/sql/json_each.c 's/    int quote = sz == 0 || !idb_json_isalpha((unsigned char)z\[0\]);/    int quote = sz == 0;/'
one src/sql/json_each.c 's/            pp->key = -1;/            pp->key = 0;/'
one src/sql/json_each.c 's/        if (!c.rc \&\& (cur->p.blob\[i\] \& 0x0f) >= IDB_JSONB_ARRAY)/        if (0)/'
# subtype through the value layer and the arrows
one src/sql/value.c 's/            dst->subtype = src->subtype;/            ;/'
one src/sql/affinity.c 's/            v->subtype = 0; \/\* MemSetTypeFlag clears MEM_Subtype \*\//            ;/'
one src/sql/expr_bind_call.c 's/    const char \*name = e->op == IDB_SQL_OP_PTR ? "->" : "->>";/    const char *name = "->";/'

[ $bad -eq 0 ] && echo "json-redproof: every break failed the test" || echo "json-redproof: FAILED"
exit $bad
