/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file parse_select.c
 * @brief SELECT: WITH (incl. RECURSIVE, MATERIALIZED), compounds, VALUES, result columns, FROM
 *        with joins / subqueries / table functions / INDEXED BY, GROUP BY, HAVING, WINDOW,
 *        ORDER BY, LIMIT; id lists.
 *
 * @status Complete for SQLite 3.54.0's SELECT grammar.
 * @issues None
 * @todo None
 */
#include <string.h>

#include "sql/parse_int.h"

int is_select_start(int t) { return t == TK_SELECT || t == TK_VALUES || t == TK_WITH; }

static int ascii_icmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb || !ca)
            return ca - cb;
    }
}

/* ---- id lists ---- */

idb_sql_name *parse_idlist(idb_sql_parser *p, int *n)
{
    idb_sql_name *v = NULL;
    int cap = 0;

    *n = 0;
    do {
        v = grow(p, v, *n, &cap, sizeof *v);
        v[(*n)++] = parse_nm(p);
    } while (accept(p, TK_COMMA));
    return v;
}

/* eidlist ::= nm [COLLATE ids] [ASC|DESC] {, ...}; the extras are an error outside old schemas. */
idb_sql_name *parse_eidlist(idb_sql_parser *p, int *n)
{
    idb_sql_name *v = NULL;
    int cap = 0;

    *n = 0;
    do {
        ptoken t = CUR(p);
        int extra = 0;
        v = grow(p, v, *n, &cap, sizeof *v);
        v[(*n)++] = parse_nm(p);
        if (accept(p, TK_COLLATE)) {
            if (!tk_is_ids(CUR(p).type))
                fail_syntax(p);
            advance(p);
            extra = 1;
        }
        if (accept(p, TK_ASC) || accept(p, TK_DESC))
            extra = 1;
        if (extra && !p->legacy_schema)
            fail_action(p, -1, "syntax error after column name \"%.*s\"", (int)t.len,
                        (const char *)p->z + t.off);
    } while (accept(p, TK_COMMA));
    return v;
}

/* ---- WITH ---- */

idb_sql_with *parse_with(idb_sql_parser *p)
{
    idb_sql_with *w = palloc(p, sizeof *w);
    int cap = 0;

    expect(p, TK_WITH);
    if (accept(p, TK_RECURSIVE))
        w->recursive = 1;
    do {
        w->ctes = grow(p, w->ctes, w->n, &cap, sizeof *w->ctes);
        idb_sql_cte *c = &w->ctes[w->n++];
        memset(c, 0, sizeof *c);
        c->name = parse_nm(p);
        if (accept(p, TK_LP)) {
            c->has_columns = 1;
            c->columns = parse_eidlist(p, &c->ncolumns);
            expect(p, TK_RP);
        }
        expect(p, TK_AS);
        if (accept(p, TK_MATERIALIZED)) {
            c->materialized = IDB_SQL_MAT_YES;
        } else if (accept(p, TK_NOT)) {
            expect(p, TK_MATERIALIZED);
            c->materialized = IDB_SQL_MAT_NO;
        }
        expect(p, TK_LP);
        enter(p, 5);  /* WITH wqlist withnm eidlist_opt wqas LP */
        c->select = parse_select(p);
        leave(p, 5);
        expect(p, TK_RP);
        for (int i = 0; i < w->n - 1; i++)
            if (ascii_icmp(w->ctes[i].name.z, c->name.z) == 0)
                fail_action(p, -1, "duplicate WITH table name: %s", c->name.z);
    } while (accept(p, TK_COMMA));
    return w;
}

/* ---- result columns ---- */

static int is_table_star(idb_sql_parser *p)
{
    int t = CUR(p).type;
    if (!tk_is_nm(t) || t == TK_CAST || t == TK_RAISE || t == TK_CTIME_KW)
        return 0;
    return peek(p, 1)->type == TK_DOT && peek(p, 2)->type == TK_STAR;
}

idb_sql_list *parse_selcollist(idb_sql_parser *p)
{
    idb_sql_list *l = NULL;

    do {
        idb_sql_item *it = list_push(p, &l);
        uint32_t start = CUR(p).off;
        if (CUR(p).type == TK_STAR) {
            it->expr = palloc(p, sizeof *it->expr);
            it->expr->kind = IDB_SQL_E_STAR;
            it->expr->off = start;
            it->expr->height = 1;
            advance(p);
            continue;
        }
        if (is_table_star(p)) {
            idb_sql_expr *e = palloc(p, sizeof *e);
            e->kind = IDB_SQL_E_STAR;
            e->off = start;
            e->height = 1;
            e->names[0] = parse_nm(p);
            e->nnames = 1;
            advance(p);  /* . */
            advance(p);  /* * */
            it->expr = e;
            continue;
        }
        it->expr = parse_expr(p);
        it->span.off = start;
        it->span.len = CUR(p).off - start;
        if (accept(p, TK_AS))
            it->name = parse_nm(p);
        else if (tk_is_ids(CUR(p).type))
            it->name = parse_nm(p);
    } while (accept(p, TK_COMMA));
    return l;
}

/* ---- FROM ---- */

/* SQLite's sqlite3JoinType over the one to three JOIN_KW / name words. */
static uint32_t join_type(idb_sql_parser *p, const ptoken *w, int n)
{
    static const struct { const char *word; uint32_t code; } kw[] = {
        {"natural", IDB_SQL_JOIN_NATURAL},
        {"left", IDB_SQL_JOIN_LEFT | IDB_SQL_JOIN_OUTER},
        {"outer", IDB_SQL_JOIN_OUTER},
        {"right", IDB_SQL_JOIN_RIGHT | IDB_SQL_JOIN_OUTER},
        {"full", IDB_SQL_JOIN_LEFT | IDB_SQL_JOIN_RIGHT | IDB_SQL_JOIN_OUTER},
        {"inner", IDB_SQL_JOIN_INNER},
        {"cross", IDB_SQL_JOIN_INNER | IDB_SQL_JOIN_CROSS},
    };
    uint32_t jt = 0;
    int bad = 0;

    for (int i = 0; i < n && !bad; i++) {
        size_t j;
        for (j = 0; j < sizeof kw / sizeof kw[0]; j++) {
            if (strlen(kw[j].word) == w[i].len) {
                const char *a = (const char *)p->z + w[i].off;
                size_t k;
                for (k = 0; k < w[i].len; k++)
                    if ((a[k] | 0x20) != kw[j].word[k])
                        break;
                if (k == w[i].len) {
                    jt |= kw[j].code;
                    break;
                }
            }
        }
        if (j == sizeof kw / sizeof kw[0])
            bad = 1;
    }
    if ((jt & (IDB_SQL_JOIN_INNER | IDB_SQL_JOIN_OUTER)) ==
            (IDB_SQL_JOIN_INNER | IDB_SQL_JOIN_OUTER) || bad ||
        (jt & (IDB_SQL_JOIN_OUTER | IDB_SQL_JOIN_LEFT | IDB_SQL_JOIN_RIGHT)) ==
            IDB_SQL_JOIN_OUTER) {
        const char *z = (const char *)p->z;
        fail_action(p, (int)w[0].off, "unknown join type: %.*s%s%.*s%s%.*s", (int)w[0].len,
                    z + w[0].off, n > 1 ? " " : "", n > 1 ? (int)w[1].len : 0,
                    n > 1 ? z + w[1].off : "", n > 2 ? " " : "", n > 2 ? (int)w[2].len : 0,
                    n > 2 ? z + w[2].off : "");
        jt = IDB_SQL_JOIN_INNER;
    }
    return jt;
}

/* joinop ::= COMMA | JOIN | JOIN_KW [nm [nm]] JOIN; 0 if cur starts none. */
static int parse_joinop(idb_sql_parser *p, idb_sql_src_item *it)
{
    ptoken w[3];
    int n = 0;

    if (accept(p, TK_COMMA)) {
        it->join = IDB_SQL_JOIN_INNER | IDB_SQL_JOIN_COMMA;
        return 1;
    }
    if (accept(p, TK_JOIN)) {
        it->join = IDB_SQL_JOIN_INNER;
        return 1;
    }
    if (CUR(p).type != TK_JOIN_KW)
        return 0;
    w[n++] = CUR(p);
    advance(p);
    while (!accept(p, TK_JOIN)) {
        if (n == 3 || !tk_is_nm(CUR(p).type))
            fail_syntax(p);
        w[n++] = CUR(p);
        advance(p);
    }
    for (int i = 0; i < n; i++)
        it->join_words[i] = name_from_token(p, &w[i]);
    it->njoin_words = n;
    it->join = join_type(p, w, n);
    return 1;
}

static void parse_alias(idb_sql_parser *p, idb_sql_name *alias)
{
    if (accept(p, TK_AS))
        *alias = parse_nm(p);
    else if (tk_is_ids(CUR(p).type))
        *alias = parse_nm(p);
}

static void parse_on_using(idb_sql_parser *p, idb_sql_src_item *it)
{
    if (accept(p, TK_ON)) {
        it->on = parse_expr(p);
    } else if (accept(p, TK_USING)) {
        expect(p, TK_LP);
        it->has_using = 1;
        it->using_names = parse_idlist(p, &it->nusing);
        expect(p, TK_RP);
    }
}

static idb_sql_src *parse_seltablist(idb_sql_parser *p);

static void parse_table_item(idb_sql_parser *p, idb_sql_src_item *it)
{
    if (accept(p, TK_LP)) {
        enter(p, 2);  /* stl_prefix LP */
        if (is_select_start(CUR(p).type))
            it->subquery = parse_select(p);
        else
            it->nested = parse_seltablist(p);
        leave(p, 2);
        expect(p, TK_RP);
        parse_alias(p, &it->alias);
        parse_on_using(p, it);
        return;
    }
    it->table = parse_nm(p);
    if (accept(p, TK_DOT)) {
        it->schema = it->table;
        it->table = parse_nm(p);
    }
    if (accept(p, TK_LP)) {
        it->has_args = 1;
        it->args = parse_exprlist_until_rp(p);
        expect(p, TK_RP);
        parse_alias(p, &it->alias);
        parse_on_using(p, it);
        return;
    }
    parse_alias(p, &it->alias);
    if (accept(p, TK_INDEXED)) {
        expect(p, TK_BY);
        it->indexed_by = parse_nm(p);
    } else if (accept(p, TK_NOT)) {
        expect(p, TK_INDEXED);
        it->not_indexed = 1;
    }
    parse_on_using(p, it);
}

static idb_sql_src *parse_seltablist(idb_sql_parser *p)
{
    idb_sql_src *s = palloc(p, sizeof *s);
    idb_sql_src_item pending_join;

    enter(p, 0);
    memset(&pending_join, 0, sizeof pending_join);
    for (;;) {
        if (s->n >= 200)
            fail_action(p, -1, "too many FROM clause terms, max: %d", 200);
        s->items = grow(p, s->items, s->n, &s->cap, sizeof *s->items);
        idb_sql_src_item *it = &s->items[s->n++];
        *it = pending_join;
        parse_table_item(p, it);
        /* SQLite's action for a "#N" variable yields no node, so ON #1 has no ON to complain of */
        int on = it->on && !(it->on->kind == IDB_SQL_E_VARIABLE && it->on->text[0] == '#');
        if (s->n == 1 && (on || it->has_using))
            fail_action(p, -1, "a JOIN clause is required before %s", on ? "ON" : "USING");
        memset(&pending_join, 0, sizeof pending_join);
        if (!parse_joinop(p, &pending_join))
            break;
    }
    leave(p, 0);
    return s;
}

idb_sql_src *parse_from(idb_sql_parser *p)
{
    expect(p, TK_FROM);
    return parse_seltablist(p);
}

/* ---- WINDOW clause ---- */

static void check_window_chain(idb_sql_parser *p, idb_sql_window *first, idb_sql_window *w)
{
    idb_sql_window *e;

    if (!w->base_raw)
        return;
    for (e = first; e && e != w; e = e->next)
        if (ascii_icmp(e->name_raw, w->base_raw) == 0)
            break;
    if (!e || e == w) {
        fail_action(p, -1, "no such window: %s", w->base_raw);
        return;
    }
    const char *why = NULL;
    if (w->partition)
        why = "PARTITION clause";
    else if (e->order && w->order)
        why = "ORDER BY clause";
    else if (e->frame != IDB_SQL_FRAME_NONE)
        why = "frame specification";
    if (why)
        fail_action(p, -1, "cannot override %s of window: %s", why, w->base_raw);
}

static idb_sql_window *parse_window_clause(idb_sql_parser *p)
{
    idb_sql_window *first = NULL, *last = NULL;

    expect(p, TK_WINDOW);
    do {
        ptoken nt = CUR(p);
        idb_sql_name name = parse_nm(p);
        expect(p, TK_AS);
        expect(p, TK_LP);
        idb_sql_window *w = parse_window_body(p);
        expect(p, TK_RP);
        w->name = name;
        w->name_raw = tok_text(p, &nt);
        if (last) {
            last->next = w;
            check_window_chain(p, first, w);
        } else {
            first = w;
        }
        last = w;
    } while (accept(p, TK_COMMA));
    return first;
}

/* ---- one SELECT ---- */

static idb_sql_select *parse_values(idb_sql_parser *p)
{
    idb_sql_select *s = palloc(p, sizeof *s);
    int cap = 0;

    s->is_values = 1;
    expect(p, TK_VALUES);
    do {
        expect(p, TK_LP);
        s->rows = grow(p, s->rows, s->nrows, &cap, sizeof *s->rows);
        s->rows[s->nrows++] = parse_nexprlist(p);
        expect(p, TK_RP);
    } while (accept(p, TK_COMMA));
    return s;
}

static void parse_limit(idb_sql_parser *p, idb_sql_select *s)
{
    if (!accept(p, TK_LIMIT))
        return;
    s->limit = parse_expr(p);
    if (accept(p, TK_OFFSET)) {
        s->offset = parse_expr(p);
        s->limit_form = IDB_SQL_LIMIT_OFFSET;
    } else if (accept(p, TK_COMMA)) {
        s->offset = s->limit;  /* LIMIT a, b means OFFSET a LIMIT b */
        s->limit = parse_expr(p);
        s->limit_form = IDB_SQL_LIMIT_COMMA;
    }
}

static idb_sql_select *parse_oneselect(idb_sql_parser *p)
{
    if (CUR(p).type == TK_VALUES)
        return parse_values(p);

    idb_sql_select *s = palloc(p, sizeof *s);
    expect(p, TK_SELECT);
    if (accept(p, TK_DISTINCT))
        s->distinct = IDB_SQL_DISTINCT_DISTINCT;
    else if (accept(p, TK_ALL))
        s->distinct = IDB_SQL_DISTINCT_ALL;
    enter(p, 4);  /* SELECT distinct sclp scanpt */
    s->result = parse_selcollist(p);
    leave(p, 4);
    enter(p, 4);  /* SELECT distinct selcollist <clause keyword> */
    if (CUR(p).type == TK_FROM)
        s->from = parse_from(p);
    leave(p, 4);
    enter(p, 5);
    if (accept(p, TK_WHERE))
        s->where = parse_expr(p);
    if (accept(p, TK_GROUP)) {
        expect(p, TK_BY);
        s->group_by = parse_nexprlist(p);
    }
    if (accept(p, TK_HAVING))
        s->having = parse_expr(p);
    if (CUR(p).type == TK_WINDOW)
        s->windows = parse_window_clause(p);
    if (accept(p, TK_ORDER)) {
        expect(p, TK_BY);
        s->order_by = parse_sortlist(p);
    }
    parse_limit(p, s);
    leave(p, 5);
    return s;
}

static const char *compound_name(int op)
{
    switch (op) {
    case IDB_SQL_COMPOUND_UNION_ALL: return "UNION ALL";
    case IDB_SQL_COMPOUND_INTERSECT: return "INTERSECT";
    case IDB_SQL_COMPOUND_EXCEPT: return "EXCEPT";
    default: return "UNION";
    }
}

/* SQLite's parserDoubleLinkSelect: ORDER BY / LIMIT only on the last term, and the term limit. */
static void check_compound(idb_sql_parser *p, idb_sql_select *last)
{
    idb_sql_select *next = last, *loop = last->prior;
    int cnt = 1;

    if (!loop)
        return;
    for (; loop; next = loop, loop = loop->prior) {
        cnt++;
        if (loop->order_by || loop->limit) {
            fail_action(p, -1, "%s clause should come after %s not before",
                        loop->order_by ? "ORDER BY" : "LIMIT", compound_name(next->compound_op));
            break;
        }
    }
    if (!last->is_values && cnt > p->max_compound)
        fail_action(p, -1, "too many terms in compound SELECT");
}

idb_sql_select *parse_select_after_with(idb_sql_parser *p, idb_sql_with *with)
{
    enter(p, 0);
    idb_sql_select *last = parse_oneselect(p);
    for (;;) {
        int op;
        if (accept(p, TK_UNION))
            op = accept(p, TK_ALL) ? IDB_SQL_COMPOUND_UNION_ALL : IDB_SQL_COMPOUND_UNION;
        else if (accept(p, TK_INTERSECT))
            op = IDB_SQL_COMPOUND_INTERSECT;
        else if (accept(p, TK_EXCEPT))
            op = IDB_SQL_COMPOUND_EXCEPT;
        else
            break;
        idb_sql_select *rhs = parse_oneselect(p);
        rhs->compound_op = op;
        rhs->prior = last;
        last = rhs;
    }
    last->with = with;
    check_compound(p, last);
    leave(p, 0);
    return last;
}

idb_sql_select *parse_select(idb_sql_parser *p)
{
    idb_sql_with *with = CUR(p).type == TK_WITH ? parse_with(p) : NULL;
    return parse_select_after_with(p, with);
}
