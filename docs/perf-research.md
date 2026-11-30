# Performance research: where Wua's 300-450x goes, and what the literature says closes it

Measured on this host (RTX 4050 laptop, Ryzen 5 8645HS) against PUC Lua 5.4.8 built
without a JIT (`lua54ref.exe -v` reports `Lua 5.4.8 ... PUC-Rio`, `jit` is nil).
Reproduce with `tests/bench.lua` on both engines; numbers are self-timed with `os.clock`.

## 1. Our own profile, first (measure before theorising)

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
