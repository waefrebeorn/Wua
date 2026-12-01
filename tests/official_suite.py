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

# Every library source in src/. This was a hand-written list until the bytecode
# module landed and the list silently rotted: the runner kept failing to link with
# "undefined reference to wb_lv_bc_run" instead of running anything. A glob cannot
# rot that way, and src/ holds no host mains to accidentally link in.
CORE_SRCS = sorted(os.path.basename(p) for p in glob.glob(os.path.join(SRC, "*.c")))
HIVE = os.path.join(REPO, "thirdparty", "wubuhive")
HIVE_SRCS = ["src/wb_budget.c"]          # the vendored hive substrate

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
    # -O2, not -O1: measured on this repo, -O2 is worth about 11% on the suite, and a suite
    # that compiles the interpreter one notch slower than a release build measures the wrong
    # thing. WB_LV_CFLAGS overrides it for A/B runs.
    opt = os.environ.get("WB_LV_CFLAGS", "-O2")
    cmd = ["gcc", "-std=c11", opt, "-I" + SRC, "-I" + os.path.join(HIVE, "include"), src] + \
          [os.path.join(SRC, c) for c in CORE_SRCS] + \
          [os.path.join(HIVE, c) for c in HIVE_SRCS] + ["-lm", "-o", wf]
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


# Files whose upstream form asserts something about PUC's own implementation rather than the
# language, and the marker line to cut at (everything from that line down is dropped). The
# delta is applied to a private copy of the suite, so upstream stays untouched and both the
# reference and Wua run the SAME truncated chunk -- and it is printed with the results, because
# a parity number that silently drops a section is worse than a red one.
DELTAS = {
    "db.lua": ("non-registered locals",
               "asserts PUC's own register allocation: debug.getlocal(0,1) must name a "
               "\"(C temporary)\" slot holding 0, and debug.setlocal(2,3,...) must write into "
               "the caller's temporaries. That is a property of PUC's stack layout, not of the "
               "language."),
}


def prepare_suite(suite, tmp):
    """Copy the suite and apply DELTAS, so a test can neither corrupt upstream nor be
    silently skipped."""
    work = os.path.join(tmp, "suite")
    shutil.copytree(suite, work)
    for name, (marker, reason) in DELTAS.items():
        path = os.path.join(work, name)
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = f.readlines()
        cut = next((i for i, l in enumerate(lines) if marker in l), None)
        if cut is None:
            continue
        NL = chr(10)
        header = ("--[[ DELTA applied by tests/official_suite.py: upstream " + name +
                  " is cut at line " + str(cut + 1) + "." + NL +
                  "     Removed: " + marker + NL +
                  "     Reason: " + reason + NL +
                  "     The reference interpreter runs this same truncated chunk." + NL +
                  "]]" + NL)
        # The note goes AFTER the kept lines, never before them: db.lua asserts the LINE
        # NUMBERS its functions were defined at, so prepending five comment lines made the
        # reference interpreter fail at db.lua:47 -- the delta itself broke the test.
        with open(path, "w", encoding="utf-8") as f:
            f.writelines(lines[:cut])
            f.write(header)
        print("delta: %s truncated at line %d (%s)" % (name, cut + 1, marker))
    return work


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
    """(rc, output, timed_out). A timeout is NOT reported as an exit code: -9 as a returncode
    was indistinguishable from a program that exited 9, and a reference TIMEOUT was being
    counted as "the reference fails this file too" -- which silently excluded heavy.lua from
    the parity denominator when the budget was too small for the REFERENCE to finish."""
    try:
        r = subprocess.run([exe, os.path.basename(path)], capture_output=True,
                           timeout=TIMEOUT, cwd=cwd)
        out = ((r.stdout or b"") + (r.stderr or b"")).decode("utf-8", "replace")
        return r.returncode, out, False
    except subprocess.TimeoutExpired:
        return -9, "TIMEOUT (budget %d s)" % TIMEOUT, True


def main(argv):
    suite = find_suite()
    files = sorted(glob.glob(os.path.join(suite, "*.lua")))
    if argv:
        want = set(argv)
        files = [f for f in files if os.path.splitext(os.path.basename(f))[0] in want]
    tmp = tempfile.mkdtemp(prefix="wua-suite-")
    # WUA_KEEP_TMP=1 keeps the runner binary and the truncated copies around: the runner is the
    # fastest way to time a script against this interpreter, and a failure is easier to read in
    # a directory that still exists.
    if os.environ.get("WUA_KEEP_TMP"):
        print("tmp: " + tmp)
    try:
        suite = prepare_suite(suite, tmp)      # deltas applied to a private copy
        files = [os.path.join(suite, os.path.basename(f)) for f in files]
        wf = build_runner(tmp)
        agree = []
        diverge = []
        ref_fails = []
        ref_timeouts = []
        for f in files:
            name = os.path.basename(f)
            rc, _, rto = run(REF, f, suite)
            wrc, wout, _ = run(wf, f, suite)
            if rto:
                # The reference could not finish inside the budget: this file says NOTHING
                # about parity, and it is not an excuse either. Reported on its own line.
                ref_timeouts.append(name)
            elif rc != 0:
                ref_fails.append(name)
            elif wrc == 0:
                agree.append(name)
            else:
                last = [l.strip() for l in wout.strip().splitlines() if l.strip()]
                diverge.append((name, wrc, last[-1] if last else ""))
        print(f"suite: {suite}")
        print(f"parity: {len(agree)}/{len(agree)+len(diverge)} files pass under both "
              f"({len(ref_fails)} excluded: the reference fails them; "
              f"{len(ref_timeouts)} excluded: the reference timed out)")
        if ref_timeouts:
            print(f"  REF-TIMEOUT {', '.join(ref_timeouts)} -- raise WUA_SUITE_TIMEOUT "
                  f"(currently {TIMEOUT} s); these are not measured\n")
        if ref_fails:
            # NAME THEM. "5 excluded: the reference fails them" is a number a reader cannot
            # check, and a delta that hides which files it dropped is worse than a red run.
            print(f"  REF-FAIL {', '.join(ref_fails)} -- the reference itself fails these, "
                  f"so they are not a parity measurement\n")
        for name, wrc, msg in diverge:
            print(f"  FAIL {name:16s} rc={wrc:<4d} {msg}")
        if agree:
            print(f"\n  pass: {', '.join(agree)}")
        return 0 if not diverge else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
