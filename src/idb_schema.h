/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_schema.h
 * @brief The schema: tables, their columns and key, secondary index definitions, and the binary
 *        schema record the log (and later the manifest) carries.
 *
 * @status Complete: tables, idb_column_add, secondary index definitions (created by
 *         idb_index_create, maintained by idb_index.c), objects (triggers, views; record format 2).
 * @issues None
 * @todo None
 *
 * A schema is immutable once installed: a change clones it, edits the clone and installs the
 * clone at the commit that writes its record, so a read transaction keeps the schema of its
 * snapshot. Table and index ids share one id space (they are the first part of every key);
 * id 0 is never used.
 *
 * IDB_TABLE_SQL tables (spec v2 §23.5): one INT key column (the rowid), non-key columns of type
 * 0 (any storage class, "dynamic"), column names not checked (the SQL text is the truth), and
 * the CREATE text of the table and of each index kept in the record.
 */
#ifndef IDB_SCHEMA_H
#define IDB_SCHEMA_H

#include <stddef.h>
#include <stdint.h>

#include "idb_buf.h"
#include "ingotdb.h"

#define IDB_MAX_COLS 2000   /* columns per table (SQLite's default limit) */
#define IDB_MAX_NAME 255    /* bytes in a table, column or index name */
#define IDB_COL_SHUFFLE_MASK (IDB_COL_SHUFFLE2 | IDB_COL_SHUFFLE4)
#define IDB_COL_FLAGS (IDB_COL_NOT_NULL | IDB_COL_SHUFFLE_MASK) /* every column flag */

typedef struct {
    char *name;
    int type;          /* IDB_INT / REAL / TEXT / BLOB; 0 = any (IDB_TABLE_SQL tables) */
    uint32_t flags;    /* IDB_COL_* */
    idb_val dflt;      /* text/blob bytes owned by the schema */
    uint32_t added;    /* the table version that added it (1 = created with the table) */
} idb_scol;

typedef struct {
    uint64_t id;
    char *name;
    int unique;
    int ncols;
    int *cols;         /* table column indexes */
    char *sql;         /* IDB_TABLE_SQL: CREATE INDEX text; NULL = none (an implicit index) */
} idb_sidx;

typedef struct {
    uint64_t id;
    char *name;
    uint32_t flags;    /* IDB_KEY_AUTO */
    int nkey;
    int ncols;
    idb_scol *cols;    /* key columns first */
    uint32_t version;  /* 1 at create, +1 per idb_column_add */
    uint64_t blob_inline_max;
    int nidx;
    idb_sidx *idx;
    char *sql;         /* IDB_TABLE_SQL: the CREATE TABLE text, else NULL */
} idb_stable;

enum { IDB_SOBJ_TRIGGER = 1, IDB_SOBJ_VIEW = 2 };

/** A SQL schema object that owns no rows (a trigger or a view): its CREATE text as SQLite stores
 *  it. A view's tbl is its own name, as SQLite's tbl_name. */
typedef struct {
    uint64_t id;       /* from the shared id space (creation order among tables and indexes) */
    int type;          /* IDB_SOBJ_* */
    char *name;
    char *tbl;         /* the table it belongs to, as its CREATE text names it (a view: itself) */
    char *sql;
} idb_sobj;

typedef struct idb_schema {
    uint64_t stamp;        /* unique per schema object in the process (new, clone, decode): the
                              SQL layer's schema cookie (spec v2 §23.5); never stored */
    uint64_t gen;          /* +1 per change */
    uint64_t next_obj_id;  /* the id the next table or index gets */
    int ntables;
    idb_stable *tables;
    int nobjs;             /* triggers and views, in creation order */
    idb_sobj *objs;
    int32_t user_version;  /* PRAGMA user_version (0 = none: the record stays format 1 or 2) */
    struct idb_schema *older; /* the schema this one replaced (freed together at close) */
} idb_schema;

/** An empty schema (gen 0, next id 1). NULL when out of memory. */
idb_schema *idb_schema_new(void);
/** A deep copy (older = NULL). NULL when out of memory. */
idb_schema *idb_schema_clone(const idb_schema *s);
/** Free s and every schema in its older chain. NULL is a no-op. */
void idb_schema_free(idb_schema *s);

const idb_stable *idb_schema_table(const idb_schema *s, const char *name);
const idb_stable *idb_schema_table_by_id(const idb_schema *s, uint64_t id);

/** Add a table to s (a clone being edited). @return 0, IDB_EEXIST, IDB_ESCHEMA, IDB_EARG or
 *  IDB_ENOMEM. IDB_TABLE_SQL: one INT NOT NULL key column (the rowid). */
int idb_schema_add_table(idb_schema *s, const idb_table_def *def);
/** Add a column (non-key, with a default) to table of s. @return 0, IDB_ENOTFOUND, IDB_ESCHEMA,
 *  IDB_EARG or IDB_ENOMEM */
int idb_schema_add_column(idb_schema *s, const char *table, const idb_col_def *col);

/** Set the CREATE text of table (index NULL) or of its index (IDB_TABLE_SQL tables only).
 *  @return 0, IDB_ENOTFOUND, IDB_ESCHEMA (not a SQL table) or IDB_ENOMEM */
int idb_schema_set_sql(idb_schema *s, const char *table, const char *index, const char *sql,
                       size_t n);
/** idb_schema_add_index by column positions (cols[] index the table's columns). */
int idb_schema_add_index_cols(idb_schema *s, const char *table, const char *name,
                              const int *cols, int ncols, int unique);
/** Add a secondary index over the named columns of table (names unique in the store).
 *  @return 0, IDB_ENOTFOUND (table or column), IDB_EEXIST (name), IDB_ESCHEMA or IDB_ENOMEM */
int idb_schema_add_index(idb_schema *s, const char *table, const char *name,
                         const char *const *cols, int ncols, int unique);
/** The table that owns object id (a table, or one of its indexes: *ix then points at it, else
 *  NULL). NULL when no object has that id. */
const idb_stable *idb_schema_owner(const idb_schema *s, uint64_t id, const idb_sidx **ix);

/** Add an object to s (a clone being edited); it takes the next object id, texts are copied.
 *  @return 0, IDB_EEXIST (same type and name), IDB_EARG or IDB_ENOMEM */
int idb_schema_add_obj(idb_schema *s, int type, const char *name, const char *tbl, const char *sql);
/** Remove the object of this type and exact name. @return 0 or IDB_ENOTFOUND */
int idb_schema_drop_obj(idb_schema *s, int type, const char *name);
/** Remove a table (exact name) with its indexes. Its rows stay in storage under an id no table
 *  owns (ids are never reused): commits, seals and compaction drop them. @return 0 or
 *  IDB_ENOTFOUND */
int idb_schema_drop_table(idb_schema *s, const char *name);
/** Remove index name (exact) of table. @return 0 or IDB_ENOTFOUND */
int idb_schema_drop_index(idb_schema *s, const char *table, const char *name);
/** 1 when id was a table or index of s's past that s no longer has (below next_obj_id, no
 *  owner): its keys are garbage. */
int idb_schema_dropped(const idb_schema *s, uint64_t id);

/** Count of columns that existed at table version v. */
int idb_stable_ncols_at(const idb_stable *t, uint32_t v);

/** Append the schema record (docs/format.md, "Schema record"). */
void idb_schema_encode(const idb_schema *s, idb_buf *b);
/** Parse a schema record. @return 0, IDB_ECORRUPT or IDB_ENOMEM */
int idb_schema_decode(const uint8_t *p, size_t n, idb_schema **out);

#endif /* IDB_SCHEMA_H */
