# IngotDB SQL

Status: the front end (tokenizer, parser, printer), expressions (values, affinity, comparison, the binder and
evaluator, the core functions and aggregates), date/time, printf, the JSON functions, SQL tables on v1 storage and the VM
with single-table statements are built (see "VM and statements"), with SQLite's C API over them ("Public API"). Every feature of a later phase is refused at prepare
with `unsupported: <what>` (see "Features" below): never a wrong answer.

## Parser

`src/sql/`: a hand-written tokenizer and recursive-descent parser for SQLite 3.54.0's whole grammar (the default
amalgamation build, so no ordered-set aggregates and no `DELETE/UPDATE ... ORDER BY ... LIMIT`).

| File | What |
|---|---|
| `tok.c`, `keyword.c` | tokenizer (SQLite's character classes and token rules), the 147 keywords, the 73 fallback keywords |
| `parse_core.c` | token stream, error model, statement dispatch, `idb_sql_parse` |
| `parse_expr.c`, `parse_select.c`, `parse_dml.c`, `parse_ddl.c`, `parse_misc.c` | the grammar, by area |
| `ast.h` | the tree the binder reads |
| `ast_print.c`, `ast_print_stmt.c`, `ast_dump.c` | tree back to SQL; tree as text for tests |
| `features.def`, `features.c` | the feature list and the `unsupported:` check |

### API (`src/sql/parse.h`)

- `idb_sql_parse(sql, nbytes, opts, &parsed, &err)` parses the first statement, as `sqlite3_prepare_v2`: leading `;`
  are skipped, parsing stops after the statement's `;`, `parsed.tail` is where the next statement starts. Input ends
  at `nbytes` or the first NUL. `parsed.stmt` is NULL when the input held no statement.
- Everything (tree, names, the error message) lives in one arena per statement: `idb_sql_parsed_free`.
- `idb_sql_print` gives SQL that parses back to the same tree; `idb_sql_dump` gives the tree as indented text.
- Parameters are numbered as SQLite numbers them (`?`, `?N`, `:a`, `@a`, `$a`); `parsed.params` lists the named ones.

### Errors

Same text, same byte offset (`err.offset`, SQLite's `sqlite3_error_offset`) and same order as SQLite:

- `near "X": syntax error` at the first token that cannot continue; `incomplete input` at the end of input.
- `unrecognized token: "X"` for bytes that start no token (an open quote, a lone `!`, `1x`, `x'0'`, `1__0`).
- The messages SQLite's parser actions raise: unknown join type, `a JOIN clause is required before ON`, ORDER BY / LIMIT
  before a compound operator, too many compound terms, unsupported frame specification, window chaining, `DISTINCT`
  window functions, variable numbers, function argument count, expression depth, duplicate WITH names, row-value sizes,
  unknown table options, `syntax error after column name`, `INDEXED BY` / `RETURNING` inside triggers.
- Order: an action error is replaced by a syntax error on the same token and becomes final once that token is consumed
  (`SELECT ?0 1` reports the syntax error, `SELECT ?0, 1 2` the variable error), as in SQLite.

Errors that need the schema (no such table, duplicate column, `AUTOINCREMENT` on a non-integer key, a non-TEMP
trigger's qualified table names, the resolver's own depth count) belong to the binder.

### Keywords used as names

SQLite lets 73 keywords (`key`, `replace`, `end`, `offset`, `if`, `like` ...) be identifiers wherever the keyword itself
cannot parse. The parser takes the keyword meaning first and the name otherwise, which matches SQLite's tables on the
corpus and the fuzz below. A declared type takes such keywords as words (`a INT KEY` has the type `INT KEY`); SQLite
then drops a trailing `GENERATED ALWAYS` from the type, and so does the parser.

### Limits

Defaults are SQLite's: SQL length 10^9 bytes, 32766 parameters, 1000 function arguments, 500 compound terms, expression
depth 1000. SQLite also caps its parser stack at 2500 cells ("Recursion limit"). A recursive-descent parser has no such
stack, so each nesting construct counts the cells SQLite's would hold (measured: a parenthesis or unary operator 1, a
binary operator 2, a call 3, CASE 5, a subquery 5, a FROM subquery 6). The first failing depth matches SQLite's exactly
for 12 of 15 measured shapes and is one level early or late for unary chains, calls and CAST. At the default the parser
needs about 0.5 MiB of C stack; a thread with less sets `max_nesting` lower.

### Tree

- Names are dequoted; `quote` keeps whether a name was double-quoted (SQLite's double-quoted-string rule is the
  binder's). Literals keep their text (`_` separators removed); values are computed by the binder.
- Nothing is rewritten: `x IS NULL`, `x IN ()`, `NOT` over `LIKE` stay as written.
- Source spans are kept where SQLite uses the original text: result-column names, DEFAULT / CHECK / generated-column
  text, statement text, trigger steps, the ADD COLUMN definition, virtual-table arguments.

### Features

`features.def` lists every feature the parser tells apart with the phase that builds it. `idb_sql_features_scan`
finds those a statement uses; `idb_sql_first_unsupported(used, built_phase)` names the first one not built yet, and
prepare fails with `unsupported: <what>`. Function names are checked by the binder.

### Tests

- `tests/sql/corpus/*.sql`: one statement per line, the shapes the stores run and SQLite's grammar. `make sql-golden`
  writes SQLite 3.54.0's verdict for each (`tests/sql/golden/*.expect`); `make sql-golden-ast` writes the parser's trees
  (`*.ast`, reviewed). `test_sql_golden` checks both, plus print → re-parse → same tree, with no SQLite present.
- `make sql-diff` / `sql_oracle fuzz` (`tests/sql/sql_oracle.c`) link SQLite (fetched by `tests/sql/fetch_oracle.sh`,
  sha256-pinned, test-only) beside the parser: token-level mutants and random expressions are compared on verdict,
  message, offset and tail; every accepted SELECT is run in SQLite both as written and as printed (fully parenthesised)
  and the rows must match, which checks operator precedence against SQLite's own tables.
- `make sql-catalogue` (`sql_oracle catalogue`): every template in the store catalogue (`SQL_CATALOGUE=`, a TSV
  kept outside this repo, template last; store SQL is never copied here) gets SQLite's verdict and tail, and prints
  and re-parses to the same tree. printf holes (`%s`, `%d`, `%Q`) are filled first; a string SQLite rejects even
  then (a prefix the code concatenates onto) must get SQLite's exact error.
- `make fuzz-sql` (libFuzzer, ASan + UBSan + LSan) and `make fuzz-sql-driver` (the same target without libFuzzer, for
  gcc boxes): no crash, no leak, no UB, round trip holds.
  `tests/fuzz/parse_fuzz_job.sh SEED SECONDS CC` is the scheduled 30-minute run (gcc, a workset of the tree).
- `make sql-redproof` breaks the code twelve ways and requires the matching test to fail.

## Types, affinity and expressions

Everything below matches SQLite 3.54.0 value for value (types, integer values, REAL bits, text and blob bytes, error
text and offset); `tests/sql/expr_oracle.c` checks it against SQLite itself.

| File | What |
|---|---|
| `value.h`, `value.c` | the five storage classes, value lifetime, SQLite's `sqlite3_value_*` conversions, CAST's integerify / realify / numerify |
| `num.c` | text → real (SQLite's AtoF, the rsc/fpfmt algorithm), text → integer, literal integers, the decimal decode of a double |
| `fmt_real.c` | doubles to text (`%f` / `%e` / `%g` with `!` and `#`); a REAL as TEXT is `%!.17g` |
| `affinity.c` | affinity from a declared type, on store, on compare, CAST |
| `compare.c` | ordering (NULL < numbers < TEXT < BLOB), collations (BINARY; NOCASE and RTRIM are Phase 31), the comparison operators |
| `value_ops.c` | `+ - * / %` (integer overflow → REAL), `& | << >>`, `||`, NOT, `~`, truth |
| `func.c`, `func_core.c`, `func_text.c`, `func_agg.c` | the function registry and the core functions; every other SQLite built-in is listed and refused |
| `expr.h`, `expr_bind.c`, `expr_bind_call.c` | the binder: a parsed expression to a bound tree |
| `expr_eval.c`, `expr_agg.c` | evaluation over one row; aggregates over a group of rows |

### Values

- INTEGER (i64), REAL (f64), TEXT (UTF-8 bytes, may hold NULs, always stored with a NUL after), BLOB, NULL. A NaN is
  stored as NULL. `zeroblob(n)` is kept as a count until its bytes are needed.
- A REAL renders as SQLite does: up to 17 significant digits, the shortest that reads back to the same double when 15
  or 16 digits do (`0.1`, `49.47`), `.0` kept on integral values (`1.0`, `1.0e+17`), `Inf` / `-Inf`; `quote()` writes
  infinity as `9.0e+999`.
- Text → number takes the longest numeric prefix in arithmetic (`'12abc' + 1` is 13), the whole text for affinity.

### Affinity

- Declared type → affinity in SQLite's order: contains `INT` → INTEGER; `CHAR` / `CLOB` / `TEXT` → TEXT; `BLOB` →
  BLOB; `REAL` / `FLOA` / `DOUB` → REAL; else NUMERIC. A column with no type has BLOB affinity; `CAST(x AS "")` is
  NUMERIC. (`FLOATING POINT` is INTEGER: it contains `INT`.)
- Only a column, `CAST(... AS t)` (and later `COLLATE` and subqueries) carry affinity. `+x`, `likely(x)`,
  `coalesce(x)`, `CASE ... THEN x` do not, so `+s = 1` compares a TEXT column's text with an integer.
- A comparison applies `sqlite3CompareAffinity` to copies: numeric when either side is a numeric column (a text that
  looks like a number compares as one), TEXT when one side is a TEXT column and the other has no affinity. `x IN
  (list)` uses x's affinity only; `x IN (c)` with one constant is rewritten to `x = +c` (as parse.y does).

### Binding (SQLite's resolver, in its order)

- Literals become values: an integer literal too big for i64 is REAL (`hex literal too big` for hex), `-` folds into
  the literal, `-(+x)` is `-x`. A double-quoted name that is no column is a string; bare `true` / `false` are 1 / 0.
- `x IS TRUE` / `IS FALSE` / `IS NOT ...` are truth tests; `x IS NULL` is `x ISNULL`; a literal `ISNULL` is folded to 0.
  `x IN ()` is FALSE (`NOT IN ()` TRUE) and x is dropped, unless x calls a function.
- Functions are looked up by name and arity (an exact arity beats a variadic one, so `min(x)` is the aggregate and
  `min(x, y)` the scalar). Errors: `no such function: f`, `wrong number of arguments to function f()`, `misuse of
  aggregate function f()`, `second argument to likelihood() must be a constant between 0.0 and 1.0`, then (after
  resolving) `DISTINCT aggregates must have exactly one argument` and `hex literal too big: ...`.
- Which error wins follows SQLite's walk: nodes are visited before their children; a call raises its error and still
  walks its arguments; any other node visited once an error exists stops the walk up to the nearest call (or
  `ISNULL`), which stops its remaining arguments. `no such column` stops the same way. The last error raised is the
  one reported.

### Evaluation (SQLite's generated code, so laziness and errors match)

- In a value, `AND` / `OR` evaluate both sides, except where an always-true / always-false literal (an int32 integer
  literal, TRUE, FALSE) simplifies them (`0 AND abs(-9223372036854775808)` is 0, `2 AND ...` raises the error).
- Conditions (`CASE WHEN`, `iif`) jump and short-circuit (`AND`, `OR`, `NOT`, `BETWEEN`); a `+x` or `likely(x)` is
  evaluated as a value there. `CASE` branches, `coalesce`, `ifnull` and `iif` are lazy; other functions get every
  argument.
- `x IN (list)`: the list is evaluated in order until a match, except that a list of 3 or more constants is evaluated
  in full first (SQLite builds an ephemeral index), so an error anywhere in it is raised.
- Aggregates step in slot order per row and finalize once; `DISTINCT` skips values already stepped. Over no rows,
  `count` is 0, `total` 0.0, the rest NULL; `sum` raises `integer overflow` when integers overflow and no REAL followed.

### Functions built

Scalars: abs, changes, char, coalesce, concat, concat_ws, glob, hex, if, ifnull, iif, instr, last_insert_rowid, length,
like, likelihood, likely, lower, ltrim, max, min, nullif, octet_length, quote, random, randomblob, replace, round, rtrim,
sign, substr, substring, total_changes, trim, typeof, unhex, unicode, unlikely, upper, zeroblob. Aggregates: avg, count,
count(*), group_concat (1 and 2 arguments), max, min, sum, total, each with `DISTINCT`. Date/time and printf (Phase
12b) and JSON (Phase 13) are below. Every other SQLite built-in (math, window functions, ...) is refused with
`unsupported: name()` until its phase.

### Tests

- `tests/sql/expr/*.sql`: one statement per line over `fixture.sql` (a typed table of edge values). `make expr-golden`
  writes SQLite's results (`tests/sql/expr/golden/`); `unsupported.expect` is IngotDB's own refusals.
  `test_sql_expr` checks every case and two seeded streams (random statements; random doubles and numeric texts)
  against digests of SQLite's results (`digests.txt`), with no SQLite present.
- `make expr-diff`, `make expr-fuzz EXPR_SEED=S EXPR_N=N`, `make expr-real EXPR_SEED=S EXPR_N=N`: the differential
  against SQLite (cases; random statements over parameters and random typed tables, scalar and aggregate; real → text,
  `quote()`, and text → REAL / INTEGER / NUMERIC).
- `make expr-redproof` breaks the code many ways and requires `test_sql_expr` to fail each time.

## Storage: SQL tables and the transaction overlay

SQL tables live on v1 storage (spec v2 §23.5-§23.6, Phase 14a; the byte formats are in `docs/format.md`, "SQL tables").

### Tables and indexes (`src/sql/table.h`)

- `idb_sql_table_create(t, sql, msg, cap)` / `idb_sql_index_create(...)` run one CREATE TABLE / CREATE [UNIQUE] INDEX inside
  a write transaction, as SQLite 3.54.0 does: the stored text, implicit indexes for `PRIMARY KEY` and `UNIQUE` in constraint
  order named `sqlite_autoindex_<table>_<n>` (one with the same columns as an earlier one is not made), `INTEGER PRIMARY KEY`
  aliasing the rowid (one column declared exactly `INTEGER`; not the column form with `DESC`), and SQLite's messages (`table
  t already exists`, `duplicate column name: a`, `AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY`, `no such table:
  main.t`, `UNIQUE constraint failed: t.a`, ...). `IF NOT EXISTS` on an existing object changes nothing.
- Refused with `unsupported: ...`: TEMP, attached schemas, WITHOUT ROWID, STRICT, `CREATE TABLE ... AS SELECT`, generated
  columns, non-BINARY collations, expression and partial indexes. `DESC` index columns are accepted and stored ascending
  (only the order of results without ORDER BY can differ, §22.7).
- `NOT NULL`, `DEFAULT`, `CHECK` and `REFERENCES` stay in the text; the VM enforces NOT NULL and DEFAULT (14b); a write to
  a table with a CHECK is refused until Phase 16; `REFERENCES` does nothing while `foreign_keys` is off (SQLite's default,
  and no PRAGMA before Phase 17).
- `idb_sql_rowid_new`: `max(rowid) + 1` (1 when empty; a deleted top rowid comes again); with `AUTOINCREMENT`
  `max(counter, max(rowid)) + 1`. At `INT64_MAX` both are `IDB_EFULL` (SQLite tries random rowids for a plain table:
  a documented difference). Nothing changes until the row is put; a put above the counter moves it.
- `idb_sql_schema_cookie`: different for every schema object the transaction can see (a commit, a DDL, a rollback that
  takes one back), so a prepared statement re-prepares when it differs. `idb_sql_schema_rows`: the `sqlite_schema` rows
  in creation order.

### Overlay, undo log, savepoints (`include/ingotdb.h`, `src/idb_undo.c`)

- A write transaction's overlay is read first by gets and scans (read-your-writes). Every overlay, id-counter and schema
  change goes through an undo log; a savepoint is a mark in it (`idb_savepoint`, `idb_savepoint_rollback` keeps the
  savepoint open, `idb_savepoint_release` closes it and the ones inside it).
- Every row call and DDL runs inside an implicit savepoint: one that fails changes nothing (its index entries and id-counter
  move included), as SQLite's statement rollback does. The VM wraps each statement the same way.
- The overlay is capped at 256 MiB (`IDB_ENOMEM` past it). An iterator open across a rollback stays valid and may see
  either state.

### Tests

- `test_idb_undo`, `test_sql_table`, `test_sql_keyenc` (10^6 random mixed pairs against Phase 12a's comparator) and the
  reference model `test_idb_diff` (savepoints and rollbacks to them in every seed) run in `make test`.
- `test_sql_table_oracle` (in `make difftest`): 10^6 mixed values sorted by the key encoding vs SQLite's `ORDER BY`, position
  by position; DDL outcomes, messages and `sqlite_schema` rows vs SQLite; random write transactions with savepoints (SQL on
  SQLite, storage calls on IngotDB), tables and index order compared after every statement.
- `make redproof` holds a mutant for each rule above; each must fail its test.

## Date/time and printf

SQLite 3.54.0's `date.c` and SQL `printf` (`sqlite3_str_vappendf` in its SQL-argument mode), ported step for step
(`src/sql/func_date*.c`, `func_printf.c`, `fmt_real.c`, `str.c`); results are bit-identical to the oracle.

### Date/time functions

- `date`, `time`, `datetime`, `julianday` (REAL), `unixepoch` (INTEGER; REAL with `subsec`), `strftime(FORMAT, ...)`,
  `timediff(A, B)` (`±YYYY-MM-DD HH:MM:SS.SSS`, the time to add to B to reach A), and `CURRENT_DATE`, `CURRENT_TIME`,
  `CURRENT_TIMESTAMP` (keywords; `current_date()` is a syntax error, as in SQLite). No arguments means `'now'`.
- Time values: `[-]YYYY-MM-DD`, then optionally `[ |T]HH:MM[:SS[.F...]]` and a zone (`Z`, `±HH:MM`); a time alone
  (date 2000-01-01); `now`; `subsec` / `subsecond` (now, with milliseconds); a number (julian day when in
  0..5373484.5, kept raw for `unixepoch` / `auto`). Years -4713..9999; anything else is NULL. Fractions past 3 digits
  are truncated, not rounded.
- Modifiers, applied left to right: `±N second|minute|hour|day|month|year[s]` (fractional N; months and years by
  calendar, overflowing days roll forward), `±HH:MM[:SS[.FFF]]`, `±YYYY-MM-DD[ HH:MM[:SS[.FFF]]]` (months 0-11, days
  0-30), `start of day|month|year`, `end of day|month|year`, `weekday N` (`-N` backward), `unixepoch`, `julianday`,
  `auto` (these three only as the first modifier), `localtime`, `utc`, `subsec`, `subsecond`, `ceiling`, `floor`
  (resolve day overflow back to the month end). Case-insensitive. An unknown modifier makes the result NULL.
- `strftime` specifiers: `%d %e %f %F %G %g %H %k %I %l %j %J %m %M %p %P %R %s %S %T %u %w %U %V %W %Y %%`; any
  other (or a trailing `%`) makes the result NULL.
- `'now'` is read once per statement (`idb_sql_env.now`, julian day ms; NULL = the system clock; `now_jdms` caches it
  and whoever runs a statement clears it at the start). Local time: `idb_sql_env.localtime`, or `localtime_r` after
  `tzset()` (the `TZ` variable); a failure raises `local time unavailable`. Dates outside 1970-2037 are mapped into
  that range for the zone lookup, as SQLite does.
- One deliberate definition: a seconds field of 300+ fraction digits makes SQLite cast a NaN to an integer
  (undefined in C; 0 on arm64, the reference Mac; INT64_MIN on x86). IngotDB uses the arm64 values everywhere.

### printf / format

- `printf(FORMAT, ...)` = `format(...)`; NULL format or no arguments: NULL; `''`: `''`. Arguments are read as the
  conversion needs them (`sqlite3_value_int64` / `_double` / `_text`); missing ones are 0, 0.0 or NULL.
- Conversions: `d i u x X o p r` (integers; `r` ordinal), `f e E g G` (SQLite's own float digits, not libc's),
  `s z` (text), `c` (first character; precision repeats it), `q Q w` (SQL quoting; `#` adds `unistr()` escapes),
  `j J` (JSON string), `n` (nothing, consumes nothing), `%%`. `T`, `S` and unknown conversions end the output there.
- Flags `- + space # ! 0 ,`; width and precision literal or `*` (from an argument: 32-bit wrap, negative width =
  left-justify, negative precision = its absolute value); `l` / `ll` accepted. `!` counts characters, not bytes, for
  strings and `%c`; `,` groups thousands in `%d` and the float conversions.
- The result is limited by `idb_sql_env.max_length` (SQLite's `SQLITE_LIMIT_LENGTH`, default 1,000,000,000): any step
  that would reach it raises `string or blob too big`, with SQLite's exact accounting (floats reserve their full
  field first). `strftime` uses the same limit.

### Date/time and printf tests

- `tests/sql/expr/date.sql`, `printf.sql`: every catalogued call shape (`strftime('%s','now')`,
  `datetime(x,'unixepoch','localtime')`, `date(x,'unixepoch')`, `printf('%.1f', x)`, ...), every modifier, specifier,
  conversion and flag, and the limits; golden from SQLite. The bench pins `'now'` (2026-12-25 15:04:05.678 UTC, the
  oracle's VFS clock) and `TZ`, and uses a C-coded fake zone on both sides (SQLite's `LOCALTIME_FAULT` hook), so the
  goldens are the same on every platform.
- Seeded streams in `digests.txt`: `date` (random time values, modifier chains, formats, timediff), `printf` (random
  formats and arguments), `limit` (printf under `SQLITE_LIMIT_LENGTH` 4096, reaching the limit with small strings).
  `make expr-date`, `expr-printf` (and `expr_oracle limit SEED N`) run them against SQLite; `EXPR_TZ=--real-tz` uses
  the C library's local time on both sides.
- `test_sql_date`: `'now'` read once per statement, the C library's local time under the bench `TZ`, and round trips
  (julian day, unix time, `strftime`, `timediff`, `end of month`; printf against CAST, `,`, widths).
- `make fuzz-sql-date`, `fuzz-sql-printf` (libFuzzer, ASan + UBSan; `-driver` variants for gcc).

## JSON

The text JSON functions of SQLite 3.54.0, value for value and error for error (`tests/sql/expr_oracle.c` checks them
against SQLite itself). JSONB results (`jsonb_*`), `json_pretty`, `json_error_position` and `json_array_insert` are
Phase 33b; `FROM json_each(...)` needs table-valued functions in the VM (Phase 31), which drive the cursor below.

| File | What |
|---|---|
| `json.h` | the JSON layer's API |
| `json_text.c` | JSON text → JSONB: RFC 8259 and the JSON5 SQLite accepts |
| `json_blob.c` | JSONB header codec, validity check, "is this BLOB JSONB", the output string |
| `json_render.c` | JSONB → minified text; SQL values in and out; a function argument as JSON |
| `json_path.c` | paths, edits (delete / replace / insert / set), RFC 7396 merge patch, path errors |
| `json_cache.c` | SQLite's per-statement parse cache |
| `json_each.c` | the json_each / json_tree cursor (every column, ids included) |
| `func_json.c` | the SQL functions |

### Functions

`json`, `json_array`, `json_array_length` (1, 2 args), `json_extract`, `->`, `->>`, `json_insert`, `json_object`,
`json_patch`, `json_quote`, `json_remove`, `json_replace`, `json_set`, `json_type` (1, 2), `json_valid` (1, 2), the
aggregates `json_group_array` and `json_group_object`, and the json_each / json_tree cursor.

### How it works (SQLite's design, kept)

- JSON is parsed into SQLite's JSONB format (a 1-9 byte header per element, number and string payloads in their
  source spelling) and rendered back as minified RFC 8259 text: `json(' [1, 0x1F, .5, ''a''] ')` is `[1,31,0.5,"a"]`.
- JSON5 input is accepted (comments, Unicode spaces, single quotes, unquoted keys, hex, `+1`, `.5`, `5.`, `Infinity`,
  `NaN`, trailing commas, `\x41` / `\v` / `\0` / `\'` / line-continuation escapes); `json_valid(x)` is 0 for it,
  `json_valid(x, 2)` 1. Nesting deeper than 1000 is `malformed JSON` (parsing) or `JSON nested too deep`.
- A BLOB argument is JSONB when its outer header spans the whole blob (blobs of 7 payload bytes or fewer get the full
  validity check); otherwise its bytes are read as JSON text. A BLOB value inside JSON is `JSON cannot hold BLOB values`.
- Paths: `$`, `.key`, `."quoted key"`, `[N]`, `[#]`, `[#-N]`; keys compare after unescaping. `->` and `->>` also take
  `5` (= `$[5]`), `-1` (= `$[#-1]`), `key` (= `$.key`), `[5]`, and anything else as `$."anything else"`.
- Results that are JSON text carry the JSON subtype, so an outer JSON function embeds them as JSON
  (`json_array(json('[1]'), '[1]')` is `[[1],"[1]"]`). The subtype follows SQLite: kept through `nullif`, `coalesce`,
  `ifnull`, `iif`, `CASE`, `+x`, `likely`, `min` / `max`, `CAST(x AS TEXT)`; dropped by `||`, the text functions,
  `CAST(x AS BLOB)` and storage. `idb_sql_value.subtype` holds it.
- Errors: `malformed JSON`, `bad JSON path: '<path>'`, `JSON path too deep`, `JSON nested too deep`,
  `json_object() requires an even number of arguments`, `json_object() labels must be TEXT`,
  `json_insert() / json_replace() / json_set() needs an odd number of arguments`,
  `FLAGS parameter to json_valid() must be between 1 and 15`.

### The parse cache is part of the result

SQLite keeps a 4-entry, oldest-evicted cache per statement mapping a JSON text to its parse, and caches the output of
`json_set` / `json_insert` / `json_replace` / `json_remove` / `json_patch` together with the edited JSONB of their input
when the output outgrew SQLite's 100-byte static string buffer. A later argument with the same text gets the cached
parse, including its "used JSON5" flag and any malformed number the JSONB held. So in one statement
`json_insert('-0x10', '$.a', 1)` returns `-16` and a later `json_valid('-16')` returns 0. IngotDB keeps the same cache
(`json_cache.c`, in `idb_sql_env`, ended by `idb_sql_json_cache_reset` per statement) with SQLite's exact growth checks,
so these results match too. One gap remains: SQLite also matches the very buffer of a value it produced, which differs
from matching by text only when two entries hold equal texts.

### json_each / json_tree

`idb_json_each_open` / `_next` / `_eof` / `_column` / `_rowid` / `_close` mirror the virtual table's xFilter, xNext,
xEof, xColumn and xRowid. Columns: key, value (JSON subtype for containers), type, atom, id (the JSONB byte offset, as
SQLite reports it), parent, fullkey, path, json, root; a root argument as `json_each(x, '$.a')`.

### Tests

- `tests/sql/expr/json.sql`: every call shape and edge (golden `json.expect` from SQLite), checked by `test_sql_expr`.
- Streams (`tests/sql/json_gen.c`, `json_stream.c`): random JSON calls with JSON5, near-misses, hand-built JSONB (padded
  headers, corruptions), good and bad paths, nested calls, columns and aggregates of `json_fixture.sql`; random
  json_each / json_tree scans. `test_sql_expr` checks their digests; `make json-diff JSON_SEED=S JSON_N=N` runs them
  against SQLite.
- `make fuzz-sql-json` (libFuzzer, ASan + UBSan + LSan) and `make fuzz-sql-json-driver` (gcc): every function and both
  scans on random input; parsed JSONB must pass the validity check, `json()` must be idempotent and its output strict RFC 8259, every
  error has text.
- `make json-redproof` breaks the JSON layer 32 ways and requires `test_sql_expr` to fail each time.

## VM and statements

Statements run on a register VM (spec v2 §23.4, Phase 14b; multi-table queries and the planner, §23.3, Phase 15).
`src/sql/stmt.h` is the internal statement API
(Phase 18 wraps it as `include/idb_sql.h` with SQLite's signatures).

### What runs

- `SELECT` over any number of FROM items (tables, subqueries, non-recursive CTEs; comma joins, `JOIN ... ON`, `LEFT JOIN`,
  `USING`): expressions, `*` / `t.*`, `WHERE`, `DISTINCT`, aggregates with or without `GROUP BY` / `HAVING` (each
  distinct aggregate call stepped once, as SQLite's AggInfo), scalar / `EXISTS` / `IN (SELECT ...)` subqueries anywhere
  (correlated or not), `UNION` / `UNION ALL` (with `ORDER BY`, `LIMIT`), `ORDER BY` (by alias, column number or expression; an
  expression equal to a result column reuses its value), `LIMIT` / `OFFSET` (negative LIMIT = none, negative OFFSET = 0,
  non-integer = `datatype mismatch`). `VALUES` rows.
- `INSERT ... VALUES` or `INSERT ... SELECT` (one row or many, column lists, `rowid` / `oid` / `_rowid_` as a column), `UPDATE ... SET ... WHERE`
  (the rowid and the INTEGER PRIMARY KEY included), `DELETE ... WHERE`; `OR` conflict clauses, `REPLACE INTO`, UPSERT, and
  the triggers and foreign keys they fire (Phase 16, below).
- `CREATE TRIGGER` / `DROP TRIGGER`.
- `CREATE TABLE` / `CREATE [UNIQUE] INDEX` (through `src/sql/table.h`; `IF NOT EXISTS` on a taken name compiles to nothing
  and `table x already exists` fails at prepare, as SQLite settles both while it parses), `DROP TABLE` / `INDEX` / `VIEW`
  `[IF EXISTS]`, `ALTER TABLE ... ADD COLUMN`, `sqlite_schema` / `sqlite_master` and `pragma_table_info(...)` in FROM,
  `BEGIN [DEFERRED | IMMEDIATE | EXCLUSIVE]`, `COMMIT` / `END`, `ROLLBACK`, `SAVEPOINT` / `RELEASE` / `ROLLBACK TO`, and the
  pragmas `journal_mode`, `synchronous`, `foreign_keys`, `user_version`, `busy_timeout`, `table_info` (Phase 17, below).
- Refused (`unsupported: ...`, their phases in `src/sql/features.def`): `RIGHT` / `FULL` / `NATURAL` joins, `INTERSECT` /
  `EXCEPT`, recursive CTEs, other table-valued functions, TEMP views, INSTEAD OF triggers, `RETURNING`, `ALTER TABLE
  RENAME` / `DROP COLUMN` (Phase 28), the other pragmas SQLite knows (`unsupported: PRAGMA x`; a name SQLite does not
  know does nothing, as there), `sqlite_sequence`, `DEFERRABLE` foreign keys, TEMP triggers.

### Programs

- One program per statement (`src/sql/vdbe.h`, 76 opcodes; `idb_sql_explain` prints the plan and the listing). Expressions
  compile to opcodes (`codegen_expr.c`), op for op what the 12a evaluator does, so evaluation order, laziness, eager IN
  lists and errors match SQLite the same way; no C recursion at run time.
- Every expression is evaluated per row, as SQLite's code does for these shapes. Seek keys are evaluated once before the
  loop, so (as in SQLite) an erroring constant in an indexed term fails even on an empty table.
- Bare columns beside aggregates follow SQLite's updateAccumulator: with a `min()` / `max()`, the row the last one stepped
  took as its new extreme; without one, the first row.
- Index maintenance is storage's (`idb_put` keeps every secondary index); the constraint checks are generated code, in
  SQLite's order (below).
- INSERT evaluates a one-row VALUES in table column order, then the rowid (NULL = a new one, else `MustBeInt`); a
  multi-row VALUES as written. UPDATE computes the new rowid first, then the columns. UPDATE and DELETE collect the matching
  rowids first, then change each row once. An UPDATE never moves an AUTOINCREMENT counter (SQLite leaves `sqlite_sequence`
  alone; storage's put would raise it, so it is put back).

### Constraints, UPSERT, foreign keys, triggers (Phase 16)

SQLite 3.54.0's generated code (insert.c sqlite3GenerateConstraintChecks, update.c, delete.c, upsert.c, fkey.c, trigger.c),
op for op where it shows: `codegen_cons.c`, `codegen_upsert.c`, `codegen_fk.c`, `codegen_trig.c`, `codegen_ddl.c`.

- **Check order** per row: NOT NULL (columns in order; REPLACE puts the default, then a second pass), affinity, CHECK (in
  declaration order; an UPDATE skips a CHECK that reads no changed column), the rowid, then each UNIQUE / PRIMARY KEY index
  newest first. An UPSERT's target indexes go first, in clause order; REPLACE for the rowid alone waits until after the
  indexes. Messages and codes are SQLite's: `NOT NULL constraint failed: t.c` 1299, `CHECK constraint failed: <name>` 275
  (the `CONSTRAINT` name, else the expression's text), `UNIQUE constraint failed: t.a, t.b` 2067, `... t.id` 1555 (PRIMARY
  KEY), 2579 (a plain rowid), `FOREIGN KEY constraint failed` 787, RAISE 1811.
- **Conflict actions** (statement `OR`, else the constraint's `ON CONFLICT`, else ABORT): ABORT takes the statement back;
  FAIL keeps the rows changed before the failure (and their `changes()`); IGNORE skips the row; REPLACE deletes the
  conflicting rows (their delete triggers fire only with `recursive_triggers`, off as SQLite's default; foreign key
  actions do run, and then every unique constraint is checked again with ABORT); ROLLBACK ends the transaction, and
  every other statement running in it ends with `abort due to ROLLBACK` (516). A CHECK takes only the statement's `OR`
  (REPLACE acts as ABORT).
- **UPSERT:** every form (`DO NOTHING`, `DO UPDATE SET ... WHERE`, several clauses, the last without a target). A target
  must match a PRIMARY KEY or UNIQUE index (`%s ON CONFLICT clause does not match any PRIMARY KEY or UNIQUE constraint`,
  with `2nd` etc.). `excluded.x` reads the new row (a REAL column's INTEGER made REAL first); the DO UPDATE runs SQLite's
  UPDATE checks and triggers on the existing row.
- **AUTOINCREMENT:** the statement's largest rowid is kept aside and written at its end (none on ABORT; FAIL keeps it only
  for the rows kept); an ignored row takes no number.
- **Foreign keys** with `PRAGMA foreign_keys = ON` (per connection, off by default; setting it inside a transaction does
  nothing, as SQLite). One counter per statement: an orphaned child adds 1, removing it or adding its parent takes 1 away;
  the statement fails at its end unless the counter is 0 (so a new parent for an older orphan fails too, as SQLite). A
  one-row INSERT outside a trigger fails at once. The parent key must be the rowid, the PRIMARY KEY or a UNIQUE index
  with its default collation (`foreign key mismatch - "c" referencing "p"`; a missing parent table: `no such table:
  main.p`), checked when a write needs it, as SQLite. Actions (`CASCADE`, `SET NULL`, `SET DEFAULT`, `RESTRICT`, `NO
  ACTION`) are trigger programs made from SQL text, as SQLite makes them from parse trees.
- **Triggers:** `BEFORE` / `AFTER`, `INSERT` / `UPDATE [OF cols]` / `DELETE`, `FOR EACH ROW`, `WHEN`, `new.x` / `old.x`,
  `RAISE(IGNORE | ABORT | FAIL | ROLLBACK, msg)`, INSERT / UPDATE / DELETE / SELECT steps (a step's `OR` is replaced by the
  firing statement's). Triggers of one event fire newest first (SQLite's list order); a BEFORE INSERT sees `new.rowid` -1
  for a new rowid. A trigger program runs in a VM frame (no C recursion): a trigger that reaches itself does not fire
  (`recursive_triggers` off), and 1000 nested frames fail with `triggers nested too deep`. Inside, `changes()` counts from
  each step, `last_insert_rowid()` is the frame's own; both go back to the caller's at the frame's end, and `total_changes()`
  gets the frame's rows. `RAISE()` outside a trigger: `RAISE() may only be used within a trigger-program`.
  `CREATE TRIGGER` checks and messages follow SQLite's BeginTrigger (`trigger t already exists`, `no such table: main.x`,
  `cannot create trigger on system table`, `object name reserved for internal use: ...`); the text is stored as SQLite
  stores it (`CREATE TRIGGER ` + the statement from the name to `END`). INSTEAD OF is refused (not catalogued); on a
  table it is SQLite's `cannot create INSTEAD OF trigger on table: x`; BEFORE / AFTER on a view is `cannot create AFTER
  trigger on view: v`.
- `idb_sql_conn_set_triggers(c, 0)` turns triggers off (SQLITE_DBCONFIG_ENABLE_TRIGGER; foreign key actions still run).
- **CREATE TABLE** refuses what SQLite refuses while it parses: a CHECK naming a missing column, aggregates, subqueries
  (`subqueries prohibited in CHECK constraints`) or parameters in a CHECK, foreign key column count errors.

### Access paths (`src/sql/plan.c`)

- WHERE terms split on `AND`; a term is usable when one side is a column and the other constant (parameters allowed, no
  non-deterministic calls) and the comparison's affinity orders like the column's keys. Ranked: rowid `=` > a unique index
  with every column `=` > the index with the longest `=` prefix then one range column > a rowid range > a full scan (ties:
  the index made first). `IN (...)` terms are tested in the loop, not used to seek.
- Seeks are conservative (a superset of the matching rows) and the loop still tests the whole WHERE, so a plan changes
  speed, never the rows. A seek key takes the comparison's affinity (an INTEGER stays exact against a REAL column).
- `IDB_SQL_PLAN_SCAN` (`idb_sql_conn_set_plan`) makes every table a full scan in the written join order, every subquery
  rerun; tests require the same rows.

### Planner (`src/sql/codegen_where.c`, Phase 15)

- **Join order.** With no `LEFT JOIN`: greedy, outermost first, the FROM item whose best access path (using constants,
  outer scopes and the items already placed) ranks highest goes next; ties keep the written order. With a `LEFT JOIN` the
  written order. Each item gets the best path its outer loops allow; an index is used for an inner lookup whenever one
  matches the join columns.
- **Terms.** WHERE and inner `ON` terms are split on `AND`; each is tested at the outermost loop that has everything it
  reads. A term that reads no FROM item of its SELECT (constants, parameters, outer columns, an uncorrelated subquery) is
  tested once before the loops, as SQLite does. A `LEFT JOIN`'s `ON` filters only its own item: no match gives one row of
  NULLs (`NullRow`), and later terms see it. `USING (a)` is `left.a = right.a`; `*` shows `a` once, an unqualified `a` is
  the left one.
- **ORDER BY by the access path.** When every `ORDER BY` key is a column of the outermost loop's table and its index (after
  the `=` columns, then the rowid) or the rowid gives that order in one direction, there is no sorter; `DESC` scans the
  index or table backwards (`SeekRev`: storage's prefix range, highest key first). Otherwise a sorter (top-N under `LIMIT`).
- **Subqueries** are compiled where they are bound, as subroutines (`Gosub` / `Return`). A column of an outer query they
  read is a parameter register the caller loads before each call (from its own row, a group's saved values, or its own
  parameters). Uncorrelated: run once per statement (`Once`); correlated: on every call. Scalar: the first row's first
  column (NULL if none; more columns = `sub-select returns N columns - expected 1`); `EXISTS`: 1 or 0; `x IN (SELECT y)`:
  an ephemeral set of `y` values with the comparison affinity of `x` and `y` (exprINAffinity; the rightmost arm's for a
  compound), then SQLite's NULL rules (NULL `x`: NULL unless the set is empty; not found: NULL when a NULL went in).
- **FROM subqueries and CTEs** are materialized where the FROM is, into a key-less sorter (rows in the order made), and read
  back through registers for every outer row. Their columns are named as SQLite names them (AS name, column name, the
  expression's text; repeats get `:N`; a CTE's column list wins) and take sqlite3SubqueryColumnTypes' affinities. Each
  reference to a CTE materializes it again; a CTE that reaches itself is `circular reference: x`.
- **Views** (`src/sql/view.c`, `codegen_view.c`) are schema objects (format 2, type 2) holding SQLite's stored text
  (`CREATE VIEW ` + the statement from the name to its `;` or end, comments kept, trailing space dropped). The SELECT is
  not checked at CREATE (only parameters: `parameters are not allowed in views`); a view over a missing table or column
  fails where it is read. In FROM a view is its text parsed again and materialized like a FROM subquery, named by the
  view and its column list (`expected N columns for 'v' but got M`), its body seeing nothing of the statement that reads
  it (no outer columns, no CTEs); its tables are `main.x` in errors; `view v is circularly defined`. Writes (`cannot
  modify v because it is a view`, after the body's own errors), indexes, BEFORE / AFTER triggers, ADD COLUMN and the
  DROP TABLE / DROP VIEW cross cases give SQLite's messages. A name is one table, view or index: `IF NOT EXISTS` skips
  only a clash of its own kind (a CREATE INDEX named as a table or view fails either way).
- **GROUP BY** sorts the rows by the group terms (stable: a group's rows keep the loop order), then steps each group's
  aggregates; group keys compare as `IS` with no affinity (NULLs group together, 1 and 1.0 are one group). `GROUP BY 2` is
  result column 2; aliases are visible in `GROUP BY` / `HAVING`. Bare columns: SQLite's updateAccumulator rule per group.
  A GROUP BY term holding an aggregate, or exactly an aggregate's alias, is `aggregate functions are not allowed in the
  GROUP BY clause`; an aggregate's alias inside a larger term is `misuse of aggregate: f()` (SQLite copies it in).
- **UNION** collects its left side and its arm in a sorter keyed by every column and reads it back in key order, one row per
  run of equal rows (the last put, as an index insert of an equal key replaces it); `UNION ALL` concatenates. A compound's
  `ORDER BY` names a column number, an AS name of any arm, or the leftmost arm's column name. Before any arm is compiled, the
  arms' FROM items are checked rightmost arm first (SQLite's expansion order), so a missing table is the one SQLite names.
- **INSERT ... SELECT** runs the SELECT into a sorter first, then inserts the rows in order (SQLite uses a temp table when
  the SELECT reads the target; the rows are the same).
- `idb_sql_explain` prints one plan line per loop (`SCAN t`, `SEARCH t USING INDEX i (a=?)`, `... REVERSE`) and the
  temporaries (`USE TEMP B-TREE FOR ORDER BY / DISTINCT / GROUP BY / UNION`); a subquery's lines, indented, come first.

### Temporaries

- Sorters (with a top-N cut under `LIMIT`; ties keep insertion order, as SQLite's sorter sequence column), DISTINCT sets,
  DISTINCT-aggregate sets and rowid lists are held in memory up to 64 MiB per statement (`idb_sql_conn_set_spill`), then
  spill to a temporary IngotDB under `<store>/tmp/<pid>-<n>/`, removed when the run ends. A spilled sort or set key above
  60,000 bytes fails with `unsupported: ...`.

### Schema changes (Phase 17, `src/sql/codegen_alter.c`, `table_ddl.c`)

- `DROP TABLE` takes the table's indexes and triggers with it (an fts5 table its shadow tables); with `foreign_keys` on and
  the table a parent, an implicit `DELETE FROM` runs first (its triggers off, foreign key actions on), as SQLite's
  sqlite3FkDropTable. `DROP INDEX` refuses a constraint's index. `DROP VIEW` on a table
  is `use DROP TABLE to delete table x`, `DROP TABLE` on a view `use DROP VIEW to delete view v`. `sqlite_schema` /
  `sqlite_master` / `sqlite_sequence` may not be dropped or altered; a DROP while another statement of the connection runs
  is `database table is locked` (SQLITE_LOCKED, OP_Destroy's rule).
- Storage: a dropped table's or index's rows stay under an id no object owns (ids are never reused). The dropping commit
  leaves out the frames it wrote for them, a seal writes them as tombstones and leaves their counters out of the manifest,
  compaction drops them (`idb_schema_dropped`).
- `ADD COLUMN`: SQLite's checks in its order: no such table, `virtual tables may not be altered`, `duplicate column name`,
  the column's own constraint errors, `Cannot add a PRIMARY KEY column` / `a UNIQUE column`, `cannot add rowid alias`; then,
  only when the table has a row (SQLite's `raise(ABORT, ...)` over it): a REFERENCES column with a default (foreign keys
  on), NOT NULL without a default, a default `sqlite3ValueFromExpr` cannot make (anything but literals, `-`, `+`, CAST,
  TRUE / FALSE; `DEFAULT (1 + 1)`, `CURRENT_TIME`). A CHECK on the new column checks every row against every CHECK (`CHECK
  constraint failed`). The definition text, trailing `;` and spaces cut, goes into the stored CREATE text at SQLite's
  addColOffset (before the first table constraint's comma, else the closing parenthesis). Old rows read the default with
  the column's affinity (the storage column's default). `DEFAULT word` (no parentheses) is the string `'word'`.
- `sqlite_schema` (`type, name, tbl_name, rootpage, sql`; affinities TEXT, INTEGER for rootpage) and
  `pragma_table_info('t')` / `PRAGMA table_info(t)` (`cid, name, type, notnull, dflt_value, pk`, no types; nothing for a
  missing table) are read as rows in creation order. A `pragma_table_info` argument may not reference the query's columns.
- A statement prepared against an older schema compiles again at its next step; one whose re-prepare failed compiles
  first at its next step, then takes the transaction it needs.

### Transactions and connections (Phase 17, `src/sql/stmt_txn.c`)

- Autocommit: a read-only statement runs in a read transaction held until it ends or is reset; a write statement in a write
  transaction committed at its end (waiting for LOCK up to the busy timeout).
- `BEGIN` / `BEGIN DEFERRED` starts nothing: the first statement takes a read snapshot, or LOCK if it writes. A write after
  reads takes LOCK at once (`database is locked`, SQLITE_BUSY, without waiting: SQLite calls no busy handler while a read
  transaction is open), and if a commit landed after the snapshot it fails with BUSY_SNAPSHOT (517); the transaction
  stays, as a read one. `BEGIN IMMEDIATE` / `EXCLUSIVE` take LOCK at BEGIN (BUSY after the timeout; inside a transaction
  they try LOCK before `cannot start a transaction within a transaction`, SQLite's opcode order). A SAVEPOINT outside a
  transaction begins a deferred one; its RELEASE commits.
- `COMMIT` / `END` while another statement of the connection runs is BUSY `cannot commit transaction - SQL statements in
  progress` (RELEASE: `cannot release savepoint - ...`). `ROLLBACK` ends every other running statement
  (SQLITE_ABORT_ROLLBACK at its next step). `cannot commit - no transaction is active`, `cannot rollback - ...`.
- Every write statement runs inside a savepoint: an error takes back that statement only. `changes()` is 0 after a failed
  statement, one that failed to get its transaction (BUSY, BUSY_SNAPSHOT) included; `last_insert_rowid()` keeps the last
  row it inserted (both as SQLite).

### Pragmas (Phase 17, `src/sql/codegen_pragma.c`)

| Pragma | Reads | Sets |
|---|---|---|
| `journal_mode` | `wal` | any value; still `wal` (one mode) |
| `synchronous` | SQLite's level - 1 | `(value + 1) & 7` (0 = 1), names by getSafetyLevel; OFF / NORMAL = `IDB_SYNC_NONE`, FULL = `IDB_SYNC_DATA`, EXTRA = `IDB_SYNC_FULL`; `Safety level may not be changed inside a transaction` (at prepare) |
| `foreign_keys` | 0 / 1 | a boolean; nothing inside a transaction |
| `user_version` | the 32-bit cookie | sqlite3Atoi (decimal or `0x`, 0 otherwise); in the schema record, so a ROLLBACK takes it back |
| `busy_timeout` | column `timeout`: the lock timeout (0 = none) | sqlite3GetInt32; 0 or less turns it off; returns the new value |
| `table_info(t)` | see above | |

### Known differences (documented, spec v2 §22.6-§22.7)

- Refused (`unsupported: ...`) where SQLite answers, since SQLite's answer there depends on its plan or is not built (Phase
  15, `test_sql_view_oracle` checks each message):
  - a WHERE or inner `ON` term that SQLite would copy into the arms of a compound FROM item (a subquery, CTE or view
    over `UNION [ALL]`, no LIMIT; not the right side of a LEFT JOIN for WHERE) and that compares a column whose arms
    differ in affinity, directly or through a plain view over it: SQLite's push-down applies each arm's affinity there,
    the compound's blended one elsewhere. `IS NULL` and function arguments are not refused.
  - an aggregate inside a subquery that reads only outer queries' columns (SQLite makes it the outer query's).
  - `INSTEAD OF` triggers, `table_info` of a view, TEMP views.
- A statement with missing tables or columns in several places: for compounds the rightmost arm's missing table is named,
  as SQLite; a column error in two arms, or a FROM subquery's error before a later outer table's, can name another one.
- At rowid `INT64_MAX` IngotDB returns `SQLITE_FULL` where SQLite tries random rowids.
- Phase 17 (each one proven by `test_sql_ddl_oracle`'s known-differences step):
  - `sqlite_schema` has no `sqlite_sequence` row and `rootpage` is 0.
  - `journal_mode` is always `wal`.
  - A write transaction whose every write a `ROLLBACK TO` took back commits nothing; SQLite writes its pages back, so
    there a reader's later write gets BUSY_SNAPSHOT and here it does not.
  - `COMMIT` while a read statement of the connection runs is BUSY here; SQLite commits and the reader goes on.
  - A statement is prepared against the current schema. SQLite prepares against its connection's cached schema and finds
    out at step when another connection changed it: it can then fail at step (after re-preparing) where IngotDB fails at
    prepare, report an error from the old schema, or ask for LOCK first. The oracle refreshes SQLite's cache before every
    statement outside a transaction and counts the few it cannot (a transaction that has not read yet).
- An fts5 table's own statements (its shadow tables) count in SQLite's `total_changes()` and, when fts5 flushes at a
  statement's start, set `changes()` before that statement; IngotDB's fts5 writes are storage writes and count nowhere.
  `changes()` after a DML statement, and every table's rows, agree. No store reads `total_changes()`.
- Where SQLite's plan differs (it may scan a covering index, or stream an `ORDER BY` from an index), the order of rows
  without `ORDER BY`, `group_concat()`'s order, which of equal values `DISTINCT` / `min()` / `max()` keep (1 or 1.0), first-row
  bare columns, `sum()` integer overflow, the last bits of a REAL `sum()` / `avg()` / `total()` (a join's loop order), and which
  row fails first can differ: the order is the plan's (§22.7). The harness reports these as order-dependent; the store's
  code adds `ORDER BY` where it matters.
- Phase 20 (`idb_sqlfuzz` counts each, docs/testing.md):
  - A value that raises an error (malformed JSON, an integer overflow, an fts5 query that does not parse) raises it only
    where the plan evaluates it. SQLite folds some expressions at parse time (`x > NULL`, `NULL % x`), drives an `IN`
    from its subquery, and orders rows by its plan; which row fails first is the plan's too. IngotDB now skips what
    SQLite never evaluates: an EXISTS's values, a FROM subquery its loops never reach, a WHERE term with a subquery in a
    loop that never runs, the other side of `x AND 0`, and a subquery on one side of AND / OR, a comparison or arithmetic
    when the other side decides (that side goes first, SQLite's exprEvalRhsFirst: an uncorrelated subquery in an UPDATE
    first runs at the row that reaches it).
  - `last_insert_rowid()` after a statement that failed: SQLite may have inserted a row before the error (a streamed
    INSERT ... SELECT, a multi-row VALUES, its multi-write rule for foreign keys); IngotDB makes those rows first. The
    value stays apart until the next statement that inserts.
  - A multi-row VALUES with a subquery, a trigger or an UPSERT is made in full before the first insert (SQLite does so
    when it reads the target table): only `changes()` or `last_insert_rowid()` inside a later row can tell.
  - A prepare never returns SQLITE_BUSY: IngotDB reads its schema without the database lock. SQLite's can, in a
    rollback journal while another connection holds EXCLUSIVE (Superconnector's `test_wal_concurrent_read` switches to
    `journal_mode = DELETE`; IngotDB has no rollback journal, §24.8.1).

### Tests

- `test_sql_vdbe` (`make test`): every 12a golden case and SQLite's recorded fuzz digest through real tables and compiled
  code, and 20,000 fuzz statements against the tree evaluator.
- `test_sql_stmt` (`make test`): the spill path forced (a 1-byte budget) against memory, planner-on vs planner-off over
  random WHERE clauses, the plans `idb_sql_explain` names, statement atomicity, `changes()` / `last_insert_rowid()`,
  reset / rebind, re-prepare after another connection's DDL, savepoints, explicit transactions and isolation, refusals.
- `test_sql_vm_oracle` (`make difftest`): random schemas and single-table statements on SQLite and IngotDB with the same
  bound values: rows, codes, messages, `changes()`, `last_insert_rowid()`, and both tables and index order after every
  write; every SELECT again with the planner off.
- `test_sql_trigger` (`make test`): trigger DDL checks and messages, `sqlite_schema` order, triggers surviving a reopen
  (schema record format 2, back to format 1 without them) and the record's corruption checks, `PRAGMA foreign_keys`, the
  CREATE TABLE refusals, a missing or mismatched parent, RAISE outside a trigger and with NULL, triggers turned off.
- `test_sql_cons_oracle` (`make difftest`): a schema shaped like Superconnector's (CHECKs with `json_valid` / `IN` /
  `BETWEEN`, `ON CONFLICT REPLACE` keys, CASCADE / SET NULL / SET DEFAULT / RESTRICT foreign keys, self references, an
  fts5 table synced by triggers, in random combinations) plus 20 random triggers (RAISE of every kind, `UPDATE OF`,
  `WHEN`, nested, `changes()` / `last_insert_rowid()` inside) and 150 random statements per round (every `OR`, UPSERT
  forms, `REPLACE INTO`, savepoints, `PRAGMA foreign_keys` flips, DDL between writes): codes, messages, `changes()`,
  `total_changes()`, `last_insert_rowid()`, every table and `sqlite_schema` after each statement. `make cons-redproof`
  holds a mutant for each rule (21); each fails it.
- `test_sql_schema` (`make test`): DROP through commit, recovery, seal, compaction and `idb_check --deep`; ADD COLUMN
  defaults in sealed and compacted rows; `user_version` across reopen and ROLLBACK (schema record format 3 only while it
  is not 0); re-prepare across handles; a write after reads not waiting for LOCK; ROLLBACK ending a running statement;
  DROP while a statement runs; the `synchronous` to sync mapping; an fts5 table dropped and made again; history's ADD
  COLUMNs at a second open; queue's claim and drain lock by four processes (each job claimed once, the lock never held by
  two).
- `test_sql_ddl_oracle` (`make difftest`): SQLite on a WAL file and IngotDB, two statement connections each plus one
  that reads the committed state: 213 scripted statements (every DROP / ADD COLUMN check and message, the stored texts,
  the defaults old rows read, `sqlite_schema`, table_info, every pragma and value form, BEGIN modes, BUSY, BUSY_SNAPSHOT,
  savepoints, re-prepare after DROP and ADD COLUMN), the stores' migrations (history's ten ADD COLUMNs at three opens,
  context's table_info migration, mail- and Superconnector-shaped `user_version` migrations from every old version, one
  failing its CHECK), the known differences, and 40 rounds of 150 random statements over both connections. Compared:
  rows, codes, messages, `changes()`, `last_insert_rowid()`, autocommit and the transaction state (none / read / write)
  after every statement, and every committed table, `sqlite_schema` and `user_version` after each. `make ddl-redproof`
  holds 36 mutants; each fails it or `test_sql_schema`.
- `test_sql_view_oracle` (`make difftest`): scripted view cases (every CREATE / DROP and error above, reads, column names,
  nesting, writes / indexes / triggers / ALTER, transactions, other connections, held statements, reopen; compared
  strictly until a second connection is used), the refusals with their messages, and 40 rounds of random views (filters,
  UNION ALL, joins, GROUP BY, DISTINCT, column lists, a view over a view, correlated subqueries, LIMIT) read 100 ways
  per round with writes and views made again between: rows, messages, column names, `changes()`; every SELECT again
  planner-off. `make view-redproof` holds 27 mutants; each fails it or `test_cli_schema`.
- `test_sql_query_oracle` (`make difftest`): three random tables, random multi-table queries (joins, subqueries, FROM
  subqueries, CTEs, GROUP BY / HAVING, UNION, INSERT ... SELECT, UPDATE / DELETE with subqueries) on SQLite and IngotDB:
  rows, codes, messages, `changes()`, table states; every SELECT again with the planner off.
- The `ingotdb` / `ingotdb-planoff` difftest backends replay the store corpora (`docs/difftest.md`).
- `make redproof` holds a mutant for each rule above; each must fail its test.

## Public API (`include/idb_sql.h`, `include/idb_sqlite_compat.h`)

SQLite's C calls with the same signatures, meanings and result-code numbers, prefixed `idb_sql_`
(`src/sql/api.c`, `api_util.c`, over the statement layer `src/sql/stmt.h`). A store moves by including
`idb_sqlite_compat.h` instead of `<sqlite3.h>`: it maps the `sqlite3_*` names and `SQLITE_*` constants, and the
public types use SQLite's struct tags (`struct sqlite3`, `struct sqlite3_stmt`), so a store header's own
`typedef struct sqlite3 sqlite3;` names the same type in either include order.

Calls: `open`, `open_v2` (READONLY, READWRITE, CREATE, NOMUTEX / FULLMUTEX, EXRESCODE), `close`, `prepare_v2`, `step`,
`reset`, `clear_bindings`, `finalize`, `bind_text|blob|int|int64|double|null`, `bind_parameter_count|index`,
`column_count|name|type|text|blob|bytes|int|int64|double`, `changes[64]`, `total_changes[64]`, `last_insert_rowid`,
`exec` (with its row callback), `errmsg`, `errcode`, `extended_errcode`, `errstr`, `extended_result_codes`,
`busy_timeout`, `db_filename`, `get_autocommit`, `trace_v2`, `sql`, `stmt_readonly`, `db_handle`, `complete`,
`malloc[64]`, `realloc`, `free`, `mprintf`, `vmprintf`, `libversion[_number]`, `compileoption_used`, `threadsafe`,
and IngotDB's `explain` (the plan and the program). The backup API is not mapped: `idb_snapshot_copy` replaces it.

### SQLite rules kept

- **Error state**: each call changes the connection's code and message exactly when SQLite's does: prepare, bind (OK
  or its error), step (ROW 100 "another row available", DONE 101, or the error), reset / finalize of a statement that
  ran (the run's result), a column read with no row (RANGE), close while statements are live (BUSY), exec.
- **Codes** are primary unless extended result codes are on (then `step`, `reset`, `exec` return 2067 and so on).
- **Run state**: a bind is MISUSE once stepped until reset (also after DONE); a step after DONE or an error starts
  over (auto-reset); reset and finalize return the run's error.
- **Bindings**: text and blobs are copied; a destructor (not STATIC / TRANSIENT) runs when SQLite's would: when the
  value is replaced, cleared or finalized, or at once when the bind fails. `bind_blob` with a negative length is
  MISUSE (no destructor call, as SQLite's API_ARMOR build).
- **Columns**: conversions as `sqlite3_value_*`; a text pointer lives until the next step / reset / finalize; a
  zero-length BLOB's pointer is NULL; `column_text` on a BLOB makes `column_type` say TEXT for that row.
- **trace_v2**: STMT at a run's first step (X = the statement's text), ROW before each row, PROFILE (X = nanoseconds)
  when a step ends the run or a reset / finalize cuts it short, CLOSE at close.
- **mprintf** is SQLite's printf (the engine behind SQL `printf()`, reading C arguments): `%q %Q %w %z %c` (a code
  point as UTF-8), `%n`, `%p`, `l`/`ll`, the `! , #` flags.
- **complete** is 3.54.0's: a trailing unterminated comment, quote or bracket makes text incomplete.

### Different by design

- **Paths**: `x.db` opens the store directory `x.idb` beside it; a name ending `.idb` is used as is; any other name gets
  `.idb`. `db_filename` returns the absolute name given. `:memory:`, `""` and `file:` URIs are CANTOPEN
  ("unsupported: ..."), a VFS name is ERROR "no such vfs".
- **Locks**: each connection is its own store handle and takes the store's LOCK for a write transaction (two
  connections in one process behave like two processes). The busy timeout is the LOCK wait (default none: BUSY at once).
- **Threads**: every connection not opened NOMUTEX has a recursive mutex every call takes (SQLite's serialized mode).
- `libversion` is IngotDB's (`0.1.0`); `compileoption_used` knows `THREADSAFE=1` and `OMIT_LOAD_EXTENSION`.

### Tests

- `make compattest` (in `make difftest`): `tests/compat/compat_calls.c` uses `sqlite3.h` names and is built twice,
  against the 3.54.0 oracle and against the compat header; the two transcripts (every call's result, the error state
  after it, rows, every accessor on every storage class, BUSY between two connections, READONLY, threads on one
  FULLMUTEX connection, trace events, mprintf, complete, errstr) must be identical.
- `test_sql_api` (`make test`): what the oracle cannot be compared on: paths, refused names, busy_timeout waiting for
  the LOCK and giving up, NOMUTEX, explain, PROFILE times.
- `make compat-redproof`: 15 mutants of the API rules; each must fail one of the two.
- `make compile-store STORE=<checkout> STORE_REV=<rev> STORE_FILES="..."`: a store's own SQLite sources (from git, never
  copied here) compile unchanged against the compat header (`tests/compat/shim/sqlite3.h`), reference no `sqlite3_*`
  symbol, and every `idb_sql_*` call they make is in `libingotdb`.
