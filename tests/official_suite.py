#!/usr/bin/env python3
"""official_suite.py -- run PUC Lua's own test suite against Wua (slerm-Lua).

The differential fuzzers (fuzz_lua.py / fuzz_grids.py) generate programs in the
domains they already understand. This runner instead takes the 33 files that
ship with Lua 5.4.8 -- the corpus the Lua authors use -- and reports, per file,
whether the reference interpreter and Wua agree.

    python3 tests/official_suite.py                 # all files, 60 s each
    python3 tests/official_suite.py strings pm      # named files only
    WUA_LUA_TESTS=/path/to/lua-5.4.8-tests python3 tests/official_suite.py

Setup (once):
    curl -O https://www.lua.org/tests/lua-5.4.8-tests.tar.gz && tar xzf lua-5.4.8-tests.tar.gz
    python3 tests/official_suite.py      # reads ../lua-5.4.8-tests, or WUA_LUA_TESTS

Files whose REFERENCE run also fails are reported as "ref-fails" and excluded
from the parity count: several of them need PUC's private C test library (T)
or a host feature Wua does not claim.

The stack note matters: Wua's evaluator recurses one C frame per Lua call, so a
host that links it with the default 1-2 MB stack dies on calls.lua's deep
recursion. Build the runner with `-Wl,--stack,33554432` (MinGW) or
`ulimit -s 32768` on ELF.
"""
import os, subprocess, sys, tempfile, glob, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
SRC  = os.path.join(REPO, "src")
REF  = os.path.join(REPO, "lua54ref.exe")     # real Lua 5.4, kept in-repo
# constructs.lua compiles 200,000 short chunks (one per short-circuit case) and
# Wua's interpreter is ~20-50x slower than the reference on that workload, so the
# default has to be generous; a real hang is still caught, just later.
TIMEOUT = int(os.environ.get("WUA_SUITE_TIMEOUT", "600"))

CORE_SRCS = ["wb_lv_arena.c", "wb_lv_coro.c", "wb_lv_eval.c", "wb_lv_host.c",
             "wb_lv_lex.c", "wb_lv_parse.c", "wb_lv_stdlib.c", "wb_lv_string.c",
             "wb_lv_value.c"]

RUNNER_C = r'''
#include "wb_lv.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: wf <file.lua>\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f); b[got] = 0; fclose(f);
    wb_lv *L = wb_lv_new();
    const char *err = wb_lv_run(L, b, argv[1]);
    if (err) { fprintf(stderr, "%s\n", err); return 1; }
    return 0;
}
'''


def build_runner(tmp):
    wf = os.path.join(tmp, "wf.exe" if os.name == "nt" else "wf")
    src = os.path.join(tmp, "wf.c")
    open(src, "w").write(RUNNER_C)
    cmd = ["gcc", "-std=c11", "-O1", "-I" + SRC, src] + \
          [os.path.join(SRC, c) for c in CORE_SRCS] + ["-lm", "-o", wf]
    if os.name == "nt":
        cmd.insert(-2, "-Wl,--stack,33554432")   # one C frame per Lua call
    # The interpreter's depth limits are a stack budget (src/wb_lv_internal.h).
    # The suite gives it 32 MB, so raise them the way a host with a large stack
    # would: Lua copes with thousands of nested calls when it has the room, and
    # cstack.lua/vararg.lua measure exactly that.
    cmd[1:1] = ["-DWB_LV_MAX_EVAL_DEPTH=2000", "-DWB_LV_MAX_CALL=2000"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("build failed:\n" + r.stderr[-2000:])
    return wf


def find_suite():
    for cand in (os.environ.get("WUA_LUA_TESTS"),
                 os.path.join(REPO, "lua-5.4.8-tests"),
                 os.path.join(REPO, "..", "lua-5.4.8-tests"),
                 os.path.expanduser("~/lua-5.4.8-tests")):
        if cand and os.path.isdir(cand) and glob.glob(os.path.join(cand, "*.lua")):
            return os.path.abspath(cand)
    sys.exit("no Lua test suite found: set WUA_LUA_TESTS to a lua-5.4.8-tests tree\n"
             "  curl -O https://www.lua.org/tests/lua-5.4.8-tests.tar.gz && tar xzf lua-5.4.8-tests.tar.gz")


def run(exe, path, cwd):
    try:
        r = subprocess.run([exe, os.path.basename(path)], capture_output=True,
                           timeout=TIMEOUT, cwd=cwd)
        out = ((r.stdout or b"") + (r.stderr or b"")).decode("utf-8", "replace")
        return r.returncode, out
    except subprocess.TimeoutExpired:
        return -9, "TIMEOUT"


def main(argv):
    suite = find_suite()
    files = sorted(glob.glob(os.path.join(suite, "*.lua")))
    if argv:
        want = set(argv)
        files = [f for f in files if os.path.splitext(os.path.basename(f))[0] in want]
    tmp = tempfile.mkdtemp(prefix="wua-suite-")
    try:
        wf = build_runner(tmp)
        agree = []
        diverge = []
        ref_fails = []
        for f in files:
            name = os.path.basename(f)
            rc, _ = run(REF, f, suite)
            wrc, wout = run(wf, f, suite)
            if rc != 0:
                ref_fails.append(name)
            elif wrc == 0:
                agree.append(name)
            else:
                last = [l.strip() for l in wout.strip().splitlines() if l.strip()]
                diverge.append((name, wrc, last[-1] if last else ""))
        print(f"suite: {suite}")
        print(f"parity: {len(agree)}/{len(agree)+len(diverge)} files pass under both "
              f"({len(ref_fails)} excluded: the reference fails them too)\n")
        for name, wrc, msg in diverge:
            print(f"  FAIL {name:16s} rc={wrc:<4d} {msg}")
        if agree:
            print(f"\n  pass: {', '.join(agree)}")
        return 0 if not diverge else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
