/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ast.h
 * @brief The SQL abstract syntax tree the parser builds and the binder (spec §23.2) reads: every
 *        statement, clause and expression of SQLite 3.54.0's grammar.
 *
 * @status Complete for the 3.54.0 grammar (default build).
 * @issues None
 * @todo None
 *
 * Conventions
 * - Every node lives in the statement's arena (arena.h); nothing is freed on its own.
 * - Names are dequoted, NUL-terminated, case kept as written; idb_sql_name.quote says how they were
 *   written (the binder needs it: a double-quoted name that matches no column is a string, SQLite's
 *   DQS rule). Keywords used as names (SQLite's fallback) are plain names.
 * - Literal text is kept as written (numbers: digits with '_' separators removed; strings and blobs:
 *   dequoted content, blob as its hex digits). Values are computed by the binder (Phase 12a).
 * - The tree is not simplified: `x IS NULL`, `x IN ()`, `NOT` over LIKE stay as written, so the
 *   printer can reproduce them and the binder applies SQLite's rewrites in one place.
 * - Spans (byte offset + length into the statement's SQL text) are kept where SQLite uses the
 *   original text: result-column names, DEFAULT and CHECK text, CREATE text, trigger steps.
 */
#ifndef IDB_SQL_AST_H
#define IDB_SQL_AST_H

#include <stdint.h>

typedef struct idb_sql_expr idb_sql_expr;
typedef struct idb_sql_select idb_sql_select;
typedef struct idb_sql_window idb_sql_window;
typedef struct idb_sql_src idb_sql_src;
typedef struct idb_sql_with idb_sql_with;
typedef struct idb_sql_upsert idb_sql_upsert;
typedef struct idb_sql_stmt idb_sql_stmt;

typedef struct {
    uint32_t off, len; /* bytes in the statement's SQL text; len 0 = absent */
} idb_sql_span;

typedef struct {
    const char *z;     /* dequoted text; NULL = absent */
    uint8_t quote;     /* 0 bare, '"', '\'', '[' or '`' */
} idb_sql_name;

/* ---- lists ---- */

enum { IDB_SQL_SORT_UNDEF = 0, IDB_SQL_SORT_ASC = 1, IDB_SQL_SORT_DESC = 2 };
enum { IDB_SQL_NULLS_UNDEF = 0, IDB_SQL_NULLS_FIRST = 1, IDB_SQL_NULLS_LAST = 2 };

/** One element of an expression list: a result column, ORDER BY term, argument, SET item, ... */
typedef struct {
    idb_sql_expr *expr;
    idb_sql_name name;        /* result alias; SET column; eidlist/idlist name */
    idb_sql_span span;        /* result columns: the expression's text (SQLite's column name) */
    uint8_t sort;             /* IDB_SQL_SORT_* (ORDER BY, index columns, upsert target) */
    uint8_t nulls;            /* IDB_SQL_NULLS_* */
    idb_sql_name *set_names;  /* UPDATE SET (a, b) = expr: the names; NULL for one name */
    int nset_names;
} idb_sql_item;

typedef struct {
    int n, cap;
    idb_sql_item *items;
} idb_sql_list;

/* ---- expressions ---- */

enum {
    IDB_SQL_E_INTEGER = 1, /* text: decimal or 0x hex digits */
    IDB_SQL_E_FLOAT,       /* text */
    IDB_SQL_E_STRING,      /* text: dequoted */
    IDB_SQL_E_BLOB,        /* text: the hex digits between X' and ' */
    IDB_SQL_E_NULL,
    IDB_SQL_E_ID,          /* names[0..nnames-1]: column | table.column | schema.table.column */
    IDB_SQL_E_VARIABLE,    /* text: as written ("?", "?3", ":x"); var_index: SQLite's number */
    IDB_SQL_E_UNARY,       /* op: IDB_SQL_OP_NEG / POS / NOT / BITNOT; left */
    IDB_SQL_E_BINARY,      /* op: IDB_SQL_OP_*; left, right */
    IDB_SQL_E_LIKE,        /* names[0]: LIKE / GLOB / REGEXP / MATCH; left LIKE right [ESCAPE third] */
    IDB_SQL_E_ISNULL,      /* left ISNULL; op: IDB_SQL_POSTFIX_* (how it was written) */
    IDB_SQL_E_NOTNULL,     /* left NOTNULL / NOT NULL; op: IDB_SQL_POSTFIX_* */
    IDB_SQL_E_BETWEEN,     /* left BETWEEN right AND third */
    IDB_SQL_E_IN,          /* left IN (list) | (select) | names[0].names[1](list) table/function */
    IDB_SQL_E_SUBQUERY,    /* (select), scalar */
    IDB_SQL_E_EXISTS,      /* EXISTS (select) */
    IDB_SQL_E_CASE,        /* CASE [left] list: WHEN/THEN pairs [ELSE right] END */
    IDB_SQL_E_CAST,        /* CAST(left AS text) ; text = the type name as written (may be "") */
    IDB_SQL_E_COLLATE,     /* left COLLATE names[0] */
    IDB_SQL_E_FUNCTION,    /* names[0](list), see IDB_SQL_F_* flags, filter, window */
    IDB_SQL_E_VECTOR,      /* (list), a row value of two or more */
    IDB_SQL_E_RAISE,       /* RAISE(op = IDB_SQL_RAISE_*, left = message or NULL) */
    IDB_SQL_E_STAR         /* result column * or names[0].* */
};

enum {
    IDB_SQL_OP_NONE = 0,
    IDB_SQL_OP_OR, IDB_SQL_OP_AND,
    IDB_SQL_OP_EQ, IDB_SQL_OP_NE, IDB_SQL_OP_IS, IDB_SQL_OP_ISNOT,
    IDB_SQL_OP_LT, IDB_SQL_OP_LE, IDB_SQL_OP_GT, IDB_SQL_OP_GE,
    IDB_SQL_OP_BITAND, IDB_SQL_OP_BITOR, IDB_SQL_OP_LSHIFT, IDB_SQL_OP_RSHIFT,
    IDB_SQL_OP_ADD, IDB_SQL_OP_SUB, IDB_SQL_OP_MUL, IDB_SQL_OP_DIV, IDB_SQL_OP_REM,
    IDB_SQL_OP_CONCAT, IDB_SQL_OP_PTR, IDB_SQL_OP_PTR2, /* -> and ->> */
    IDB_SQL_OP_NEG, IDB_SQL_OP_POS, IDB_SQL_OP_NOT, IDB_SQL_OP_BITNOT
};

/* How a NULL test was written (SQLite treats each pair the same). */
enum { IDB_SQL_POSTFIX_KEYWORD = 0, /* ISNULL / NOTNULL */ IDB_SQL_POSTFIX_NOT_NULL = 1 /* NOT NULL */ };

enum { IDB_SQL_RAISE_IGNORE = 1, IDB_SQL_RAISE_ROLLBACK, IDB_SQL_RAISE_ABORT, IDB_SQL_RAISE_FAIL };

enum {
    IDB_SQL_F_DISTINCT = 1u << 0, /* f(DISTINCT ...) */
    IDB_SQL_F_ALL = 1u << 1,      /* f(ALL ...) */
    IDB_SQL_F_STAR = 1u << 2,     /* f(*) */
    IDB_SQL_F_CTIME = 1u << 3,    /* CURRENT_DATE / CURRENT_TIME / CURRENT_TIMESTAMP (no parens) */
    IDB_SQL_F_NEGATED = 1u << 4,  /* NOT LIKE / NOT BETWEEN / NOT IN */
    IDB_SQL_F_PAREN = 1u << 5,    /* the expression was written in parentheses (printer only) */
    IDB_SQL_F_IN_TABLE = 1u << 6, /* E_IN against names[] (x IN t, x IN f(...)) */
    IDB_SQL_F_IN_ARGS = 1u << 7   /* ... with an argument list (possibly empty) */
};

struct idb_sql_expr {
    uint8_t kind;              /* IDB_SQL_E_* */
    uint8_t op;                /* IDB_SQL_OP_*, IDB_SQL_POSTFIX_*, IDB_SQL_RAISE_* */
    uint16_t flags;            /* IDB_SQL_F_* */
    uint32_t off;              /* byte offset of the expression's first token */
    idb_sql_expr *left, *right, *third;
    idb_sql_list *list;        /* arguments, IN list, CASE pairs, vector members */
    idb_sql_select *select;    /* subquery, EXISTS, IN (select) */
    idb_sql_list *order_by;    /* f(x ORDER BY y) */
    idb_sql_expr *filter;      /* FILTER (WHERE ...) */
    idb_sql_window *window;    /* OVER (...) or OVER name */
    idb_sql_name names[3];
    int nnames;
    const char *text;          /* literal / variable / CAST type text */
    int var_index;             /* VARIABLE: 1-based number as SQLite assigns it */
    int height;                /* SQLite's Expr.nHeight (the expression-depth limit) */
};

/* ---- windows ---- */

enum { IDB_SQL_FRAME_NONE = 0, IDB_SQL_FRAME_RANGE, IDB_SQL_FRAME_ROWS, IDB_SQL_FRAME_GROUPS };
enum {
    IDB_SQL_BOUND_NONE = 0, IDB_SQL_BOUND_UNBOUNDED_PRECEDING, IDB_SQL_BOUND_PRECEDING,
    IDB_SQL_BOUND_CURRENT_ROW, IDB_SQL_BOUND_FOLLOWING, IDB_SQL_BOUND_UNBOUNDED_FOLLOWING
};
enum {
    IDB_SQL_EXCLUDE_NONE = 0, IDB_SQL_EXCLUDE_NO_OTHERS, IDB_SQL_EXCLUDE_CURRENT_ROW,
    IDB_SQL_EXCLUDE_GROUP, IDB_SQL_EXCLUDE_TIES
};

struct idb_sql_window {
    idb_sql_name name;         /* WINDOW name AS (...): the definition's name */
    idb_sql_name base;         /* window ::= base-name ...; or OVER name when is_ref */
    int is_ref;                /* OVER name (no parentheses) */
    int is_filter_only;        /* f(...) FILTER (...) with no OVER */
    idb_sql_list *partition, *order;
    uint8_t frame;             /* IDB_SQL_FRAME_* */
    uint8_t between;           /* the BETWEEN ... AND ... form */
    uint8_t start, end;        /* IDB_SQL_BOUND_*; end NONE without BETWEEN */
    uint8_t exclude;           /* IDB_SQL_EXCLUDE_* */
    idb_sql_expr *start_expr, *end_expr;
    idb_sql_window *next;      /* WINDOW clause: next definition, in source order */
    const char *name_raw;      /* name and base as written: SQLite matches window names on */
    const char *base_raw;      /* the raw token text (quotes included), case-insensitively */
};

/* ---- FROM ---- */

enum {
    IDB_SQL_JOIN_INNER = 1u << 0, IDB_SQL_JOIN_CROSS = 1u << 1, IDB_SQL_JOIN_NATURAL = 1u << 2,
    IDB_SQL_JOIN_LEFT = 1u << 3, IDB_SQL_JOIN_RIGHT = 1u << 4, IDB_SQL_JOIN_OUTER = 1u << 5,
    IDB_SQL_JOIN_COMMA = 1u << 6 /* written as a comma (otherwise JOIN) */
};

typedef struct {
    uint32_t join;             /* IDB_SQL_JOIN_* joining this item to the previous one (0 = first) */
    idb_sql_name join_words[3];/* the JOIN_KW words as written (printer; NATURAL LEFT OUTER) */
    int njoin_words;
    idb_sql_name schema, table, alias;
    idb_sql_list *args;        /* table-valued function arguments: t(args) */
    int has_args;
    idb_sql_select *subquery;  /* (SELECT ...) */
    idb_sql_src *nested;       /* (a JOIN b): a parenthesised FROM list */
    idb_sql_name indexed_by;
    int not_indexed;
    idb_sql_expr *on;
    idb_sql_name *using_names;
    int nusing;
    int has_using;
} idb_sql_src_item;

struct idb_sql_src {
    int n, cap;
    idb_sql_src_item *items;
};

/* ---- SELECT ---- */

enum { IDB_SQL_DISTINCT_NONE = 0, IDB_SQL_DISTINCT_ALL, IDB_SQL_DISTINCT_DISTINCT };
enum {
    IDB_SQL_COMPOUND_NONE = 0, IDB_SQL_COMPOUND_UNION, IDB_SQL_COMPOUND_UNION_ALL,
    IDB_SQL_COMPOUND_INTERSECT, IDB_SQL_COMPOUND_EXCEPT
};
enum { IDB_SQL_LIMIT_PLAIN = 0, IDB_SQL_LIMIT_OFFSET, IDB_SQL_LIMIT_COMMA };

/**
 * One SELECT core or VALUES. A compound is a chain: the last element holds `prior` (its left
 * neighbour) and the compound's op, ORDER BY and LIMIT; `with` hangs on the last element too.
 */
struct idb_sql_select {
    int compound_op;           /* IDB_SQL_COMPOUND_*: how this joins to prior */
    idb_sql_select *prior;
    int is_values;             /* VALUES (...), (...) */
    idb_sql_list **rows;       /* VALUES rows */
    int nrows;
    int distinct;              /* IDB_SQL_DISTINCT_* */
    idb_sql_list *result;
    idb_sql_src *from;
    idb_sql_expr *where;
    idb_sql_list *group_by;
    idb_sql_expr *having;
    idb_sql_window *windows;   /* WINDOW clause */
    idb_sql_list *order_by;
    idb_sql_expr *limit, *offset;
    int limit_form;            /* IDB_SQL_LIMIT_* */
    idb_sql_with *with;
};

/* ---- WITH ---- */

enum { IDB_SQL_MAT_ANY = 0, IDB_SQL_MAT_YES, IDB_SQL_MAT_NO };

typedef struct {
    idb_sql_name name;
    idb_sql_name *columns;
    int ncolumns;
    int has_columns;
    int materialized;          /* IDB_SQL_MAT_* */
    idb_sql_select *select;
} idb_sql_cte;

struct idb_sql_with {
    int recursive;
    int n;
    idb_sql_cte *ctes;
};

/* ---- INSERT / UPDATE / DELETE ---- */

enum {
    IDB_SQL_CONFLICT_NONE = 0, IDB_SQL_CONFLICT_ROLLBACK, IDB_SQL_CONFLICT_ABORT,
    IDB_SQL_CONFLICT_FAIL, IDB_SQL_CONFLICT_IGNORE, IDB_SQL_CONFLICT_REPLACE
};

struct idb_sql_upsert {
    idb_sql_list *target;      /* ON CONFLICT (target); NULL = no target */
    idb_sql_expr *target_where;
    int do_nothing;
    idb_sql_list *set;         /* DO UPDATE SET ... */
    idb_sql_expr *where;
    idb_sql_upsert *next;
};

typedef struct {
    idb_sql_name schema, table, alias;
} idb_sql_qualified;

typedef struct {
    idb_sql_with *with;
    int conflict;              /* IDB_SQL_CONFLICT_* from INSERT OR x */
    int replace_into;          /* written REPLACE INTO */
    idb_sql_qualified target;
    idb_sql_name *columns;
    int ncolumns, has_columns;
    idb_sql_select *select;    /* VALUES or SELECT; NULL with default_values */
    int default_values;
    idb_sql_upsert *upsert;
    idb_sql_list *returning;
} idb_sql_insert;

typedef struct {
    idb_sql_with *with;
    int conflict;
    idb_sql_qualified target;
    idb_sql_name indexed_by;
    int not_indexed;
    idb_sql_list *set;
    idb_sql_src *from;
    idb_sql_expr *where;
    idb_sql_list *returning;
} idb_sql_update;

typedef struct {
    idb_sql_with *with;
    idb_sql_qualified target;
    idb_sql_name indexed_by;
    int not_indexed;
    idb_sql_expr *where;
    idb_sql_list *returning;
} idb_sql_delete;

/* ---- CREATE TABLE ---- */

enum {
    IDB_SQL_CC_NAME = 1,       /* CONSTRAINT name (applies to the next constraint) */
    IDB_SQL_CC_NULL,           /* NULL [ON CONFLICT] */
    IDB_SQL_CC_NOT_NULL,
    IDB_SQL_CC_PRIMARY_KEY,    /* sort, conflict, autoincrement */
    IDB_SQL_CC_UNIQUE,
    IDB_SQL_CC_CHECK,          /* expr; text span */
    IDB_SQL_CC_DEFAULT,        /* expr; text span (as SQLite stores dflt_value) */
    IDB_SQL_CC_COLLATE,        /* name */
    IDB_SQL_CC_REFERENCES,     /* fk */
    IDB_SQL_CC_DEFER,          /* a DEFERRABLE clause on its own (applies to the last FK) */
    IDB_SQL_CC_GENERATED       /* expr; gen_type (STORED / VIRTUAL / ""); gen_always */
};

/* refargs entries, in written order (MATCH and ON INSERT are parsed and ignored, as SQLite) */
enum { IDB_SQL_FK_ARG_MATCH = 1, IDB_SQL_FK_ARG_INSERT, IDB_SQL_FK_ARG_DELETE, IDB_SQL_FK_ARG_UPDATE };

enum { IDB_SQL_FK_NONE = 0, IDB_SQL_FK_SET_NULL, IDB_SQL_FK_SET_DEFAULT, IDB_SQL_FK_CASCADE,
       IDB_SQL_FK_RESTRICT, IDB_SQL_FK_NO_ACTION };

/* DEFERRABLE clause: none, NOT DEFERRABLE [INITIALLY x], DEFERRABLE [INITIALLY x]. */
enum { IDB_SQL_DEFER_NONE = 0, IDB_SQL_DEFER_NOT, IDB_SQL_DEFER_YES };
enum { IDB_SQL_INIT_NONE = 0, IDB_SQL_INIT_DEFERRED, IDB_SQL_INIT_IMMEDIATE };

typedef struct {
    idb_sql_name table;
    idb_sql_name *columns;
    int ncolumns, has_columns;
    int on_delete, on_update;  /* IDB_SQL_FK_* (last one written wins, as SQLite) */
    idb_sql_name *match;       /* MATCH names, in order (parsed, ignored by SQLite) */
    int nmatch;
    int on_insert;             /* ON INSERT action written (parsed, ignored) */
    int nargs;                 /* refargs written, in order: for the printer */
    struct idb_sql_fk_arg { int kind; int action; idb_sql_name name; } *args;
    int defer;                 /* IDB_SQL_DEFER_* */
    int initially;             /* IDB_SQL_INIT_* */
} idb_sql_fk;

typedef struct {
    int kind;                  /* IDB_SQL_CC_* */
    idb_sql_name name;         /* CC_NAME: the name; CC_COLLATE: collation */
    int conflict;              /* ON CONFLICT x */
    int sort;                  /* PRIMARY KEY ASC/DESC */
    int autoincrement;
    idb_sql_expr *expr;
    idb_sql_span text;         /* CHECK (...) / DEFAULT text / generated expr text */
    idb_sql_fk fk;
    int defer, initially;      /* CC_DEFER */
    int gen_always;            /* written GENERATED ALWAYS AS (same meaning as AS; not dumped) */
    const char *gen_type;      /* AS (...) STORED|VIRTUAL|other ID; NULL = none */
} idb_sql_col_constraint;

typedef struct {
    idb_sql_name name;
    const char *type;          /* declared type text as SQLite keeps it ("" = none) */
    idb_sql_col_constraint *cons;
    int ncons;
} idb_sql_column;

enum { IDB_SQL_TC_NAME = 1, IDB_SQL_TC_PRIMARY_KEY, IDB_SQL_TC_UNIQUE, IDB_SQL_TC_CHECK,
       IDB_SQL_TC_FOREIGN_KEY };

typedef struct {
    int kind;                  /* IDB_SQL_TC_* */
    idb_sql_name name;         /* TC_NAME */
    int comma_before;          /* separated from the previous constraint by a comma */
    idb_sql_list *columns;     /* PRIMARY KEY / UNIQUE: sortlist; FOREIGN KEY: names */
    int autoincrement;
    int conflict;
    idb_sql_expr *expr;        /* CHECK */
    idb_sql_span text;
    idb_sql_fk fk;             /* FOREIGN KEY ... REFERENCES */
} idb_sql_table_constraint;

enum { IDB_SQL_TABLE_WITHOUT_ROWID = 1u << 0, IDB_SQL_TABLE_STRICT = 1u << 1 };

typedef struct {
    int temp, if_not_exists;
    idb_sql_name schema, name;
    idb_sql_column *columns;
    int ncolumns;
    idb_sql_table_constraint *cons;
    int ncons;
    uint32_t options;          /* IDB_SQL_TABLE_* */
    struct idb_sql_table_option { idb_sql_name name; int without; } *opts; /* as written */
    int noptions;
    idb_sql_select *as_select; /* CREATE TABLE ... AS SELECT */
} idb_sql_create_table;

typedef struct {
    int unique, if_not_exists;
    idb_sql_name schema, name, table;
    idb_sql_list *columns;     /* sortlist (expressions allowed) */
    idb_sql_expr *where;
} idb_sql_create_index;

typedef struct {
    int temp, if_not_exists;
    idb_sql_name schema, name;
    idb_sql_name *columns;
    int ncolumns, has_columns;
    idb_sql_select *select;
} idb_sql_create_view;

typedef struct {
    int if_not_exists;
    idb_sql_name schema, name, module;
    idb_sql_span *args;        /* module arguments, raw text each (empty ones dropped) */
    const char **arg_text;     /* the same arguments as strings */
    int nargs, has_args;
} idb_sql_create_vtab;

enum { IDB_SQL_TRIG_BEFORE = 1, IDB_SQL_TRIG_AFTER, IDB_SQL_TRIG_INSTEAD_OF };
enum { IDB_SQL_TRIG_DELETE = 1, IDB_SQL_TRIG_INSERT, IDB_SQL_TRIG_UPDATE };

typedef struct {
    int temp, if_not_exists;
    idb_sql_name schema, name;
    int time;                  /* IDB_SQL_TRIG_BEFORE/AFTER/INSTEAD_OF; 0 = not written */
    int event;                 /* IDB_SQL_TRIG_DELETE/INSERT/UPDATE */
    idb_sql_name *of_columns;  /* UPDATE OF a, b */
    int nof_columns;
    idb_sql_name table_schema, table;
    int for_each_row;
    idb_sql_expr *when;
    idb_sql_stmt **steps;      /* INSERT / UPDATE / DELETE / SELECT */
    int nsteps;
} idb_sql_create_trigger;

enum { IDB_SQL_DROP_TABLE = 1, IDB_SQL_DROP_INDEX, IDB_SQL_DROP_VIEW, IDB_SQL_DROP_TRIGGER };

typedef struct {
    int what;                  /* IDB_SQL_DROP_* */
    int if_exists;
    idb_sql_name schema, name;
} idb_sql_drop;

enum {
    IDB_SQL_ALTER_RENAME_TABLE = 1, IDB_SQL_ALTER_RENAME_COLUMN, IDB_SQL_ALTER_ADD_COLUMN,
    IDB_SQL_ALTER_DROP_COLUMN, IDB_SQL_ALTER_DROP_CONSTRAINT, IDB_SQL_ALTER_DROP_NOT_NULL,
    IDB_SQL_ALTER_SET_NOT_NULL, IDB_SQL_ALTER_ADD_CHECK
};

typedef struct {
    int action;                /* IDB_SQL_ALTER_* */
    idb_sql_name schema, table;
    int column_kw;             /* COLUMN keyword written */
    idb_sql_name name, new_name; /* column / constraint; RENAME targets */
    idb_sql_column column;     /* ADD COLUMN definition */
    idb_sql_span def_text;     /* ADD COLUMN: the definition text (SQLite stores it) */
    idb_sql_name constraint_name; /* ADD CONSTRAINT name CHECK */
    idb_sql_expr *check;
    idb_sql_span check_text;
    int conflict;
} idb_sql_alter;

/* ---- transactions and the rest ---- */

enum { IDB_SQL_TXN_DEFAULT = 0, IDB_SQL_TXN_DEFERRED, IDB_SQL_TXN_IMMEDIATE, IDB_SQL_TXN_EXCLUSIVE };

typedef struct {
    int mode;                  /* BEGIN: IDB_SQL_TXN_* */
    int end_kw;                /* COMMIT written as END */
    int transaction_kw;        /* TRANSACTION written */
    idb_sql_name txn_name;     /* TRANSACTION name (ignored by SQLite) */
    int savepoint_kw;          /* ROLLBACK TO SAVEPOINT / RELEASE SAVEPOINT */
    idb_sql_name savepoint;    /* SAVEPOINT x / RELEASE x / ROLLBACK TO x */
} idb_sql_txn;

typedef struct {
    idb_sql_name schema, name;
    int has_value, paren, negative;
    const char *value;         /* the value token as written (dequoted when a name or string) */
    uint8_t value_quote;
    int value_is_name;         /* the value was a name / string (else a number or ON/DELETE/DEFAULT) */
} idb_sql_pragma;

typedef struct {
    idb_sql_name schema, name; /* VACUUM schema, REINDEX/ANALYZE [schema.]name */
    int has_name;
    idb_sql_expr *expr, *expr2, *key; /* ATTACH file AS name KEY k; DETACH name; VACUUM INTO */
    int database_kw;
} idb_sql_misc;

enum {
    IDB_SQL_STMT_SELECT = 1, IDB_SQL_STMT_INSERT, IDB_SQL_STMT_UPDATE, IDB_SQL_STMT_DELETE,
    IDB_SQL_STMT_CREATE_TABLE, IDB_SQL_STMT_CREATE_INDEX, IDB_SQL_STMT_CREATE_VIEW,
    IDB_SQL_STMT_CREATE_TRIGGER, IDB_SQL_STMT_CREATE_VTAB, IDB_SQL_STMT_DROP, IDB_SQL_STMT_ALTER,
    IDB_SQL_STMT_BEGIN, IDB_SQL_STMT_COMMIT, IDB_SQL_STMT_ROLLBACK, IDB_SQL_STMT_SAVEPOINT,
    IDB_SQL_STMT_RELEASE, IDB_SQL_STMT_PRAGMA, IDB_SQL_STMT_VACUUM, IDB_SQL_STMT_ANALYZE,
    IDB_SQL_STMT_REINDEX, IDB_SQL_STMT_ATTACH, IDB_SQL_STMT_DETACH
};

enum { IDB_SQL_EXPLAIN_NONE = 0, IDB_SQL_EXPLAIN, IDB_SQL_EXPLAIN_QUERY_PLAN };

struct idb_sql_stmt {
    int kind;                  /* IDB_SQL_STMT_* */
    int explain;               /* IDB_SQL_EXPLAIN_* */
    idb_sql_span text;         /* the statement (without the trailing ';') */
    union {
        idb_sql_select *select;
        idb_sql_insert insert;
        idb_sql_update update;
        idb_sql_delete del;
        idb_sql_create_table create_table;
        idb_sql_create_index create_index;
        idb_sql_create_view create_view;
        idb_sql_create_trigger create_trigger;
        idb_sql_create_vtab create_vtab;
        idb_sql_drop drop;
        idb_sql_alter alter;
        idb_sql_txn txn;
        idb_sql_pragma pragma;
        idb_sql_misc misc;
    } u;
};

#endif /* IDB_SQL_AST_H */
