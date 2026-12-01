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

- Wua: 24,576 KB counted by `collectgarbage("count")` -- 16 MB of values plus the
  growth blocks the arena cannot return.
- PUC 5.4.8: 16,384 KB.

The 1.5x is the arena's bump-only growth, not the layout. Returning those blocks is the
tagheap question above.
