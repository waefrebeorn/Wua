# Wua on hivememory: what the hive already solves, measured

WuBuOS and wubuwizard carry a hive-memory substrate (`WuBuHIVE`: `wb_hive`, `wb_tagheap`,
`wb_hive_foreach`, per-thread heaps with budgets). This note maps every open Wua defect
onto that substrate, with the numbers we already measured, and states what Wua does about
it given its own rule: **C11, no external deps**.

The relevant contract, quoted from `WuBuHIVE/include/wb_hive.h`:

> "The element address is stable from emit() until drop(); that is the contract the
> pool's queue links rely on."

## 1. Why that contract is the variable-cell answer

`docs/plan-variable-cells.md` needs exactly one property from a cell: **an address that
does not move while a declaration is live.** Not "a slot that is usually the same" -- the
whole point is that a closure can hold the address, and that an assignment through any
alias is visible to every other alias.

Current state of the work and why it is stuck:

* item 209 -- cells keyed by NAME are wrong: `local x = 1; local x = 2` in one block is
  legal, the scope table keeps the second, a name-keyed array keeps the first.
* item 211 -- a prototype keyed by declaration id found the parser never declares
  parameters, `local function` names or for-control variables (they are created at
  runtime by `env_set`), so four of five binding sites had no id at all.
* item 213 -- parameters and `local function` names now DO carry ids. `f` used to
  resolve to `-1` (a global) to the parser; it is now `0`.

So the identity side is nearly there. What is missing is a **home for the cell**: an
allocator whose elements have stable addresses, are reclaimed on scope exit, can be
iterated cheaply (the collector's roots walk), and whose per-scope usage is known
exactly. That is a hive, and it is also a tag heap.

    cell            = hive element (elem_size = sizeof(wb_lv_value))
    declaration id  = the slot index the declaration was emitted into
    scope exit      = wb_hive_drop_at (O(1), skipfield mark + freelist push)
    roots walk      = wb_hive_foreach (one skip read per slot; no pointer chasing)
    per-coroutine   = per-thread heap (no shared arena growth)
    budget          = wb_tagheap_set_budget + wb_tagheap_over

## 2. Every open defect, and the primitive that closes it

| defect (measured) | why the arena cannot express it | hive primitive |
|---|---|---|
| `gc6.lua`: `collectgarbage("count")` delta **4.0 KB** where ref shows **8192.7 KB** for a 2x2^22-byte weak table (item 417) | the arena has one counter for everything; `count` uses a sweep-time live estimate blind to arena growth | `size_t wb_tagheap_used(h, tag)` -- exact bytes per tag, no sweep needed |
| `errors.lua` runs past 240 s, arena `not enough memory` (item 207) | unbounded bump pointer; failure is "ran out", with no attribution | `wb_tagheap_set_budget` / `wb_tagheap_over` -- bounded, attributable, and the budget can be reported in the message |
| `locals.lua` crash `0xC00000FF` in coroutine mode (item 419) | one shared arena; a popped scope's `env*` stays "valid" memory, so a stale walk reads garbage instead of trapping | stable slots + skipfield: a dropped slot is a *marked* slot, and `wb_hive_validate` can assert the invariant |
| close cascade nests 1 deep where PUC nests 99 (`cstack.lua:108`) | unrelated to allocation, but the scope teardown path is where the fix lands | `wb_hive_foreach` over the live scope chain, in reverse emit order, gives a defined nesting order |
| 2M-iteration loop 0.02 s vs 1.82 s (item 422) | every local access is a string hash through a scope chain | cell = one pointer dereference; the hive's cache locality is the same reason `wb_hive.h` exists |

## 3. What Wua does: embed the pattern, keep the repo free-standing

`WuBuHIVE` is the reference implementation (173 lines `wb_hive.c`, 167 lines
`wb_tagheap.c`, no deps). Wua must not grow a dependency on a sibling repo -- that is a
build-order and drift hazard, and Wua's rule is C11 with no external deps -- so the
pattern is embedded as `src/wb_lv_hive.h`, same design, Wua's allocator underneath:

* fixed-capacity blocks linked together, elements inline (vector locality inside a
  block, list-like growth);
* a skipfield byte per slot marking dropped slots;
* a LIFO freelist of reusable slots (element addresses of live slots never move);
* per-tag `used`/`peak`/`budget`, so `collectgarbage("count")` is exact and a budget
  failure is reported instead of being discovered as a crash;
* `wb_lv_hive_foreach(h, fn, user)` for the roots walk.

Order of adoption, each step gated on the 18-file green set:

1. **env scopes** (`docs/wua-hivememory.md` step 1) -- `env` is emitted from a hive,
   dropped on scope exit, iterated for roots. Lowest risk, it exercises every primitive.
2. **cells** -- one hive of `wb_lv_value`, cells keyed by declaration id (step 2c of the
   cells plan), cross-checked against the name table until silent.
3. **count/budget** -- `collectgarbage("count")` from tag usage; `errors.lua` given a
   budget so it fails with a message instead of timing out.
4. **per-coroutine heaps** -- each coroutine owns a tag heap, which also replaces the
   per-coroutine scope array added in item 197.

Step 1 is the one to do first: it is the only step that touches the GC roots walk, and
the two worst defects (`locals.lua` crash, `gc6.lua` count) both live there.
