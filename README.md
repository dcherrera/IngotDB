# IngotDB

An embedded database in C whose sealed segments are IngotTS shards: typed rows, indexes and transactions, crash-safe, many readers
and one writer at a time per store, across processes. Work in progress: tables, typed rows, transactions, the write-ahead logs,
the manifest, multi-process locking, sealed segments with a decoded-block cache, scans, secondary indexes, blob extents,
compaction with table dictionaries, `idb_check`, snapshots and the `ingotdb` tool are built (`include/ingotdb.h` says which
calls). Formats are in `docs/format.md`, locking, refresh and sealing in `docs/concurrency.md`, compaction in
`docs/compaction.md`, the tool in `docs/cli.md`, the crash suites in `docs/testing.md`.

## Build

```sh
git clone --recurse-submodules https://github.com/dcherrera/IngotDB.git   # or: git submodule update --init
make test                        # library + test suite, products in build/<config>/
make CC=gcc-15 test              # any C11 compiler; CI checks clang and gcc 15
make MARCH=x86-64-v2 test        # the baseline target: SSE4.2/POPCNT, no AVX
make SAN=1 test                  # AddressSanitizer + UndefinedBehaviorSanitizer
make redproof                    # break the library one line at a time: every break must fail a test
make crash                       # 10,000 kill -9 iterations (long; docs/testing.md)
make bench                       # the spec's speed targets (gets, scans, commits, open, blob restore) on synthetic data
make cli-sqlite                  # the ingotdb tool with import-sqlite / verify-against-sqlite (links the fetched SQLite)
```

Needs a C11 compiler, make, and a POSIX system (Linux or macOS). The only dependency is IngotTS, from
[Ingot](https://github.com/dcherrera/Ingot) (`ingot/ingotts/`), pinned as the submodule `third_party/ingot`. Warnings are
errors.

On macOS with Homebrew gcc, pass the SDK: `SDKROOT=$(xcrun --show-sdk-path) make CC=gcc-15 test`.

## Layout

| Path | What |
|---|---|
| `include/ingotdb.h` | public C API and error codes |
| `src/` | the library: keys, rows, schema, log, memtable, transactions, locks, manifest, refresh, segments, block cache, views, scans, sealing, indexes, blob extents, dictionaries, compaction, cleanup, check, snapshots; `idb_io.*` is the vtable every file call goes through; `idb_ingotts.*` is the only file that calls IngotTS |
| `src/fts/` | text index: tokenizers (`unicode61`, generated tables) |
| `src/sql/` | SQL: tokenizer, parser, printer; values, affinity, expressions, core functions (`docs/sql.md`) |
| `tools/` | the `ingotdb` tool (`ingotdb*.c`), table generators (`gen_unicode61.c`) and data fetch scripts |
| `tests/` | test suites (`make test`) |
| `docs/format.md` | on-disk format |
| `docs/concurrency.md` | locks, refresh, views, logs, manifests, sealing and snapshots across processes |
| `docs/compaction.md` | levels, compaction, blob shard rewrites, dictionaries, leftovers |
| `docs/cli.md` | the `ingotdb` tool |
| `docs/fts.md` | full-text index and tokenizers |
| `docs/sql.md` | SQL: parser, errors, limits, types and affinity, expressions, tests |
| `third_party/ingot` | Ingot, for IngotTS (submodule) |

## Contributing

Every commit carries a DCO sign-off (`git commit -s`) matching its author, and every author signs the CLA (`CLA.md`, roster in
`.cla/signatures.md`). New C files start with the SPDX line and a header block (`@file`, `@brief`, `@status`, `@issues`, `@todo`).
CI runs `scripts/check-dco.sh`, `check-cla.sh` and `check-headers.sh`; run them before opening a pull request.

Licence: AGPL-3.0-or-later (LICENSE, NOTICE).
