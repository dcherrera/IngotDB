# Full-text index

IngotDB's text index replaces SQLite's FTS5. Built and equal to SQLite 3.54.0's FTS5:

- the tokenizer;
- the index core (`src/fts/`): table options, index tables, row writes, the MATCH language, matching, bm25;
- fts5 tables in SQL (`src/sql/*fts*`).

Phase 40 builds the remaining options and functions.

## In SQL

`CREATE VIRTUAL TABLE f USING fts5(...)` makes a SQL table `f` with no rows. Its stored text is the statement, so
`sqlite_schema` lists it as SQLite does. The index tables are not listed, and FTS5's own shadow tables (`f_data`,
`f_idx`, ...) do not exist. The columns are the declared ones, then two hidden ones: `f` itself and `rank`.

| Form | Behaviour |
|---|---|
| `INSERT INTO f(rowid, c...) VALUES (...)`, multi-row, `OR REPLACE` | rowid NULL: the next free one (from `f%doc`, or from the content records); a non-NULL rowid must be an integer (`datatype mismatch`); a taken rowid without content=: `constraint failed` |
| `INSERT INTO f(f, ...) VALUES ('delete', rowid, c...)` | external content only; the rowid must be an INTEGER |
| `'delete-all'` / `'rebuild'` / `'integrity-check'` (`rank` = its argument) | FTS5's messages; integrity-check compares content and index (internal content, or an argument other than 0) |
| `optimize`, `merge` and the other tuning commands | `unsupported` (Phase 40); an unknown command is `SQL logic error`, as in FTS5 |
| `f MATCH q`, `col MATCH q`, `f = q` | WHERE and inner ON terms; several are ANDed in SQLite's order (last term first) |
| `rowid = / < / <= / > / >=` | FTS5's limits (a non-integer limit is ignored); `rowid =` alone is a lookup |
| `ORDER BY rowid [DESC]` | FTS5 iterates in that order |
| `bm25(f [, w...])`, `rank` | bm25 of the current row (`rank` is NULL without MATCH); NaN is NULL |
| MATCH anywhere else (`NOT`, `OR`, a constant) | `unable to use function MATCH in the requested context` (SQLite answers MATCH under OR with its multi-index OR: Phase 40) |
| `UPDATE` / `DELETE` of an fts5 table, `rank MATCH`, `INSERT ... SELECT` | `unsupported` (Phase 40; the stores do not use them) |

The planner treats an fts5 table as SQLite treats a virtual table. FTS5's rules decide which terms it takes, and its
costs decide the join order: MATCH goes before a table scan or a range-only index, and after an index equality.
`CREATE VIRTUAL TABLE` leaves `changes()` at 1 and `last_insert_rowid()` at 10, the traces of FTS5's own shadow writes.
A command counts as one change and sets `last_insert_rowid()` to 0, as SQLite's OP_VUpdate does.

The content: external content is read by `content_rowid`, which must be the content table's rowid or INTEGER PRIMARY
KEY. A missing table or column is SQLite's error at first use. A missing row is
`fts5: missing row N from content table 'main'.'t'`.

## Index core

API: `src/fts/fts.h`.

| Part | File | What |
|---|---|---|
| Options | `fts_config.c` | `fts5(...)` arguments, parsed as FTS5 parses them: same quotes, option-name prefixes, order and messages. Phase 40 options parse, then are refused as `unsupported: ...`. |
| Index | `fts_index.c` | the tables below, inserts, `'delete'`, `'delete-all'`, internal content records |
| Query language | `fts_parse.c` | FTS5's query tokenizer, its LALR(1) grammar (Lemon's tables for 3.54.0, verified identical), the tree-building steps |
| Matching | `fts_expr.c` | FTS5's node iterators, step for step |
| bm25 | `fts_bm25.c` | `fts5_aux.c`'s bm25, same operations in the same order |

### Tables

For an fts table `f` with `c` columns:

| Table | Key | Value |
|---|---|---|
| `f%post` | term BLOB, rowid INT | positions: per column with any, varint column, varint count, varint offset deltas |
| `f%doc` | rowid INT | `n0..n(c-1)`: tokens per column (FTS5's docsize) |
| `f%stat` | id INT = 0 | rows, `t0..t(c-1)`: row count and tokens per column (FTS5's averages record) |
| `f%content` | rowid INT | the column values, one typed record (only without `content=`) |

Ordinary v1 rows: logged, sealed, compacted and crash-tested like the rest. Every change happens in the caller's write
transaction.

### Behaviour kept from FTS5

- **Writes.** An insert replaces each of its terms' postings for that rowid. A `'delete'` removes the postings of the terms
  the given values tokenize to, so values that differ from what was indexed leave stale postings. A total below zero, or
  a row count below one, is `IDB_ECORRUPT` (SQLITE_CORRUPT_VTAB) and changes nothing.
- **Queries.** Every FTS5 form: barewords, `"phrases"`, `+`, `*`, `^`, implicit AND, `AND` / `OR` / `NOT`, parentheses,
  `NEAR(... , N)`, `col:`, `{a b}:`, `-col:`, `-{a b}:`. Errors carry FTS5's messages, in FTS5's order. `MATCH '*...'` is
  `unknown special query: ...` (`*reads` / `*id`: `unsupported`).
- **Matching** follows FTS5's iterators, because they decide which phrase instances bm25 counts. The NEAR scan keeps the
  positions FTS5's greedy scan keeps. A column filter with no columns (`-c0:` on a one-column table) makes the term's
  iterator end at once, as in 3.54.0.
- **Two MATCH constraints.** SQLite hands FTS5 the last one first. The SQL side must do the same: parse the later term,
  then AND the earlier one in with `idb_fts_expr_and`, which puts its phrases first.
- **bm25:** N, avgdl and per-phrase IDF (rows the phrase alone matches, clamped to 1e-6) per query; per row, the weighted
  instance counts and the row's tokens. If N is 0 or a matched row has no sizes, the result is `IDB_ECORRUPT`. A NaN
  score (avgdl 0) is NULL at the SQL level, as in SQLite.

### Tests

- `make fts-query-oracle` (`tests/oracle/test_fts_index_oracle.c`) compares against SQLite 3.54.0 FTS5 on random rows and
  random queries (`FTS_SEED`, `FTS_ROUNDS`).
  - **Rows:** 1 to 3 columns and three tokenizer option sets. Inserts use new and repeated rowids. Deletes use the indexed
    values, stale values, or values that push a total below zero (both sides must fail).
  - **Index:** every posting is compared via `fts5vocab` `instance`, plus the totals and every row size.
  - **Queries:** valid and malformed, a column on the MATCH's left, two MATCH terms, rowid bounds, ascending and
    descending. Compared: the error message, or the rows and bm25 with random column weights. Equal means within 4 ulps;
    bit-equal results are counted separately.
- `make fts-query-redproof` (`tests/oracle/fts_index_redproof.sh`): 25 single-line breaks across options, writes, grammar,
  matching and bm25. Each must fail the oracle.
- `make fts-sql-oracle` (`tests/oracle/test_fts_sql_oracle.c`) runs the same statements on SQLite and IngotDB.
  - **Shapes:** external content written the way the stores' triggers write it (stale updates included), and internal
    content.
  - **Statements:** odd rowids, the commands, and every query form above, including the stores' query shapes (MATCH
    joined to the content table, a status filter, ORDER BY bm25 LIMIT, a third table).
  - **Compared:** result codes, messages, rows, values (REALs within 4 ulps, bit-equal counted), `changes()` and
    `last_insert_rowid()`.
- `make fts-sql-redproof` (`tests/oracle/fts_sql_redproof.sh`): 15 breaks of the SQL side; each must fail it.
- `make fuzz-fts` / `make fuzz-fts-driver` (`tests/fuzz/fuzz_fts_query.c`): random queries over a small index with
  bm25. Checks: ordered rows, bm25 at most 0 or NaN, the same rows twice, under ASan and UBSan.
- `make difftest`: fts5 tables stay in the `ingotdb` backend's SQLite shadow. The engine cannot run the triggers that
  keep them in sync until Phase 16.

## Tokenizers

Interface: `src/fts/fts_tok.h`, shaped like FTS5's `fts5_tokenizer_v2`. A tokenizer is created from the option words
after its name in an FTS5 `tokenize=` string (`unicode61 remove_diacritics 2` gives `{"remove_diacritics", "2"}`) and
called on UTF-8 text. For each token it calls back with the folded token bytes and their byte range `[start, end)` in the
input. The callback returns `IDB_OK` to go on, `IDB_TOK_DONE` to stop early, or an error code, which is passed back.

| Tokenizer | State |
|---|---|
| `unicode61` | built: every option, byte-for-byte SQLite 3.54.0 |
| `ascii`, `porter`, `trigram` | not built (no store uses them) |

### unicode61

Same output as SQLite 3.54.0's FTS5 `unicode61`, with the same tables, built from the same Unicode data (6.1.0).

- **Token characters:** a codepoint is a token character when its Unicode category is in `categories` (default
  `L* N* Co`), or it is listed in `tokenchars`, and it is not listed in `separators`. Once a token has started, combining
  marks U+0300..U+0331 that have a diacritic mapping (`isdiacritic`) also continue it.
- **Category 0:** codepoints with no table entry are category 0, and any non-empty `categories` list includes category 0.
  These are unassigned codepoints, codepoints inside a UnicodeData First/Last range (CJK ideographs, Hangul syllables,
  private-use planes) and everything at U+100000 and above. So `中文` is one token, as in SQLite.
- **Folding:** ASCII `A-Z` become lower case. Other codepoints below U+10000 fold with the CaseFolding.txt C and S
  mappings, and Deseret (U+10400..U+10427) folds too.
- **remove_diacritics:**
  - `1` (default): drops marks and maps a letter with one mark to its ASCII letter.
  - `2`: also maps letters with two marks (`ǖ` → `u`).
  - `0`: keeps everything.
- **Malformed UTF-8** is read the way the amalgamation reads it:
  - a lead byte takes every continuation byte after it;
  - overlong forms below U+0080 and surrogates become U+FFFD (a separator);
  - a stray continuation byte stands for the codepoint of its own value;
  - U+FFFE/U+FFFF are kept (category 0, so token characters).
- **Options:** names are ASCII case-insensitive. An odd word count, an unknown name, a `remove_diacritics` value other
  than `0`/`1`/`2`, or a category name SQLite refuses gives `IDB_EARG`. A `tokenchars`/`separators` entry outside ASCII
  counts only when it changes the codepoint's class and is not a combining mark. An empty `categories` string makes every
  codepoint a separator.

### Tables

`src/fts/tok_unicode61_tables.c` is generated by `tools/gen_unicode61.c`, a C port of SQLite's
`ext/fts3/unicode/mkunicode.tcl -fts5`. It is built from Unicode 6.1.0 `UnicodeData.txt` and `CaseFolding.txt`, which are
byte-identical to the copies in SQLite 3.54.0's source tree. The generated arrays are identical to SQLite's
`fts5_unicode2.c`.

```sh
make fts-tables          # fetch the Unicode files (sha256-pinned, into build/unicode/) and regenerate
make fts-tables-check    # regenerate into build/ and fail if the committed file differs
```

### Tests

- `make test` (`tests/test_fts_unicode61.c`):
  - golden cases (`tests/fts_unicode61_golden.h`);
  - a fingerprint of every codepoint's category, folds and mark flag;
  - buffer growth, early stop and error return.
- `make fts-oracle` (`tests/oracle/test_fts_unicode61_oracle.c`), against the SQLite 3.54.0 amalgamation with FTS5. The
  amalgamation is fetched into `build/oracle/`.
  - **Table functions:** category, fold (0/1/2) and isdiacritic for every codepoint. It also checks that SQLite's
    fingerprint and the golden cases agree with what `make test` uses.
  - **Every codepoint through FTS5 + `fts5vocab` `instance`:** 0..U+10FFFF without the surrogates, as `a<cp>b` and as
    `<cp>`. This runs for the option sets the stores use: the default, and `remove_diacritics 2`.
  - **Every codepoint through FTS5's tokenizer API (offsets compared):** `remove_diacritics 0`, `categories L* N* Co Mn`,
    `categories P* S* Zs`, and a `tokenchars`/`separators` set.
  - **Random text and random options:** 600,000 random texts mixing ASCII, codepoints from many blocks and malformed
    UTF-8, plus 20,000 random option sets (accepting or refusing must agree). Both use a fixed seed.
