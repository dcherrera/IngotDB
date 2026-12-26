/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json.h
 * @brief The JSON layer under the json_* SQL functions (spec v2 §21.4, v3 §33.6): JSON text
 *        (RFC 8259 + the JSON5 extensions SQLite accepts) is parsed into SQLite's JSONB bytes,
 *        searched and edited by path there, and rendered back to minified text.
 *
 * @status Complete for Phase 13 (text JSON functions, json_each / json_tree).
 * @issues None
 * @todo Phase 33b: jsonb_* results, json_pretty, json_error_position, json_array_insert.
 *
 * Everything follows SQLite 3.54.0's json.c step for step (public domain), so every result,
 * every accepted and rejected input, every error text and every json_each id is the oracle's:
 * - JSONB is SQLite's documented format: a 1-9 byte header (type in the low nibble, payload
 *   size in the high nibble or the following 1/2/4/8 bytes, big-endian), then the payload.
 *   Number and text payloads keep their source spelling (no quotes); containers hold elements.
 * - The text parser writes JSONB as it goes and reports errors as "malformed JSON"; the byte
 *   offset of the first error is kept (json_error_position, Phase 33b).
 * - A BLOB argument is JSONB when its outer header spans the whole blob (small blobs get the
 *   full validity check); otherwise its bytes are parsed as JSON text, as SQLite does.
 * - Nesting is capped at 1000 (SQLite's JSON_MAX_DEPTH) in parsing, rendering and paths.
 * SQLite's parse cache is left out: it changes speed only, never a result.
 */
#ifndef IDB_SQL_JSON_H
#define IDB_SQL_JSON_H

#include <stddef.h>
#include <stdint.h>

#include "sql/func.h"
#include "sql/parse.h"
#include "sql/value.h"

/* JSONB element types (the low nibble of a header). */
enum {
    IDB_JSONB_NULL = 0, IDB_JSONB_TRUE, IDB_JSONB_FALSE, IDB_JSONB_INT, IDB_JSONB_INT5,
    IDB_JSONB_FLOAT, IDB_JSONB_FLOAT5, IDB_JSONB_TEXT, IDB_JSONB_TEXTJ, IDB_JSONB_TEXT5,
    IDB_JSONB_TEXTRAW, IDB_JSONB_ARRAY, IDB_JSONB_OBJECT
};

/** The subtype SQLite gives a JSON text result ('J'), so an outer JSON function embeds it. */
#define IDB_JSON_SUBTYPE 74
#define IDB_JSON_MAX_DEPTH 1000

/* Edits a path lookup applies where it lands (idb_json.edit). */
enum { IDB_JEDIT_DEL = 1, IDB_JEDIT_REPL, IDB_JEDIT_INS, IDB_JEDIT_SET };

/* Path lookup results above every valid offset (JSON_LOOKUP_*). */
#define IDB_JSON_LOOKUP_ERROR 0xffffffffu
#define IDB_JSON_LOOKUP_NOTFOUND 0xfffffffeu
#define IDB_JSON_LOOKUP_NOTARRAY 0xfffffffdu
#define IDB_JSON_LOOKUP_TOODEEP 0xfffffffcu
#define IDB_JSON_LOOKUP_PATHERROR 0xfffffffbu
#define IDB_JSON_LOOKUP_ISERROR(x) ((x) >= IDB_JSON_LOOKUP_PATHERROR)

/** One JSON value as JSONB, with its source text and the state of a search or edit. */
typedef struct {
    uint8_t *blob;       /* JSONB bytes */
    uint32_t nblob;      /* bytes used */
    uint32_t nalloc;     /* bytes malloc'ed at blob; 0 = borrowed (a BLOB argument) */
    const char *json;    /* source text (NUL-terminated), NULL for JSONB input */
    int njson;
    uint32_t ierr;       /* offset in json of the first error */
    uint16_t depth;      /* nesting depth (parse, render, lookup) */
    uint8_t oom;
    uint8_t nonstd;      /* the text used JSON5 (json_valid(x, 1) is 0) */
    uint8_t edit;        /* IDB_JEDIT_*, 0 for a plain lookup */
    int delta;           /* size change the current edit made */
    uint32_t nins;       /* bytes to insert (edit) */
    const uint8_t *ins;
    uint32_t label;      /* the lookup landed on an object value: offset of its label */
    uint8_t cached;      /* this parse is (a copy of) a parse-cache entry: never cached again */
} idb_json;

/** A growable output string; err: IDB_JSTR_*. dyn: SQLite's JsonString would have left its
 *  100-byte static buffer by now (only such outputs enter the parse cache, json_cache.c). */
typedef struct {
    char *z;
    uint64_t n, cap;
    uint8_t err;
    uint8_t dyn;
} idb_json_str;

#define IDB_JSON_STR_STATIC 100 /* JsonString.zSpace */

enum { IDB_JSTR_OOM = 1, IDB_JSTR_MALFORMED = 2, IDB_JSTR_TOODEEP = 4, IDB_JSTR_BLOB = 8 };

/* ---- the output string (json_blob.c) ---- */
void idb_json_str_init(idb_json_str *s);
void idb_json_str_free(idb_json_str *s);
/** Append without SQLite's growth check (the caller makes the check its call site makes). */
void idb_json_str_raw(idb_json_str *s, const char *z, uint64_t n);
/** Append (jsonAppendRaw / jsonAppendRawNZ). */
void idb_json_str_add(idb_json_str *s, const char *z, uint64_t n);
void idb_json_str_char(idb_json_str *s, char c);
/** One control character escaped (no growth check). */
void idb_json_str_control(idb_json_str *s, unsigned c);
/** Remove the last byte (no-op after an error). */
void idb_json_str_trim(idb_json_str *s);
/** A ',' unless the string is empty or ends in '[' or '{'. */
void idb_json_str_sep(idb_json_str *s);
/** z (n bytes) as a quoted JSON string, escaped as SQLite escapes it. */
void idb_json_str_quoted(idb_json_str *s, const char *z, uint32_t n);

/* ---- JSONB bytes (json_blob.c), JSON text to JSONB (json_text.c) ---- */
void idb_json_reset(idb_json *p);
/** Header size of the element at i (payload size in *sz), or 0 when it does not fit. */
uint32_t idb_json_payload(const idb_json *p, uint32_t i, uint32_t *sz);
void idb_json_append_node(idb_json *p, uint8_t type, uint64_t sz, const void *payload);
/** Rewrite the header at i for payload size sz; returns the header size change. */
int idb_json_set_payload_size(idb_json *p, uint32_t i, uint32_t sz);
/** 0 when the element at i..end is valid JSONB, else the 1-based offset of the error. */
uint32_t idb_json_validity(const idb_json *p, uint32_t i, uint32_t end, uint32_t depth);
/** Make blob owned (copied, room for extra more bytes). 0 on out of memory. */
int idb_json_make_editable(idb_json *p, uint32_t extra);
/** Parse p->json (p->njson bytes) into p->blob. 0 ok, 1 malformed (p->ierr), p->oom on OOM. */
int idb_json_parse_text(idb_json *p);
/** Parse text (n bytes, NUL-terminated) with JSONB appended to p (jsonTranslateTextToBlob). */
int idb_json_translate(idb_json *p, uint32_t i);
/** 1 when v is a BLOB that looks like JSONB (p then borrows it), else 0. */
int idb_json_arg_is_jsonb(idb_sql_value *v, idb_json *p);

/* ---- rendering and values (json_render.c) ---- */
/** Append the element at i as minified JSON text; returns the offset past it. */
uint32_t idb_json_render(idb_json *p, uint32_t i, idb_json_str *out);
/** Decode one backslash escape at z (n bytes); returns its length, the code point in *c
 *  (IDB_JSON_INVALID_CHAR on a bad escape). */
uint32_t idb_json_unescape(const char *z, uint32_t n, uint32_t *c);
#define IDB_JSON_INVALID_CHAR 0x99999u
/** 1 when two object labels name the same key (raw: no escapes inside). */
int idb_json_label_eq(const char *a, uint32_t na, int rawa, const char *b, uint32_t nb, int rawb);
/** The element at i as an SQL value (as_json: containers as JSON text, else per mode).
 *  Errors go to c. */
void idb_json_to_value(idb_json *p, uint32_t i, idb_sql_func_ctx *c, idb_sql_value *out);
/** Append an SQL value as JSON (jsonAppendSqlValue); errors go to c. */
void idb_json_append_value(idb_json_str *s, idb_sql_func_ctx *c, idb_sql_value *v);
/** v (a function argument) as one JSONB element in p (jsonFunctionArgToBlob). 0 ok, else the
 *  error is in c. */
int idb_json_arg_to_blob(idb_sql_func_ctx *c, idb_sql_value *v, idb_json *p);
/** Make s the function's TEXT result (with the JSON subtype when json is set). */
void idb_json_result_str(idb_sql_func_ctx *c, idb_json_str *s, int json);
/** The JSON value of argument v (jsonParseFuncArg); NULL for SQL NULL or on an error (in c).
 *  keep_error: return the parse with nerr set instead of raising "malformed JSON". */
idb_json *idb_json_from_arg(idb_sql_func_ctx *c, idb_sql_value *v, int editable,
                            int keep_error, int *nerr);
void idb_json_free(idb_json *p);
/** The function's result: p rendered as JSON text with the JSON subtype. */
void idb_json_result_parse(idb_sql_func_ctx *c, idb_json *p);

/* ---- the parse cache (json_cache.c) ---- */
/** A cache hit for TEXT v: p gets a copy of the entry's JSONB (1), or 0. */
int idb_json_cache_find(idb_sql_func_ctx *c, idb_sql_value *v, int editable, idb_json *p);
/** Remember json (njson bytes) as parsing to p's JSONB. */
void idb_json_cache_add(idb_sql_func_ctx *c, const char *json, int njson, const idb_json *p);
/** End the statement's cache. */
void idb_sql_json_cache_reset(idb_sql_env *env);

/* ---- paths and edits (json_path.c) ---- */
/** Follow path (after its '$') from the element at root; applies p->edit where it lands. */
uint32_t idb_json_lookup(idb_json *p, uint32_t root, const char *path, uint32_t label);
/** The count of elements of the array at root. */
uint32_t idb_json_array_count(idb_json *p, uint32_t root);
/** Replace ndel bytes at at with nins bytes of ins (ins NULL: leave the room uninitialized). */
void idb_json_edit(idb_json *p, uint32_t at, uint32_t ndel, const uint8_t *ins, uint32_t nins);
/** RFC 7396 merge of patch into target (in place). 0 ok, 1 bad target, 2 bad patch, 3 OOM,
 *  4 too deep. */
int idb_json_merge_patch(idb_json *target, uint32_t it, const idb_json *patch, uint32_t ip,
                         uint32_t depth);
/** Raise the path error rc (or "bad JSON path" for 0) in c. */
void idb_json_path_error(idb_sql_func_ctx *c, const char *path, uint32_t rc);
/** The message idb_json_path_error raises, malloc'ed (NULL on out of memory). */
char *idb_json_path_error_text(const char *path, uint32_t rc);

/* ---- json_each / json_tree (json_each.c) ---- */

/* Columns, in SQLite's order (json and root are hidden: the arguments). */
enum {
    IDB_JEACH_KEY = 0, IDB_JEACH_VALUE, IDB_JEACH_TYPE, IDB_JEACH_ATOM, IDB_JEACH_ID,
    IDB_JEACH_PARENT, IDB_JEACH_FULLKEY, IDB_JEACH_PATH, IDB_JEACH_JSON, IDB_JEACH_ROOT
};

typedef struct {
    uint32_t head;   /* the container (or its label) */
    uint32_t value;  /* the container itself */
    uint32_t end;
    uint32_t npath;  /* path length before it */
    int64_t key;     /* array index */
} idb_json_each_parent;

/** A json_each (recursive = 0) or json_tree (1) scan. Zero it before the first open. */
typedef struct {
    idb_json p;             /* the document (owned) */
    char *text;             /* its text, NULL for JSONB input */
    int ntext;
    uint32_t rowid, i, end, nroot;
    uint8_t type;           /* the container of element i (0: the root itself) */
    uint8_t recursive;
    uint32_t nparent, capparent;
    idb_json_each_parent *parent;
    idb_json_str path;
} idb_json_each;

/** Start a scan of json (root NULL: no root argument). IDB_SQL_OK, or an error with *errmsg
 *  malloc'ed ("malformed JSON", "bad JSON path: ...") or IDB_SQL_NOMEM. */
int idb_json_each_open(idb_json_each *cur, int recursive, idb_sql_value *json, idb_sql_value *root,
                       char **errmsg);
int idb_json_each_eof(const idb_json_each *cur);
int idb_json_each_next(idb_json_each *cur, char **errmsg);
/** Column col (IDB_JEACH_*) of the current row into out. */
int idb_json_each_column(idb_json_each *cur, int col, idb_sql_value *out, char **errmsg);
int64_t idb_json_each_rowid(const idb_json_each *cur);
void idb_json_each_close(idb_json_each *cur);

/* SQLite's character classes for JSON (sqlite3Isalnum, sqlite3JsonId1 / Id2). */
int idb_json_isalnum(int c);
int idb_json_isalpha(int c);
int idb_json_id1(int c);
int idb_json_id2(int c);

#endif /* IDB_SQL_JSON_H */
