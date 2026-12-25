/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_dml.c
 * @brief INSERT / REPLACE (VALUES, SELECT, DEFAULT VALUES, every UPSERT form, RETURNING), UPDATE
 *        (OR conflict, SET lists incl. row values, FROM, RETURNING), DELETE, and their trigger-body
 *        forms.
 *
 * @status Complete for SQLite 3.54.0's grammar (the amalgamation has no DELETE/UPDATE
 *         ORDER BY ... LIMIT, so neither does this).
 * @issues None
 * @todo None
 */
#include "sql/parse_int.h"

int parse_resolvetype(idb_sql_parser *p)
{
    static const struct { int tk, conflict; } map[] = {
        {TK_ROLLBACK, IDB_SQL_CONFLICT_ROLLBACK}, {TK_ABORT, IDB_SQL_CONFLICT_ABORT},
        {TK_FAIL, IDB_SQL_CONFLICT_FAIL}, {TK_IGNORE, IDB_SQL_CONFLICT_IGNORE},
        {TK_REPLACE, IDB_SQL_CONFLICT_REPLACE},
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (accept(p, map[i].tk))
            return map[i].conflict;
    fail_syntax(p);
}

int parse_orconf(idb_sql_parser *p)
{
    return accept(p, TK_OR) ? parse_resolvetype(p) : IDB_SQL_CONFLICT_NONE;
}

/* xfullname ::= nm [. nm] [AS nm] */
void parse_qualified(idb_sql_parser *p, idb_sql_qualified *q, int allow_alias)
{
    q->table = parse_nm(p);
    if (accept(p, TK_DOT)) {
        q->schema = q->table;
        q->table = parse_nm(p);
    }
    if (allow_alias && accept(p, TK_AS))
        q->alias = parse_nm(p);
}

static int vector_size(const idb_sql_expr *e)
{
    return e->kind == IDB_SQL_E_VECTOR ? e->list->n : 1;
}

/* setlist ::= (nm | (idlist)) = expr {, ...} */
idb_sql_list *parse_setlist(idb_sql_parser *p)
{
    idb_sql_list *l = NULL;

    do {
        idb_sql_item *it = list_push(p, &l);
        if (accept(p, TK_LP)) {
            it->set_names = parse_idlist(p, &it->nset_names);
            expect(p, TK_RP);
            expect(p, TK_EQ);
            it->expr = parse_expr(p);
            int n = vector_size(it->expr);
            if (it->expr->kind != IDB_SQL_E_SUBQUERY && n != it->nset_names)
                fail_action(p, -1, "%d columns assigned %d values", it->nset_names, n);
        } else {
            it->name = parse_nm(p);
            expect(p, TK_EQ);
            it->expr = parse_expr(p);
        }
    } while (accept(p, TK_COMMA));
    return l;
}

static idb_sql_list *parse_returning(idb_sql_parser *p, int in_trigger)
{
    idb_sql_list *l = parse_selcollist(p);
    if (in_trigger)
        fail_action(p, -1, "cannot use RETURNING in a trigger");
    return l;
}

/* upsert ::= [ON CONFLICT [(sortlist) [WHERE expr]] DO (NOTHING | UPDATE SET setlist [WHERE])]...
 *            [RETURNING selcollist]; only the last clause may leave out the target. */
static void parse_upsert(idb_sql_parser *p, idb_sql_insert *ins, int in_trigger)
{
    idb_sql_upsert **tail = &ins->upsert;

    for (;;) {
        if (accept(p, TK_RETURNING)) {
            ins->returning = parse_returning(p, in_trigger);
            return;
        }
        if (!accept(p, TK_ON))
            return;
        expect(p, TK_CONFLICT);
        idb_sql_upsert *u = palloc(p, sizeof *u);
        *tail = u;
        tail = &u->next;
        int targeted = 0;
        if (accept(p, TK_LP)) {
            targeted = 1;
            u->target = parse_sortlist(p);
            expect(p, TK_RP);
            if (accept(p, TK_WHERE))
                u->target_where = parse_expr(p);
        }
        expect(p, TK_DO);
        if (accept(p, TK_NOTHING)) {
            u->do_nothing = 1;
        } else {
            expect(p, TK_UPDATE);
            expect(p, TK_SET);
            u->set = parse_setlist(p);
            if (accept(p, TK_WHERE))
                u->where = parse_expr(p);
        }
        if (!targeted) {
            if (accept(p, TK_RETURNING))
                ins->returning = parse_returning(p, in_trigger);
            return;
        }
    }
}

void parse_insert(idb_sql_parser *p, idb_sql_stmt *s, idb_sql_with *with, int in_trigger)
{
    idb_sql_insert *ins = &s->u.insert;

    s->kind = IDB_SQL_STMT_INSERT;
    ins->with = with;
    if (accept(p, TK_REPLACE)) {
        ins->replace_into = 1;
        ins->conflict = IDB_SQL_CONFLICT_REPLACE;
    } else {
        expect(p, TK_INSERT);
        ins->conflict = parse_orconf(p);
    }
    expect(p, TK_INTO);
    parse_qualified(p, &ins->target, 1);
    if (accept(p, TK_LP)) {
        ins->has_columns = 1;
        ins->columns = parse_idlist(p, &ins->ncolumns);
        expect(p, TK_RP);
    }
    if (!in_trigger && accept(p, TK_DEFAULT)) {
        expect(p, TK_VALUES);
        ins->default_values = 1;
        if (accept(p, TK_RETURNING))
            ins->returning = parse_returning(p, 0);
        return;
    }
    ins->select = parse_select(p);
    parse_upsert(p, ins, in_trigger);
}

static void parse_indexed_opt(idb_sql_parser *p, idb_sql_name *by, int *not_indexed,
                              int in_trigger)
{
    if (accept(p, TK_INDEXED)) {
        expect(p, TK_BY);
        *by = parse_nm(p);
        if (in_trigger)
            fail_action(p, -1, "the INDEXED BY clause is not allowed on UPDATE or DELETE "
                               "statements within triggers");
    } else if (accept(p, TK_NOT)) {
        expect(p, TK_INDEXED);
        *not_indexed = 1;
        if (in_trigger)
            fail_action(p, -1, "the NOT INDEXED clause is not allowed on UPDATE or DELETE "
                               "statements within triggers");
    }
}

void parse_update(idb_sql_parser *p, idb_sql_stmt *s, idb_sql_with *with, int in_trigger)
{
    idb_sql_update *u = &s->u.update;

    s->kind = IDB_SQL_STMT_UPDATE;
    u->with = with;
    expect(p, TK_UPDATE);
    u->conflict = parse_orconf(p);
    parse_qualified(p, &u->target, 1);
    parse_indexed_opt(p, &u->indexed_by, &u->not_indexed, in_trigger);
    expect(p, TK_SET);
    u->set = parse_setlist(p);
    if (CUR(p).type == TK_FROM)
        u->from = parse_from(p);
    if (accept(p, TK_WHERE))
        u->where = parse_expr(p);
    if (!in_trigger && accept(p, TK_RETURNING))
        u->returning = parse_returning(p, 0);
    if (u->set->n > p->max_column)
        fail_action(p, -1, "too many columns in set list");
}

void parse_delete(idb_sql_parser *p, idb_sql_stmt *s, idb_sql_with *with, int in_trigger)
{
    idb_sql_delete *d = &s->u.del;

    s->kind = IDB_SQL_STMT_DELETE;
    d->with = with;
    expect(p, TK_DELETE);
    expect(p, TK_FROM);
    parse_qualified(p, &d->target, 1);
    parse_indexed_opt(p, &d->indexed_by, &d->not_indexed, in_trigger);
    if (accept(p, TK_WHERE))
        d->where = parse_expr(p);
    if (!in_trigger && accept(p, TK_RETURNING))
        d->returning = parse_returning(p, 0);
}
