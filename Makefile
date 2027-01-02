# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 David (Corey) Herrera
#
# IngotDB build. Products go to build/<config>/ (one directory per compiler and flag set, so
# builds never mix objects).
#
#   make                       library + tests
#   make test                  build and run the test suite
#   make CC=gcc-15 test        any C11 compiler (clang and gcc 15 are both checked in CI)
#   make MARCH=x86-64-v2 test  the target-board baseline: SSE4.2/POPCNT, no AVX
#   make SAN=1 test            AddressSanitizer + UndefinedBehaviorSanitizer
#   make crash                 the long crash suites + 30 min of fuzzing (a scheduled job)
#   make redproof              break the library one line at a time; each break must fail a test
#   make difftest              the SQL engine against SQLite: corpora, oracles, fuzz smoke, SQL kill
#   make difffuzz              DIFFFUZZ_SECONDS (30 min) of idb_sqlfuzz per schema (a scheduled job)
#   make RUN="qemu-x86_64 -cpu Nehalem" test   run each test under a launcher (CI: no-AVX CPU)
#   make clean                 remove build/
#
# Warnings are errors everywhere. IngotTS (third_party/ingot = dcherrera/Ingot, a pinned submodule)
# builds with its own upstream warning set; IngotDB's sources add -Wconversion on top.

CC ?= cc
MARCH ?=
SAN ?= 0
RUN ?=

ITS_ROOT := third_party/ingot
ITS_DIR := $(ITS_ROOT)/ingot/ingotts

CONFIG := $(notdir $(firstword $(CC)))$(if $(MARCH),-$(MARCH))$(if $(filter 1,$(SAN)),-san)
B := build/$(CONFIG)

OPT := -O2 -g
ifeq ($(SAN),1)
OPT := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
endif
ARCH := $(if $(MARCH),-march=$(MARCH))

BASE_CFLAGS := -std=c11 $(OPT) $(ARCH) -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -MMD -MP
ITS_WARN := -Wall -Wextra -Werror -pedantic -Wshadow -Wstrict-prototypes -Wformat=2
IDB_WARN := $(ITS_WARN) -Wconversion -Wmissing-prototypes -Wvla
CPPFLAGS_ALL := -Iinclude -Isrc -I$(ITS_ROOT)
LDFLAGS += $(filter -fsanitize=%,$(OPT))
LDLIBS := -lm -lpthread

# IngotTS v2: container, encoder, decoder and the default its_io backend (the same file set
# Ingot's ingot/Makefile builds).
ITS_SRC := its_zstd_frame.c its_zstd_entropy.c its_zstd_literals.c its_zstd_seq.c its_xxh64.c \
           its_sha256.c its_container_format.c its_dict.c its_enc.c its_block.c \
           its_shard_read.c its_shard_write.c its_io.c \
           its_enc_fse.c its_enc_huf.c its_enc_literals.c its_enc_seq.c its_enc_block.c \
           its_enc_fast.c its_enc_dict.c its_enc_sais.c its_enc_price.c its_enc_high.c
ITS_OBJ := $(addprefix $(B)/its/,$(ITS_SRC:.c=.o))

IDB_SRC := src/idb_error.c src/idb_io.c src/idb_buf.c src/idb_hash.c \
           src/idb_arena.c src/idb_key.c src/idb_row.c src/idb_schema.c src/idb_log.c \
           src/idb_mem.c src/idb_db.c src/idb_txn.c src/idb_lock.c src/idb_manifest.c \
           src/idb_refresh.c src/idb_ingotts.c src/idb_cache.c src/idb_seg_write.c \
           src/idb_seg_read.c src/idb_view.c src/idb_read.c src/idb_iter.c src/idb_seal.c \
           src/idb_index.c src/idb_undo.c src/idb_dict.c src/idb_blob.c src/idb_extent.c \
           src/idb_compact.c src/idb_cleanup.c src/idb_check.c src/idb_snapshot.c \
           src/fts/tok_unicode61.c src/fts/tok_unicode61_tables.c \
           src/fts/fts_config.c src/fts/fts_index.c src/fts/fts_parse.c src/fts/fts_expr.c \
           src/fts/fts_bm25.c

# SQL front end (spec v2 §23.1): tokenizer, parser, printer, dump.
SQL_SRC := src/sql/arena.c src/sql/tok.c src/sql/keyword.c src/sql/parse_core.c \
           src/sql/parse_expr.c src/sql/parse_select.c src/sql/parse_dml.c src/sql/parse_ddl.c \
           src/sql/parse_misc.c src/sql/ast_print.c src/sql/ast_print_stmt.c src/sql/ast_dump.c \
           src/sql/features.c
# Values, affinity, comparison, expressions and core functions (spec v2 §22, Phase 12a).
SQL_SRC += src/sql/num.c src/sql/fmt_real.c src/sql/value.c src/sql/affinity.c src/sql/compare.c \
           src/sql/value_ops.c src/sql/func.c src/sql/func_core.c src/sql/func_text.c \
           src/sql/func_agg.c src/sql/expr_bind.c src/sql/expr_bind_call.c src/sql/expr_eval.c \
           src/sql/expr_agg.c src/sql/keyenc.c src/sql/table.c
# Date/time and printf/format (spec v2 §21.4, Phase 12b).
SQL_SRC += src/sql/str.c src/sql/func_printf.c src/sql/func_date.c src/sql/func_date_mod.c \
           src/sql/func_date_fn.c
# JSON functions (spec v2 §21.4, Phase 13).
SQL_SRC += src/sql/json_blob.c src/sql/json_text.c src/sql/json_render.c src/sql/json_path.c \
           src/sql/json_cache.c src/sql/json_each.c src/sql/func_json.c
# Phase 14b: the VM, the code generator, statements (kept out of SQL_SRC: the fuzz targets
# build SQL_SRC alone, without storage)
VM_SRC := src/sql/vdbe.c src/sql/vdbe_cursor.c src/sql/vdbe_sort.c src/sql/vdbe_explain.c \
          src/sql/tabinfo.c src/sql/codegen.c src/sql/codegen_expr.c src/sql/codegen_select.c \
          src/sql/codegen_dml.c src/sql/plan.c src/sql/stmt.c \
          src/sql/codegen_where.c src/sql/codegen_from.c src/sql/codegen_subq.c src/sql/codegen_agg.c \
          src/sql/codegen_compound.c \
          src/sql/vtab_fts.c src/sql/codegen_fts.c src/sql/vdbe_fts.c
# Phase 16: constraints, conflicts, UPSERT, foreign keys, triggers
VM_SRC += src/sql/codegen_cons.c src/sql/codegen_upsert.c src/sql/codegen_fk.c src/sql/codegen_trig.c \
          src/sql/codegen_ddl.c src/sql/vdbe_frame.c src/sql/vdbe_fk.c src/sql/trigger.c
# Phase 17: schema changes, transactions, pragmas
VM_SRC += src/sql/table_ddl.c src/sql/codegen_alter.c src/sql/codegen_pragma.c src/sql/vdbe_schema.c \
          src/sql/stmt_txn.c
# Phase 15, views: the stored object and its expansion in FROM
VM_SRC += src/sql/view.c src/sql/codegen_view.c
# Phase 18: the public SQL API (include/idb_sql.h)
VM_SRC += src/sql/api.c src/sql/api_util.c
IDB_SRC += $(SQL_SRC) $(VM_SRC)
# What the SQL fuzz targets link: the SQL sources without the two that call into v1 storage.
FUZZ_SQL_SRC := $(filter-out src/sql/table.c src/sql/keyenc.c,$(SQL_SRC))
IDB_OBJ := $(addprefix $(B)/,$(IDB_SRC:.c=.o))

TESTS := test_idb_error test_idb_api test_idb_io test_idb_buf test_idb_key test_idb_row test_idb_log test_idb_mem test_idb_txn test_idb_recover test_idb_diff test_idb_threads test_fts_unicode61 test_fts_index \
         test_idb_lock test_idb_manifest test_idb_refresh test_idb_multiproc test_idb_kill test_idb_powerloss test_idb_corrupt \
         test_idb_cache test_idb_seg test_idb_seal test_idb_iter test_idb_index test_idb_undo \
         test_idb_blob test_idb_compact test_idb_its_io test_cli \
         test_sql_tok test_sql_parse test_sql_features test_sql_golden test_sql_expr test_sql_value \
         test_sql_keyenc test_sql_table \
         test_sql_date test_sql_vdbe test_sql_stmt test_sql_trigger test_sql_schema test_sql_api test_cli_sql
TEST_BINS := $(addprefix $(B)/tests/,$(TESTS))
# Test tools: built with the tests, not run by make test.
TOOLS := sql/sqlparse sql/sqlrun
TOOL_BINS := $(addprefix $(B)/tests/,$(TOOLS))
TEST_TMP := build/test-tmp

LIB_IDB := $(B)/libingotdb.a
LIB_ITS := $(B)/libingotts.a

.PHONY: all lib test bench crash redproof clean submodule-check fts-tables fts-tables-check fts-oracle fts-query-oracle fts-query-redproof fts-sql-oracle fts-sql-redproof \
        sql-oracle sql-golden sql-golden-ast sql-diff sql-catalogue sql-redproof fuzz-sql fuzz-sql-driver \
        expr-oracle expr-diff expr-golden expr-fuzz expr-real expr-date expr-printf expr-redproof \
        cons-redproof json-diff json-redproof fuzz-sql-json fuzz-sql-json-driver fuzz-fts fuzz-fts-driver \
        fuzz-idb fuzz-idb-driver
.SECONDARY: $(TEST_BINS:=.o) $(TOOL_BINS:=.o) $(B)/tests/bench_idb.o $(B)/tests/idb_io_record.o
.DEFAULT_GOAL := all

all: lib $(TEST_BINS) $(TOOL_BINS) $(B)/ingotdb
lib: $(LIB_IDB) $(LIB_ITS)

submodule-check:
	@test -f $(ITS_DIR)/ingotts.h || { \
	    echo "third_party/ingot is empty: run git submodule update --init" >&2; exit 1; }

$(B)/its/%.o: $(ITS_DIR)/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ITS_WARN) -I$(ITS_ROOT) -c -o $@ $<

$(B)/src/%.o: src/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -c -o $@ $<

$(B)/tests/%.o: tests/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(LIB_IDB): $(IDB_OBJ)
	@rm -f $@
	$(AR) rcs $@ $^

$(LIB_ITS): $(ITS_OBJ)
	@rm -f $@
	$(AR) rcs $@ $^

$(B)/tests/%: $(B)/tests/%.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $< $(LIB_IDB) $(LIB_ITS) $(LDLIBS)

# Each test runs from the repository root (scratch files under build/test-tmp/); a failure
# stops make with the failing test's name. Tests that spawn processes run under a process
# limit (tests/run_capped.sh, spec §14.1).
test: all
	@mkdir -p $(TEST_TMP)
	@set -e; for t in $(TEST_BINS); do case $$t in \
	    *multiproc|*kill) tests/run_capped.sh $(RUN) $$t ;; *) $(RUN) $$t ;; esac; done
	@echo "make test: $(words $(TESTS)) suites passed ($(CONFIG))"

# The spec §17 targets (tests/bench_idb.c): one run, not part of make test.
bench: $(B)/tests/bench_idb
	@mkdir -p $(TEST_TMP)
	$(RUN) $(B)/tests/bench_idb

# Suite 3 links the recording I/O backend (tests/idb_io_record.c).
$(B)/tests/test_idb_powerloss: $(B)/tests/test_idb_powerloss.o $(B)/tests/idb_io_record.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# The long crash run (spec §14.2, gates G-H and G-Q): 10,000 kill -9 iterations, 3,000 more with the
# SQL workload (test_sql_kill, needs the oracle), power cuts of a 60-transaction
# workload with every write failed once, every flip and cut with idb_check on each, and the
# store-parser fuzz drivers (CRASH_FUZZ_SECONDS each, 30 minutes in all). A scheduled job
# (tests/crash_job.sh), not make test.
CRASH_ITERATIONS ?= 10000
CRASH_SQL_ITERATIONS ?= 3000
SQL_KILL := $(B)/oracle/test_sql_kill
CRASH_FUZZ_SECONDS ?= 600
crash: $(B)/tests/test_idb_kill $(B)/tests/test_idb_powerloss $(B)/tests/test_idb_corrupt $(SQL_KILL)
	@mkdir -p $(TEST_TMP)
	tests/run_capped.sh $(RUN) $(B)/tests/test_idb_kill --iterations $(CRASH_ITERATIONS)
	tests/run_capped.sh $(RUN) $(SQL_KILL) --iterations $(CRASH_SQL_ITERATIONS)
	$(RUN) $(B)/tests/test_idb_powerloss --txns 60 --write-step 1
	$(RUN) $(B)/tests/test_idb_corrupt --check-every 1
	$(MAKE) fuzz-idb-driver FUZZ_SECONDS=$(CRASH_FUZZ_SECONDS)
	@echo "make crash: every crash suite passed ($(CONFIG))"

# Every mutant in tests/idb_redproof.sh must make its test fail (slow: one rebuild per mutant).
redproof:
	CC="$(CC)" tests/idb_redproof.sh

# SQL parser oracle (test-only): SQLite 3.54.0 fetched into build/oracle/ by
# tests/sql/fetch_oracle.sh, linked with the parser into one differential tool.
ORACLE_DIR := build/oracle/sqlite-amalgamation-3540000
ORACLE_BIN := $(B)/tests/sql/sql_oracle
SQL_CORPUS := $(sort $(wildcard tests/sql/corpus/*.sql))

$(ORACLE_DIR)/sqlite3.c:
	sh tests/sql/fetch_oracle.sh build >/dev/null

$(B)/oracle/sqlite3_parser.o: $(ORACLE_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(CC) -O1 -w -DSQLITE_THREADSAFE=0 -DSQLITE_ENABLE_FTS5 -DSQLITE_OMIT_LOAD_EXTENSION -c -o $@ $<

$(ORACLE_BIN): tests/sql/sql_oracle.c $(B)/oracle/sqlite3_parser.o $(LIB_IDB)
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ITS_WARN) $(CPPFLAGS_ALL) -I$(ORACLE_DIR) -o $@ $< $(B)/oracle/sqlite3_parser.o \
	    $(LIB_IDB) $(LDFLAGS) $(LDLIBS)

sql-oracle: $(ORACLE_BIN)

# Regenerate the golden verdicts from SQLite (review the diff before committing).
sql-golden: $(ORACLE_BIN)
	@set -e; for f in $(SQL_CORPUS); do \
	    $(ORACLE_BIN) golden tests/sql/fixture.sql $$f > tests/sql/golden/$$(basename $$f .sql).expect; \
	done; echo "sql-golden: $(words $(SQL_CORPUS)) files"

# Regenerate the golden trees from IngotDB's parser (review the diff: these are the AST contract).
sql-golden-ast: $(B)/tests/sql/sqlparse
	@set -e; for f in tests/sql/golden/*.expect; do \
	    $(B)/tests/sql/sqlparse ast $$f > $${f%.expect}.ast; \
	done; echo "sql-golden-ast: done"

# Prove the SQL tests can fail (tests/sql/redproof.sh breaks the code on purpose, then restores it).
sql-redproof:
	CFG=$(B) sh tests/sql/redproof.sh

sql-diff: $(ORACLE_BIN)
	$(ORACLE_BIN) diff tests/sql/fixture.sql $(SQL_CORPUS)

# Phase 11: every catalogued store template parses as SQLite parses it and round-trips.
#   make sql-catalogue SQL_CATALOGUE=path/to/sql_catalogue.tsv   (store SQL, kept outside this repo)
sql-catalogue: $(ORACLE_BIN)
	@test -n "$(SQL_CATALOGUE)" || { echo "make sql-catalogue SQL_CATALOGUE=path/to/sql_catalogue.tsv" >&2; exit 2; }
	$(ORACLE_BIN) catalogue tests/sql/fixture.sql $(SQL_CATALOGUE)

# Expression bench (Phase 12a): IngotDB's binder + evaluator against SQLite 3.54.0, value by
# value. test_sql_expr checks the committed golden results and stream digests without SQLite;
# expr_oracle regenerates them and runs the differential fuzz and the real <-> text test.
#   make expr-diff                       every case file against the oracle
#   make expr-golden                     regenerate tests/sql/expr/golden (review the diff;
#                                        unsupported.expect is IngotDB's own refusals)
#   make expr-fuzz EXPR_SEED=1 EXPR_N=100000
#   make expr-real EXPR_SEED=1 EXPR_N=10000000
#   make expr-date EXPR_SEED=1 EXPR_N=100000     date/time calls (Phase 12b); EXPR_TZ=--real-tz
#                                                uses the C library's localtime (bench TZ)
#   make expr-printf EXPR_SEED=1 EXPR_N=100000   printf() / format() calls
#   make expr-redproof                   every break in tests/sql/expr_redproof.sh fails the test
EXPR_BENCH_SRC := tests/sql/expr_run.c tests/sql/expr_gen.c tests/sql/expr_stream.c \
                  tests/sql/expr_gen_fmt.c tests/sql/json_gen.c tests/sql/json_stream.c \
                  tests/sql/expr_vm.c
EXPR_BENCH_OBJ := $(addprefix $(B)/,$(EXPR_BENCH_SRC:.c=.o))
EXPR_ORACLE := $(B)/tests/sql/expr_oracle
EXPR_CASES := $(sort $(wildcard tests/sql/expr/*.sql))
EXPR_CASE_FILES := $(filter-out tests/sql/expr/fixture.sql tests/sql/expr/json_fixture.sql \
                   tests/sql/expr/unsupported.sql,$(EXPR_CASES))
EXPR_SEED ?= 1
EXPR_N ?= 100000
JSON_SEED ?= 1
JSON_N ?= 200000
JSON_EACH_N ?= 50000

$(B)/tests/test_sql_vdbe: $(B)/tests/test_sql_vdbe.o $(EXPR_BENCH_OBJ) $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
$(B)/tests/test_sql_expr: $(B)/tests/test_sql_expr.o $(EXPR_BENCH_OBJ) $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/tests/test_sql_date: $(B)/tests/test_sql_date.o $(EXPR_BENCH_OBJ) $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(EXPR_ORACLE): tests/sql/expr_oracle.c $(EXPR_BENCH_OBJ) $(B)/oracle/sqlite3_parser.o $(LIB_IDB) $(LIB_ITS)
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ITS_WARN) $(CPPFLAGS_ALL) -Itests -I$(ORACLE_DIR) -o $@ $< \
	    $(EXPR_BENCH_OBJ) $(B)/oracle/sqlite3_parser.o $(LIB_IDB) $(LIB_ITS) $(LDFLAGS) $(LDLIBS)

expr-oracle: $(EXPR_ORACLE)

expr-diff: $(EXPR_ORACLE)
	$(EXPR_ORACLE) cases tests/sql/expr/fixture.sql $(EXPR_CASE_FILES)

expr-golden: $(EXPR_ORACLE)
	@set -e; mkdir -p tests/sql/expr/golden; for f in $(EXPR_CASE_FILES); do \
	    $(EXPR_ORACLE) golden tests/sql/expr/fixture.sql $$f > tests/sql/expr/golden/$$(basename $$f .sql).expect; \
	done; $(EXPR_ORACLE) self tests/sql/expr/fixture.sql tests/sql/expr/unsupported.sql \
	    > tests/sql/expr/golden/unsupported.expect; \
	echo "expr-golden: $(words $(EXPR_CASE_FILES)) files from SQLite, unsupported.expect from IngotDB"

# Prove test_sql_expr can fail: every break in tests/sql/expr_redproof.sh must fail it.
expr-redproof:
	CFG=$(B) sh tests/sql/expr_redproof.sh

expr-fuzz: $(EXPR_ORACLE)
	$(EXPR_ORACLE) fuzz $(EXPR_SEED) $(EXPR_N)

expr-real: $(EXPR_ORACLE)
	$(EXPR_ORACLE) real $(EXPR_SEED) $(EXPR_N)

EXPR_TZ ?=
expr-date: $(EXPR_ORACLE)
	$(EXPR_ORACLE) $(EXPR_TZ) date $(EXPR_SEED) $(EXPR_N)

expr-printf: $(EXPR_ORACLE)
	$(EXPR_ORACLE) printf $(EXPR_SEED) $(EXPR_N)

# JSON (Phase 13): random JSON calls and json_each / json_tree scans against the oracle.
#   make json-diff JSON_SEED=1 JSON_N=200000       make json-redproof
json-diff: $(EXPR_ORACLE)
	$(EXPR_ORACLE) json $(JSON_SEED) $(JSON_N)
	$(EXPR_ORACLE) each $(JSON_SEED) $(JSON_EACH_N)

json-redproof:
	CFG=$(B) sh tests/sql/json_redproof.sh

# libFuzzer target for the SQL parser (ASan + UBSan). Needs a clang with libFuzzer (Linux clang;
# on macOS the Homebrew llvm clang). make fuzz-sql FUZZ_SECONDS=1800 runs it for 30 minutes.
FUZZ_CC ?= $(firstword $(wildcard /opt/homebrew/opt/llvm/bin/clang) clang)
FUZZ_SECONDS ?= 60
FUZZ_DIR := build/fuzz
FUZZ_FLAGS := -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
              -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Iinclude -Isrc
FUZZ_SDK := $(shell xcrun --show-sdk-path 2>/dev/null)
FUZZ_FLAGS += $(if $(FUZZ_SDK),-isysroot $(FUZZ_SDK))
# Homebrew clang's objects need Homebrew's linker on macOS (Apple ld rejects them)
FUZZ_LLD := $(firstword $(wildcard $(dir $(FUZZ_CC))ld64.lld /opt/homebrew/opt/lld/bin/ld64.lld))
FUZZ_FLAGS += $(if $(FUZZ_LLD),--ld-path=$(FUZZ_LLD))

$(FUZZ_DIR)/fuzz_sql_parse: tests/fuzz/fuzz_sql_parse.c $(FUZZ_SQL_SRC) $(wildcard src/sql/*.h src/sql/*.def)
	@mkdir -p $(dir $@)/tmp
	TMPDIR=$(abspath $(dir $@)tmp) $(FUZZ_CC) $(FUZZ_FLAGS) -o $@ tests/fuzz/fuzz_sql_parse.c $(FUZZ_SQL_SRC)

# Seeds: one file per corpus statement.
$(FUZZ_DIR)/seeds/.done: $(SQL_CORPUS)
	@rm -rf $(dir $@) && mkdir -p $(dir $@)
	@cat $(SQL_CORPUS) | grep -v '^--' | grep -v '^$$' | split -l 1 - $(dir $@)s
	@touch $@

fuzz-sql: $(FUZZ_DIR)/fuzz_sql_parse $(FUZZ_DIR)/seeds/.done
	@mkdir -p $(FUZZ_DIR)/corpus
	ASAN_OPTIONS=detect_leaks=1:allocator_may_return_null=1 \
	LSAN_OPTIONS=suppressions=$(abspath tests/fuzz/lsan.supp) $(FUZZ_DIR)/fuzz_sql_parse \
	    -max_total_time=$(FUZZ_SECONDS) -dict=tests/fuzz/sql.dict -max_len=4096 \
	    -print_final_stats=1 $(FUZZ_DIR)/corpus $(FUZZ_DIR)/seeds

# The same target without libFuzzer (gcc boxes): fuzz_driver.c mutates the seeds, ASan + UBSan
# (LeakSanitizer is on by default with Linux ASan; Apple's ASan has none).
DRIVER_BIN := $(FUZZ_DIR)/fuzz_sql_driver-$(CONFIG)
FUZZ_SEED ?= 1

$(DRIVER_BIN): tests/fuzz/fuzz_sql_parse.c tests/fuzz/fuzz_driver.c $(FUZZ_SQL_SRC) $(wildcard src/sql/*.h src/sql/*.def)
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Iinclude -Isrc -o $@ tests/fuzz/fuzz_driver.c \
	    tests/fuzz/fuzz_sql_parse.c $(FUZZ_SQL_SRC)

fuzz-sql-driver: $(DRIVER_BIN) $(FUZZ_DIR)/seeds/.done
	$(DRIVER_BIN) $(FUZZ_SEED) $(FUZZ_SECONDS) tests/fuzz/sql.dict \
	    $(FUZZ_DIR)/seeds/s*

# libFuzzer target for the JSON functions (Phase 13): every JSON function and json_each /
# json_tree on random documents, paths and values, ASan + UBSan, with the invariants in the
# target. make fuzz-sql-json FUZZ_SECONDS=1800; fuzz-sql-json-driver is the same without
# libFuzzer (gcc boxes). Seeds: the string literals of tests/sql/expr/json.sql.
$(FUZZ_DIR)/fuzz_sql_json: tests/fuzz/fuzz_sql_json.c $(FUZZ_SQL_SRC) $(wildcard src/sql/*.h src/sql/*.def)
	@mkdir -p $(dir $@)/tmp
	TMPDIR=$(abspath $(dir $@)tmp) $(FUZZ_CC) $(FUZZ_FLAGS) -o $@ tests/fuzz/fuzz_sql_json.c $(FUZZ_SQL_SRC)

$(FUZZ_DIR)/json_seeds/.done: tests/sql/expr/json.sql
	@rm -rf $(dir $@) && mkdir -p $(dir $@)
	@grep -o "'[^']*'" tests/sql/expr/json.sql | sed "s/^'//; s/'$$//" | split -l 1 - $(dir $@)s
	@touch $@

fuzz-sql-json: $(FUZZ_DIR)/fuzz_sql_json $(FUZZ_DIR)/json_seeds/.done
	@mkdir -p $(FUZZ_DIR)/json_corpus
	ASAN_OPTIONS=detect_leaks=1:allocator_may_return_null=1 \
	LSAN_OPTIONS=suppressions=$(abspath tests/fuzz/lsan.supp) $(FUZZ_DIR)/fuzz_sql_json \
	    -max_total_time=$(FUZZ_SECONDS) -dict=tests/fuzz/json.dict -max_len=4096 \
	    -print_final_stats=1 $(FUZZ_DIR)/json_corpus $(FUZZ_DIR)/json_seeds

JSON_DRIVER_BIN := $(FUZZ_DIR)/fuzz_sql_json_driver-$(CONFIG)

$(JSON_DRIVER_BIN): tests/fuzz/fuzz_sql_json.c tests/fuzz/fuzz_driver.c $(FUZZ_SQL_SRC) $(wildcard src/sql/*.h src/sql/*.def)
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Iinclude -Isrc -o $@ tests/fuzz/fuzz_driver.c \
	    tests/fuzz/fuzz_sql_json.c $(FUZZ_SQL_SRC)

fuzz-sql-json-driver: $(JSON_DRIVER_BIN) $(FUZZ_DIR)/json_seeds/.done
	$(JSON_DRIVER_BIN) $(FUZZ_SEED) $(FUZZ_SECONDS) tests/fuzz/json.dict $(FUZZ_DIR)/json_seeds/s*

# libFuzzer target for the MATCH language (Phase 19b): random queries parsed and run over a
# small text index with bm25 (tests/fuzz/fuzz_fts_query.c), ASan + UBSan. It links the whole
# library (the index lives in a store). make fuzz-fts FUZZ_SECONDS=1800; fuzz-fts-driver is the
# same without libFuzzer (gcc boxes). Seeds: tests/fuzz/fts_query.dict's entries.
FTS_FUZZ_SRC := $(IDB_SRC) $(addprefix $(ITS_DIR)/,$(ITS_SRC))

$(FUZZ_DIR)/fuzz_fts_query: tests/fuzz/fuzz_fts_query.c $(FTS_FUZZ_SRC) | submodule-check
	@mkdir -p $(dir $@)/tmp
	TMPDIR=$(abspath $(dir $@)tmp) $(FUZZ_CC) $(FUZZ_FLAGS) -I$(ITS_ROOT) -o $@ tests/fuzz/fuzz_fts_query.c \
	    $(FTS_FUZZ_SRC) -lm -lpthread

$(FUZZ_DIR)/fts_seeds/.done: tests/fuzz/fts_query.dict
	@rm -rf $(dir $@) && mkdir -p $(dir $@)
	@grep -v '^#' tests/fuzz/fts_query.dict | sed 's/^"//; s/"$$//; s/^/x/' | split -l 1 - $(dir $@)s
	@touch $@

fuzz-fts: $(FUZZ_DIR)/fuzz_fts_query $(FUZZ_DIR)/fts_seeds/.done
	@mkdir -p $(FUZZ_DIR)/fts_corpus $(FUZZ_DIR)/tmp
	TMPDIR=$(abspath $(FUZZ_DIR)/tmp) ASAN_OPTIONS=detect_leaks=1:allocator_may_return_null=1 \
	LSAN_OPTIONS=suppressions=$(abspath tests/fuzz/lsan.supp) $(FUZZ_DIR)/fuzz_fts_query \
	    -max_total_time=$(FUZZ_SECONDS) -dict=tests/fuzz/fts_query.dict -max_len=512 \
	    -print_final_stats=1 $(FUZZ_DIR)/fts_corpus $(FUZZ_DIR)/fts_seeds

FTS_DRIVER_BIN := $(FUZZ_DIR)/fuzz_fts_driver-$(CONFIG)
FUZZ_DRIVER_SAN ?= -fsanitize=address,undefined

$(FTS_DRIVER_BIN): tests/fuzz/fuzz_fts_query.c tests/fuzz/fuzz_driver.c $(FTS_FUZZ_SRC) | submodule-check
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -g -O1 $(FUZZ_DRIVER_SAN) -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Iinclude -Isrc -I$(ITS_ROOT) -o $@ tests/fuzz/fuzz_driver.c \
	    tests/fuzz/fuzz_fts_query.c $(FTS_FUZZ_SRC) -lm -lpthread

fuzz-fts-driver: $(FTS_DRIVER_BIN) $(FUZZ_DIR)/fts_seeds/.done
	@mkdir -p $(FUZZ_DIR)/tmp
	TMPDIR=$(abspath $(FUZZ_DIR)/tmp) $(FTS_DRIVER_BIN) $(FUZZ_SEED) $(FUZZ_SECONDS) tests/fuzz/fts_query.dict \
	    $(FUZZ_DIR)/fts_seeds/s*

# libFuzzer targets for the store's own parsers (spec §14.2 suite 4): the manifest, log frames,
# and a segment's directory and row blocks (tests/fuzz/fuzz_idb_*.c), each with the hashes in
# front of it put right, ASan + UBSan. Seeds: test_idb_corrupt's store (--seeds). make fuzz-idb
# FUZZ_SECONDS=1800 runs each for 30 minutes; fuzz-idb-driver is the same without libFuzzer.
IDB_FUZZ := manifest log seg
IDB_SEEDS := $(FUZZ_DIR)/idb_seeds

$(FUZZ_DIR)/fuzz_idb_%: tests/fuzz/fuzz_idb_%.c $(FTS_FUZZ_SRC) | submodule-check
	@mkdir -p $(dir $@)/tmp
	TMPDIR=$(abspath $(dir $@)tmp) $(FUZZ_CC) $(FUZZ_FLAGS) -I$(ITS_ROOT) -o $@ $< $(FTS_FUZZ_SRC) -lm -lpthread

$(FUZZ_DIR)/fuzz_idb_%_driver-$(CONFIG): tests/fuzz/fuzz_idb_%.c tests/fuzz/fuzz_driver.c $(FTS_FUZZ_SRC) | submodule-check
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -g -O1 $(FUZZ_DRIVER_SAN) -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Iinclude -Isrc -I$(ITS_ROOT) -o $@ tests/fuzz/fuzz_driver.c \
	    $< $(FTS_FUZZ_SRC) -lm -lpthread

$(IDB_SEEDS)/.done: $(B)/tests/test_idb_corrupt
	@rm -rf $(IDB_SEEDS) && mkdir -p $(TEST_TMP)
	$(B)/tests/test_idb_corrupt --seeds $(IDB_SEEDS) --file-max 0 >/dev/null
	@touch $@

fuzz-idb: $(addprefix $(FUZZ_DIR)/fuzz_idb_,$(IDB_FUZZ)) $(IDB_SEEDS)/.done
	@set -e; for t in $(IDB_FUZZ); do mkdir -p $(FUZZ_DIR)/idb_corpus_$$t $(FUZZ_DIR)/tmp; \
	    TMPDIR=$(abspath $(FUZZ_DIR)/tmp) ASAN_OPTIONS=detect_leaks=1:allocator_may_return_null=1 \
	    LSAN_OPTIONS=suppressions=$(abspath tests/fuzz/lsan.supp) $(FUZZ_DIR)/fuzz_idb_$$t \
	        -max_total_time=$(FUZZ_SECONDS) -max_len=4096 -print_final_stats=1 \
	        $(FUZZ_DIR)/idb_corpus_$$t $(IDB_SEEDS)/$$t; done

fuzz-idb-driver: $(foreach t,$(IDB_FUZZ),$(FUZZ_DIR)/fuzz_idb_$(t)_driver-$(CONFIG)) $(IDB_SEEDS)/.done
	@set -e; for t in $(IDB_FUZZ); do \
	    $(FUZZ_DIR)/fuzz_idb_$${t}_driver-$(CONFIG) $(FUZZ_SEED) $(FUZZ_SECONDS) /dev/null $(IDB_SEEDS)/$$t/*; \
	done

clean:
	rm -rf build

# unicode61 tables (src/fts/tok_unicode61_tables.c) from Unicode 6.1.0, the data SQLite 3.54.0's
# tables were made from (fetched into build/unicode/, sha256-pinned, never committed).
#   make fts-tables         regenerate the committed file
#   make fts-tables-check   regenerate into build/ and fail if it differs from the committed file
UNICODE_DIR := build/unicode/6.1.0
GEN_U61 := $(B)/tools/gen_unicode61

$(GEN_U61): tools/gen_unicode61.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) -o $@ $<

$(UNICODE_DIR)/UnicodeData.txt $(UNICODE_DIR)/CaseFolding.txt:
	sh tools/fetch_unicode.sh build

fts-tables: $(GEN_U61) $(UNICODE_DIR)/UnicodeData.txt $(UNICODE_DIR)/CaseFolding.txt
	$(GEN_U61) $(UNICODE_DIR)/CaseFolding.txt $(UNICODE_DIR)/UnicodeData.txt > $(B)/tok_unicode61_tables.c
	mv $(B)/tok_unicode61_tables.c src/fts/tok_unicode61_tables.c

fts-tables-check: $(GEN_U61) $(UNICODE_DIR)/UnicodeData.txt $(UNICODE_DIR)/CaseFolding.txt
	$(GEN_U61) $(UNICODE_DIR)/CaseFolding.txt $(UNICODE_DIR)/UnicodeData.txt > $(B)/tok_unicode61_tables.c
	cmp $(B)/tok_unicode61_tables.c src/fts/tok_unicode61_tables.c
	@echo "fts-tables-check: src/fts/tok_unicode61_tables.c matches its generator"

# unicode61 vs the SQLite 3.54.0 oracle (FTS5), every codepoint and random text. The oracle
# amalgamation is fetched into ORACLE_DIR by the oracle fetch rule; the shim compiles it with
# warnings off (upstream code) and exports its static unicode61 table functions.
ORACLE_DIR ?= build/oracle/sqlite-amalgamation-3540000
FTS_ORACLE_DEFS := -DSQLITE_ENABLE_FTS5 -DSQLITE_OMIT_LOAD_EXTENSION
FTS_ORACLE := $(B)/oracle/test_fts_unicode61_oracle

$(B)/oracle/fts_oracle_shim.o: tests/oracle/fts_oracle_shim.c $(ORACLE_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 -g $(ARCH) $(filter -fsanitize=%,$(OPT)) -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -w \
	    $(FTS_ORACLE_DEFS) -I$(ORACLE_DIR) -c -o $@ $<

$(B)/oracle/test_fts_unicode61_oracle.o: tests/oracle/test_fts_unicode61_oracle.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -I$(ORACLE_DIR) -c -o $@ $<

$(FTS_ORACLE): $(B)/oracle/test_fts_unicode61_oracle.o $(B)/oracle/fts_oracle_shim.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

fts-oracle: $(FTS_ORACLE)
	$(RUN) $(FTS_ORACLE)

# The text index core (postings, MATCH, bm25) vs SQLite 3.54.0's FTS5 on random rows and queries
# (Phase 19b). make fts-query-oracle FTS_SEED=1 FTS_ROUNDS=200
FTS_QUERY_ORACLE := $(B)/oracle/test_fts_index_oracle
FTS_SEED ?= 1
FTS_ROUNDS ?= 200

$(B)/oracle/test_fts_index_oracle.o: tests/oracle/test_fts_index_oracle.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -I$(ORACLE_DIR) -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(FTS_QUERY_ORACLE): $(B)/oracle/test_fts_index_oracle.o $(B)/oracle/fts_oracle_shim.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

fts-query-oracle: $(FTS_QUERY_ORACLE)
	$(RUN) $(FTS_QUERY_ORACLE) --seed $(FTS_SEED) --rounds $(FTS_ROUNDS)

# fts5 tables through SQL vs SQLite 3.54.0 (Phase 19b). make fts-sql-oracle FTS_SEED=1 FTS_SQL_ROUNDS=100
FTS_SQL_ORACLE := $(B)/oracle/test_fts_sql_oracle
FTS_SQL_ROUNDS ?= 100

$(B)/oracle/test_fts_sql_oracle.o: tests/oracle/test_fts_sql_oracle.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -I$(ORACLE_DIR) -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(FTS_SQL_ORACLE): $(B)/oracle/test_fts_sql_oracle.o $(B)/oracle/fts_oracle_shim.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

fts-sql-oracle: $(FTS_SQL_ORACLE)
	$(RUN) $(FTS_SQL_ORACLE) --seed $(FTS_SEED) --rounds $(FTS_SQL_ROUNDS)

# Every break in tests/oracle/fts_sql_redproof.sh must fail fts-sql-oracle.
fts-sql-redproof: $(FTS_SQL_ORACLE)
	CFG=$(B) sh tests/oracle/fts_sql_redproof.sh

# Every break in tests/oracle/fts_index_redproof.sh must fail fts-query-oracle.
fts-query-redproof: $(FTS_QUERY_ORACLE)
	CFG=$(B) sh tests/oracle/fts_index_redproof.sh

-include $(IDB_OBJ:.o=.d) $(ITS_OBJ:.o=.d) $(TEST_BINS:=.d) $(TOOL_BINS:=.d) $(EXPR_BENCH_OBJ:.o=.d)

# ---- differential harness (spec §26) -----------------------------------------------------
# The SQLite oracle (3.54.0 amalgamation, public domain) is test-only: fetched with a sha256
# pin into build/oracle/ by tests/oracle/fetch_sqlite.sh, never committed, never in libingotdb.
#
#   make difftest   oracle vs oracle green on the public corpora, every red-proof perturbation
#                   caught (docs/difftest.md)
# ORACLE_DIR is set above (the fts-oracle block).
ORACLE_FLAGS := -DSQLITE_ENABLE_FTS3 -DSQLITE_ENABLE_FTS3_PARENTHESIS -DSQLITE_ENABLE_FTS4 \
  -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE -DSQLITE_ENABLE_GEOPOLY -DSQLITE_ENABLE_MATH_FUNCTIONS \
  -DSQLITE_ENABLE_PERCENTILE -DSQLITE_ENABLE_DBSTAT_VTAB -DSQLITE_ENABLE_DBPAGE_VTAB \
  -DSQLITE_ENABLE_BYTECODE_VTAB -DSQLITE_ENABLE_STMTVTAB -DSQLITE_ENABLE_CARRAY \
  -DSQLITE_ENABLE_COLUMN_METADATA -DSQLITE_ENABLE_PREUPDATE_HOOK -DSQLITE_ENABLE_SESSION \
  -DSQLITE_ENABLE_SNAPSHOT -DSQLITE_ENABLE_STAT4 -DSQLITE_ENABLE_NORMALIZE \
  -DSQLITE_ENABLE_EXPLAIN_COMMENTS -DSQLITE_ENABLE_STMT_SCANSTATUS -DSQLITE_ENABLE_UNLOCK_NOTIFY \
  -DSQLITE_ENABLE_SETLK_TIMEOUT -DSQLITE_ENABLE_UPDATE_DELETE_LIMIT -DSQLITE_ENABLE_SERIES \
  -DSQLITE_ENABLE_API_ARMOR -DSQLITE_THREADSAFE=1
DIFF_SRC := idb_difftest.c diff_util.c diff_corpus.c diff_compare.c diff_replay.c diff_be_sqlite.c \
            diff_be_perturb.c diff_be_ingotdb.c diff_be_ingotdb_sync.c
DIFF_OBJ := $(addprefix $(B)/difftest/,$(DIFF_SRC:.c=.o))
DIFF_BIN := $(B)/idb_difftest
DIFF_WORK := build/difftest/$(CONFIG)

.PHONY: oracle difftest ddl-redproof view-redproof
oracle: $(ORACLE_DIR)/sqlite3.c

$(ORACLE_DIR)/sqlite3.c:
	sh tests/oracle/fetch_sqlite.sh build

$(B)/oracle/sqlite3.o: $(ORACLE_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(OPT) $(ARCH) -w $(ORACLE_FLAGS) -c -o $@ $<

$(B)/difftest/%.o: tests/diff/%.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests/diff -isystem $(ORACLE_DIR) -c -o $@ $<

$(DIFF_BIN): $(DIFF_OBJ) $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Phase 14a's storage (key order, DDL, rowids, unique indexes, savepoints) against the same
# oracle, linked with libingotdb (tests/oracle/test_sql_table_oracle.c).
TABLE_ORACLE := $(B)/oracle/test_sql_table_oracle

$(B)/oracle/test_sql_table_oracle.o: tests/oracle/test_sql_table_oracle.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(TABLE_ORACLE): $(B)/oracle/test_sql_table_oracle.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Phase 14b's VM and single-table statements against the oracle (tests/oracle/test_sql_vm_oracle.c).
VM_ORACLE := $(B)/oracle/test_sql_vm_oracle
QUERY_ORACLE := $(B)/oracle/test_sql_query_oracle
CONS_ORACLE := $(B)/oracle/test_sql_cons_oracle

$(B)/oracle/test_sql_vm_oracle.o: tests/oracle/test_sql_vm_oracle.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(VM_ORACLE): $(B)/oracle/test_sql_vm_oracle.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Phase 15's planner and multi-table queries against the oracle (tests/oracle/test_sql_query_oracle.c).
$(B)/oracle/test_sql_query_oracle.o: tests/oracle/test_sql_query_oracle.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(QUERY_ORACLE): $(B)/oracle/test_sql_query_oracle.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Phase 16's constraints, conflicts, UPSERT, foreign keys and triggers against the oracle
# (tests/oracle/test_sql_cons_oracle.c).
$(B)/oracle/test_sql_cons_oracle.o: tests/oracle/test_sql_cons_oracle.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(CONS_ORACLE): $(B)/oracle/test_sql_cons_oracle.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Phase 17's schema changes, transactions and pragmas against the oracle (tests/oracle/test_sql_ddl_oracle.c).
DDL_ORACLE := $(B)/oracle/test_sql_ddl_oracle

$(B)/oracle/test_sql_ddl_oracle.o: tests/oracle/test_sql_ddl_oracle.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(DDL_ORACLE): $(B)/oracle/test_sql_ddl_oracle.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Phase 15's views against the oracle (tests/oracle/test_sql_view_oracle.c).
VIEW_ORACLE := $(B)/oracle/test_sql_view_oracle

$(B)/oracle/test_sql_view_oracle.o: tests/oracle/test_sql_view_oracle.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(VIEW_ORACLE): $(B)/oracle/test_sql_view_oracle.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Every break in tests/oracle/ddl_redproof.sh must fail the DDL oracle or test_sql_schema.
ddl-redproof: $(DDL_ORACLE) $(B)/tests/test_sql_schema
	CFG=$(B) sh tests/oracle/ddl_redproof.sh

# Every break in tests/oracle/view_redproof.sh must fail the view oracle or test_cli_schema.
view-redproof: $(VIEW_ORACLE) $(CLI_SCHEMA_TEST)
	CFG=$(B) sh tests/oracle/view_redproof.sh

# Every break in tests/oracle/cons_redproof.sh must fail the constraints oracle or test_sql_trigger.
cons-redproof: $(CONS_ORACLE) $(B)/tests/test_sql_trigger
	CFG=$(B) sh tests/oracle/cons_redproof.sh

difftest: $(DIFF_BIN) $(TABLE_ORACLE) $(VM_ORACLE) $(QUERY_ORACLE) $(CONS_ORACLE) $(DDL_ORACLE) $(VIEW_ORACLE)
	@mkdir -p $(DIFF_WORK) $(TEST_TMP)
	$(RUN) $(DIFF_BIN) --work $(DIFF_WORK) --expect green tests/diff/corpus/*.sqlrec
	$(RUN) $(DIFF_BIN) -b ingotdb --work $(DIFF_WORK)/ingotdb --expect green tests/diff/corpus/*.sqlrec
	$(RUN) $(DIFF_BIN) -b ingotdb-planoff --work $(DIFF_WORK)/planoff --expect green tests/diff/corpus/*.sqlrec
	IDB_DIFF_SPILL=1 $(RUN) $(DIFF_BIN) -b ingotdb --work $(DIFF_WORK)/spill --expect green tests/diff/corpus/*.sqlrec
	sh tests/diff/redproof.sh $(DIFF_BIN) $(DIFF_WORK) "$(RUN)"
	$(RUN) $(TABLE_ORACLE)
	$(RUN) $(VM_ORACLE)
	$(RUN) $(QUERY_ORACLE)
	$(RUN) $(CONS_ORACLE)
	$(RUN) $(DDL_ORACLE)
	$(RUN) $(VIEW_ORACLE)
	$(MAKE) --no-print-directory cli-sqlite-test
	$(MAKE) --no-print-directory compattest
	$(MAKE) --no-print-directory cli-import-corpora
	$(MAKE) --no-print-directory sqlfuzz-regress sqlfuzz-smoke
	$(MAKE) --no-print-directory sql-kill

# Spec §14.2 suite 2 with a SQL workload (tests/oracle/test_sql_kill.c): kill -9 mid-statement,
# mid-trigger, mid-text-index update; the store against SQLite after every kill. 150 kills here,
# CRASH_SQL_ITERATIONS in make crash. It spawns children: under tests/run_capped.sh.
SQL_KILL_ITERATIONS ?= 150

$(B)/oracle/test_sql_kill.o: tests/oracle/test_sql_kill.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itests/oracle -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(SQL_KILL): $(B)/oracle/test_sql_kill.o $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: sql-kill
sql-kill: $(SQL_KILL)
	@mkdir -p $(TEST_TMP)
	tests/run_capped.sh $(RUN) $(SQL_KILL) --iterations $(SQL_KILL_ITERATIONS)

-include $(DIFF_OBJ:.o=.d) $(B)/oracle/test_sql_table_oracle.d $(B)/oracle/test_sql_vm_oracle.d \
    $(B)/oracle/test_sql_query_oracle.d $(B)/oracle/test_sql_ddl_oracle.d $(B)/oracle/test_sql_view_oracle.d \
    $(B)/oracle/test_sql_kill.d

# ---- the SQL grammar fuzzer (spec v2 §26.4, docs/testing.md) ----
# idb_sqlfuzz: random statements over a schema on the oracle and the engine (planner on and
# off), TLP and NoREC on the engine, a minimizer for every difference. sqlfuzz-regress replays
# the minimized findings (tests/diff/fuzz/regress/); sqlfuzz-smoke runs a few seconds per public
# schema; difffuzz runs DIFFFUZZ_SECONDS (30 min) per schema: the public ones and FUZZ_SCHEMAS
# (store schemas written by --write-schema from their private corpora).
SQLFUZZ_SRC := fz_main.c fz_util.c fz_schema.c fz_gen.c fz_gen_stmt.c fz_run.c fz_min.c
SQLFUZZ_OBJ := $(addprefix $(B)/sqlfuzz/,$(SQLFUZZ_SRC:.c=.o))
SQLFUZZ_BIN := $(B)/idb_sqlfuzz
SQLFUZZ_WORK := build/sqlfuzz/$(CONFIG)
SQLFUZZ_SCHEMAS := $(sort $(wildcard tests/diff/fuzz/schemas/*.sql))
FUZZ_SCHEMAS ?=
# FUZZ_SEED (above) is shared with the parser fuzz
DIFFFUZZ_SECONDS ?= 1800
SQLFUZZ_SMOKE_CASES ?= 40

.PHONY: sqlfuzz sqlfuzz-regress sqlfuzz-smoke difffuzz
sqlfuzz: $(SQLFUZZ_BIN)

$(B)/sqlfuzz/%.o: tests/diff/fuzz/%.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests/diff -Itests/diff/fuzz -isystem $(ORACLE_DIR) -c -o $@ $<

$(SQLFUZZ_BIN): $(SQLFUZZ_OBJ) $(B)/difftest/diff_util.o $(B)/difftest/diff_compare.o $(B)/difftest/diff_corpus.o \
                $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

sqlfuzz-regress: $(SQLFUZZ_BIN)
	@mkdir -p $(SQLFUZZ_WORK)
	$(RUN) $(SQLFUZZ_BIN) --replay tests/diff/fuzz/regress/*.sql

sqlfuzz-smoke: $(SQLFUZZ_BIN)
	@mkdir -p $(SQLFUZZ_WORK)
	@for s in $(SQLFUZZ_SCHEMAS); do \
	    $(RUN) $(SQLFUZZ_BIN) --schema $$s --seed $(FUZZ_SEED) --cases $(SQLFUZZ_SMOKE_CASES) \
	        --work $(SQLFUZZ_WORK)/work --out $(SQLFUZZ_WORK)/out || exit 1; done

difffuzz: $(SQLFUZZ_BIN)
	@mkdir -p $(SQLFUZZ_WORK)
	@bad=0; for s in $(SQLFUZZ_SCHEMAS) $(FUZZ_SCHEMAS); do \
	    $(RUN) $(SQLFUZZ_BIN) --schema $$s --seed $(FUZZ_SEED) --seconds $(DIFFFUZZ_SECONDS) \
	        --work $(SQLFUZZ_WORK)/work --out $(SQLFUZZ_WORK)/out || bad=1; done; exit $$bad

-include $(SQLFUZZ_OBJ:.o=.d)

# ---- the ingotdb tool (docs/cli.md) ----
# Plain build (in `all`): check, dump, stats, compact, snapshot. `make cli-sqlite` links the
# fetched SQLite (the test oracle) for import-sqlite and verify-against-sqlite; its test runs
# with `make difftest`.
CLI_OBJ := $(B)/tools/ingotdb_cli.o $(B)/tools/ingotdb_sql.o
CLI_SQLITE_OBJ := $(B)/tools/ingotdb_sqlite.o $(B)/tools/ingotdb_sqlite_sql.o
CLI_BIN := $(B)/ingotdb
CLI_SQLITE_BIN := $(B)/ingotdb-sqlite
CLI_SQLITE_TEST := $(B)/tests/test_cli_sqlite
CLI_SCHEMA_TEST := $(B)/tests/test_cli_schema

$(B)/tools/%.o: tools/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itools -c -o $@ $<

$(CLI_SQLITE_OBJ): $(B)/tools/%.o: tools/%.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itools -isystem $(ORACLE_DIR) -c -o $@ $<

$(CLI_BIN): $(B)/tools/ingotdb.o $(CLI_OBJ) $(B)/tools/ingotdb_nosqlite.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(CLI_SQLITE_BIN): $(B)/tools/ingotdb.o $(CLI_OBJ) $(CLI_SQLITE_OBJ) \
                   $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/tests/test_cli: $(B)/tests/test_cli.o $(CLI_OBJ) $(B)/tools/ingotdb_nosqlite.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/tests/test_cli_sql: $(B)/tests/test_cli_sql.o $(CLI_OBJ) $(B)/tools/ingotdb_nosqlite.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/tests/test_cli_sqlite.o $(B)/tests/test_cli_schema.o: $(B)/tests/%.o: tests/%.c $(ORACLE_DIR)/sqlite3.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -Itests -Itools -isystem $(ORACLE_DIR) \
	    -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(CLI_SQLITE_TEST): $(B)/tests/test_cli_sqlite.o $(CLI_OBJ) $(CLI_SQLITE_OBJ) \
                    $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(CLI_SCHEMA_TEST): $(B)/tests/test_cli_schema.o $(CLI_OBJ) $(CLI_SQLITE_OBJ) \
                    $(B)/oracle/sqlite3.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: cli cli-sqlite cli-sqlite-test
cli: $(CLI_BIN)
cli-sqlite: $(CLI_SQLITE_BIN)
cli-sqlite-test: $(CLI_SQLITE_TEST) $(CLI_SCHEMA_TEST)
	@mkdir -p $(TEST_TMP)
	$(RUN) $(CLI_SQLITE_TEST)
	$(RUN) $(CLI_SCHEMA_TEST)

# ---- date/time and printf fuzz targets (Phase 12b) ---------------------------------------
# The same shape as fuzz-sql: libFuzzer (clang) or the seeded driver (gcc), ASan + UBSan, seeds
# one per line of tests/fuzz/<name>.seeds (TAB-separated fields).
#   make fuzz-sql-date FUZZ_SECONDS=600      make fuzz-sql-printf FUZZ_SECONDS=600
#   make fuzz-sql-date-driver                make fuzz-sql-printf-driver
FUZZ_FN := date printf
.PHONY: $(FUZZ_FN:%=fuzz-sql-%) $(FUZZ_FN:%=fuzz-sql-%-driver)

$(FUZZ_FN:%=$(FUZZ_DIR)/fuzz_sql_%): $(FUZZ_DIR)/fuzz_sql_%: tests/fuzz/fuzz_sql_%.c $(FUZZ_SQL_SRC) \
        $(wildcard src/sql/*.h src/sql/*.def)
	@mkdir -p $(dir $@)/tmp
	TMPDIR=$(abspath $(dir $@)tmp) $(FUZZ_CC) $(FUZZ_FLAGS) -o $@ $< $(FUZZ_SQL_SRC)

$(FUZZ_FN:%=$(FUZZ_DIR)/seeds-%/.done): $(FUZZ_DIR)/seeds-%/.done: tests/fuzz/%.seeds
	@rm -rf $(dir $@) && mkdir -p $(dir $@)
	@split -l 1 $< $(dir $@)s
	@for f in $(dir $@)s*; do printf '%s' "$$(cat $$f)" > $$f; done
	@touch $@

$(FUZZ_FN:%=fuzz-sql-%): fuzz-sql-%: $(FUZZ_DIR)/fuzz_sql_% $(FUZZ_DIR)/seeds-%/.done
	@mkdir -p $(FUZZ_DIR)/corpus-$*
	ASAN_OPTIONS=detect_leaks=1:allocator_may_return_null=1 \
	LSAN_OPTIONS=suppressions=$(abspath tests/fuzz/lsan.supp) $(FUZZ_DIR)/fuzz_sql_$* \
	    -max_total_time=$(FUZZ_SECONDS) -max_len=1024 -print_final_stats=1 \
	    $(FUZZ_DIR)/corpus-$* $(FUZZ_DIR)/seeds-$*

$(FUZZ_FN:%=$(FUZZ_DIR)/fuzz_sql_%_driver-$(CONFIG)): $(FUZZ_DIR)/fuzz_sql_%_driver-$(CONFIG): \
        tests/fuzz/fuzz_sql_%.c tests/fuzz/fuzz_driver.c $(FUZZ_SQL_SRC) $(wildcard src/sql/*.h src/sql/*.def)
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	    -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Iinclude -Isrc -o $@ tests/fuzz/fuzz_driver.c $< $(FUZZ_SQL_SRC)

$(FUZZ_FN:%=fuzz-sql-%-driver): fuzz-sql-%-driver: $(FUZZ_DIR)/fuzz_sql_%_driver-$(CONFIG) \
        $(FUZZ_DIR)/seeds-%/.done
	$< $(FUZZ_SEED) $(FUZZ_SECONDS) tests/fuzz/sql.dict $(FUZZ_DIR)/seeds-$*/s*

# ---- the public SQL API and the compat header (Phase 18, spec v2 §23.8) ----------------------
# tests/compat/compat_calls.c uses sqlite3.h names; built against the oracle and against
# idb_sqlite_compat.h + libingotdb, the two transcripts must be identical.
#   make compattest         make compat-redproof
COMPAT_IDB := $(B)/tests/compat/compat_calls
COMPAT_ORA := $(B)/tests/compat/compat_calls_oracle

$(B)/tests/compat/compat_calls_oracle.o: tests/compat/compat_calls.c $(ORACLE_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) -DCOMPAT_ORACLE -isystem $(ORACLE_DIR) -c -o $@ $<

$(COMPAT_ORA): $(B)/tests/compat/compat_calls_oracle.o $(B)/oracle/sqlite3.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: compattest
compattest: $(COMPAT_IDB) $(COMPAT_ORA)
	sh tests/compat/run_compat.sh $(COMPAT_ORA) $(COMPAT_IDB) $(TEST_TMP)/compat "$(RUN)"

# Every mutant in tests/compat/redproof.sh must fail compattest or test_sql_api.
# import-sqlite --schema + verify on every database the public corpora leave (tests/compat).
.PHONY: cli-import-corpora
cli-import-corpora: $(DIFF_BIN) $(CLI_SQLITE_BIN)
	sh tests/compat/import_corpora.sh $(DIFF_BIN) $(CLI_SQLITE_BIN) $(TEST_TMP)/import-corpora "$(RUN)" tests/diff/corpus/*.sqlrec

.PHONY: compat-redproof
compat-redproof:
	CC="$(CC)" sh tests/compat/redproof.sh

-include $(B)/tests/compat/compat_calls.d $(B)/tests/compat/compat_calls_oracle.d

# A store's own sources compiled unchanged against the compat header (git at STORE_REV of the
# checkout STORE; nothing of it is kept here). STORE_CFLAGS: the store's compile flags.
#   make compile-store STORE=<checkout> STORE_REV=<rev> STORE_FILES="src/a.c src/b.c"
STORE_REV ?= HEAD
STORE_CFLAGS ?= -std=c11 -D_DEFAULT_SOURCE -O2 -Wall -Wextra -Werror -pedantic -Wshadow \
                -Wstrict-prototypes -Wformat=2
.PHONY: compile-store
compile-store: $(LIB_IDB)
	@test -n "$(STORE)" -a -n "$(STORE_FILES)" || { echo "make compile-store STORE=<checkout> STORE_FILES=..." >&2; exit 2; }
	sh tests/compat/compile_store.sh "$(STORE)" "$(STORE_REV)" build/compat-store/$(CONFIG) $(LIB_IDB) \
	    "$(CC) $(STORE_CFLAGS)" $(STORE_FILES)
