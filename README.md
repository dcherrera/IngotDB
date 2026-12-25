# IngotDB

An embedded database in C whose sealed segments are IngotTS shards: typed rows, indexes and transactions, crash-safe, many readers
and one writer per store. Work in progress: the API is declared (`include/ingotdb.h`) and every call returns `IDB_ENOTIMPL` until
its part lands; the I/O layer (`src/idb_io.h`) is built and tested.

## Build

```sh
git clone --recurse-submodules https://github.com/dcherrera/IngotDB.git   # or: git submodule update --init
make test                        # library + test suite, products in build/<config>/
make CC=gcc-15 test              # any C11 compiler; CI checks clang and gcc 15
make MARCH=x86-64-v2 test        # the baseline target: SSE4.2/POPCNT, no AVX
make SAN=1 test                  # AddressSanitizer + UndefinedBehaviorSanitizer
```

Needs a C11 compiler, make, and a POSIX system (Linux or macOS). The only dependency is IngotTS, from
[Foundry](https://github.com/dcherrera/Foundry) (`ingot/ingotts/`), pinned as the submodule `third_party/ingotts`. Warnings are
errors.

On macOS with Homebrew gcc, pass the SDK: `SDKROOT=$(xcrun --show-sdk-path) make CC=gcc-15 test`.

## Layout

| Path | What |
|---|---|
| `include/ingotdb.h` | public C API and error codes |
| `src/` | the library (`idb_io.*`: every file, directory, lock and map call goes through this vtable) |
| `src/fts/` | text index: tokenizers (`unicode61`, generated tables) |
| `tools/` | table generators (`gen_unicode61.c`) and data fetch scripts |
| `tests/` | test suites (`make test`) |
| `docs/format.md` | on-disk format |
| `docs/fts.md` | full-text index and tokenizers |
| `third_party/ingotts` | IngotTS (submodule) |

## Contributing

Every commit carries a DCO sign-off (`git commit -s`) matching its author, and every author signs the CLA (`CLA.md`, roster in
`.cla/signatures.md`). New C files start with the SPDX line and a header block (`@file`, `@brief`, `@status`, `@issues`, `@todo`).
CI runs `scripts/check-dco.sh`, `check-cla.sh` and `check-headers.sh`; run them before opening a pull request.

Licence: AGPL-3.0-or-later (LICENSE, NOTICE).
