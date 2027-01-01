/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file tabinfo.h
 * @brief What the code generator needs to know about a SQL table (spec v2 §23.5): its declared
 *        columns (name, declared type, affinity, NOT NULL, DEFAULT), the rowid alias, CHECK
 *        constraints, and its indexes with their storage columns, read from the CREATE text
 *        storage keeps (the text is the truth).
 *
 * @status Complete for Phase 16 (CHECK names, ON CONFLICT clauses, FOREIGN KEY definitions).
 * @issues None
 * @todo None
 */
#ifndef IDB_SQL_TABINFO_H
#define IDB_SQL_TABINFO_H

#include "ingotdb.h"
#include "sql/arena.h"
#include "sql/ast.h"
#include "sql/parse.h"

typedef struct {
    const char *name;           /* as declared */
    const char *type;           /* declared type text ("" = none) */
    int aff;                    /* IDB_SQL_AFF_* */
    int notnull;
    int notnull_conf;           /* the NOT NULL's ON CONFLICT (IDB_SQL_CONFLICT_*, 0 = none) */
    const idb_sql_expr *dflt;   /* DEFAULT expression (in parsed), NULL = none */
    const char *dflt_text;      /* its text as written (a FOREIGN KEY's SET DEFAULT), NULL = none */
    int dflt_name;              /* DEFAULT name without parentheses: the string 'name' (SQLite's
                                   "DEFAULT scantok id"), unless it is TRUE / FALSE */
} idb_sql_colinfo;

typedef struct {
    const char *name;
    int unique;
    int primary;                /* the implicit index of a PRIMARY KEY that is not the rowid */
    int onerror;                /* UNIQUE / PRIMARY KEY ON CONFLICT (IDB_SQL_CONFLICT_*, 0 = none) */
    int explicit_sql;           /* made by CREATE INDEX (else a constraint's implicit index) */
    int ncols;
    int *scols;                 /* storage columns (0 = the rowid) */
} idb_sql_idxinfo;

/** A CHECK constraint: its expression (in parsed) and the name its failure reports. */
typedef struct {
    const idb_sql_expr *expr;
    const char *name;           /* the CONSTRAINT name, else the expression's text trimmed */
} idb_sql_checkinfo;

/** A FOREIGN KEY of the table (the child): its columns, the parent and the parent's columns. */
typedef struct {
    int ncols;
    int *cols;                  /* the child's declared columns */
    const char *parent;         /* the parent table, as written */
    const char **pcols;         /* the parent's columns as written; NULL = its PRIMARY KEY */
    int on_delete, on_update;   /* IDB_SQL_FK_* (NONE and NO_ACTION are the same) */
} idb_sql_fkinfo;

typedef struct {
    idb_sql_parsed *parsed;     /* the CREATE TABLE text, parsed (malloc'ed; see _load) */
    const char *name;           /* the table's name as created */
    int ncols;                  /* declared columns; storage column j + 1 holds column j */
    idb_sql_colinfo *cols;
    int ipk;                    /* the declared column aliasing the rowid, -1 = none */
    int keyconf;                /* the INTEGER PRIMARY KEY's ON CONFLICT (0 = none) */
    int autoinc;
    int nchecks;                /* CHECK constraints in SQLite's order (columns, then the table's) */
    idb_sql_checkinfo *checks;
    int nfks;                   /* FOREIGN KEYs in declaration order */
    idb_sql_fkinfo *fks;
    int nidx;                   /* indexes in creation order */
    idb_sql_idxinfo *idx;
    /* an fts5 table (fts_sql.h): its options; cols then has two more entries, the hidden
     * columns named like the table (slot ncols) and rank (slot ncols + 1) */
    const struct idb_fts_config_s *fts;
} idb_sql_tabinfo;

/**
 * Load table name (matched as SQLite does) as transaction t sees it. Strings and arrays go into
 * arena a; out->parsed is malloc'ed and must outlive every DEFAULT expression bound from it
 * (idb_sql_tabinfo_free frees it, or the caller takes it). @return 0, IDB_ENOTFOUND (no such
 * table), IDB_EARG (not a SQL table), IDB_ECORRUPT or IDB_ENOMEM
 */
int idb_sql_tabinfo_load(idb_txn *t, idb_sql_arena *a, const char *name, idb_sql_tabinfo *out);

/** Free out->parsed (if still held). */
void idb_sql_tabinfo_free(idb_sql_tabinfo *ti);

/** The declared column with this name (ASCII case-insensitive), -1 = the rowid (rowid / oid /
 *  _rowid_ when no column has the name), -2 = none. An fts5 table's hidden columns come after
 *  its declared ones (slots ncols and ncols + 1). */
int idb_sql_tabinfo_column(const idb_sql_tabinfo *ti, const char *name);

/** ASCII case-insensitive equality (SQLite's sqlite3StrICmp). */
int idb_sql_ieq(const char *a, const char *b);

#endif /* IDB_SQL_TABINFO_H */
