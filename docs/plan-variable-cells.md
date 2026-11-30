# Plan: variable cells (names → addresses)

## Why this, why now

Four of the six remaining conformance files fail on one defect: a variable has no
identity that code can hold. Measured stops:

    calls.lua:405      closure.lua:266     coroutine.lua:218     goto.lua:203

Coroutine.lua:218 is the crispest statement of it: a `<close>` handler assigns an upvalue
and the assignment is lost, because the "upvalue" is a name looked up through a chain of
tables that the closing scope has already replaced.

The same defect is the reason the engine runs 90-110x slower than lua54ref on loops
(2M iterations: 0.02s vs 1.82s). Every variable access is a string-keyed hash lookup
through the scope chain; there is no address to reuse. Fixing cells is therefore not
cosmetic parity work -- it is the prerequisite for both the remaining files and for the
suite being fast enough that a regression shows up as a failure, not a timeout.

## Current design (what has to change)

* `env` (wb_lv_internal.h) is a scope: `wb_lv_table *t` maps NAME -> value, `consts`
  marks `<const>`, `parent` chains outward.
* `env_get` / `env_assign` walk that chain, hashing the name at every level, on every
  access (`wb_lv_eval.c:178`, `:196`).
* A function's "upvalues" are resolved by the same walk into the defining env, so a
  closure captures a *scope*, not a variable.
* Closures are copied by pointer to that scope; when the scope is popped (or replaced by
  a nested block's table), the "upvalue" writes into whatever took its place.

## Target design

1. **Cell**: `typedef struct { wb_lv_value v; } wb_lv_cell;` one per *declared variable*,
   allocated in the arena, never moved.
2. **Scope layout**: a scope owns a fixed array of cells (`wb_lv_cell **slots`,
   `int nslots`) plus the name->slot index used only by the parser and by
   `debug.getlocal`. Lookup at runtime is `scope->slots[i]->v`, no hashing.
3. **Binding at parse time**: the parser already builds a scope tree. For each `N_NAME`
   and each assignment target it records `(depth, slot)` -- the same numbers PUC's
   compiler emits as `GETUPVAL`/`GETLOCAL` operands. A name that resolves nowhere stays
   a global access through `_ENV`, as now.
4. **Closures capture cells, not scopes**: `wb_lv_func` gets `wb_lv_cell **upvals; int nup`
   filled when the closure is created. This is what makes a write inside a `<close>`
   handler visible after the scope is gone.
5. **`_ENV` stays dynamic**: no change to env_envtbl / custom_env / nil-marker
   semantics. `_ENV` itself becomes a cell like any other local, which is exactly how
   Lua treats it.
6. **debug.getlocal** can then answer for real, which is what files.lua:443 wants (the
   loop's `(for state)` slots are just cells 1..4 of the for scope).

## Migration order (each step keeps the suite runnable)

The 18 green files are the gate at every step; run them plus the four target files
before and after each step, and record the tally in docs/official-suite-gaps.md.

1. **Cells in the scope, names still authoritative.** Add `slots`/`nslots` to `env`;
   `env_set`/`env_get` keep working through the table but ALSO allocate/refresh a cell so
   the two representations agree. Gate: 18/18 and no new failures. This step is pure
   plumbing and is where a regression is cheapest to find.
2. **Parser emits (depth, slot) for locals.** Emit for reads first; assignments still go
   through `env_assign` (which now writes the cell too). Gate: 18/18. Watch `goto.lua`,
   `locals.lua`, `constructs.lua` -- block scoping and shadowing live here.
3. **Assignments write cells.** Drop the table write for names that resolved to a slot.
   The env table then exists only for `debug.getinfo`/`getlocal` and for globals. Gate:
   18/18 plus `calls.lua`/`closure.lua` should start moving.
4. **Closures capture cells.** `wb_lv_func.upvals`, created at closure construction.
   This is the step that fixes coroutine.lua:218. Gate: the four target files.
5. **Delete the dead paths.** `env_get`/`env_assign` shrink to globals + `_ENV` only.

## Risks and their measurements

* **Shadowing/block exit**: a slot index is only valid inside its scope. Mitigate by
  emitting slots relative to the *enclosing function's* scope depth, and by keeping the
  step-2 read path checked against the table during development
  (`if (getenv("WUA_CELLDBG")) assert(cell value == table value)`).
* **`<const>`**: const is checked in `env_assign` today; it moves to a per-slot flag.
* **Tail calls and scope lifetime** (`any_close_pending`): a tail call must not drop a
  scope whose cells are still referenced by a live closure. Step 4 makes this visible;
  the existing check at `wb_lv_eval.c:1828` is the place to extend it.
* **Speed**: expected 5-10x on loops from step 3 on (one pointer deref per access
  instead of hashing a name through 1-3 tables). `constructs.lua` at 119.6s is the
  benchmark; it should drop below 20s or the design is wrong somewhere.

## Not in this plan

Arena reclamation. Cells make it *easier* (a scope's cells are a known extent that can be
freed at scope exit), but reclamation is a separate design with its own risks, and the
two should not be attempted in the same change.


## Correction after measuring (item 211 and 212)

"Five binding sites" understated it. `push_local` has exactly ONE call site -- plain
`local` statements. The parser never declares:

  * function parameters,
  * `local function f` names,
  * for-loop control variables.

Those are created at RUNTIME by env_set, by name, and never enter the scoped-local stack
(`scname`/`scdecl`), so they have no declaration id at all. `local function f() f() end`
works only because the call-time env has the name; the parser's idea of `f` is a global.

So step 2b is not a five-site patch: the parser must first LEARN TO DECLARE every binding
it currently leaves to the runtime, assigning ids in the same order the runtime creates
them. Only then can cells be created at those sites with ids that match what the reader
saw at parse time.

Revised step 2:

  2a. (done) NAME nodes carry the declaration id of a `local` they resolve to.
  2b. Parser declares parameters, local-function names and for-control variables in the
      scoped stack, with ids, and stores those ids on the function/for/statement nodes.
      Nothing reads them yet. Gate: 18/18, plus WUA_DECLDUMP showing ids for
      `local function f(a, b)` (f, a, b all numbered) and `for i = 1, 3` / `for k, v in ...`.
  2c. Cells created at those five sites from those ids, still cross-checked against the
      name-keyed table. Gate: WUA_CELLDBG reports ZERO disagreements on the green set --
      this is the gate that failed twice (items 209, 211) and it is the only evidence
      that the representation is right.
  2d. Reads switch to the cell (unchanged behaviour, but now one pointer dereference
      instead of a name hash); assignments next; closures capture cells after that.

The lesson from both failed attempts is the same and it belongs in the plan: a
representation is only correct when the cross-check is silent, and the cross-check has to
exist before the switch, not after it.
