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
#   make redproof              break the library one line at a time; each break must fail a test
#   make RUN="qemu-x86_64 -cpu Nehalem" test   run each test under a launcher (CI: no-AVX CPU)
#   make clean                 remove build/
#
# Warnings are errors everywhere. IngotTS (third_party/ingotts, a pinned submodule) builds with
# its own upstream warning set; IngotDB's sources add -Wconversion on top.

CC ?= cc
MARCH ?=
SAN ?= 0
RUN ?=

ITS_ROOT := third_party/ingotts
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

# IngotTS v2: container, encoder and decoder (the same file set Foundry's ingot/Makefile builds).
ITS_SRC := its_zstd_frame.c its_zstd_entropy.c its_zstd_literals.c its_zstd_seq.c its_xxh64.c \
           its_sha256.c its_container_format.c its_dict.c its_enc.c its_block.c \
           its_shard_read.c its_shard_write.c \
           its_enc_fse.c its_enc_huf.c its_enc_literals.c its_enc_seq.c its_enc_block.c \
           its_enc_fast.c its_enc_dict.c its_enc_sais.c its_enc_price.c its_enc_high.c
ITS_OBJ := $(addprefix $(B)/its/,$(ITS_SRC:.c=.o))

IDB_SRC := src/idb_error.c src/idb_io.c src/idb_stub.c src/idb_buf.c src/idb_hash.c \
           src/idb_arena.c src/idb_key.c src/idb_row.c src/idb_schema.c src/idb_log.c \
           src/idb_mem.c src/idb_db.c src/idb_txn.c \
           src/fts/tok_unicode61.c src/fts/tok_unicode61_tables.c
IDB_OBJ := $(addprefix $(B)/,$(IDB_SRC:.c=.o))

TESTS := test_idb_error test_idb_api test_idb_io test_idb_buf test_idb_key test_idb_row test_idb_log test_idb_mem test_idb_txn test_idb_recover test_idb_diff test_idb_threads test_fts_unicode61
TEST_BINS := $(addprefix $(B)/tests/,$(TESTS))
TEST_TMP := build/test-tmp

LIB_IDB := $(B)/libingotdb.a
LIB_ITS := $(B)/libingotts.a

.PHONY: all lib test redproof clean submodule-check fts-tables fts-tables-check fts-oracle
.SECONDARY: $(TEST_BINS:=.o)
.DEFAULT_GOAL := all

all: lib $(TEST_BINS)
lib: $(LIB_IDB) $(LIB_ITS)

submodule-check:
	@test -f $(ITS_DIR)/ingotts.h || { \
	    echo "third_party/ingotts is empty: run git submodule update --init" >&2; exit 1; }

$(B)/its/%.o: $(ITS_DIR)/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ITS_WARN) -I$(ITS_ROOT) -c -o $@ $<

$(B)/src/%.o: src/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -c -o $@ $<

$(B)/tests/%.o: tests/%.c | submodule-check
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) $(CPPFLAGS_ALL) -DIDB_TEST_TMPDIR='"$(TEST_TMP)"' -c -o $@ $<

$(LIB_IDB): $(IDB_OBJ)
	@rm -f $@
	$(AR) rcs $@ $^

$(LIB_ITS): $(ITS_OBJ)
	@rm -f $@
	$(AR) rcs $@ $^

$(B)/tests/%: $(B)/tests/%.o $(LIB_IDB) $(LIB_ITS)
	$(CC) $(LDFLAGS) -o $@ $< $(LIB_IDB) $(LIB_ITS) $(LDLIBS)

# Each test runs from the repository root (scratch files under build/test-tmp/); a failure
# stops make with the failing test's name.
test: all
	@mkdir -p $(TEST_TMP)
	@set -e; for t in $(TEST_BINS); do $(RUN) $$t; done
	@echo "make test: $(words $(TESTS)) suites passed ($(CONFIG))"

# Every mutant in tests/idb_redproof.sh must make its test fail (slow: one rebuild per mutant).
redproof:
	CC="$(CC)" tests/idb_redproof.sh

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

-include $(IDB_OBJ:.o=.d) $(ITS_OBJ:.o=.d) $(TEST_BINS:=.d)

# ---- differential harness (spec §26) -----------------------------------------------------
# The SQLite oracle (3.54.0 amalgamation, public domain) is test-only: fetched with a sha256
# pin into build/oracle/ by tests/oracle/fetch_sqlite.sh, never committed, never in libingotdb.
#
#   make difftest   oracle vs oracle green on the public corpora, every red-proof perturbation
#                   caught (docs/difftest.md)
ORACLE_DIR ?= build/oracle/sqlite-amalgamation-3540000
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
            diff_be_perturb.c
DIFF_OBJ := $(addprefix $(B)/difftest/,$(DIFF_SRC:.c=.o))
DIFF_BIN := $(B)/idb_difftest
DIFF_WORK := build/difftest/$(CONFIG)

.PHONY: oracle difftest
oracle: $(ORACLE_DIR)/sqlite3.c

$(ORACLE_DIR)/sqlite3.c:
	sh tests/oracle/fetch_sqlite.sh build

$(B)/oracle/sqlite3.o: $(ORACLE_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(OPT) $(ARCH) -w $(ORACLE_FLAGS) -c -o $@ $<

$(B)/difftest/%.o: tests/diff/%.c $(ORACLE_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(IDB_WARN) -Itests/diff -isystem $(ORACLE_DIR) -c -o $@ $<

$(DIFF_BIN): $(DIFF_OBJ) $(B)/oracle/sqlite3.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

difftest: $(DIFF_BIN)
	@mkdir -p $(DIFF_WORK)
	$(RUN) $(DIFF_BIN) --work $(DIFF_WORK) --expect green tests/diff/corpus/*.sqlrec
	sh tests/diff/redproof.sh $(DIFF_BIN) $(DIFF_WORK) "$(RUN)"

-include $(DIFF_OBJ:.o=.d)
