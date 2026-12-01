#!/usr/bin/env python3
"""Memory parity against the reference interpreter, case by case.

`docs/memory-budget.md` argues a number: `collectgarbage("count")` for 1,000,000 integers
is 16,400 KB against PUC 5.4.8's 16,384 KB. A paragraph is not a measurement anyone can
re-run. This is: each case runs under both interpreters and the ratio is printed with the
*got* on each side, because a single number with no reference next to it is how the old
"1.5x is the arena's growth" story survived as long as it did.

A ratio is not required to be 1.00 -- the two interpreters have different object layouts,
different string interning and different hash tables, and demanding equality would be
demanding that Wua be PUC. The gate is an upper bound per case, stated here and printed
with every run: above BOUND the case fails and says by how much.

    python3 tests/mem_parity.py            # run every case
    python3 tests/mem_parity.py 3          # only case 3
    MEM_BOUND=1.2 python3 tests/mem_parity.py    # move the bound for one run
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
REF = os.path.join(REPO, "lua54ref.exe")
WUA = os.path.join(REPO, "build", "wf.exe")

BOUND = float(os.environ.get("MEM_BOUND", "1.30"))

# Each case: name, why it is worth counting, body. The body must print one integer, KB.
CASES = [
    ("int-array-1m", "the array part, values only", """
        local t = {}
        for i = 1, 1000000 do t[i] = i end
        collectgarbage()
        print(math.floor(collectgarbage("count")))
    """),
    ("hash-1m", "the hash part: keys and values, no array", """
        local t = {}
        for i = 1, 1000000 do t[i * 7 + 0.5] = i end
        collectgarbage()
        print(math.floor(collectgarbage("count")))
    """),
    ("str-200k", "interned short strings (the interpreter keeps these)", """
        local t = {}
        for i = 1, 200000 do t[i] = string.format("k%d", i) end
        collectgarbage()
        print(math.floor(collectgarbage("count")))
    """),
    ("tables-100k", "one table per element: header + array part", """
        local t = {}
        for i = 1, 100000 do t[i] = {i, i + 1} end
        collectgarbage()
        print(math.floor(collectgarbage("count")))
    """),
    ("closures-100k", "closures over an upvalue: function objects", """
        local t = {}
        for i = 1, 100000 do local x = i; t[i] = function() return x end end
        collectgarbage()
        print(math.floor(collectgarbage("count")))
    """),
    ("mixed-50k", "strings in the array part, not interned", """
        local t = {}
        for i = 1, 50000 do t[i] = ("x"):rep(20) .. i end
        collectgarbage()
        print(math.floor(collectgarbage("count")))
    """),
]


def run(exe, path):
    r = subprocess.run([exe, path], capture_output=True, text=True, timeout=600)
    out = r.stdout.strip().splitlines()
    if r.returncode != 0 or not out:
        return None, (r.stderr.strip().splitlines() or ["no output"])[-1]
    try:
        return int(out[-1]), None
    except ValueError:
        return None, "unparsable output: " + out[-1][:80]


def main(argv):
    want = None
    if len(argv) > 1 and argv[1].isdigit():
        want = int(argv[1])
    if not os.path.exists(WUA):
        sys.exit("no build/wf.exe: run `make wf` first")
    if not os.path.exists(REF):
        sys.exit("no lua54ref.exe: the reference interpreter is missing from the repo root")

    fails = 0
    print(f"bound: Wua <= {BOUND:.2f} x reference, per case\n")
    print(f"{'case':<14} {'wua':>10} {'ref':>10} {'ratio':>7}  what is counted")
    tmp = tempfile.mkdtemp(prefix="mempor-")
    for i, (name, why, body) in enumerate(CASES, 1):
        if want is not None and i != want:
            continue
        path = os.path.join(tmp, name + ".lua")
        with open(path, "w") as f:
            f.write(body)
        wua, werr = run(WUA, path)
        ref, rerr = run(REF, path)
        if wua is None or ref is None:
            # A case that cannot run is reported, not skipped: a memory gate with silent
            # holes is the thing this file exists to replace.
            fails += 1
            print(f"{name:<14} {'FAIL':>10} {'FAIL':>10} {'-':>7}  "
                  f"wua: {werr or 'ran'} / ref: {rerr or 'ran'}")
            continue
        ratio = wua / ref if ref else float("inf")
        bad = ratio > BOUND
        fails += bad
        print(f"{name:<14} {wua:>10} {ref:>10} {ratio:>7.3f}  {why}{'  <-- over' if bad else ''}")
    print()
    if fails:
        print(f"{fails} case(s) over the bound")
        return 1
    print(f"all {len(CASES) if want is None else 1} case(s) within {BOUND:.2f}x")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
