# IngotDB SQL

Status: the front end (tokenizer, parser, printer) is built. Nothing executes yet: every statement is refused at prepare
with `unsupported: <what>` until the phase that builds it lands (see "Features" below).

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
- `make fuzz-sql` (libFuzzer, ASan + UBSan + LSan) and `make fuzz-sql-driver` (the same target without libFuzzer, for
  gcc boxes): no crash, no leak, no UB, round trip holds.
- `make sql-redproof` breaks the code twelve ways and requires the matching test to fail.
