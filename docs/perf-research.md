# Performance research: where Wua's 300-450x goes, and what the literature says closes it

Measured on this host (RTX 4050 laptop, Ryzen 5 8645HS) against PUC Lua 5.4.8 built
without a JIT (`lua54ref.exe -v` reports `Lua 5.4.8 ... PUC-Rio`, `jit` is nil).
Reproduce with `tests/bench.lua` on both engines; numbers are self-timed with `os.clock`.

## 1. Our own profile, first (measure before theorising)

> **Historical (AST evaluator era).** Every ratio in this section and in section 3 was measured
> before the register VM became the default. The current numbers are in the last section,
> "Per-operation ratios, re-measured"; the 130-450x figures below describe `wb_lv_eval.c`, which
> `WUA_VM=0` still selects. They are kept because the analysis of *why* a name-lookup interpreter
> loses is what motivated the VM.

| bench | iterations | PUC 5.4.8 | Wua | ratio |
|---|---|---|---|---|
| loop (numeric for, `s=s+i`) | 2,000,000 | 0.006 s | 1.724 s | **287x** |
| call (`f(x)` per iteration) | 1,000,000 | 0.013 s | 4.827 s | **371x** |
| upvalue (`inc()` mutating an upvalue) | 1,000,000 | 0.011 s | 4.986 s | **453x** |
| table (write then read 200k) | 200,000 | 0.004 s | 0.579 s | **145x** |
| method (`o:m(x)`) | 300,000 | 0.004 s | 1.741 s | **435x** |
| closure (`function() return i end`) | 100,000 | 0.012 s | 1.588 s | **132x** |
| string (`s = s .. "x"`) | 20,000 | 0.034 s | 0.151 s | 4.4x |
| sort (`table.sort`, 20k) | 20,000 | 0.004 s | 0.050 s | 12.5x |

The shape of that table is the whole diagnosis:

* Everything that costs a **name lookup or a call** is 130-450x slower.
* Everything whose work happens **inside a C helper** (string building, `table.sort`) is
  within one order of magnitude, and string is within 4.4x.

So the library is not the problem and micro-optimising C helpers will not move the needle.
The per-operation overhead is the problem: every local read is a string-keyed hash probe
through a scope chain, and every call rebuilds an environment. PUC, by contrast, reads a
local with a single indexed load from a stack frame (Bendersky's micro-VM result -- 25%
for dispatch alone -- is small compared with that).

## 2. What the literature says, with numbers

**Register machines beat stack machines on execution, and Lua is deliberately
register-based.** Lua has used a register VM since 5.0, with a stack only for activation
records (`The Implementation of Lua 5.0`, JUCS 11(7)). A recent survey with two
purpose-built VMs measures the register machine at **20.39% less execution time** on
average (Fang & Liu, *A Performance Survey on Stack-based and Register-based Virtual
Machines*, arXiv:1611.00467). 20% is the *floor* for this choice, not the prize: the
prize is that a local becomes an index instead of a hash.

**Dispatch matters less than representation.** Computed goto (`&&label` tables) is worth
**15-20% in CPython** and 25% in a micro-benchmark (Bendersky, *Computed goto for
efficient dispatch tables*, 2012). Worth having -- it is nearly free in a C interpreter --
but it cannot recover 300x. It is the last 20%, not the first 20x.

**Specialisation is the biggest post-VM win.** CPython 3.11's specialising adaptive
interpreter is **10-60% faster, 1.25x on average** over 3.10 on the standard suite
(`What's New In Python 3.11`; PEP 659). Dynamic superinstructions and replication reach
**up to 4x** in the Cacao JVM interpreter (TU Wien), and *Multi-Level Quickening: Ten Years
Later* reports **up to 5.5x for CPython** (arXiv:2109.02958). These are the techniques that
turn "a bytecode VM at parity" into "faster than PUC".

**A JIT is a different league, and not the next step.** LuaJIT runs standard benchmarks
**about 7x faster than the standard interpreter and uses about 7x less energy**
(*The Green Side of the Lua*, arXiv:2601.16670). That is the ceiling if a tracer is ever
built; it is also a multi-year project and not required for "best Lua replacement".

## 3. The plan this implies, in gate order

1. **Cells keyed by declaration** (docs/plan-variable-cells.md, steps 2c-2d). Locals
   become pointer dereferences instead of hash probes. This is the prerequisite for
   everything below and is already half-built: parse-time declaration ids exist for all
   five binding sites (items 209-213, 219).
2. **Compile the AST to register bytecode, and run that.** Registers live in the frame
   array, so `GETLOCAL A` is one load; calls push a frame instead of building an
   environment. This is the 100x-class change and the only route to parity -- an AST
   walker with dynamic scopes cannot get there by being tuned.
3. **Computed-goto dispatch** in the VM loop: 15-20% for a day of work.
4. **Inline caches / quickening** for global reads, field reads and method calls: the
   1.25x-to-5.5x band, and where our `call`/`method`/`upvalue` numbers say the remaining
   time is.
5. **NaN boxing** for value size (memory, and a few percent of speed), only once the VM
   exists and the memory profile justifies it.

The AST evaluator stays, deliberately: it is the **conformance oracle**. Compile and
interpret both, run the official suite against both, and any disagreement is a compiler
bug. That is how the bytecode path gets adopted without risking the 19 files that pass
today, and it is the same "two engines, diff the output" discipline the rest of this work
has used.

## 4. What not to do

* Do not micro-tune the AST evaluator. Its cost is structural: 287x on a numeric loop is
  not a tuning problem.
* Do not start with computed goto. 20% of an AST walker is still 200x behind.
* Do not add a JIT before the VM is at parity; a tracer over an AST walker has nothing to
  trace.

## Re-measured after the conformance work (tests/bench.lua, PUC 5.4.8 = lua54ref.exe)

Wall clock for the whole file: AST **34.4 s**, `WUA_VM=1` **0.4 s**, PUC **0.1 s**.

    case      wua-vm     PUC       ratio
    loop      0.029      0.006     4.8x
    call      0.039      0.015     2.6x
    upvalue   0.031      0.011     2.8x
    table     0.033      0.004     8.3x   <-- worst
    method    0.020      0.005     4.0x
    closure   0.031      0.012     2.6x
    string    0.080      0.036     2.2x
    sort      0.011      0.004     2.8x
    global    0.024      0.011     2.2x
    field     0.039      0.023     1.7x

Against the original AST baseline (287x-453x on name/call shapes) the VM is now within
2-8x of the reference C implementation. The ranking says where to look next:

  1. `table` at 8.3x -- the constructor/`t[i]=v` path has no inline cache; `SETFIELDK` does a
     full hash lookup every time (GETFIELDK already has an IC).
  2. `loop` at 4.8x -- still two instructions per increment where PUC has one (ADD with a
     constant operand), i.e. the immediate-operand forms from docs/lilypads.md are not in.
  3. `method` at 4.0x -- the object/self shuffle costs a register copy per call.

## Table lookups: six divisions removed, and where the time actually goes (measured)

VM benchmark (WUA_VM=1, 300k calls / 100k table ops, os.clock), ours vs lua54ref:

    call empty()   0.067 us   (ref 0.010)      add3      0.067  (0.013)
    t[i] = i       0.120 us   (ref 0.010)      t[i] read 0.070  (0.000)
    overwrite      0.063 us   (ref 0.007)      bare loop 0.023  (0.003)

`tfind`/`tgrow`/`wb_lv_table_set` all took `% t->cap` (a 32-bit division per probe). `cap` is always a
power of two (tgrow doubles from 16), so all six sites are now `& (cap-1)`; `valhash`/`keyeq` also got an
`WB_LV_INT` fast path that skips `num_canon`. Measured effect: t[i]=i 0.140 -> 0.120 us, overwrite
0.067 -> 0.063, read unchanged at 0.070. Suite 25/25 both executors.

CONCLUSION, so the next attempt does not repeat this: the hash is NOT the bottleneck. A read that is a
single hash hit costs 0.070 us while the bare loop around it costs 0.023 -- i.e. ~50 ns is spent in the
VM's dispatch and operand lifting for one instruction, not in the table. The same holds for the call gap
(0.067 vs 0.010): call overhead is dispatch, not the frame itself. Anything that chases table or hash
micro-costs further is wasted work; the win has to come from the dispatch loop (specialising the hot
N_INDEX/N_ASSIGN/N_CALL paths, or a compact opcode stream instead of re-dispatching on AST node types).

## External corpus (benchmarks game): where the time and the memory actually go

Measured against `lua54ref` on the same programs, same machine, VM path:

    program          ours        reference   output
    nbody  (N=?)     0.02 s      0.01 s      byte-identical
    binary-trees 8   0.63 s      0.21 s      byte-identical (needs io.popen + arg[-1])
    fannkuchredux 7  0.29 s      0.04 s      byte-identical
    spectralnorm 100 2.21 s      0.04 s      identical number
    spectralnorm 200 10.81 s     0.13 s      identical number
    spectralnorm 1000  FAILED ("not enough memory", line 7, after 59 s)   reference 1.44 s

spectralnorm is the diagnostic one: it is a pure nested-loop of function calls (A(i,j) three
arithmetic ops), so its cost is exactly the per-call figure already measured -- 0.067 us against the
reference's 0.010 -- multiplied by 10^6 calls. It is not a float problem, and not a hash problem.

MEMORY, measured directly: `collectgarbage("count")` after 200 k integer inserts `t[i]=i` reports
81,997 KB -- 410 bytes per entry -- against 19,281 KB on the AST path. Empty calls do NOT leak (200 k
calls grow 3,137 KB, and one collectgarbage() returns it to 29 KB), so the growth is table storage:
wb_lv_kv slots are wide AND every growth generation's array stays in the arena (the total is the sum of
all generations, roughly 2x the final array). spectralnorm-1000 then dies of it.

Next two items, in order of payoff:
  1. table storage: free the old generation instead of leaving it in the arena, and consider a compact
     slot (the value tag is already there; the array part PUC keeps for 1..n is what makes it 10 ns/op
     and ~24 B/entry);
  2. the dispatch loop, as recorded above -- it is the same cost that makes calls 6-8x slower.

## Table slots: 80 -> 72 bytes, 50% -> 75% load (measured effects)

`wb_lv_kv` was `wb_lv_value k, v; int used, tomb, cm, dead;` = 80 bytes. The four flags are now one
packed bitfield (`unsigned used:1, tomb:1, dead:1, cm:4`), 72 bytes, and the grow threshold moved from
`count*2 >= cap` to `count*4 >= cap*3` (75% load). Measured: `t[i]=i` x200k goes 81,997 KB ->
73,747 KB of collectgarbage("count"); overwrite 0.063 -> 0.057 us, insert 0.120 us unchanged, read
0.070 unchanged. Suite 25/25 both executors.

Still OOM: spectralnorm at N=1000 (61 s, "not enough memory") where the reference takes 1.44 s; N=300
completes in 26.8 s. The remaining exponent is NOT the slot: it is that every growth generation's array
stays in the arena (sum of generations ~2x the live array) AND every call allocates its frame env
(env = 120 bytes) from the same arena, which never returns memory. 10^6 calls therefore exhaust it
regardless of slot size. The fix is frame/env REUSE (a free list per frame shape) plus freeing the old
table generation, not more slot squeezing -- slot squeezing has now been measured as worth ~10%.

## FAILED EXPERIMENT, recorded: initial bucket count 16 -> 4

Rationale: most tables are a call frame's params plus a few locals, and 16 slots x 72 bytes x two tables
per call is what fills the arena in a 10^6-call loop. Measured on its own it looked good -- the AST path's
200 k empty calls went 448 KB -> 128 KB, table inserts 19,870 -> 17,053 KB -- but it turned files.lua
RED on BOTH executors:

    files.lua:567: attempt to load a text chunk (mode is 'b')

and reverting the one line makes files.lua pass again. So a table's INITIAL BUCKET COUNT decides whether
`load` reports a text chunk as binary -- i.e. something on that path depends on bucket layout (iteration
order of a small table is the plausible mechanism; not yet proved). Reverted; suite 25/25 both executors.
Whoever retries this must find that dependency first, because shrinking the first generation is the
obvious per-call memory win (3.5x on the AST path).

spectralnorm-1000 still OOMs (75.8 s) while the reference needs 1.44 s: the arena never returns memory
and every call allocates its frame env (120 bytes) plus two tables. The real fix remains env/table
REUSE, which needs a captured-scope flag so a closure that captured a frame does not get it recycled.

## Narrowing the 16->4 bucket failure (two hypotheses killed)

Ran the same probe on a 16-slot build and a 4-slot build:

  * table insert/delete/grow integrity (40 shapes: m keys, delete every other, add 3 more, then check
    every survivor, every deletion and every addition, plus a `pairs` count): IDENTICAL on both builds --
    no lost writes, no resurrected tombstones. So it is not table corruption;
  * the files.lua:562-570 pattern in isolation (`io.output(io.open(f,"wb"))`, `io.write(string.dump(f))`,
    `io.close()`, then `loadfile(f, "b", {})`): identical on both builds, dump_len = file_len = 53 and
    loadfile returns a function.

So the failure is state-dependent: it needs the EARLIER part of files.lua (the io stream registry is the
prime suspect -- if handle lookup goes through a table, bucket layout changes its iteration order and a
stale entry can be picked). That is where to look next; the 3.5x per-call memory win behind it is still
worth having.

## The 16->4 failure, localised to a single read

Instrumented loadfile to print `len`, the BOM/shebang `bias` and the first bytes of every chunk it reads
(WUA_LFDBG), then ran files.lua on both builds:

    16-slot: ... len=53 bias=0 bytes=1b4c7561 ("\x1bLua" -- a real dump)      -> loadfile succeeds
     4-slot: ... len=53 bias=0 bytes=1b4c7561  ... then len=0 bias=0 bytes=   -> error at :567

The last load under the 4-slot build reads an EMPTY file. So the dump was written somewhere else and the
path was re-created empty afterwards: `io.output(io.open(file,"wb"))` + `io.write(...)`, where the write
did not land on the handle io.output installed.

In ISOLATION the same two-block sequence (files.lua:553-559 then :562-570, including the same os.tmpname
path, remove, re-create) passes on BOTH builds -- block2 size=53, loadfile=function. So it needs
files.lua's earlier state: something opened during the io tests is still around and, with a different
bucket layout, wins the "current output" lookup (or a stale handle's flush/close lands between the
truncate and the write).

That is the precise next probe: print the handle io.output stores and the handle io.write uses, for both
builds, in the failing run.

## ...and the vanished write does not go to stdout either

Checked where the missing dump went under the 4-slot build: files.lua's own stdout for the whole run is
22 bytes and contains no `\x1bLua` signature at all. So `io.write(dump)` neither wrote the file nor fell
back to the console -- it went to a handle whose `f` is not the one `io.open(file,"wb")` returned.
`i_write` resolves the destination through `default_out(L)` (the `__wua_stdout` global), while
`i_output` stores the handle there -- so on the failing run those two disagree, and the most likely
mechanism is a STALE `__wua_stdout` from the earlier io section (its `f` slot already zeroed by a close,
which fwrite on a closed FILE* silently swallows).

Next probe, exact: print the FILE* `i_output` stores and the FILE* `default_out` returns at each
`io.write` in that section, on the 4-slot build. Nothing else in this investigation is worth reopening
until that is answered.

## FAILED EXPERIMENT, recorded: recycling call-frame scopes

Hypothesis: each call allocates an `env` (208 B) plus two tables (8 slots and 4 slots, ~1 KB together),
so 10^6 calls is a gigabyte -- that arithmetic is the spectralnorm OOM, and recycling would make it zero.

Tried: `env` gained `captured` + `fnext`, `wb_lv` gained a `free_env` list, `new_env` popped from it and
`wb_lv_table_reset`-ed the tables in place (memset buckets, `count = 0`, `ver++` so inline caches miss),
`env_pop` pushed back anything with no closure pointing into it, and closure creation marked the whole
`fn->defining` chain captured.

Result: locals.lua and calls.lua stayed GREEN, closure.lua TIMED OUT -- a recycled scope was still
reachable, so a closure saw another frame's locals and a loop never terminated. Marking only the N_FUNC
chain is not enough: closures also come from load/string.dump, coroutine.wrap, C-level natives, the
bytecode VM's own frames, and any box (`boxv`) a captured name lives in -- and a table reset while a box
pointer is still live is silent corruption, not a crash. Fully reverted; tree identical to the pre-attempt
commit, suite 25/25 both executors.

Whoever retries this: the invariant to prove is "no pointer into this env survives its scope", and it
must be established for EVERY closure-creation path plus coroutine frames before a single env is reused.

## Per-call cost is FIXED, not per-parameter (measured)

z_cc.lua, 300k iterations each, same machine, ours = WUA_VM=1:

    call0     PUC 0.017 us   ours 0.143 us
    call2     PUC 0.020 us   ours 0.150 us
    call3     PUC 0.023 us   ours 0.153 us

(each figure includes one enclosing harness call, so ours is ~70 ns per call.)

Three more parameters cost ours 10 ns but cost PUC 6 ns -- i.e. binding is NOT where our 8x lives. The
cost is flat per call, so it is the VM prologue/epilogue and the dispatch entry, not arguments. That
retargets the work: stop looking at parameter handling, profile `bc_run_body`'s entry (root publishing,
register clear, proto fetch, hook check) and the first dispatch.

Also noted for the record: the micro-benchmark printed nothing past `call3` under both builds because the
harness's later cases (`t:f`, `math.floor`) were cut by my own output slice, not by an error.

## WIN: the per-call debug env lookup (1.43 -> 1.17 us/op on the call bench, 18%)

`bc_run_body` began every call with

    if (wb_lv_env_cached("WUA_BCDBG") && p->nparams > 0) fprintf(...)

The `&&` does not help: the left side is evaluated FIRST, so every single call did an env/string lookup
before it could discover that debugging is off. Cached in a `static int` like `bc_prof` already was.

Measured on probes/zz_cc.lua (300k iters, harness call included, WUA_VM=1):
call0 0.143 -> 0.117 us, call2 -> 0.107, call3 -> 0.110. -O1 and -O2 measure the same 0.117, -O3 0.110,
so this is not a build-flag artefact. Suite 25/25 both executors; benchmarks-game nbody 5000,
fannkuchredux 7, binarytrees 8 and spectralnorm 100 all still byte-identical.

## Why three of the four benchmarks never touch the VM (measured, WUA_BCDBG)

Timings after the prologue fix, ours (WUA_VM=1) vs PUC:

    nbody 10000           0.13 s   / 0.02 s     (6.5x)
    binarytrees 12        2.14 s   / 1.50 s     (1.4x)
    spectralnorm 300     34.65 s   / 0.17 s     (204x)
    fannkuchredux 9      19.11 s   / 0.10 s     (191x)

All four outputs are identical, so this is speed only. WUA_BCDBG says why the two 200x outliers are
outliers:

    nbody.lua         BC: compile=1 ncode=192   ran, unsupported=0        <- VM all the way
    binarytrees.lua   BC: FIRST refusal node type 7  (line 51) nloc=12    <- AST
    spectralnorm.lua  BC: FIRST refusal node type 7  (line 43) nloc=10    <- AST
    fannkuchredux.lua BC: FIRST refusal node type 2  (line 43) depth=1    <- AST

node 7 is N_NAME and node 2 is N_FALSE. `io.write(string.format(...))` at spectralnorm's last line is
where the N_NAME refusal lands, and binarytrees' is at line 51. So the 200x is not the interpreter's
quality: 3 of 4 programs never enter it, and run on the AST evaluator at ~6 us per call.

Two minimal repros, both found while narrowing this, both REAL BUGS in the opt-in VM:

    -- (1) miscompile: prints nothing, errors "attempt to perform arithmetic on a nil value"
    local N=3 local u,v = {1},{1} local vBv,vv = 0.0,0.0
    for i=1,N do local ui,vi = u[i],v[i] vBv = vBv + ui*vi vv = vv + vi*vi end
    print(vBv, vv)          -- reference: 1.0  1.0

    -- (2) refusal: a for-body that reads an outer local by name after a multi-name local
    local N=3 local u,v = {1,2,3},{1,2,3} local vBv,vv = 0,0
    for i=1,N do local ui, vi = u[i], v[i] vBv = vBv + ui*vi vv = vv + vi*vi end
    io.write(string.format("%0.9f\n", math.sqrt(vBv/vv)))

Single-name locals in a loop body compile fine (v1/v3/v4 probes), so the trigger is the two-name
`local a, b = expr, expr` inside a loop body. Fixing these two is worth more than any further micro-
optimisation of the dispatch loop: it is the difference between 204x and whatever the VM does on nbody.

### CORRECTION to the section above

The "miscompile" repro was MY bug, not the VM's: `local u,v = {1},{1}` with N=3 makes `u[2]` legitimately
nil, and PUC raises the same error. With correctly sized tables the loop is byte-identical on PUC, the VM
and the AST (3.0 3.0). Retracted; no VM arithmetic/multi-local bug was ever demonstrated.

What IS real, and is now pinned exactly: `N_CALL` refuses when the LAST argument is a call whose OWN last
argument is a call/method -- `f(g(h(x)))` -- via an explicit `deep` scan. Minimal proof:

    d2  ... loop ... print(vBv, vv)                              BC: compile=1  (VM)
    t7  ... loop ... io.write(string.format("%0.9f", math.sqrt(vBv)))   FIRST refusal node 7
    t9  ... loop ... local x = math.sqrt(vBv) io.write(string.format("%0.9f", x))  compile=1
    t2  print(string.format("%0.9f", 1.0))                       compile=1  (two levels fine)

The runtime already has the machinery for it: BC_CALLALL publishes its result count (`last_n`) and
BC_CALLVAR with c=1 consumes it, which is exactly how the one-level case `f(g(x))` is compiled today.

Attempted fix: a recursive `compile_args(s, call, base, &expand)` replacing the refusal, dedented from
the existing one-level block. It compiled (t7/t10 went from refusal to compile=1) but
`f(g(h()))` returned 1 value where PUC returns 4, and t7/t10 then failed at RUNTIME -- the inner
CALLALL's count did not chain through two levels of CALLVAR. Reverted; suite 25/25 both executors.
Next attempt must propagate the inner result count explicitly (fixed args + the inner CALLALL's `last_n`
must both reach the outer CALLVAR), not rely on a single `last_n` slot.

### Second attempt, and the exact missing piece

Reworked the recursion to pick the right opcode per level (CALLALL when the inner call has no expansion,
CALLVAR(c=1) when it does). That made t7/t10 compile AND run correctly (1.732050808, matching PUC), so the
compiler side of the chain is right. It is still wrong for MULTI-VALUE chaining, and the reason is in the
VM, not the compiler:

    L_CALLVAR: ... vm_unpack(r, &R[a], 1); NEXT();

CALLVAR keeps exactly ONE result and never updates `last_n`, so a second CALLVAR above it reads a STALE
count. Measured on `f(g(h()))` where h returns 3 and g returns select('#',...): PUC prints 1, this build
printed 1 1 1, and `(...)(h())` gave 2 against PUC's 3. Silent wrong values -> reverted again; suite
25/25 both executors, tree clean.

To land this properly, CALLVAR needs an "expand" mode (keep ALL results and publish `last_n`, exactly what
L_CALLALL does today) and the compiler must emit that mode for every level of the chain. That is a VM
opcode-semantics change plus a compiler change, which is why it is not being rushed here: the refusal it
removes is worth 200x on three benchmarks, and shipping it half-right would silently truncate results in
programs that nobody would think to test.

### Third attempt: correct values, but a 6x perf trap and one suite regression

Implemented the whole chain (CALLVAR expand mode that keeps all results and republishes `last_n`, a
c=7 mode for "args = varargs, results expand", the recursive compiler, and `return f()` /
`return a, f()` compiled through it). Multi-value behaviour then matched PUC exactly:

    f(g(h()))                     1        (PUC 1)
    (function(...) ...)(h())      3        (PUC 3)
    return select('#', ...)       3, 0, 3  (PUC 3, 0, 3)   <- was 1, 1, 3 on the clean tree
    format("%s%s%s", three())     abc      (PUC abc)
    t7 io.write(format(... sqrt()))   1.732050808 (PUC same)

Two reasons it is NOT shipped:

  * PERF: the expand path went through wb_lv_call_value (the general call path) because only it reports
    how many values came back. spectralnorm then COMPILED (ncode=103) and ran in 158 s -- 4.6x SLOWER than
    falling back to the AST (34.65 s), and nbody went 0.13 s -> 0.88 s. Any expand mode MUST use the VM
    fast path (bc_run + expand of the returned MULTI) or the "fix" makes the benchmarks worse.
  * CORRECTNESS: errors.lua:528 fails under WUA_VM=1 with the change (25/25 -> 24/25). Unresolved.

Reverted; suite 25/25 both executors at the pre-attempt commit.

SEPARATE, PRE-EXISTING BUG confirmed on the clean tree, worth fixing on its own: `return f()` truncates
to one value in the VM.

    local function f(...) return select('#',...) end
    print(f(1,2,3))   -- PUC 3   clean tree 1
    print(f())        -- PUC 0   clean tree 1

`return f()` and `return a, f()` must compile as CALLALL + RETVAR(c=2); today the single-value case falls
through the generic path and reads one register.

### The real blocker is not the compiler: the VM records NO call frames

With the expand mode moved onto the VM fast path (`bc_run` + a MULTI expand, no `wb_lv_call_value` in
the hot path), the nesting work gave PUC-identical values AND compiled errors.lua for the first time.
errors.lua then failed at :528, and the reason is worth more than the fix:

    local function auxy(n) if n > 0 then auxy(n-1) else error("x") end end
    xpcall(auxy, debug.traceback, 6)      PUC: 2,2,2,2,2,2,2,2,4
                                          AST: 2,2,2,2,2,2,2,2,4
                                          VM : 4            <- one frame, no stack

The VM never pushes `L->frames[]`/`L->cframes[]` for a bytecode call -- the AST path does it at its call
site -- so every traceback under WUA_VM=1 is `--- frames (0) ---`. That is also why our VM error output
has always shown "--- frames (0) ---". Every program that uses debug.traceback, xpcall with a handler, or
error levels is wrong on the VM today, independently of any benchmark.

So the order of work is: (1) record frames for bc calls, (2) then let more chunks compile. Landing the
compiler fix first would turn a performance fallback into a correctness regression, which is exactly what
the errors.lua red proved.

### After the frames fix: values right, errors.lua still red, and the compiled code is SLOW

Re-applied the whole chain on top of VM frames (commit aa736dd). Multi-value behaviour matches PUC on
every probe (3/0/3; 1; 3; abc; 1.732050808). Still not shippable, for two measured reasons:

  * errors.lua:528 still fails under WUA_VM=1 (24/25), even with frames. Unresolved.
  * spectralnorm now COMPILES (ncode=103) and takes 154-155 s at N=300, against 34.65 s for the AST.
    The VM->VM fast path is NOT the problem any more: the inner loop's call is a plain BC_CALL
    (disassembly: `18 CALL a=16 b=2`), 11 instructions per iteration, maxregs=27. So the pathology is
    somewhere else and must be found before this ships -- 43 us per call is far beyond even the general
    call path's 1.7 us.

Reverted again; suite 25/25 both executors. The next probe is to count BC_CALL vs vmfast vs slow on a
small N and find what makes one call cost ~40 us.

## SHIPPED: nested-call expansion in the VM compiler (spectralnorm 26.19 s -> 0.68 s)

The chain finally lands. What it took, in order:

  1. `compile_args` -- a recursive argument-list compiler (replaces the `deep` refusal that rejected
     `f(g(h(x)))` outright).
  2. `BC_CALLVAR` modes c=2 (args = nfixed + the previous call's results) and c=7 (args = nfixed + the
     frame's varargs), both keeping ALL results and republishing the count, so each level of a chain hands
     its count upward.
  3. VM fast paths for CALLALL/CALLVAR expand: `wb_lv_bc_run` + `vm_expand` of its MULTI result, NOT
     `wb_lv_call_value` -- the general path made spectralnorm 4.6x slower than the AST when the compiler
     first started emitting these opcodes.
  4. `return f()` / `return a, f()` compile through the same helper (they truncated to one value before:
     `return select('#', ...)` answered 1 for three arguments).
  5. Frames: the chunk's frame is already pushed by wb_lv_run, so the ROOT bc run skips pushing another
     (`bc_root_noframe`), and VM frames now record `fnames` too.

Results on the external corpus (same machine), all outputs identical to PUC:

    spectralnorm 300    26.19 s -> 0.68 s     (PUC 0.10 s;  was 204x, now 6.8x)
    spectralnorm 1000   OOM     -> 8.39 s     (PUC 1.11 s;  correct answer for the first time)
    binarytrees 12       2.14 s -> 1.67 s     (PUC 0.36 s)
    nbody 10000          0.13 s -> 0.15 s     (PUC 0.09 s)
    fannkuchredux 9     18.76 s (unchanged -- STILL REFUSED, node type 2 at depth 1)

Suite 25/25 on BOTH executors, including errors.lua, whose traceback-line check (:528) now passes.

Remaining divergence, recorded: traceback ROWS are named differently from PUC -- we print
"in function <file:2>" where PUC prints "in upvalue 'auxy'", and the handler row says 'traceback' where
PUC says 'error'. Line numbers agree, which is what the suite checks, so this is a naming gap, not a
stack-shape one.

Next: fannkuchredux's refusal is a different cause (node 2 = N_FALSE reported at depth 1).

## SHIPPED: `repeat` loops were never compiled at all (fannkuchredux 18.76 s -> 0.92 s)

`N_REPEAT` compiled `e->e1` as the body and `e->e2` as the condition, but the PARSER stores the opposite
(wb_lv_parse.c:882-883: `e2 = parse_loop_body(...)`, then `e1 = parse_expr()` for the `until`). So the
compiler tried to compile the CONDITION as a statement, hit `default: bc_err`, and every `repeat` loop in
existence fell back to the AST. Proof, on the old build: `while i<3 do` compiles (`compile=1`), and
`repeat i=i+1 until true` / `until i>=3` / `until false` all refuse with the condition's own node type
(1 / 13 / 2) as the reported cause.

Fixed by reading the fields correctly. Now:

    repeat i=i+1 until true          compile=1  prints 1
    repeat ... until i>=3            compile=1  prints 3
    repeat ... break ... until false compile=1  prints 3
    fannkuchredux 9 (repeat-built)   compile=1  8629 in 0.92 s   (PUC 0.10 s; was 18.76 s)

Suite 25/25 on BOTH executors. External corpus now, all outputs identical to PUC:

    fannkuchredux 9     0.92 s   (PUC 0.10)    was 18.76 s / refused
    spectralnorm 300    0.71 s   (PUC 0.10)    was 26.19 s
    binarytrees 12      1.65 s   (PUC 0.34)    still refused at node 7
    nbody 10000         0.13 s   (PUC 0.02)

## binarytrees' refusal: a trailing METHOD call, not a plain call

Narrowed by editing the benchmark itself: replacing its `io.popen(...)` line with any simpler form makes
the chunk compile (b1/b2/b3 all `compile=1`). The exact refusal trigger is

    handles[i+1] = io.popen(("%s %s %d %d %d %d %d"):format(arg[-1], arg[0], N, children, depth, cs, ce))

i.e. a call whose last argument is a METHOD call that itself expands. `compile_args` handles a trailing
N_CALL but bails on N_METHOD (`f(s:format(...))`).

Attempted: `compile_args_at()` with an explicit argument base plus a method-call branch (receiver in
`ar`, GETFIELDK for the method, MOVE `ar+1` for self, args from `ar+2`). Builds, keeps the multi-value
probes correct, but binarytrees then dies with 0xC0000005 -- so the receiver/method register discipline in
that path is wrong somewhere. Reverted; suite 25/25 both executors.

For whoever retries: compare against the working N_METHOD code in `expr()` (which compiles a method call
into `base`/`base+1` and then sets `nextreg = base + 2`); the difference is that the expanding variant must
let the LAST argument's own call occupy the registers above `base+2` and publish its count.

## SHIPPED: trailing METHOD calls expand (binarytrees 1.65 s -> 0.33 s, PUC 0.35 s)

The last refusal in the benchmark set was `io.popen(s:format(...))`: a call whose final argument is a
METHOD call that expands. `compile_args` handled a trailing N_CALL and bailed on N_METHOD.

Fixed by mirroring `expr()`'s N_METHOD register discipline exactly rather than inventing one: the receiver
is computed INTO `ar+2` (its own temporaries live above), the method lands in `ar`, `self` in `ar+1`, and
the arguments start at `ar+2` (the receiver's slot is recycled after the MOVE). The first attempt put the
receiver in `ar+1` and segfaulted -- putting the object between fn and the argument vector feeds `self`
twice.

`compile_args_at(s, call, argbase, &expand)` now takes the argument base explicitly, so a method call can
compile its args from `ar+2` while `compile_args()` keeps the old `base+1` behaviour for plain calls.

All four benchmarks now compile and run on the VM, outputs identical to PUC:

    binarytrees 12      0.33 s   (PUC 0.35 s)   was 1.65 s, refused at compile time
    fannkuchredux 9     0.94 s   (PUC 0.10 s)   was 18.76 s
    spectralnorm 300    0.69 s   (PUC 0.10 s)   was 26.19 s
    nbody 10000         0.13 s   (PUC 0.02 s)

Suite 25/25 on BOTH executors. binarytrees matching PUC is the first benchmark where we are at parity or
better; the remaining gap is per-call cost (fannkuchredux/spectralnorm ~7-9x, nbody ~6x).

## SHIPPED: `s = s + i` compiles in place; NEXT() fast path trimmed

Two measured dispatch wins after the compile fixes:

  * `x = <safe value>` into a plain LOCAL now compiles STRAIGHT into the local's register
    (`ADD s, s, i` instead of `MOVE t,i; ADD t,s,t; SETLOCAL s,t`). `le_safe_inplace()` allows only
    values that write their destination last -- constants, name reads, unary, arithmetic -- because a call
    or table constructor needs the registers above the destination for its operands.
  * NEXT() no longer re-reads `L->curline` every instruction (a local `lastline` mirror), the bounds
    check is `__builtin_expect`, and the profiler/probe tests collapsed into ONE `bc_slow` flag instead of
    two global loads.

Measured, 5M-iteration loop bodies (probes/zz_ops.lua):

    int add    0.094 -> 0.065 s   (PUC 0.015)
    mul+add    0.123 -> 0.096 s   (PUC 0.022)
    float add  0.168 -> 0.149 s   (PUC 0.014)
    tbl read   0.350 -> 0.345 s   (PUC 0.047)
    if branch  0.282 -> 0.265 s   (PUC 0.026)

Suite 25/25 both executors; benchmarks unchanged to two decimals (they are call/table dominated, not
arithmetic dominated): binarytrees 0.33 s (PUC 0.34), spectralnorm 300 0.68 s (PUC 0.10),
fannkuchredux 9 0.93 s (PUC 0.10), nbody 0.13 s (PUC 0.06).

Also measured and NOT the problem: SETTOP's register clear is only ~20% of a loop body's cost (removing
it entirely: int add 0.091 -> 0.074 s), so the remaining gap is per-instruction work, not the GC window.

## SHIPPED: SETTOP clears only what is dirty (loop bodies 23-28% faster)

An empty `for` body compiled to MOVE + SETTOP + FORLOOP, and every SETTOP cleared the whole register
window up to `p->maxregs` (24+ stores per statement in a normal function). The compiler now tracks a
`dirty` high-water mark (highest register possibly written since the last SETTOP, updated in `emit()` and
reset by each SETTOP) and every SETTOP emission carries that bound; L_SETTOP clears `[a, b)` instead of
`[a, maxregs)`.

Measured, 5M iterations:

    empty loop   0.035 -> 0.029 s   (PUC 0.009)
    assign only  0.057 -> 0.044 s   (PUC 0.014)
    two adds     0.056 -> 0.041 s   (PUC 0.014)
    while empty  0.104 -> 0.101 s   (PUC 0.021)
    int add      0.061 -> 0.054 s   (PUC 0.015)
    mul+add      0.089 -> 0.083 s   (PUC 0.022)
    if branch    0.243 -> 0.231 s   (PUC 0.026)
    tbl read     0.328 -> 0.322 s   (PUC 0.047)

fannkuchredux 9: 0.93 -> 0.65 s. Suite 25/25 both executors.

Also measured: the FORLOOP per-iteration hook check (`L->hook_mask & 4`) costs ~1.6 ns in an
assignment loop and ~0 in an empty one, so it is not the empty-loop cost; the remaining 2.5x there is
the MOVE that materialises the control variable even when the body never reads it.

## SHIPPED: a SETTOP with nothing dirty is not emitted at all

Follow-up to the dirty bound: when `dirty == nextreg` there is nothing above the top to clear, so `emit()`
now DROPS the SETTOP instruction instead of emitting a no-op. In a loop body that was one dispatch per
iteration for zero work.

    assign only  0.044 -> 0.035 s   (PUC 0.014)
    two adds     0.041 -> 0.032 s   (PUC 0.014)
    int add      0.054 -> 0.048 s   (PUC 0.015)
    mul+add      0.083 -> 0.079 s   (PUC 0.022)
    if branch    0.231 -> 0.221 s   (PUC 0.026)
    empty loop   0.029 -> 0.027 s   (PUC 0.009)

Cumulative for this stretch (5M iterations, probes/zz_ops.lua): int add 0.094 -> 0.048, mul+add 0.123 ->
0.079, assign 0.057 -> 0.035, tbl read 0.350 -> 0.321, if branch 0.282 -> 0.221.

Benchmarks (best of 3): binarytrees 12 0.33 s (PUC 0.29), spectralnorm 300 0.66 s (PUC 0.10),
fannkuchredux 9 0.60 s (PUC 0.10), nbody 10000 0.12 s (PUC 0.02). Suite 25/25 both executors.

## SHIPPED: an unused loop variable costs nothing (empty loop 0.027 -> 0.013 s, PUC 0.009)

`for i=1,N do <body> end` always emitted a MOVE copying the control register into the body's visible
variable. The compiler now scans the body for that name (AST walk that INCLUDES nested function bodies,
because a closure can capture the loop variable) and skips the MOVE when nothing reads it.

    empty loop   0.027 -> 0.013 s   (PUC 0.009 -- near parity)
    two adds     0.032 -> 0.024 s   (PUC 0.014)

Correctness probes against PUC, all identical: `for i` accumulating (55), building a table (1,2,3),
nested loops (36), break (1), concatenation (123), and closures capturing the counter per iteration
(`f[1]() f[2]() f[3]()` -> 1 2 3). Suite 25/25 both executors.

Benchmarks (best of 3): binarytrees 12 0.32 s (PUC 0.25), spectralnorm 300 0.66 s, fannkuchredux 9 0.60 s,
nbody 10000 0.12 s.

## SHIPPED: BC_ADDI / BC_SUBI (a small-integer add is one instruction)

`i = i + 1` compiled to LOADINT + ADD (two instructions and a register for the constant). Two opcodes,
`BC_ADDI`/`BC_SUBI`, take a signed 8-bit immediate in the C field, so the load and its register
disappear. The compiler folds the pattern when the right operand is an integer literal in [-128,127].

    while empty  0.100 -> 0.081 s   (PUC 0.021)
    float add    0.134 -> 0.114 s   (PUC 0.014)
    tbl read     0.321 -> 0.300 s   (PUC 0.047)
    if branch    0.221 -> 0.215 s   (PUC 0.026)

Probes: `x = x + 1` -> 6, `x = x - 1` -> 4, `for k=1,3 do x = x + 1 end` -> 3 (all match PUC). Suite 25/25
both executors. Benchmarks (best of 3): binarytrees 12 0.32 s (PUC 0.25), spectralnorm 300 0.65 s,
fannkuchredux 9 0.58 s, nbody 10000 0.12 s.

Bug worth recording: the first version passed the immediate as `bx` instead of `c`, so ADDI added ZERO --
`x = x + 1` printed 5 and `while i<N do i=i+1 end` looped forever. The disassembler showing `bx=1` on an
instruction whose operand should be `c` was the tell; a disassembler that prints both fields caught it,
a runtime test alone would have said "infinite loop, cause unknown".

## SHIPPED: a frames that cannot allocate needs no root and no window clear

`bc_run_body` cleared the register window (memset of maxregs x 32 bytes) and published a GC root on EVERY
call. A proto that contains no call, table constructor, closure, concat or cell cannot allocate, so no
collection can run inside it: those two steps are dead work there. The compiler now sets `p->may_alloc` at
every allocating opcode and the prologue skips the clear and the root for the rest.

    call0  0.093 -> 0.085 us/op        (PUC 0.017)
    call1  0.090 -> 0.085
    call2  0.095 -> 0.086

Benchmarks (best of 3): binarytrees 12 0.33 s (PUC 0.30), spectralnorm 300 0.61 s (PUC 0.10) -- down from
0.66 -- fannkuchredux 9 0.58 s, nbody 0.12 s. Suite 25/25 both executors.

Safety: the guard is exact. A call is the only way this frame can trigger a collection (calls are exactly
what sets `may_alloc`), and the parameters are still written explicitly, with a missing argument as nil.

## Measurement hygiene: never pick the "newest" binary by name

Scratch binaries are named `wua_<tag>_<seconds % 10000>.exe`, so a lexicographic glob
(`sorted(glob('wua_final_*.exe'))[-1]`) picks by the RANDOM-LOOKING suffix, not by build time. That produced a
false 35x regression report (fannkuchredux 20.6 s against 0.68 s for the same tree) because the "newest" match
was actually an old experimental build that falls back to the AST -- it printed no `BC: ran` line, no proto dump
and no ENTER, which is the tell that the VM never ran at all.

Rebuilt from HEAD and timed properly:

    binarytrees  PUC 0.25 / VM 0.21      (we are faster)
    fannkuch 9   PUC 0.10 / VM 0.68      (6.8x)
    nbody 10000  PUC 0.03 / VM 0.13      (4.3x)
    spectralnorm PUC 0.30 / VM 0.28      (parity)

So the standing performance gaps are exactly fannkuchredux and nbody, not a cliff. Compare build TIMES, or keep the
path in the name, before drawing a conclusion from a timing.

### ...and the timing noise on this host is large

The same four benchmarks, same binary, five minutes later:

    binarytrees  PUC 0.31 / VM 0.36
    fannkuch 9   PUC 0.10 / VM 0.61
    nbody 10000  PUC 0.02 / VM 0.12
    spectralnorm PUC 0.11 / VM 0.67        (was 0.28)

spectralnorm moved 2.4x and binarytrees 1.7x between runs, so a single reading proves nothing at this scale.
Take the MINIMUM of at least five runs interleaved with the reference, report both, and never compare a number
from one session against a number from another.

## The array-access gap, measured in isolation

`zz_arr.lua` (in the bench scratch dir): fill 1000 integers, then 2M reads `s = s + a[i]`, then 200k writes
`b[i] = i*2`. Best of three:

    PUC 0.02 s      ours (VM) 0.09 s        4.5x

So the fannkuchredux/nbody gap is not arithmetic and not calls: it is INTEGER-KEYED TABLE ACCESS. Our table is a
single open-addressed hash (`wb_lv_table.e`, cap entries of {k, v, used, tomb, dead}) with no array part, so
`a[i]` costs valhash + probe + keyeq where PUC's costs two loads.

### Design for the fix (not started)

Keep the hash as the single source of truth -- `next`, the GC, `#t` and deletion all already depend on it -- and
add an INDEXED MIRROR beside it:

    struct wb_lv_table { ...; wb_lv_kv **aidx; size_t acap; unsigned agen; ... }

* `aidx[i-1]` points at the entry holding integer key i, for 1 <= i <= acap.
* A read of an integer key first tries `aidx[i-1]`, confirms the entry is live and still has that key, and
  returns its value. One bounds check, one pointer load, one compare -- no hashing.
* A write updates the hash entry as today and refreshes the pointer.
* A REHASH moves entries, so every pointer goes stale: bump `agen` and rebuild lazily (the mirror only has to be
  correct when the generation matches).
* Pointer mirror, not a value copy: 8 bytes per element instead of 32, and no second copy to keep in sync with
  the GC's marking.

Validation plan: the micro-benchmark above must drop to PUC's ~0.02, `files.lua:567` (the table-layout canary)
stays green, and the suite stays 25/25 -- and the mirror must be built ONLY for dense integer tables, so a
sparse or mixed table pays nothing.

## 415: integer-key mirror landed -- and what it did NOT fix

`wb_lv_table` gained `aidx` (pointer mirror for integer keys 1..acap), built by doubling on insert, dropped on
every rehash, capped at 2^20 entries. Reads and writes of `a[i]` take the mirror when the table has no metatable;
`iments`/`wb_lv_table_get` still fall back to the hash for everything else.

    zz_arr.lua (2M int reads + 200k writes)   0.090 -> 0.062      (PUC 0.016)
    suite                                      25/25 AST and VM
    files.lua:567 (table-layout canary)        green

So the mirror is worth ~30% on array access and changes nothing else. Measured at the same time, the thing that
actually dominates:

    local s = 0
    for i = 1, 20000000 do s = s + i end      PUC 0.063 / ours 0.203     3.2x

A PURE arithmetic loop is already 3.2x, so per-instruction cost -- not table access -- is the wall, and the
array number above is mostly that same 3.2x showing through.

Next targets, in order of expected value:

1. `wb_lv_value` is 24 bytes {enum t; union as; size_t slen}: every register move and every table slot carries
   the string length that only strings need. PUC's TValue is 16 and keeps the length inside the TString. Dropping
   `slen` from the value means `as.s` becomes an interned-string pointer -- a wide but mechanical refactor, and it
   halves the cost of every copy.
2. The dispatch loop: ADD does two tag checks, an overflow test, a fresh 24-byte value and a store; PUC's int
   path is shorter because its stack slots are pre-tagged unions.

## 416: FORLOOP publishes the loop variable -- fewer instructions, same time

`for i=1,N do s=s+i end` compiled to MOVE var,counter ; ADD ; FORLOOP -- three instructions per iteration where
PUC has two, because PUC's OP_FORLOOP writes BOTH the internal counter and the visible variable (A+3). Ours now
does the same, and FORPREP publishes it once for the first iteration (this VM enters the body straight from
FORPREP, where PUC jumps to FORLOOP, so the first value has to come from FORPREP).

    disassembly: 5 ADD  a=0 b=0 c=4 ; 6 FORLOOP a=1     (was 5 MOVE, 6 ADD, 7 FORLOOP)
    semantics:  `for i=1,3 do n=n+i; i=i*10 end` -> 6, `for i=3,1,-1` -> 3 2 1, table build -> 1,2,3
    suite:      25/25 AST and VM, db.lua :446 unchanged

and the time did NOT move: 20M-iteration loop 0.203 -> 0.206 (PUC 0.064). One instruction fewer per iteration
bought nothing, because the work per instruction did not change -- the per-iteration 24-byte value copy moved
from MOVE into FORLOOP rather than disappearing.

That is the conclusion to act on: instruction COUNT is not the wall, the SIZE of every value is. 73 `.slen` uses
across 10 files stand between the current 24-byte {tag, union, size_t slen} and a 16-byte value whose string
length lives in the interned string, as PUC's TValue/TString split does.

## 417: where the 3.2x per-instruction gap is NOT

`WUA_BCPROF` on the 20M-iteration loop reports exactly 40,000,011 instructions -- ADD 20M, FORLOOP 20M, both
50% -- so our loop executes the SAME instruction count as PUC. Time per instruction:

    PUC   0.064 s / 40M = 1.6 ns
    ours  0.206 s / 40M = 5.15 ns

Three experiments, all measured, all negative:

* Narrowing the int fast path's store from a whole `wb_lv_value` compound literal to field writes
  (`R[a].t = ...; R[a].as.i = ...`) -- 0.207 vs 0.206. GCC was already dropping the dead field.
* `-O2` instead of `-O1` on the micro-loop: 0.205 -> 0.164 (20%). On the real benchmarks it does NOT generalise:
  nbody 0.12 -> 0.09, spectralnorm 0.58 -> 0.55, fannkuchredux 0.40 -> 0.41, binarytrees 0.36 -> 0.39. Mixed, and
  inside this host's noise. Do not switch the build default on the strength of one micro-benchmark -- that is the
  same trap as the "newest binary by name" mistake.
* Publishing the loop variable from FORLOOP (item 416): one instruction fewer per iteration, zero time change.

So the gap is not instruction count, not the store width of one opcode, and not the optimiser level. What is left
is the shape of the datum: 24 bytes moved on every register write versus PUC's 16, plus a dispatch that pays two
branches (bounds, line-change) and a `bc_slow` load per instruction where PUC pays one `hookmask` test.

## 418: 16-byte values -- the field ORDER was the whole cost (0.206 -> 0.137)

`wb_lv_value` was 24 bytes: {enum t (4); pad (4); union as (8); size_t slen (8)}. Putting the union FIRST and
the 4-byte length and 4-byte tag after it fits the same fields in 16 bytes -- the padding disappears instead of
being added:

    struct wb_lv_value { union {...} as; unsigned slen; wb_lv_type t; };

    zz_loop (20M iterations)   0.206 -> 0.137      PUC 0.063      (3.2x -> 2.2x)
    suite                      25/25 AST and VM
    db.lua                     :446 unchanged

The length is 32-bit now; a >4 GB string is not a case this engine supports.

Dropping the length ENTIRELY (the plan in item 417) was investigated and is NOT worth it: every string value
would need an interned header, which means an lua_State at every construction site -- `wb_lv_str(S)` is used
~350 times with a bare literal and has none. 73 `.slen` uses was the misleading number; the construction sites
are the real cost.

## 429: VM tail calls -- the reference behaviour, and the shape it implies here

PUC implements proper tail calls by REUSING the call's stack entry, not by growing it:

    lvm.c  vmcase(OP_TAILCALL):
        if (b != 0) L->top.p = ra + b; else b = cast_int(L->top.p - ra);
        savepc(ci);
        if (TESTARG_k(i)) luaF_closeupval(L, base);      /* close upvalues of the frame */
        if ((n = luaD_pretailcall(L, ci, ra, b, delta)) < 0)
          goto startfunc;                                 /* Lua function: same CallInfo */
        else { luaD_poscall(L, ci, n); goto ret; }        /* C function: caller returns */

    ldo.c  luaD_pretailcall: "Prepare a function for a tail call, building its call info on top of the
    current call info." It moves the function and its arguments DOWN to ci->func, fills missing parameters
    with nil, sets ci->top from the new proto's maxstacksize, points savedpc at the new code and sets
    CIST_TAIL -- then the VM jumps to the interpreter loop for that code.

The manual states the property that matters for the test: "in a tail call, the called function reuses the stack
entry of the calling function. Therefore, there is no limit on the depth of nested tail calls."

Shape for this VM (`BC_TAILCALL`, emitted for `return f(...)` where the callee is a register and the results are
the whole return list):

1. close `<close>` slots of the current frame (vm_close_slots) and drop its captured cells;
2. copy the callee's arguments down to R[0..n), nil-fill missing parameters;
3. swap `p` and `self_fn` to the callee's proto/closure, clear `cells[]`, reset `tbc_slot`/`ntbc`;
4. `goto` a REENTRY label placed AFTER the vmroot registration and frame push, so the root is not
   registered twice (the 64-slot root stack is the limit that would otherwise break deep recursion);
5. update the frame row (L->frames[vslot], flines) instead of pushing a new one -- PUC's CIST_TAIL elides the row,
   which is also what debug.getinfo must report.

Not attempted yet: db.lua cannot be closed without it (`deep`-style recursion in calls.lua:119 overflows), and
`self_fn` (item 428) has to land first or the chunk bails before reaching the tail calls.

## 459: controlled A/B on the ADD fast path -- the struct copy is NOT the cost, -O2 is worth 11%

20M-iteration `s = s + i` loop, three runs each, medians:

    clean   -O1                       0.159 s
    patched -O1 (no struct copies)    0.158 s      <- within noise
    clean   -O2                       0.141 s      <- 11% better than -O1
    reference (PUC 5.4.8, same host)  0.057 s

The "L_ADD moves 48 bytes because it copies two 16-byte values through temporaries" theory is REFUTED: rewriting it
to read through `const wb_lv_value *` and store the two result fields in place changes nothing at -O1. The
compiler already keeps those in registers.

What does move: `-O2`, which is a build-flag change worth 11% on this loop and costs nothing. Ours at -O2 is 2.5x
the reference, down from 2.8x measured at the start of this session.

Instrumentation note for whoever repeats this: the probe must print ONLY the elapsed time. A probe that prints
"s=20M loop" lets a `[\d.]+` match the wrong number and every run reports the same value (measured twice before
noticing).

## 460: nbody's opcode histogram -- 40% of executed instructions are register shuffling

`WUA_BCPROF` on nbody.lua (10k steps), top ops:

    GETLOCAL   198295   20.8%
    SETTOP     188195   19.7%
    MUL        145163   15.2%
    GETFIELDK  135205   14.2%
    ADD         65085    6.8%
    SUB         60080    6.3%
    SETFIELDK   60043    6.3%
    FORLOOP     21035    2.2%

GETLOCAL + SETTOP are 40% of everything the VM executes in this benchmark, and neither exists in PUC's stream for
the same program: PUC's register allocator reads a local where it lives and never copies it into a scratch
register, and it does not emit a STACK-TOP fixup between statements.

That, not the dispatch loop, is why nbody is 6x the reference (0.12 vs 0.02) while the tight integer loop is only
2.5x (0.141 vs 0.057 at -O2): the micro loop is already close to one instruction per operation, and nbody is paying
for 40% extra instructions that do no arithmetic at all.

**Next**: attack the emission sites, in this order:
1. `SETTOP` -- find why one is emitted between statements in a loop body and elide it when the following
   instructions overwrite every temp it would clear (the dirty-range check exists; the emission decision does not
   use it).
2. `GETLOCAL` -- the direct-operand path (`s = s + i` -> one ADD) exists; the remaining GETLOCALs come from
   operands of the form `local.field`, `local[index]` and from call arguments, where the operand is materialised
   into a scratch register first.

## 461: deferring SETTOP -- 16% fewer instructions, and it segfaults. Placement, not principle

Deferring the per-statement window clear and emitting it just before the next allocation point:

    nbody total instructions   953,000 -> 799,248   (-16%)
    SETTOP                     188,195 (19.7%) -> 32,063 (4.0%)
    GETLOCAL                   198,295 (20.8%) -> 198,295 (24.8%, same count)
    nbody output               -0.169087605  (correct)

but calls.lua, pm.lua and gc.lua die with 0xC0000005 under WUA_VM=1.

The cause is placement, not the idea: `emit()` is reached AFTER the call's arguments have been compiled into the registers
above `nextreg`, so clearing "everything above nextreg" at that moment erases the arguments themselves. A clear
emitted later cannot be safe without knowing the bound that was live at statement end, and that bound is only
meaningful before the next statement starts allocating.

So the win is real (16% of executed instructions in nbody) and the correct form is one of:

* carry the statement-end bound in the compiler and emit the clear at the START of the next statement -- instruction
  count identical to today, so only useful combined with (b);
* clear only when the dirtied range could hold a COLLECTABLE: arithmetic, moves and comparisons cannot create one,
  so a loop body of pure arithmetic needs no clear at all. Requires tracking value kinds per register (a `numeric`
  flag set by ADD/SUB/MUL/DIV/MOD/ADDI/SUBI/MULI/UNM and cleared by GETFIELD/GETTABLE/GETGLOBAL/CALL/CONCAT/...).
  nbody would still need clears because its loads are GETFIELDK (statically collectable) even though the values are
  numbers at runtime.

Reverted to HEAD: 140/146, db.lua only.

---

## Measured 2026-12-01: the VM is the default now, and what that changed

The register VM (`src/wb_lv_bc.c`) was opt-in behind `WUA_VM=1` while the AST evaluator
(`src/wb_lv_eval.c`) ran by default. That is 175x of throughput left on the table:

| workload (`tests/` scripts, same machine, wall clock) | AST evaluator | register VM | PUC 5.4 |
| --- | --- | --- | --- |
| 5,000,000-iteration integer loop (`for i=1,5e6 do s=s+i end`) | 10.6 s | **0.060 s** | 0.036 s |
| 20,000,000-iteration loop + 2,000,000 `#k` ops | > 180 s (timed out at 180) | ~1.1 s | 0.088 s |

So: the VM is 1.6x PUC on a hot integer loop, where the AST path is ~300x PUC. Measured
before flipping the default, at a 60 s per-file budget:

    parity: 27/27 files pass under both
      (5 excluded: the reference fails them; 1 excluded: the reference timed out)
    REF-TIMEOUT heavy.lua -- raise WUA_SUITE_TIMEOUT; these are not measured

`heavy.lua` needs a bigger budget on BOTH sides (it passes under both at 290 s), so it is
reported as unmeasured rather than folded into parity. The delta on `db.lua` is described in
slerm-lua-gaps.md. The differential fuzzer agrees (100/100), the eleven stress programs
agree (11/11), and the repo's own 132 tests pass. `WUA_VM=0` still selects the AST path.

The method-call fix that made this possible is worth naming: under the VM,
`local x, y = s:find(p)` returned `1, nil` because `expr_multi()` had no `N_METHOD` branch
and fell through to the single-result path. The official suite never caught it -- `print(s:find(p))`
was right -- but the stress program `09_pathological_pattern.lua` did, because it assigns the
result instead of printing it.

Two bugs had to be fixed before that flip could be honest, and both were pre-existing:

1. **An uncaught error corrupted the state.** `wb_lv_run`'s top-level catch is a `longjmp`;
   it restored `nframes` but not `depth`, `eval_depth`, `envtop`, `sp` or `nvmroots`.
   One unbounded-recursion probe in `tests/wb_lv_test.c` therefore left `L->depth` at its
   limit, and the fifteen tests that ran on the same state afterwards did nothing at all --
   they recorded no output and failed, and the failure looked like a scripting bug.
   `make test` was 36/58 at HEAD for this reason. With the snapshot/restore (the same five
   words `wb_lv_pcall` already saved) it is 58/58.

2. **The VM never collected.** `wb_lv_gc_maybe()` was called from the AST evaluator and from
   nowhere in the VM, so a VM script that allocates in a loop never saw the collector run:
   `tests/wb_lv_script_test.c`'s weak-table probe looped 500,000 times with the weak entry
   still alive. The VM now calls it at statement ends (`L_SETTOP`), which is where the
   register window has just been cleared and a collection is safe.

A third thing is worth recording because the test was wrong, not the VM: `local s = 1 .. 2 .. 3`
is a constant, so a compiler that folds it allocates nothing and the weak value is never
collected. PUC returns `false` for that probe and the VM agreed; the AST evaluator folded
nothing, collected, and returned `true` -- so the test encoded the divergence. The probe now
concatenates the loop counter, which keeps it about implicit collection, and all three
interpreter configurations agree.

## Per-operation ratios, re-measured (tests/bench_ops.lua, self-timed, VM default)

Method matters more than the numbers: this host's process startup alone is ~38 ms with
occasional 90-150 ms outliers on BOTH engines, so a benchmark that finishes in 40 ms measures
the loader, and a 200k-call micro-benchmark is 80% noise. `tests/bench_ops.lua` therefore times
each workload with `os.clock()` **inside one process**, warm, and prints the elapsed time
rather than values. Reproduce with `build/wf.exe tests/bench_ops.lua` and the same file under
`lua54ref.exe`.

| op | iterations | PUC 5.4.8 | Wua | ratio |
| --- | --- | --- | --- | --- |
| numeric for, `s = s + i` | 2,000,000 | 0.0060 s | 0.0140 s | 2.3x |
| `f(x)` per iteration | 1,000,000 | 0.0130 s | 0.0400 s | 3.1x |
| upvalue read/write (`inc()`) | 1,000,000 | 0.0110 s | 0.0470 s | 4.3x |
| dense array write+read (`t[i]=i`, `s=s+t[i]`) | 400,000 ops | 0.0030 s | 0.0350 s | **11.7x** |
| method call `o:m(x)` | 300,000 | 0.0060 s | 0.0250 s | 4.2x |
| closure creation | 100,000 | 0.0110 s | 0.0550 s | 5.0x |
| `s = s .. "x"` | 20,000 | 0.0360 s | 0.0840 s | 2.3x |
| `table.sort` of 20k | 20,000 | 0.0040 s | 0.0070 s | 1.8x |
| float `%` | 1,000,000 | 0.0150 s | 0.0690 s | 4.6x |
| integer `%` | 1,000,000 | 0.0060 s | 0.0290 s | 4.8x |
| `assert(x)` | 300,000 | 0.0040 s | 0.0230 s | 5.8x |
| float `random()` + `2^bit` + `% 1` (math.lua's block) | 530,000 | 0.0340 s | 0.0900 s | 2.6x |

Geometric mean ~3.5x, worst 11.7x -- not the 130-450x of section 1, which measured the AST
evaluator on the same machine.

What the shape says now:

* **The library is not the gap.** `table.sort`, string concatenation, `random`, `pow`,
  `tostring`, `string.format`, `tonumber` and `math.floor` are all within 2.5x, several of them
  faster than PUC.
* **Every remaining gap is a table write or a call.** The single worst row is dense array
  access, 400k operations at 87 ns each. That is not hashing cost -- it is that a dense integer
  key takes the *general* path: `wb_lv_table_set` probes an open-addressed hash, keeps a
  tombstone-aware aux index (`aidx_put`), bumps `ver` (invalidating inline caches) and sets
  `seq_dirty`, all per element. PUC puts the same write in a flat array part with a bounds
  check.
* `assert`, `math.max/min` and every other C function pay a uniform call overhead (~5x), the
  same overhead the `call` and `method` rows show. Fixing call setup moves five rows at once;
  fixing the array part moves the worst one.

### A caution the numbers earned

`math.lua` reads 5-8x slower than PUC in wall-clock (`46-103 ms` vs `350-603 ms`, six runs
each) and that *looks* like a single hot construct. It is not: the file contains a statistics
retry loop (`goto doagain`) whose trip count is seed-dependent, and both engines draw the
identical random sequence (verified: same `up`/`low`/bit-counts to six decimals), so the retry
count is the same and the gap is the *per-iteration* cost of that loop's body, ~3x, multiplied
by however many retries the statistics demand. Bisecting the file by line prefix showed the
step where it appears, but neighbouring prefixes varied 14 ms vs 70 ms -- startup noise, not
code. Trust `os.clock` inside the process, never a wall-clock delta around a short run.

## SHIPPED: script arguments, and the 9x that came with them

A Lua command line must give the main chunk its arguments: `...` at the top of a script is
`arg[1..n]`, and the global `arg` table holds `arg[0]` (the script) plus the arguments. This
engine had neither, and the cost of the gap was not only the missing values:

* `tests/wf.c` called `wb_lv_run(L, src, path)` and passed no arguments;
* `bc_proto.isvararg` was only ever set for a `function f(...)` body, never for the chunk, so
  `local what = ...` hit `expr_multi`'s "not compiled yet" refusal (line 993) and the WHOLE
  FILE fell back to the AST evaluator. `WUA_BCDBG=1` showed `BC: compile=0` on line 1.

Measured on the same 2,000,000-element array build:

| chunk | before | after | PUC 5.4.8 |
| --- | --- | --- | --- |
| no `...` | 0.613 s | 0.632 s | 0.029 s |
| `local what = ...` on line 1 | **5.44 s** (AST fallback) | 0.614 s (VM) | 0.029 s |

So any script that read its own arguments ran 9x slower than the same script without them, and
`...` was nil even then. The fix is three small pieces:

1. `wb_lv_run_args(L, src, chunkname, nargs, argv)` interns the arguments, publishes them as
   `L->va`/`L->nva` for the run, builds the `arg` table, and restores the previous varargs.
   `wb_lv_run` is now a wrapper with zero arguments.
2. `wb_lv_bc_compile`/`_compile_up` take `isvararg`; the chunk passes 1 (Lua's main chunk is
   always a vararg function), a function body passes its parser flag (`e->op & 1`), and the
   `string.dump` reload path passes the loaded prototype's own flag.
3. `expr_multi` compiles `local a, b = ...` as `BC_VARARG base+i, i` for each result, which is
   exactly Lua's "nil past the end" semantics; the executor already had `L_VARARG`.

Verified against PUC on the same script: `print(...)`, `print(arg[1], arg[0])`,
`local a,b = ...`, and a nested `function(...)` all print identical lines.

### Measurement hygiene, again (this is the second time)

`make` (the default target) builds the TESTS, not `build/wf.exe`; only `make wf` links the CLI.
The first A/B of this section compared two runs of the same stale 03:17 binary, so it read as
"no difference" while actually comparing a binary to itself. Two lessons, both already in this
file in another form: rebuild the exact artefact you are timing (`make wf`), and check its
timestamp against the source before believing a null result. The same staleness is why the
`tfind_ins` experiment below was re-run: with a correctly rebuilt binary it still showed no
gain (0.619-0.626 s with, 0.606-0.642 s without), so the extra probe was NOT the dense-array
cost and the patch was dropped rather than kept for a gain it did not have.

### FAILED EXPERIMENT, recorded: one probe pass instead of two in wb_lv_table_set

`wb_lv_table_set` called `tfind()` and then repeated the identical probe walk to find an empty
slot. Merging them (`tfind_ins`, which also returns the first `used == 0` slot) removes a full
probe pass per inserted key and does not change iteration order, because it still never reuses
a tombstone. Measured on 2,000,000 inserts + 2,000,000 reads: no difference (0.62 s either way,
PUC 0.029 s). The dense-array cost is therefore NOT in the probe walk -- it is the general
hash-plus-mirror path itself (valhash, keyeq, ver++, seq_dirty, aidx_put, and 16-byte value
copies) where PUC does a bounds check into a flat array part. That is the array-part change,
still not started.

## heavy.lua standalone: the memory ceiling, measured on both engines

`heavy.lua` passed under both at a 290 s budget, so the suite says nothing about *where* each
engine ran out. Running the file directly says it (same machine, same file, wall clock):

| | wall clock | entries in the array before "not enough memory" |
| --- | --- | --- |
| PUC 5.4.8 (`lua54ref.exe`) | 152 s | 1,073,741,824 |
| Wua (`build/wf.exe`) | 34 s | 100,663,296 |

`toomanyidx()` fills a table until allocation fails and prints `#a` at the failure point; the
exact number is not asserted, which is why both engines "pass". Ours gets there 4.5x faster and
with a ceiling 10.7x lower in element count, and that ratio is the per-entry footprint: PUC
stores a sequence element in a flat array slot (one 16-byte TValue plus its array growth),
while `wb_lv_table` stores every integer key as a hash entry (16-byte key plus 16-byte value)
AND keeps an 8-byte-per-index mirror -- roughly 40 bytes per element against PUC's 16.

So the array-part change is not only the 11.7x speed row measured earlier; it is also a ~2.5x
memory reduction for sequences, and it is the difference between a 96 MiB ceiling and a
gigabyte one on this host.

## The array part: 8x on dense tables, and the three semantics it had to keep

The table had no array part. Dense integer keys lived in the open-addressed hash like any
other key, and a pointer mirror (`aidx`) sat beside it so `a[i]` could skip the probe. The
mirror made reads O(1) and looked like enough. It was not, and the shape of the mistake is
worth writing down, because it is invisible at bench sizes.

**Per-operation cost grew with table size.** `for i=1,n do t[i]=i end` then a read pass,
self-timed in one process:

| n | before | PUC 5.4.8 | after |
|---|---|---|---|
| 50,000 | 70 ns/op | 8.5 ns | 30 ns |
| 200,000 | 90 ns | 8.6 ns | 25 ns |
| 800,000 | 187 ns | 8.8 ns | 25 ns |
| 2,000,000 | 211 ns | 9.2 ns | 27 ns |

An O(1) hash lookup that gets slower as n grows is not an algorithmic cost, it is a memory
one. Isolating it: build the table, then **overwrite** existing keys only (no growth, no
rehash) and measure the steady state -- set 143 ns/op and get 167 ns/op at n=2,000,000,
against PUC's 4-5 ns. Nothing in the set path is O(n); the cost is that each operation
touches a random 32-byte slot of a 64 MB array, and the hardware prefetcher cannot help.

So the fix is not a better probe, it is a different layout: **keys 1..alen live in a
contiguous block of 16-byte values and never in the hash at all.** Sequential accesses
prefetch; an element costs 16 bytes instead of a 32-byte hash entry (plus the 8-byte
mirror). Appends are the only thing that extends `alen`; a sparse integer key stays in the
hash, exactly as PUC does it. Capacity (`acap`) doubles from 8 and is invisible.

Three things broke on the way, each a semantics rule rather than a coding slip:

- **`tgrow` used to drop the mirror** (`t->aidx = NULL; t->acap = 0`) because the mirror
  held *pointers* into `t->e` and a rehash moves entries. With values in that block the
  line is a silent amputation: `{'a','b','c', spacing=6}` filled the array part first, the
  string key then grew the hash, and the table came back with `#t == 0` and all three
  elements gone.
- **The visible extent is not the capacity.** `next` on an integer key inside the array
  part continues without checking that the key exists (PUC does the same), so a block of 8
  holding 2 elements would accept `next(t, 3)` where PUC raises `invalid key to 'next'` --
  `nextvar.lua` asserts precisely that. `alen` (high-water mark of appends) is the visible
  boundary; `acap` is only storage.
- **The collector has to trace the block.** Array values are ordinary strong references,
  and a `__mode='v'` table must clear dead ones: without both, `wb_lv_script_test`'s weak
  probes kept a collected value alive (and reported a footprint that ignored the array).

An append also evicts a pre-existing hash entry for the same key (`t[5]=x` before the
sequence reached 5), or the key would exist under two identities.

Measured after: **27.5 ns/op flat from 50k to 2M**, worst case 3x PUC instead of 25x, and
the per-element footprint halves -- which is what the `heavy.lua` ceiling in the previous
section is made of.

`heavy.lua` standalone after the change: **268,435,456 elements in 24 s** (was 100,663,296 in
34 s), and the number is now meaningless as a memory measurement in a different way: it is
`agrow`'s own ceiling (`nc > (1 << 28)` refuses, 4 GiB of values), not the allocator running
out. A growth policy that can ask for 4 GiB from a runaway append is a hazard, so the guard
stays; what changed is that a sequence is no longer half hash overhead.

Gates: `LV TESTS 58/0`, `LV-SCRIPT 74/0`, stress `11 programs, 0 failing`, official suite
`28/28` (nextvar.lua included, which is the one that catches the `alen` rule).

## Instruction count is not the cost: the SETTOP experiment

`WUA_BCPROF=1` counts every dispatch (`bc_count[]` in `wb_lv_bc.c`). On
`tests/bench_ops.lua` the ranking was:

| opcode | dispatches | share |
|---|---|---|
| FORLOOP | 7,670,000 | 14.0% |
| SETTOP | 7,065,218 | 12.9% |
| ADD | 6,500,000 | 11.9% |
| GETLOCAL | 4,720,074 | 8.6% |
| CALL | 3,130,050 | 5.7% |
| ADDI / LOADK | 2,565,135 / 2,550,036 | 4.7% each |
| RETURN | 2,300,025 | 4.2% |

SETTOP exists only to protect the collector: a VM frame publishes its whole register window,
so a temporary left above the statement's base register kept a table alive that a weak table
should have dropped. It was emitted after *every* statement and at the end of *every* block,
which in a `for` body is one dead dispatch per iteration.

The narrowing: a clear is only needed when the statement could have put a **collectable**
value above the base -- a call, a table/closure/concat/vararg/cell creation, or a store into a
table or upvalue. `s->garb_n` counts those emits, `s->garb_seen` records the count at the last
clear, and both sites (`stmt()` and `block()`) skip the clear when the two are equal.
Arithmetic leaving a number in a register is not something `collectgarbage` can free.

Result: **51,535,842 dispatches instead of 54,831,008 (-6%), SETTOP 3,770,052 (7.3%)**.

And the wall-clock effect was **unmeasurable**: `loop` stayed at 0.0140 s for 2M iterations
across five runs, `call` moved inside its own 0.037-0.041 s noise band, `fmod` 0.066-0.069 s.
Six percent fewer instructions bought zero percent time.

That is the useful finding. Dispatch count is not what this VM spends; the per-instruction
cost is, and it is paid on FORLOOP, ADD and GETLOCAL -- the loop itself, not the bookkeeping
around it. The next optimisation has to make *those* instructions cheaper (or remove the work
they do), not remove instructions from the stream. The change is kept because it is free and
it shrinks the code stream, not because it was faster: a claim of speed here would be a claim
the measurement refuses.

Gates for the narrowing: `LV TESTS 61/0`, `LV-SCRIPT 74/0` (the weak-value checks are the
ones that exist to catch a missed clear), official suite `28/28` in three batches, with
`gc`, `gengc`, `tracegc` and `events` run separately because they are the files that would
break first.

