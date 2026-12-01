# Memory budget: the hive substrate, and the one module of it Wua uses

Wua's arena never reclaims. That is a deliberate property (it is why there is no
per-object free cost and no use-after-free class), and it has one consequence that used
to be unhandled: when a program asks for more memory than the machine has, the process
dies inside `calloc` and the reason dies with it. `heavy.lua` is in the official suite
precisely because that is a real failure mode.

`thirdparty/wubuhive` is the ~WuBu~ family's memory substrate
(`git@github.com:waefrebeorn/WuBuHIVE`, copied at `1742a61`). Upstream's own gates run
on this host: `make test` gives 91 hive checks and 5074 pool checks, 0 failures
(Windows/MinGW, gcc). Only `src/wb_budget.c` is compiled here.

## What a budget is

A named byte counter with a limit: `used`, `peak`, `over`. Every arena allocation is
charged to the budget `"arena"`; the first charge past the limit raises the ordinary Lua
error `not enough memory`, which a script can catch with `pcall`.

```c
int wb_lv_set_memlimit(wb_lv *L, size_t bytes);   /* 0 removes the limit */
```

The host sets it, or `WUA_MEMLIMIT_MB=8 ./build/wf.exe script.lua` does the same from
the environment. Without a limit the charge path is not entered at all, so an
unconstrained program pays nothing for the accounting.

```
$ WUA_MEMLIMIT_MB=8 ./build/wf.exe gc1.lua
/path/gc1.lua:1: not enough memory
$ WUA_MEMLIMIT_MB=64 ./build/wf.exe gc1.lua
before=21 after=24597 delta=24576
```

`tests/wb_lv_test.c` holds the gate: an 8 MB state must refuse a 400k-element table
*by name*, not by disappearing.

## What is deliberately not used

`wb_hive` and `wb_tagheap` are the interesting half of that library -- O(1) erase with
stable addresses, and reclamation by tag -- and Wua cannot use either yet, for a
concrete reason rather than a disinclination:

- `wb_hive` reclaims individual elements. Wua's collector marks for `__gc` and frees
  nothing, so there is no element to erase.
- `wb_tagheap` reclaims a whole tag. Wua has one allocation lifetime (the state), so
  every tag would be either permanent (no gain) or freed while still referenced.

Making either pay means giving the interpreter phase lifetimes -- a collector that
sweeps, or per-chunk allocation that ends when the chunk does. Vendoring them first and
finding a use afterwards would be the wrong order; the budget is the module whose
contract matches a problem that exists today.

## The per-element cost, measured

For scale, with the array part in place (`docs/perf-research.md`), 1,000,000 integer
elements:

- Wua: **16,400 KB** counted by `collectgarbage("count")`.
- PUC 5.4.8: 16,384 KB.

16 KB on 16 MB, i.e. the same number to within 0.1%.

It used to be 24,576 KB, and this file used to explain that as "the arena's bump-only
growth, not the layout". That explanation was wrong, and the measurement says so:
`collectgarbage("count")` reports the LIVE set, and the live set was 24 bytes per
element because `wb_lv_value` was 24 bytes -- PUC's `TValue` is 16. The growth blocks
are real, but they live in `arena_bytes`, not in `count`:

```
sizeof(wb_lv_value)                     24 -> 16
count, 1M integers                 24,576 -> 16,400 KB   (PUC 16,384)
arena_bytes, same program      64,586,264 -> 47,710,696
```

The 8 bytes were one member: `struct { wb_lv_cfn f; void *ud; } cf` inside the value
union. Everything else in the union is pointer-sized, so the pair alone forced the whole
union to 16 bytes and every value to 24. The pair now sits behind a pointer
(`struct wb_lv_cf *cf`) allocated once per C function -- a few hundred in a whole
interpreter -- and a value is 16 bytes, the same as PUC's. Nothing else about a value
changed: the tag, the length, the union members and their meanings are all as before.

Two things fall out of that:

- The arena still holds about 31 MB of growth blocks above the 16 MB live set; `count`
  does not report them because they are not live. Returning them is still the tagheap
  question above. An in-place grow (realloc the slab when the array is alone in it) was
  measured at 37.3 MB of arena, but a moving block is only safe where no live pointer
  into it exists, and `agrow`'s callers can hold one across the call. It is not shipped.
- The 16-byte layout exposed a latent GC bug rather than causing one: `bc_run_body`
  skipped clearing the register window for protos that "cannot allocate", on the theory
  that no collection can run inside such a frame. A collection can still run *under* it,
  and the frame's root entry is still registered, so the collector walked slots that
  held whatever the previous call at that C stack depth had left. With 24-byte values
  that garbage usually did not look like a pointer; with 16 it did, and `cstack.lua`
  crashed in `gcmark` at -O2 (and passed at -O0, which is what made it a layout
  question instead of a correctness one). The window is cleared unconditionally again.

## Per shape, against the reference

`tests/mem_parity.py` is the gate: each case runs under Wua and under `lua54ref.exe` and
prints both numbers and the ratio. The bound is stated there and printed every run (1.30
by default, `MEM_BOUND=` to move it). Measured:

```
case                  wua        ref   ratio  what is counted
int-array-1m        16399      16404   1.000  the array part, values only
hash-1m             39078      24596   1.589  the hash part: keys and values, no array
str-200k             4111      12303   0.334  interned short strings
tables-100k         13782      10662   1.293  one table per element: header + array part
closures-100k        2063       9881   0.209  closures over an upvalue
mixed-50k            1039       4496   0.231  strings in the array part, not interned
```

Three cases are one third of PUC's footprint because short strings are interned once and
each element is 16 bytes; the array part matches to 0.1%. The two that were over the bound
and what took them there:

- **tables-100k, 2.392x -> 1.293x.** Two causes, both measured. A table's array part
  started at 8 slots, so `{i}` in 100,000 tables paid for seven unused values (255 bytes a
  table against 91); the first block is now sized to what is needed, and a table
  constructor that knows its field count (`wb_lv_table_new(L, nlist, nlist)`) allocates
  that size once. And the header itself: six `int` flags became one bitfield word, 112
  bytes -> 88 (PUC's is 56 plus its node array).
- **hash-1m, still 1.589x, and this is the open one.** A hash entry is 40 bytes
  (`wb_lv_kv`: key 16 + value 16 + two flag bytes plus alignment) against PUC's 24-byte
  node, and the table grows at 3/4 load. Making an entry 32 bytes means folding
  `used`/`tomb`/`dead` into the key slot -- a nil key is never legal in Lua, so `k.t` can
  carry the state -- which touches every hash path; that is the next step, and the gate
  will say when it lands.
