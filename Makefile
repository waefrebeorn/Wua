# Wua — slerm-Lua
#
# A from-scratch Lua 5.4 reimplementation in C11. No third-party runtime, no
# GC dependency: one arena, one string interner, one hash table.
#
# Target: Lua 5.4 language parity + the base/string/table/math libraries.
# Not implemented yet: upvalue _ENV redirection, string.dump, the C API
# (see docs/official-suite-gaps.md for the measured list).
#
# Build:   make
# Test:    make test          (two gates: core + script)
#
# Test binaries are written to the repo root and gitignored -- no build/
# directory, so no mkdir step is needed (make's spawned mkdir.exe is restricted
# on Windows).
#
# As a submodule inside WWW:
#   git submodule add git@github.com:waefrebeorn/Wua.git '~WuBu~/src/lv'
#   git submodule update --init --recursive

CC      = gcc
# -MMD -MP emits per-object dependency files so a header edit rebuilds every
# dependent source (adopted from WuBuNOS, which commits its own .d tracking).
# -ffp-contract=off keeps a*b+c unrecontracted so results are bit-identical
# across compiler builds (see docs/math.md float-determinism note).
HIVE    := thirdparty/wubuhive
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -MMD -MP -ffp-contract=off -Isrc -I$(HIVE)/include
LDLIBS  ?= -lm

LV_SRC  := $(wildcard src/wb_lv_*.c)
# The vendored hive substrate. Only the budget module is compiled: it is the one
# contract Wua needs (a byte counter the arena can raise from), the rest reclaims by
# tag and Wua have no tags. See thirdparty/wubuhive/README.md.
HIVE_SRC:= $(HIVE)/src/wb_budget.c
LV_OBJS := $(patsubst src/%.c,src/%.o,$(LV_SRC)) $(patsubst $(HIVE)/src/%.c,$(HIVE)/src/%.o,$(HIVE_SRC))
DEPS    := $(LV_OBJS:.o=.d)
CORE    := wua_test.exe
SCRIPT  := wua_script_test.exe

-include $(DEPS)

.PHONY: all test test-core test-script fuzz gauntlet clean

all: test

# Each source compiles to its own object once, so an edit rebuilds exactly one
# file and relinks (and a cold build needs no build/ mkdir). Link serially.
src/%.o: src/%.c
	$(CC) $(CFLAGS) -c $< -o $@

$(HIVE)/src/%.o: $(HIVE)/src/%.c
	$(CC) $(CFLAGS) -c $< -o $@

$(CORE): $(LV_OBJS) tests/wb_lv_test.c
	$(CC) $(CFLAGS) $(LV_OBJS) tests/wb_lv_test.c -o $@ $(LDLIBS)

$(SCRIPT): $(LV_OBJS) tests/wb_lv_script_test.c
	$(CC) $(CFLAGS) $(LV_OBJS) tests/wb_lv_script_test.c -o $@ $(LDLIBS)

test-core: $(CORE)
	./$(CORE)

test-script: $(SCRIPT)
	./$(SCRIPT)

test: test-core test-script

# A host for timing one script against THIS interpreter, with the same stack budget the parity
# runner gives it:
#     make wf && ./build/wf.exe bench.lua
WF      := build/wf$(EXE)
WF_DEFS := -DWB_LV_MAX_EVAL_DEPTH=2000 -DWB_LV_MAX_CALL=2000

wf: $(WF)
$(WF): tests/wf.c $(LV_OBJS) | build
	$(CC) $(CFLAGS) $(WF_DEFS) $(LV_OBJS) tests/wf.c -o $@ $(LDLIBS)

# PUC Lua's OWN suite (33 files) diffed against lua54ref.exe. Needs the suite on
# disk: curl -O https://www.lua.org/tests/lua-5.4.8-tests.tar.gz && tar xzf ...
# Absolute parity gate for the language, where the fuzzers only cover the
# domains they generate.
official:
	python3 tests/official_suite.py

# differential fuzzer vs the reference interpreter (needs python3 + lua54ref)
fuzz:
	python3 tests/fuzz_lua.py 100

# stress docket: 11 tests/stress/*.lua under both interpreters, checking no
# hang / no crash / identical stdout / determinism (see stress_runner.py)
stress:
	python3 tests/stress_runner.py

# gauntlet: the deep differential corpus, one domain per interpreter build.
# Mirrors WuBuNOS's own "run a big third-party corpus" gauntlet practice.
gauntlet: test
	python3 tests/fuzz_lua.py 150
	python3 tests/fuzz_grids.py num 150
	python3 tests/fuzz_grids.py format 120
	python3 tests/fuzz_grids.py meta 120
	python3 tests/fuzz_grids.py coro 80
	python3 tests/fuzz_grids.py tbl 80
	python3 tests/fuzz_grids.py varg 120

clean:
	rm -f $(CORE) $(SCRIPT) $(LV_OBJS) $(DEPS)
