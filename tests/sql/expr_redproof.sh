#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# expr_redproof.sh: prove test_sql_expr, test_sql_value and test_sql_date can fail. Each line breaks one rule of
# the value layer, the functions, the binder or the evaluator with sed, rebuilds, and requires the
# test (test_sql_expr unless named) to FAIL; then restores the file and requires it to pass. Objects, the library and the test binary
# are deleted around every build (make 3.81 skips same-second edits). From the repository root:
# make expr-redproof.
set -u
CFG=${CFG:-build/cc}
bad=0

one() {
    f=$1; expr=$2; T=${3:-test_sql_expr}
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

# numbers and rendering (num.c, fmt_real.c)
one src/sql/num.c 's/m = (u + 1 + ((u >> 2) \& 1)) >> 2;/m = (u + 1) >> 2;/'
one src/sql/num.c 's/round = fp_decode_round17(z, n, p->idp, ex, r, round);/round += 0 * fp_decode_round17(z, n, p->idp, ex, r, round);/'
one src/sql/num.c 's/ex = ex < 10000 ? ex \* 10 + (int)v : 10000;/ex = ex < 100 ? ex * 10 + (int)v : 100;/'
one src/sql/num.c 's/    if (i < 19)$/    if (i < 18)/'
one src/sql/fmt_real.c 's/    if (bare_point \&\& alt2)/    if (0)/'
one src/sql/fmt_real.c 's/        if (exp < -4 || exp > precision) {/        if (exp < -5 || exp > precision) {/'
# values, affinity, comparison, operators
one src/sql/value.c 's/idb_sql_value_text_to_i64(v, \&ix) < 2) ||/idb_sql_value_text_to_i64(v, \&ix) < 1) ||/'
one src/sql/affinity.c 's/: IDB_SQL_AFF_BLOB;$/: IDB_SQL_AFF_NUMERIC;/'
one src/sql/affinity.c 's/(h \& 0x00ffffff) == /(h \& 0x00ffffff) != /'
one src/sql/compare.c 's/    if (r >= 9223372036854775808.0)$/    if (r > 9223372036854775808.0)/'
one src/sql/compare.c 's/    } else if (aff == IDB_SQL_AFF_TEXT \&\& (a.type/    } else if (0 \&\& (a.type/'
one src/sql/compare.c 's/        return (b->type == IDB_SQL_NULL) - (a->type == IDB_SQL_NULL);/        return 0;/'
one src/sql/value_ops.c 's/            \*fp = 1;$/            *fp = 0;/'
one src/sql/value_ops.c 's/                    ua |= UINT64_MAX << (64 - b);/                    ua |= 0;/'
one src/sql/value_ops.c 's/    if (rc <= 0) {$/    if (rc < 0) {/'
# functions
one src/sql/func_core.c 's/                    z0++;$/                    ;/'
one src/sql/func_core.c 's/r = (double)((int64_t)(r + (r < 0 ? -0.5 : 0.5)));/r = (double)((int64_t)(r + 0.5));/'
one src/sql/func_core.c 's/IDB_SQL_FMT_ALT2 | IDB_SQL_FMT_ZEROPAD);/IDB_SQL_FMT_ALT2);/'
one src/sql/func_core.c 's/            x = 0xfffd;/            x = 0x3f;/'
one src/sql/func_text.c "s/(pattern_info){'%', '_', 0, 1}/(pattern_info){'%', '_', 0, 0}/"
one src/sql/func_text.c 's/        invert = 1;/        invert = 0;/'
one src/sql/func_text.c 's/        p1 += len;/        p1 -= len;/'
one src/sql/func_text.c 's/        while ((side \& 2) \&\& nin > 0) {/        while ((side \& 4) \&\& nin > 0) {/'
one src/sql/func_text.c 's/            return; \/\* sqlite3_value_blob of an empty blob is NULL \*\//            ;/'
one src/sql/func_agg.c 's/        idb_sql_func_error(c, IDB_SQL_ERROR, "integer overflow");/        ;/'
one src/sql/func_agg.c 's/sum_total(p) \/ (double)p->cnt/sum_total(p) \/ (double)(p->cnt + 1)/'
one src/sql/func_agg.c 's/            concat_append(c, p, ",", 1);/            concat_append(c, p, ".", 1);/'
one src/sql/func_agg.c 's/(c->def->user \&\& cmp < 0)/(c->def->user \&\& cmp > 0)/'
one src/sql/expr_agg.c 's/        if (c == 0)$/        if (c == 2)/'
# binder (SQLite's resolve walk and rewrites)
one src/sql/expr_bind.c 's/    if (s->b->err.code \&\& !is_call(e) \&\& e->kind != IDB_SQL_E_ID \&\& e->kind != IDB_SQL_E_ISNULL \&\&/    if (0 \&\& !is_call(e) \&\& e->kind != IDB_SQL_E_ID \&\& e->kind != IDB_SQL_E_ISNULL \&\&/'
one src/sql/expr_bind.c 's/    if (l->always == 1 || r->always == 2)/    if (0)/'
one src/sql/expr_bind.c 's/        x->always = (uint8_t)(i32 ? 1 : 2);/        x->always = 0;/'
one src/sql/expr_bind.c "s/    if (e->nnames == 1 \&\& e->names\[0\].quote == '\"') {/    if (0) {/"
one src/sql/expr_bind.c 's/        if (e->text\[0\] == .0. \&\& (e->text\[1\] == .x. || e->text\[1\] == .X.)) {/        if (0) {/'
one src/sql/expr_bind.c 's/            tv = r->always == 1;/            tv = -1;/'
one src/sql/expr_bind.c 's/        while (operand->kind == IDB_SQL_E_UNARY \&\& operand->op == IDB_SQL_OP_POS)/        while (0)/'
one src/sql/expr_bind.c 's/    if (operand->kind == IDB_SQL_E_INTEGER || operand->kind == IDB_SQL_E_STRING ||/    if (0 ||/'
one src/sql/expr_bind_call.c 's/            s->abort = 0;$/            ;/'
one src/sql/expr_bind_call.c 's/        if (!idb_sql_calls_function(e->left))/        if (1)/'
one src/sql/expr_bind_call.c 's/    x->eager = (uint8_t)(n > 2 \&\& all_constant(args, n));/    x->eager = 0;/'
one src/sql/expr_bind_call.c 's/    x->cmp_aff = a->aff; \/\* exprINAffinity/    x->cmp_aff = 0; \/* exprINAffinity/'
one src/sql/expr_bind_call.c 's/        if (!s->allow_agg) {/        if (0) {/'
# evaluator
one src/sql/expr_eval.c 's/            take = idb_sql_eval_if_false(ev, e->args\[i\], 1);/            take = idb_sql_eval_if_false(ev, e->args[i], 0);/'
one src/sql/expr_eval.c 's/    if (e->opaque)$/    if (0)/'
one src/sql/expr_eval.c 's/            if (idb_sql_eval_expr(ev, e->args\[i\], out) || out->type != IDB_SQL_NULL)/            if (idb_sql_eval_expr(ev, e->args[i], out))/'
# Phase 12b: date/time (func_date*.c)
one src/sql/func_date.c 's/            if (ms > 0.999)/            if (ms > 0.9999)/'
one src/sql/func_date.c 's/    B = 38 - A + (A \/ 4);/    B = 38 - A;/'
one src/sql/func_date.c 's/        year_diff = (2000 + x.Y % 4) - x.Y;/        year_diff = 2000 - x.Y;/'
one src/sql/func_date.c 's/        p->nfloor = (char)(p->D - 29);/        p->nfloor = (char)(p->D - 28);/'
one src/sql/func_date.c 's/        e->now_jdms = t;/        (void)0;/' test_sql_date
one src/sql/func_date.c 's/    return localtime_r(t, out) == NULL;/    return gmtime_r(t, out) == NULL;/' test_sql_date
one src/sql/func_date_mod.c 's/            p->ijd -= 7 \* 86400000;/            ;/'
one src/sql/func_date_mod.c 's/        guess -= err;/        guess -= 0 * err;/'
one src/sql/func_date_mod.c 's/(p->M - 12) \/ 12;/(p->M - 1) \/ 12;/'
one src/sql/func_date_mod.c 's/        p->ijd -= (p->nfloor + 1) \* 86400000;/        p->ijd -= p->nfloor * 86400000;/'
one src/sql/func_date_mod.c 's/    rounder = r < 0 ? -0.5 : +0.5;/    rounder = 0.5;/'
one src/sql/func_date_mod.c 's/        p->valid_ymd = 0; \/\* normalize/        (void)0; \/* normalize/'
one src/sql/func_date_fn.c 's/    case .j.: put_int(s, days_after_jan01(x) + 1, 3, 1); break;/    case 0x6a: put_int(s, days_after_jan01(x), 3, 1); break;/'
one src/sql/func_date_fn.c 's/        put_int(s, days_after_jan01(\&y) \/ 7 + 1, 2, 1);/        put_int(s, days_after_jan01(\&y) \/ 7, 2, 1);/'
one src/sql/func_date_fn.c 's/(int64_t)1486995408 \* 100000;/(int64_t)1486995407 * 100000;/'
one src/sql/func_date_fn.c 's/    default: return 1;/    default: break;/'
one src/sql/date_int.h 's/        return 0;$/        return 1;/'
# Phase 12b: printf (func_printf.c, fmt_real.c, str.c)
one src/sql/func_printf.c 's/                ix = 3;/                ix = 2;/'
one src/sql/func_printf.c 's/    if (lv == 0)$/    if (0)/'
one src/sql/func_printf.c 's/    return u > 0x7fffffffu ? (int64_t)u - 4294967296 : (int64_t)u;/    return (int64_t)u;/'
one src/sql/func_printf.c 's/        buf\[0\] = 0;/        buf[0] = 0x20;/'
one src/sql/func_printf.c 's/                need_quote = 2;/                need_quote = 1;/'
one src/sql/func_printf.c 's/"btn?fr"\[ch - 8\]/"btn?rf"[ch - 8]/'
one src/sql/func_printf.c 's/                    f.width++;/                    ;/'
one src/sql/func_printf.c 's/            idb_sql_str_append(acc, "%", 1);/            idb_sql_str_append(acc, "%", 0);/'
one src/sql/func_printf.c 's/    if (n > acc->limit) {/    if (n > acc->limit + 100) {/'
one src/sql/fmt_real.c 's/    if (!zero)$/    if (0)/'
one src/sql/fmt_real.c 's/            if (e2 % 3 == 0 \&\& e2 > 1)/            if (e2 % 3 == 1 \&\& e2 > 1)/'
one src/sql/str.c 's/    if (n < 0 || s->n + n + 1 > s->limit) {/    if (n < 0 || s->n + n > s->limit) {/'
one src/sql/str.c 's/        idb_sql_value_set_static(c->result, IDB_SQL_TEXT, "", 0);/        ;/'
# value properties (test_sql_value)
one src/sql/num.c 's/        if (r == idb_sql_fp10_to_double(v2, ex + n - jj))/        if (r == idb_sql_fp10_to_double(v2, ex + n - jj) || v2 > 0)/' test_sql_value
one src/sql/compare.c 's/            return -idb_sql_int_float_compare(b->i, a->r);/            return idb_sql_int_float_compare(b->i, a->r);/' test_sql_value
one src/sql/compare.c 's/    return ((double)i < r) ? -1 : ((double)i > r);/    return 0;/' test_sql_value
one src/sql/num.c "s/        tmp\[--i\] = '-';/        ;/" test_sql_value
exit $bad
