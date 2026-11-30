# Lilypads: cheap speed for Wua, found by counting rather than guessing

Three habits, in the order they paid off:

1. **Devil's advocate** -- assume every number in a paper is not your number. CPython's
   tail-call interpreter was announced at **10-15%** and turned out to be "primarily due to
   inadvertently working around a regression in LLVM 19"; against GCC, clang-18 or a tuned
   LLVM 19 the gain is **1-5%** (nelhage, *Performance of the Python 3.14 tail-call
   interpreter*). Same for computed goto: measured 15-20% in CPython and 25% in one
   micro-VM (Bendersky) -- worth having, never worth betting an architecture on.
2. **Kevin Bacon** -- walk the chain of implementations and steal the nearest hop's idea:
   PUC 5.4 -> LuaJIT -> Luau -> Ravi -> CPython 3.11/3.14 -> Cacao/Self. Each section below
   names the hop and what it actually gives.
3. **Lilypads** -- one measured step at a time, each with a number attached, each reversible.

## The instrument that made the rest possible

`WUA_BCPROF=1` prints an opcode histogram (`src/wb_lv_bc.c`, ~20 lines, cheap enough to
leave in). On a 10M-iteration numeric loop it said:

    GETLOCAL 33.3%   MOVE 16.7%   SETLOCAL 16.7%   ADD 16.7%

That is the whole story: two thirds of executed instructions were shuffling registers for a
three-register add. Not dispatch, not GC, not the collector.

## Pads taken (all measured on this host, min of 3 runs)

| pad | idea | measured |
|---|---|---|
| P1 | clear only `maxregs` registers / `ncells` cells per call, not the whole 256-frame + cell array (6 KB of stores per call) | upvalue 1.87x, method 1.48x, calls 1.29x |
| P2 | VM->VM calls call `wb_lv_bc_run` directly instead of `wb_lv_call_value` (which allocates a result vector and pushes the value stack) | calls 1.48x, upvalues 1.45x |
| P3 | operands read IN PLACE when they are plain locals -- a local *is* a register, so `s = s + i` is one ADD, not GETLOCAL/GETLOCAL/ADD/SETLOCAL | loop 1.40x |
| P4 | integer fast paths in ADD/SUB/MUL using `__builtin_*_overflow`, falling back to `wb_lv_arith` only on overflow or mixed types | loop 2.06x, upvalues 1.61x, calls 1.55x, methods 1.20x |

Aggregate, `tests/bench.lua` (which now compiles fully):

    AST  16.52 s
    VM    0.26 s    62.7x faster than the AST path
    PUC   0.10 s    the VM is 2.71x behind PUC

Before this VM work the same file was 287x-453x behind PUC.

## Lilypads left, in the order the evidence favours

**P5 -- inline caches for globals and table fields.** Luau's interpreter uses inline caching
for table field access and, per its own documentation, "on some workloads it can match the
performance of LuaJIT interpreter which is written in highly specialized assembly"
(luau.org performance page). That is the single strongest hint available: a portable C
interpreter with ICs reaches assembly-JIT-interpreter parity *without* a JIT. Our
`GETGLOBAL`/`GETFIELDK` still do a full table probe every time. Origin: Hölzle, Chambers &
Ungar, *Polymorphic Inline Caches* (ECOOP '91). Anchor: `L_GETGLOBAL`, `L_GETFIELDK` in
`src/wb_lv_bc.c`. Expected on call/table benches: the 1.25x-5.5x band that CPython 3.11's
specialisation and multi-level quickening (arXiv:2109.02958) report, minus the field-miss case.

**P6 -- superinstructions.** Fuse the patterns the histogram shows running back to back
(`GETLOCAL,GETLOCAL,ADD,SETLOCAL` is one loop body). Dynamic superinstructions and
replication reach **up to 4x** in the Cacao JVM interpreter (TU Wien); a generic
superinstruction set for Java shows large SPECjvm98 gains (Casey et al.). Cheapest version:
hand-pick 5 sequences from `WUA_BCPROF` output rather than generating them.

**P7 -- immediate forms and constant folding.** `ADD s, s, K` and `ADDI` remove the `LOADINT`
and `MOVE` traffic that still shows in the histogram; Lua 5.4 itself has `OP_ADDI`/`OP_ADDK`.
Constant folding of literal subexpressions belongs in the compiler, where it costs nothing at
run time.

**P8 -- dispatch, honestly.** Computed goto is already in. The tail-call (clang `musttail`)
variant is *not* obviously better: Ken Jin's own measurements found it beat computed goto
mostly on MSVC, and nelhage showed the headline number was an LLVM 19 artefact. Only try
after P5-P7, and measure with the same min-of-3 harness.

**P9 -- NaN boxing, last.** "Tagged pointers entail a heap-allocation of all float objects,
and NaN-boxing puts additional run time costs on type checks" (*Float Self-Tagging*,
arXiv:2411.16544); a 2025 re-check across x86-64/AArch64 finds the layouts trade blows by
workload (*Look Before You Leap*, arXiv:2606.05466). Our `wb_lv_value` is already a tagged
struct, which is the cheap half of the idea. Do not do the other half before measuring memory.

**P10 -- grow VM coverage, not just VM speed.** The compiler refuses what it cannot express
(`bc_err`), which is why the official suite files are mostly AST. Every refusal keeps the
suite honest but hides real workloads from the fast path: varargs, `repeat`, generic `for`,
`break`, multiple assignment, `<close>`. Coverage is a speed feature -- `tests/bench.lua`
could not compile at all until upvalues landed (its closures capture `n`).

**P11 -- the suite's own cost.** `constructs.lua` runs 121 s on the AST path and its cost is
GC pacing, not dispatch (item 218 in `docs/official-suite-gaps.md`). Profiling the suite
files under `WUA_VM=1` before touching the collector is the honest order: the VM may make the
pacing question moot or may leave it untouched.

## Devil's-advocate kills (recorded so they are not re-litigated)

* **A JIT is not the next step.** LuaJIT is ~7x PUC with ~7x less energy (arXiv:2601.16670),
  but a tracer over this engine would trace AST frames that still hash scopes. Fix the
  interpreter first; a portable C interpreter matching LuaJIT's *interpreter* (P5) is the
  realistic ceiling and is already in reach.
* **Do not micro-tune the AST path.** It is the oracle. Its 16.5 s on `bench.lua` is not a
  tuning target; it is the price of being a second, independently-written implementation.
* **Do not trust a single run.** Two identical binaries measured 0.076 s and 0.116 s on the
  same 1M-call bench in this session; every number here is min-of-3 with the binary paths
  printed.
