/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_misc.c
 * @brief CREATE TRIGGER (BEFORE / AFTER / INSTEAD OF, UPDATE OF, FOR EACH ROW, WHEN, step
 *        bodies), transactions and savepoints, PRAGMA, VACUUM [INTO], ATTACH, DETACH, REINDEX,
 *        ANALYZE.
 *
 * @status Complete for SQLite 3.54.0's grammar.
 * @issues None
 * @todo None
 */
#include "sql/parse_int.h"

/* ---- CREATE TRIGGER ---- */

static idb_sql_stmt *parse_trigger_step(idb_sql_parser *p)
{
    idb_sql_stmt *s = palloc(p, sizeof *s);
    uint32_t start = CUR(p).off;

    switch (CUR(p).type) {
    case TK_UPDATE:
        parse_update(p, s, NULL, 1);
        break;
    case TK_INSERT:
    case TK_REPLACE:
        parse_insert(p, s, NULL, 1);
        break;
    case TK_DELETE:
        parse_delete(p, s, NULL, 1);
        break;
    case TK_SELECT:
    case TK_VALUES:
    case TK_WITH:
        s->kind = IDB_SQL_STMT_SELECT;
        s->u.select = parse_select(p);
        break;
    default:
        fail_syntax(p);
    }
    s->text = span_from(p, start);
    return s;
}

void parse_create_trigger(idb_sql_parser *p, idb_sql_stmt *s, int temp)
{
    idb_sql_create_trigger *tr = &s->u.create_trigger;
    int cap = 0;

    s->kind = IDB_SQL_STMT_CREATE_TRIGGER;
    tr->temp = temp;
    expect(p, TK_TRIGGER);
    parse_ifnotexists(p, &tr->if_not_exists);
    parse_fullname(p, &tr->schema, &tr->name);
    if (accept(p, TK_BEFORE)) {
        tr->time = IDB_SQL_TRIG_BEFORE;
    } else if (accept(p, TK_AFTER)) {
        tr->time = IDB_SQL_TRIG_AFTER;
    } else if (accept(p, TK_INSTEAD)) {
        expect(p, TK_OF);
        tr->time = IDB_SQL_TRIG_INSTEAD_OF;
    }
    if (accept(p, TK_DELETE)) {
        tr->event = IDB_SQL_TRIG_DELETE;
    } else if (accept(p, TK_INSERT)) {
        tr->event = IDB_SQL_TRIG_INSERT;
    } else if (accept(p, TK_UPDATE)) {
        tr->event = IDB_SQL_TRIG_UPDATE;
        if (accept(p, TK_OF))
            tr->of_columns = parse_idlist(p, &tr->nof_columns);
    } else {
        fail_syntax(p);
    }
    expect(p, TK_ON);
    parse_fullname(p, &tr->table_schema, &tr->table);
    if (accept(p, TK_FOR)) {
        expect(p, TK_EACH);
        expect(p, TK_ROW);
        tr->for_each_row = 1;
    }
    if (accept(p, TK_WHEN))
        tr->when = parse_expr(p);
    expect(p, TK_BEGIN);
    do {
        tr->steps = grow(p, tr->steps, tr->nsteps, &cap, sizeof *tr->steps);
        tr->steps[tr->nsteps++] = parse_trigger_step(p);
        expect(p, TK_SEMI);
    } while (CUR(p).type != TK_END);
    expect(p, TK_END);
}

/* ---- transactions ---- */

static void parse_trans_opt(idb_sql_parser *p, idb_sql_txn *t)
{
    if (!accept(p, TK_TRANSACTION))
        return;
    t->transaction_kw = 1;
    if (tk_is_nm(CUR(p).type))
        t->txn_name = parse_nm(p);
}

void parse_transaction(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_txn *t = &s->u.txn;
    int tk = CUR(p).type;

    advance(p);
    switch (tk) {
    case TK_BEGIN:
        s->kind = IDB_SQL_STMT_BEGIN;
        if (accept(p, TK_DEFERRED))
            t->mode = IDB_SQL_TXN_DEFERRED;
        else if (accept(p, TK_IMMEDIATE))
            t->mode = IDB_SQL_TXN_IMMEDIATE;
        else if (accept(p, TK_EXCLUSIVE))
            t->mode = IDB_SQL_TXN_EXCLUSIVE;
        parse_trans_opt(p, t);
        return;
    case TK_COMMIT:
    case TK_END:
        s->kind = IDB_SQL_STMT_COMMIT;
        t->end_kw = tk == TK_END;
        parse_trans_opt(p, t);
        return;
    case TK_ROLLBACK:
        s->kind = IDB_SQL_STMT_ROLLBACK;
        parse_trans_opt(p, t);
        if (accept(p, TK_TO)) {
            t->savepoint_kw = accept(p, TK_SAVEPOINT);
            t->savepoint = parse_nm(p);
        }
        return;
    case TK_SAVEPOINT:
        s->kind = IDB_SQL_STMT_SAVEPOINT;
        t->savepoint = parse_nm(p);
        return;
    default: /* RELEASE */
        s->kind = IDB_SQL_STMT_RELEASE;
        t->savepoint_kw = accept(p, TK_SAVEPOINT);
        t->savepoint = parse_nm(p);
        return;
    }
}

/* ---- PRAGMA nm [. nm] [= value | (value)] ---- */

static void parse_pragma_value(idb_sql_parser *p, idb_sql_pragma *pr)
{
    int t = CUR(p).type;

    pr->has_value = 1;
    if (t == TK_MINUS || t == TK_PLUS) {
        pr->negative = t == TK_MINUS;
        advance(p);
        t = CUR(p).type;
        if (t != TK_INTEGER && t != TK_FLOAT)
            fail_syntax(p);
    }
    if (t == TK_INTEGER || t == TK_FLOAT || t == TK_ON || t == TK_DELETE || t == TK_DEFAULT) {
        pr->value = tok_text(p, &CUR(p));
        advance(p);
        return;
    }
    if (pr->negative || !tk_is_nm(t))
        fail_syntax(p);
    idb_sql_name nm = parse_nm(p);
    pr->value = nm.z;
    pr->value_quote = nm.quote;
    pr->value_is_name = 1;
}

void parse_pragma(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_pragma *pr = &s->u.pragma;

    s->kind = IDB_SQL_STMT_PRAGMA;
    expect(p, TK_PRAGMA);
    parse_fullname(p, &pr->schema, &pr->name);
    if (accept(p, TK_EQ)) {
        parse_pragma_value(p, pr);
    } else if (accept(p, TK_LP)) {
        pr->paren = 1;
        parse_pragma_value(p, pr);
        expect(p, TK_RP);
    }
}

/* ---- VACUUM, ATTACH, DETACH, REINDEX, ANALYZE ---- */

void parse_misc_command(idb_sql_parser *p, idb_sql_stmt *s)
{
    idb_sql_misc *m = &s->u.misc;
    int tk = CUR(p).type;

    advance(p);
    switch (tk) {
    case TK_VACUUM:
        s->kind = IDB_SQL_STMT_VACUUM;
        if (tk_is_nm(CUR(p).type)) {
            m->has_name = 1;
            m->name = parse_nm(p);
        }
        if (accept(p, TK_INTO))
            m->expr = parse_expr(p);
        return;
    case TK_ATTACH:
        s->kind = IDB_SQL_STMT_ATTACH;
        m->database_kw = accept(p, TK_DATABASE);
        m->expr = parse_expr(p);
        expect(p, TK_AS);
        m->expr2 = parse_expr(p);
        if (accept(p, TK_KEY))
            m->key = parse_expr(p);
        return;
    case TK_DETACH:
        s->kind = IDB_SQL_STMT_DETACH;
        m->database_kw = accept(p, TK_DATABASE);
        m->expr = parse_expr(p);
        return;
    default: /* REINDEX, ANALYZE */
        s->kind = tk == TK_REINDEX ? IDB_SQL_STMT_REINDEX : IDB_SQL_STMT_ANALYZE;
        if (tk_is_nm(CUR(p).type)) {
            m->has_name = 1;
            parse_fullname(p, &m->schema, &m->name);
        }
        return;
    }
}
